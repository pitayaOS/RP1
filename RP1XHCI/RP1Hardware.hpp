//
//  RP1Hardware.hpp
//  RP1XHCI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  What is particular to the two USB controllers in the Raspberry Pi 5's RP1. Each is a Synopsys DWC3 whose host side is a standard
//  xHCI, which Apple's AppleUSBXHCI drives. What that driver does not know about: the way out of the firmware's hands and the DWC3's own registers, in USBController.hpp;
//  and here the address at which RP1 sees the Pi's memory, what the ports' registers say, and which devices failed.
//
//  The way to that memory and that of the interrupts are the base driver's, RP1.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac against a model of the registers. A block of registers is
//  any type with `uint32_t read(uint32_t offset) const` and `void write(uint32_t offset, uint32_t value) const`, offsets in bytes.
//

#ifndef RP1Hardware_hpp
#define RP1Hardware_hpp

#include <stddef.h>
#include <stdint.h>

namespace RP1Chip {

constexpr uint32_t bit(unsigned n) { return 1u << n; }

// MARK: - xHCI

/// What a port's registers say about its link (chapter 5.4.8 and 5.4.9). Reading them changes nothing.
struct Port {
    uint32_t status;            ///< PORTSC
    uint32_t power;             ///< PORTPMSC. On a USB 3 port bits 0 to 7 are the time limit for U1, in microseconds, 8 to 15 that for U2, in 256 us; 0: never

    template <class Registers>
    static Port read(uint32_t operational, const Registers &registers, uint32_t number)     // from 1. `operational`: where the operational registers start
    {
        const uint32_t at = operational + 0x400 + 0x10 * (number - 1);
        return { registers.read(at), registers.read(at + 4) };
    }

    /// The link's state in the words of USB 3. On a USB 2 port U2 is its short sleep, L1, and U3 is suspended.
    const char *link() const
    {
        static constexpr const char *kNames[16] = { "U0", "U1", "U2", "U3", "Disabled", "RxDetect", "Inactive", "Polling", "Recovery", "Hot Reset", "Compliance",
                                                    "Test", "reserved", "reserved", "reserved", "Resume" };
        return status == ~0u ? "no answer" : (status & bit(9)) == 0 ? "no power" : kNames[status >> 5 & 0xf];
    }
    bool isConnected() const { return status != ~0u && (status & bit(0)) != 0; }
};

/// Which device asks for waking while the machine sleeps. Its port was put into U3 before, and leaves it by itself when the device signals, also while the controller is halted
/// (chapter 4.15.2). Reading that changes nothing, so Apple's driver finds the port as if nobody had looked. A device that is plugged in or pulled wakes nobody.
/// A port that is left on is looked at too: it may still be on its way into U3.
struct SleepingPorts {
    static constexpr uint32_t kMost = 32;
    uint32_t watched = 0;       ///< One bit for each port that had a device when the sleep began and has kept it since
    uint32_t suspended = 0;     ///< Those of them that have been in U3: only they can say that a device asks
    uint32_t looks = 0;
    uint32_t before[kMost] = { };                           ///< PORTSC of each port when the sleep began
    struct { uint32_t number, status; } woken = { 0, 0 };   ///< The port that asked first, from 1, and its PORTSC then. 0: none

    template <class Registers>
    void begin(uint32_t operational, const Registers &registers, uint32_t ports)
    {
        *this = { };
        for (uint32_t number = 1; number <= ports && number <= kMost; number++) {
            const Port port = Port::read(operational, registers, number);
            before[number - 1] = port.status;
            if (port.isConnected()) {
                watched |= bit(number - 1);
                if (state(port) == kU3 || state(port) == kResume) {     // the key may have been quicker than we
                    suspended |= bit(number - 1);
                }
            }
        }
    }

    /// Waits for nothing, so it may be called with interrupts off.
    template <class Registers>
    bool look(uint32_t operational, const Registers &registers)
    {
        looks++;
        for (uint32_t left = watched; left != 0; left &= left - 1) {
            const uint32_t index = static_cast<uint32_t>(__builtin_ctz(left));
            const Port port = Port::read(operational, registers, index + 1);
            if (port.status == ~0u) {
                return false;                                       // RP1 does not answer
            }
            if (!port.isConnected() || (port.status & kConnectChange) != 0) {
                watched &= ~bit(index);
                suspended &= ~bit(index);
            } else if (state(port) == kU3) {
                suspended |= bit(index);
            } else if (state(port) == kResume || ((suspended & bit(index)) != 0 && (state(port) == kRecovery || state(port) == kU0))) {
                if (woken.number == 0) {
                    woken = { index + 1, port.status };
                }
                return true;
            }
        }
        return false;
    }

    /// The ports whose device cannot ask for waking, unless they are suspended later.
    uint32_t awake() const { return watched & ~suspended; }

private:
    static constexpr uint32_t kU0 = 0, kU3 = 3, kRecovery = 8, kResume = 15, kConnectChange = bit(17);
    static uint32_t state(const Port &port) { return port.status >> 5 & 0xf; }
};

/// Does an event wait that nobody has taken? For the log, when Apple's driver has missed one (chapters 5.3.8 and 5.5.2). Reading it changes nothing.
struct Waiting {
    uint32_t management = ~0u;  ///< IMAN of the first interrupter: bit 0 says that an interrupt is pending. The status register's bit for that stays, as nobody clears it
    uint32_t dequeue = ~0u;     ///< Its ERDP: bit 3 is set from an interrupt until the events are taken

    /// `length`: of the registers. RTSOFF comes from the device, so it is looked at before it is used
    template <class Registers>
    static Waiting read(const Registers &registers, uint64_t length)
    {
        const uint32_t runtime = registers.read(0x18);
        return runtime == ~0u || uint64_t(runtime & ~31u) + 0x40 > length ? Waiting { } : Waiting { registers.read((runtime & ~31u) + 0x20), registers.read((runtime & ~31u) + 0x38) };
    }
    const char *describe() const
    {
        return management == ~0u ? "no answer" : (management & bit(0)) != 0 ? "an event waits that nobody has taken" : (dequeue & bit(3)) != 0 ? "events are being taken" : "no event waits";
    }
};

/// How often a device was enumerated at each place, named by its location ID. A place that finds no room is not counted.
template <size_t kPlaces>
struct Enumerations {
    struct Place { uint32_t location, times; } places[kPlaces];     ///< `times` is 0 behind the last

    void count(uint32_t location)
    {
        for (Place &place : places) {
            if (place.times == 0 || place.location == location) {
                place.location = location;
                place.times++;
                return;
            }
        }
    }
};

/// Places at which a device was seen but took no address, several times in a row: it hangs, or is broken. Apple's driver resets the port each time and gives up after eight.
template <size_t kPlaces>
struct Failures {
    static constexpr uint32_t kMany = 3;                            ///< One or two are nothing: a plug whose contacts still move

    struct Place { uint32_t location, times; } places[kPlaces];     ///< `times` in a row. A place with 0 is free

    /// True once in a row, when there are many. A row ends with a device that takes an address.
    bool record(uint32_t location, bool worked)
    {
        Place *free = nullptr;
        for (Place &place : places) {
            if (place.times == 0) {
                free = free != nullptr ? free : &place;
            } else if (place.location == location) {
                place.times = worked ? 0 : place.times + 1;
                return place.times == kMany;
            }
        }
        if (!worked && free != nullptr) {
            *free = { location, 1 };
        }
        return false;
    }
};

/// The port's number, from 1, if the place is a port of the controller itself, and 0 for one of a hub. In a location ID each digit after the first two is a port, from the controller outwards.
constexpr uint32_t rootPort(uint32_t location)
{
    return (location & 0xfffff) == 0 ? location >> 20 & 0xf : 0;
}

// MARK: - Memory

/// RP1 is behind PCIe: it sees the Pi's memory through a window in the bridge, not at the CPU's addresses.
struct Window {
    uint64_t base;              ///< The bus address of physical address 0
    uint64_t size;

    /// The bus address of `length` bytes at `physical`, if all of them are in the window.
    constexpr bool toBus(uint64_t physical, uint64_t length, uint64_t &bus) const
    {
        if (length == 0 || physical >= size || length > size - physical) {
            return false;
        }
        bus = base + physical;
        return true;
    }

    constexpr uint64_t toPhysical(uint64_t bus) const { return bus >= base && bus - base < size ? bus - base : 0; }

    constexpr bool operator==(const Window &other) const { return base == other.base && size == other.size; }
};

} // namespace RP1Chip

#endif /* RP1Hardware_hpp */
