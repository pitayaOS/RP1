//
//  RP1XHCI.cpp
//  RP1XHCI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#if RP1_MACOS == 27
#include "RP1RequestPool.hpp"
#endif
#include "RP1XHCI.hpp"
#include "Log.hpp"

#define super AppleUSBXHCI
OSDefineMetaClassAndStructors(RP1XHCI, AppleUSBXHCI)

PI_LOG_LEVEL;

// MARK: - What both controllers share

// They start at the same time.
static IOLock *gStartLock = IOLockAlloc();

// RP1's window to memory, the same for both. Here because the segment function below gets no argument of ours.
static RP1Chip::Window gWindow;

namespace {

class StartLocker
{
public:
    StartLocker() { IOLockLock(gStartLock); }
    ~StartLocker() { IOLockUnlock(gStartLock); }
    StartLocker(const StartLocker &) = delete;
    StartLocker &operator=(const StartLocker &) = delete;
};

/// Device memory, mapped uncached.
class DeviceRegisters
{
public:
    explicit DeviceRegisters(IOMemoryMap *map) : _base(reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress())) { }
    uint32_t read(uint32_t offset) const { return *reinterpret_cast<volatile uint32_t *>(_base + offset); }
    void write(uint32_t offset, uint32_t value) const { *reinterpret_cast<volatile uint32_t *>(_base + offset) = value; }

private:
    volatile uint8_t *_base;
};

/// Memory that is there already.
struct Place {
    void *at;
};

} // namespace

inline void *operator new(size_t, Place place) noexcept { return place.at; }

uint64_t ControllerAccess::microseconds() const
{
    uint64_t now, nanoseconds;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &nanoseconds);
    return nanoseconds / NSEC_PER_USEC;
}

void ControllerAccess::waitMicroseconds(uint32_t microseconds) const
{
    if (microseconds >= 1000) {
        IOSleep((microseconds + 999) / 1000);
    } else {
        IODelay(microseconds);
    }
}

/// What the Pi 5's own device tree says of both controllers, in its nodes usb@200000 and usb@300000. The node of ours does not repeat it.
static const struct {
    const char *name;
    uint8_t length;
    char value[5];
} kBoard[] = {
    { "dr_mode", 5, "host" }, { "snps,axi-pipe-limit", 1, { 8 } }, { "snps,dis_rxdet_inp3_quirk", 0, { } }, { "snps,enhanced-nak-fs-quirk", 0, { } },
    { "snps,parkmode-disable-ss-quirk", 0, { } }, { "snps,parkmode-disable-fsls-quirk", 0, { } }, { "snps,tx-max-burst", 1, { 8 } }, { "snps,tx-thr-num-pkt", 1, { 2 } },
};

/// What was written to memory before is there for the controller before it sees a register change, and the other way round. Outer
/// shareable: RP1 is not in the processors' inner domain.
static inline void barrier()
{
    __asm__ volatile ("dmb osh" ::: "memory");
}

/// The addresses of a transfer, for IODMACommand: as RP1 sees them.
static bool outputRP1Segment(IODMACommand *, IODMACommand::Segment64 segment, void *segments, UInt32 index)
{
    uint64_t bus;
    if (!gWindow.toBus(segment.fIOVMAddr, segment.fLength, bus)) {
        return false;
    }
    static_cast<IODMACommand::Segment64 *>(segments)[index] = { bus, segment.fLength };
    return true;
}

/// A property of the device tree that is `count` numbers.
template <class Number, size_t count>
static bool readNumbers(IOService *provider, const char *name, Number (&numbers)[count])
{
    auto data = OSDynamicCast(OSData, provider->getProperty(name));
    if (data == nullptr || data->getLength() != sizeof(numbers)) {
        PiError("%s: the device tree's `%s` is missing or not %lu numbers of %lu bits", provider->getName(), name, count, 8 * sizeof(Number));
        return false;
    }
    memcpy(numbers, data->getBytesNoCopy(), sizeof(numbers));
    return true;
}

// MARK: - IOService

bool RP1XHCI::start(IOService *provider)
{
    PiLogStart();
    // A node of the same name may also be in arm-io, outside of RP1's, where nobody opens RP1's way to memory for us.
    if (provider->getProperty("rp1-nub") == nullptr) {
        PiError("%s: not on a nub of RP1: its node has to be below RP1's", provider->getName());
        return false;
    }
    _countLock = IOLockAlloc();
    // If this fails, free() releases what there is.
    _powerCall = thread_call_allocate(cyclePower, this);
    if (_countLock == nullptr || _powerCall == nullptr || !prepareMemory(provider) || !prepareHardware(provider)) {
        return false;
    }
    publishWhatIsRead();
    // RP1 keeps its power while the machine sleeps, and the controllers their state. Apple's ports ask for this when they are made: only then is a device suspended in sleep.
    // Without it each one counts as switched off: after the wake nobody resumes its pipes, and the first request to a disk is refused, so that it is set up anew while it is mounted.
    setProperty("kUSBSleepSupported", kOSBooleanTrue);
    return super::start(provider);
}

void RP1XHCI::free()
{
    endLooking();
#if RP1_MACOS == 26
    _commandPool.reset();
    _commandWorkLoop.reset();
#endif
    _dmaMapper.reset();
    _registers.reset();
    if (_powerCall != nullptr) {
        thread_call_free(_powerCall);           // not under way: it holds a reference to us
        _powerCall = nullptr;
    }
    if (_countLock != nullptr) {
        IOLockFree(_countLock);
        _countLock = nullptr;
    }
    super::free();
}

bool RP1XHCI::prepareMemory(IOService *provider)
{
    uint64_t range[2];
    if (!readNumbers(provider, "dma-window", range)) {
        return false;
    }
    const RP1Chip::Window window = { range[0], range[1] };
    {
        StartLocker locker;
        if (gWindow.size != 0 && !(gWindow == window)) {
            PiError("%s: the controllers' windows differ", provider->getName());
            return false;
        }
        gWindow = window;
    }

    // AppleUSBHostController's options for the memory of all its rings and contexts. init() set them, to 3 or 0x703.
    // It is a protected field without a name or accessor, hence the check that it is what we think. The one behind it in macOS 27, which getBufferOptions()
    // reads, is for the buffers of transfers and stays as it is, 0: they are cached, and the DMA commands look after that.
    constexpr size_t kBufferOptions = RP1_MACOS == 26 ? 1324 : 1452;
    auto options = reinterpret_cast<IOOptionBits *>(reinterpret_cast<uint8_t *>(this) + kBufferOptions);
    if ((*options & ~static_cast<IOOptionBits>(kIOMapCacheMask)) != kIODirectionInOut) {
        PiError("this is not the AppleUSBHostController we know (0x%x)", *options);
        return false;
    }
    *options = IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache;

    _dmaMapper = RP1DMAMapper::withWindow(window);
#if RP1_MACOS == 27
    return static_cast<bool>(_dmaMapper);
#else
    _commandWorkLoop.reset(IOWorkLoop::workLoop(), OSNoRetain);
    if (!_dmaMapper || !_commandWorkLoop) {
        return false;
    }
    // One piece of memory becomes one transfer block, which takes 64 KiB: nobody above us cuts it. And with an alignment Apple's pool copies each transfer that is shorter than a page through a buffer
    // of its own: the controller does not see the caches, so a line that the data shared with something else could be written back over what has just arrived. Not so isochronous ones: they ask for the least
    // alignment, 1, and have to get it, as their frames begin anywhere in one buffer.
    constexpr uint32_t kLongestPiece = 64 * 1024, kCacheLine = 64;
    _commandPool.reset(AppleUSBHostDMACommandPool::withSpecification(_commandWorkLoop.get(), outputRP1Segment, 0, 64, kLongestPiece,
                                                                     IODMACommand::kNonCoherent, 0, kCacheLine, 1, nullptr), OSNoRetain);
    return static_cast<bool>(_commandPool);
#endif
}

/// The registers are the nub's device memory, where AppleUSBXHCI looks for them too.
bool RP1XHCI::mapRegisters(IOService *provider)
{
    const uint64_t needed = _isDWC3 ? 0x10000 : 0x4000;
    _registers.reset(provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache), OSNoRetain);
    if (!_registers || _registers->getLength() < needed) {
        PiError("%s: the nub has no registers of 0x%llx bytes", provider->getName(), needed);
        return false;
    }
    return true;
}

/// What is odd about a controller that is used all the same.
static void tellNotes(const char *name, const RP1USB::Report &report)
{
    for (size_t i = 0; i < report.noteCount; i++) {
        const auto &[reason, at, reading, wanted] = report.notes[i];
        PiBasic("%s: noticed: %s (register %x: %08x, expected %08x)", name, RP1USB::words(reason), at, reading, wanted);
    }
    if (report.moreNotes) {
        PiBasic("%s: noticed more than that", name);
    }
}

bool RP1XHCI::prepareHardware(IOService *provider)
{
    _isDWC3 = provider->getProperty("snps,dwc3") != nullptr;
    if (!mapRegisters(provider)) {
        return false;
    }
    for (unsigned i = 0; i < kEventRings; i++) {
        int type;
        if (provider->getInterruptType(i, &type) != kIOReturnSuccess || (type & kIOInterruptTypeLevel) != 0) {
            PiError("%s: the device tree's `interrupts` are not three edges", provider->getName());
            return false;
        }
    }

    RP1USB::Wishes wishes;
    for (const auto &[name, length, value] : kBoard) {
        wishes.take(name, value, length);
    }
    _prepared = new (Place { _controllerMemory }) Prepared(_registers.get(), _isDWC3 ? RP1USB::Chip::dwc3(wishes) : RP1USB::Chip::otherXhci());
    const RP1USB::Report report = _prepared->usb.prepare();
    // No document of this very DWC3 is public, so the log is where one sees what it had by itself and whether it keeps what is written
    const auto look = [&](const char *when, bool read, uint32_t RP1USB::ChipSetting::*moment) {
        const auto &chip = report.chip;
        static_assert(RP1USB::kChipSettings == 10);
        if (read) {
            PiDetail("%s: bus settings %s: %08x %08x, threshold %08x, control %08x %08x, pipe %08x; and %08x %08x %08x %08x", provider->getName(), when, chip[0].*moment, chip[1].*moment,
                chip[2].*moment, chip[4].*moment, chip[5].*moment, chip[8].*moment, chip[3].*moment, chip[6].*moment, chip[7].*moment, chip[9].*moment);
        }
    };
    look("found", report.foundRead, &RP1USB::ChipSetting::found);
    look("after the reset", report.afterResetRead, &RP1USB::ChipSetting::afterReset);
    look("set", report.nowRead, &RP1USB::ChipSetting::now);
    tellNotes(provider->getName(), report);
    if (!report.right()) {
        PiError("%s: %s (register %x: %08x, wanted %08x; USBCMD %08x USBSTS %08x before)", provider->getName(), report.text(), report.at, report.reading, report.wanted,
            report.commandFound, report.statusFound);
        return false;
    }
    if (report.only32BitAddresses) {
        PiError("%s: the controller has no 64-bit addresses, and RP1 sees the Pi's memory only above 4 GiB", provider->getName());
        return false;
    }
    _operational = report.operationalStart;
    _ports = report.ports;
    PiBasic("%s: xHCI %x.%02x, %u ports, %u slots, %u interrupters, DWC3 %08x, on RP1's nub", provider->getName(), report.version >> 8, report.version & 0xff, report.ports,
        report.slots, report.interrupters, _isDWC3 ? report.core : 0);
    return true;
}

// MARK: - Properties made at each reading

/// They end with this object's property table, so with the object.
void RP1XHCI::publishWhatIsRead()
{
    OSSharedPtr<OSSerializer> ports(OSSerializer::forTarget(this, serializePorts), OSNoRetain), enumerations(OSSerializer::forTarget(this, serializeEnumerations), OSNoRetain),
        failures(OSSerializer::forTarget(this, serializeFailures), OSNoRetain);
    if (failures) {
        setProperty("Failures", failures.get());
    }
    if (ports) {
        setProperty("Ports", ports.get());
    }
    if (enumerations) {
        setProperty("Enumerations", enumerations.get());
    }
}

static void add(OSDictionary *to, const char *key, uint32_t value)
{
    OSSharedPtr<OSNumber> number(OSNumber::withNumber(value, 32), OSNoRetain);
    if (number) {
        to->setObject(key, number.get());
    }
}

bool RP1XHCI::serializePorts(void *target, void *, OSSerialize *serializer)
{
    auto self = static_cast<RP1XHCI *>(target);
    OSSharedPtr<OSDictionary> ports(OSDictionary::withCapacity(4), OSNoRetain);
    if (!ports) {
        return false;
    }
    if (!self->isInactive() && self->_registers) {
        const DeviceRegisters registers(self->_registers.get());
        for (uint32_t n = 1; n <= self->_ports && n <= 15; n++) {      // a location ID has room for 15
            const auto port = RP1Chip::Port::read(self->_operational, registers, n);
            OSSharedPtr<OSDictionary> entry(OSDictionary::withCapacity(4), OSNoRetain);
            OSSharedPtr<OSString> link(OSString::withCString(port.link()), OSNoRetain);
            if (!entry || !link) {
                return false;
            }
            entry->setObject("Link", link.get());
            entry->setObject("Connected", port.isConnected() ? kOSBooleanTrue : kOSBooleanFalse);
            add(entry.get(), "PORTSC", port.status);
            add(entry.get(), "PORTPMSC", port.power);
            char name[4];
            snprintf(name, sizeof(name), "%u", n);
            ports->setObject(name, entry.get());
        }
    }
    return ports->serialize(serializer);
}

/// { location ID: how often }
template <class Counts>
static bool serializePlaces(const Counts &counts, OSSerialize *serializer)
{
    OSSharedPtr<OSDictionary> all(OSDictionary::withCapacity(4), OSNoRetain);
    if (!all) {
        return false;
    }
    for (const auto &[location, times] : counts.places) {
        if (times != 0) {
            char name[9];
            snprintf(name, sizeof(name), "%08x", location);
            add(all.get(), name, times);
        }
    }
    return all->serialize(serializer);
}

bool RP1XHCI::serializeEnumerations(void *target, void *, OSSerialize *serializer)
{
    auto self = static_cast<RP1XHCI *>(target);
    IOLockLock(self->_countLock);
    const auto enumerations = self->_enumerations;
    IOLockUnlock(self->_countLock);
    return serializePlaces(enumerations, serializer);
}

bool RP1XHCI::serializeFailures(void *target, void *, OSSerialize *serializer)
{
    auto self = static_cast<RP1XHCI *>(target);
    IOLockLock(self->_countLock);
    const auto failures = self->_failures;
    IOLockUnlock(self->_countLock);
    return serializePlaces(failures, serializer);
}

// MARK: - AppleUSBHostController

IOUSBHostDevice *RP1XHCI::createDevice(tInternalUSBHostConnectionSpeed speed, unsigned int location, unsigned int options)
{
    IOLockLock(_countLock);
    _enumerations.count(location);
    IOLockUnlock(_countLock);
    IOUSBHostDevice *device = super::createDevice(speed, location, options);
    IOLockLock(_countLock);
    const bool hangs = _failures.record(location, device != nullptr);
    if (hangs) {
        _hangs = location;
    }
    IOLockUnlock(_countLock);
    if (hangs && !isInactive()) {
        retain();
        if (thread_call_enter(_powerCall)) {        // was on its way already
            release();
        }
    }
    return device;
}

/// On a thread of its own, as it sleeps and Apple's driver waits for createDevice().
void RP1XHCI::cyclePower(thread_call_param_t owner, thread_call_param_t)
{
    auto self = static_cast<RP1XHCI *>(owner);
    IOLockLock(self->_countLock);
    const uint32_t location = self->_hangs;
    IOLockUnlock(self->_countLock);
    const uint32_t port = RP1Chip::rootPort(location);
    IOService *nub = self->getProvider();
    IODeviceMemory *registers = nub != nullptr && !self->isInactive() ? nub->getDeviceMemoryWithIndex(0) : nullptr;
    IOReturn result = kIOReturnNotAttached;
    if (port != 0 && registers != nullptr) {
        OSSharedPtr<const OSSymbol> name(OSSymbol::withCString("rp1-cycle-usb-power"), OSNoRetain);
        result = nub->callPlatformFunction(name.get(), true, reinterpret_cast<void *>(registers->getPhysicalAddress()), reinterpret_cast<void *>(static_cast<uintptr_t>(port)),
                                           nullptr, nullptr);
    }
    PiError("%08x: the device there takes no address, %u times in a row. %s", location, self->_failures.kMany,
        port == 0 ? "It is behind a hub, whose power is not ours: pull it and plug it in again" :
        result == kIOReturnSuccess ? "Nothing else is plugged in: all ports were without power for a moment" :
        result == kIOReturnBusy ? "Pull it and plug it in again: the ports have one switch, and something else is plugged in" :
        result == kIOReturnNotPermitted ? "Pull it and plug it in again: the ports were without power less than 10 minutes ago" : "Pull it and plug it in again");
    self->release();
}

IOMapper *RP1XHCI::copyMapper()
{
    return OSSharedPtr<RP1DMAMapper>(_dmaMapper).detach();      // the caller releases it
}

#if RP1_MACOS == 26
IODMACommand *RP1XHCI::getDMACommand(unsigned int alignment, unsigned int length)
{
    IODMACommand *command = _commandPool->getCommand(alignment, length);
    if (command != nullptr) {
        // Apple prepares the pool's own buffers once and for all, for machines whose devices see the caches. Here each transfer has to clean them and flush them, which only happens from the first prepare()
        // to the last complete(). To the others, which nobody has prepared yet, this does nothing.
        command->complete(false, false);
    }
    return command;
}

void RP1XHCI::returnDMACommand(IODMACommand *command)
{
    _commandPool->returnCommand(command);
}
#endif

void RP1XHCI::hardwareException(unsigned int exception)
{
    const DeviceRegisters registers(_registers.get());
    const uint32_t operational = _operational;     // not read again: if RP1 does not answer, that would be all ones, and an access at an odd address ends in a panic
    PiError("%s: exception 0x%x, %s; USBCMD %08x USBSTS %08x", getProvider()->getName(), exception, stringFromHardwareException(exception),
        registers.read(operational), registers.read(operational + 4));
    // Before the recovery, which sets the controller back: was the event there, and only the interrupt's way or a thread late? Or had the controller not written it?
    const auto waiting = RP1Chip::Waiting::read(registers, _registers->getLength());
    PiError("%s: %s (%08x %08x)", getProvider()->getName(), waiting.describe(), waiting.management, waiting.dequeue);
    super::hardwareException(exception);
}

// MARK: - AppleUSBXHCI

#if RP1_MACOS == 27
AppleUSBRequestPool *RP1XHCI::createRequestPool(IOWorkLoop *workLoop, IOUSBHostIOSource *source)
{
    return makeRequestPool(workLoop, source, this, outputRP1Segment);
}
#endif

IOReturn RP1XHCI::reset()
{
    const IOReturn result = super::reset();
    if (result == kIOReturnSuccess && _isDWC3) {
        const RP1USB::Report report = _prepared->usb.renew();
        tellNotes(getProvider()->getName(), report);
        if (report.right() && !report.knownHalted) {        // then nothing was written, and it runs without the board's settings
            PiError("%s: the controller runs right after a reset", getProvider()->getName());
        }
        if (!report.right()) {
            PiError("%s: the DWC3 is gone after a reset: %s (register %x: %08x, wanted %08x)", getProvider()->getName(), report.text(), report.at, report.reading, report.wanted);
            return kIOReturnNoDevice;
        }
    }
    return result;
}

// In sleep Apple's class halts the controller, and a halted one sends no interrupt. A PC is woken by PCI then, which RP1's controllers are no part of. But the kernel of
// this board switches nothing off but the other cores, and asks its drivers every 30 ms whether somebody wants the machine: so the ports are looked at. What Apple's class
// does stays as it is, and it finds the device's signal by itself when it goes on.

/// Each port's state, for the log: "1 empty, 2 U3, 3 empty".
struct PortStates {
    char text[128] = "";

    PortStates(uint32_t operational, const DeviceRegisters &registers, uint32_t ports)
    {
        for (uint32_t number = 1, used = 0; number <= ports && used < sizeof(text); number++) {
            const auto port = RP1Chip::Port::read(operational, registers, number);
            used += static_cast<uint32_t>(snprintf(text + used, sizeof(text) - used, "%s%u %s", number == 1 ? "" : ", ", number, port.isConnected() || port.status == ~0u ? port.link() : "empty"));
        }
    }
};

/// The states are AppleUSBHostController's: 0 off, 1 asleep, 2 suspended, 3 and 4 on.
IOReturn RP1XHCI::lowerOnePowerStateTo(unsigned long state)
{
    endLooking();
    const IOReturn result = super::lowerOnePowerStateTo(state);
    if (state == 1 && result == kIOReturnSuccess) {
        const DeviceRegisters registers(_registers.get());
        _sleepingPorts.begin(_operational, registers, _ports);
        const bool isEmpty = _sleepingPorts.watched == 0;
        _looking = !isEmpty && askInSleep(true);
        const PortStates states(_operational, registers, _ports);
        PiDetail("%s: asleep, ports: %s; %s", getProvider()->getName(), states.text, isEmpty ? "nothing is plugged in" : _looking ? "a device can wake the machine" : "nobody looks");
        if (!isEmpty && !_looking) {
            PiError("%s: the kernel does not look at the ports in sleep: NO KEY WAKES THE MACHINE", getProvider()->getName());
        } else if (_sleepingPorts.awake() != 0) {
            PiError("%s: ports %x are not suspended, though the machine sleeps: their devices cannot wake it (%s)", getProvider()->getName(), _sleepingPorts.awake(), states.text);
        }
    }
    return result;
}

IOReturn RP1XHCI::raiseOnePowerStateTo(unsigned long state)
{
    const bool looked = _looking;
    endLooking();
    if (looked) {
        const PortStates states(_operational, DeviceRegisters(_registers.get()), _ports);
        PiDetail("%s: wakes after %u looks, ports: %s", getProvider()->getName(), _sleepingPorts.looks, states.text);
    }
    if (const auto &[number, status] = _sleepingPorts.woken; looked && number != 0) {
        PiDetail("%s: port %u asked for waking at look %u: %08x, and %08x when the sleep began", getProvider()->getName(), number, _sleepingPorts.looks, status,
            _sleepingPorts.before[number - 1]);
    }
    return super::raiseOnePowerStateTo(state);
}

/// In sleep, with interrupts off and all else standing still: registers and our own memory only.
UInt32 RP1XHCI::lookForKey(void *driver)
{
    auto self = static_cast<RP1XHCI *>(driver);
    return self->_sleepingPorts.look(self->_operational, DeviceRegisters(self->_registers.get())) ? 1 : 0;      // a person
}

/// False: this kernel does not ask, or all its places are taken.
bool RP1XHCI::askInSleep(bool on)
{
    OSSharedPtr<const OSSymbol> name(OSSymbol::withCStringNoCopy("bcm2712-wake-check"), OSNoRetain);
    return name && getPlatform()->callPlatformFunction(name.get(), false, reinterpret_cast<void *>(&RP1XHCI::lookForKey), this, reinterpret_cast<void *>(on ? 1ul : 0ul),
                                                       const_cast<char *>("USB")) == kIOReturnSuccess;
}

void RP1XHCI::endLooking()
{
    if (_looking) {
        _looking = false;
        askInSleep(false);
    }
}

UInt16 RP1XHCI::regRead16(unsigned long long base, unsigned int offset)
{
    const UInt16 value = super::regRead16(base, offset);
    barrier();
    return value;
}

UInt32 RP1XHCI::regRead32(unsigned long long base, unsigned int offset)
{
    const UInt32 value = super::regRead32(base, offset);
    barrier();
    return value;
}

UInt64 RP1XHCI::regRead64(unsigned long long base, unsigned int offset)
{
    const UInt64 value = super::regRead64(base, offset);
    barrier();
    return value;
}

void RP1XHCI::regWrite32(unsigned long long base, unsigned int offset, unsigned int value)
{
    barrier();
    super::regWrite32(base, offset, value);
}

void RP1XHCI::regWrite64(unsigned long long base, unsigned int offset, unsigned long long value)
{
    barrier();
    super::regWrite64(base, offset, value);
}
