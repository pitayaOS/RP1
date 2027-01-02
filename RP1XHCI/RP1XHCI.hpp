//
//  RP1XHCI.hpp
//  RP1XHCI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Apple's AppleUSBXHCI on the USB controllers of the Raspberry Pi 5's RP1. Apple's driver runs the controller, unpatched; this class
//  overrides the methods through which it meets the hardware:
//
//    rings, contexts     allocated uncached and in one piece, and addressed through RP1DMAMapper, which knows where RP1 sees memory
//    transfers           commands of our own: the kernel does the cache maintenance, our segment function the addresses. In macOS 26 they come from a pool of the driver's, in macOS 27 each
//                        endpoint has one, see RP1RequestPool.hpp
//    registers           a barrier that reaches RP1 before each write (the doorbells too) and after each read
//    reset               the DWC3's own registers again
//    exceptions          a message; Apple's driver halts the controller without one
//    new devices         counted, for the property `Enumerations`. If one takes no address three times in a row, RP1 is asked to take the ports' power away for a
//                        moment, which it does only if nothing else is plugged in: a mounted disk would lose its power too
//
//  Two properties are for whoever looks for a fault, and are made when somebody reads them, with `ioreg -r -c RP1XHCI -d1 -w0`:
//    Ports               for each port its link's state (U0 to U3 and so on) and the registers PORTSC and PORTPMSC. They are only read, and the USB link does not
//                        notice. One reading is one moment: a link that rests between transfers has to be asked more than once
//    Enumerations        how often macOS began to enumerate a device at each location ID, also in vain
//    Failures            how often in a row a device took no address, at each location ID at which the last one did not
//
//  The provider is a nub of the base driver RP1, which has opened RP1's way to memory and has its interrupts. We touch nothing
//  of RP1's but the controller. From the nub (its node is in DeviceTree/usb-rp1.dtsi):
//    device memory       the controller's registers
//    interrupts          three edges, one for each event ring that AppleUSBXHCI uses. It puts transfers on ring 1 whether or not that has an
//                        interrupt, and without one sees them only when ring 0 has something
//    dma-window          <base size>, 64 bits each: the bus address of physical address 0, and how much memory is there
//    snps,dwc3           there if it is one (QEMU's is not)
//

#ifndef RP1XHCI_hpp
#define RP1XHCI_hpp

#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSSharedPtr.h>
// Apple's classes differ from one macOS to the next, so each has a program of its own. RP1_MACOS says which one this is, a setting of the target
#if RP1_MACOS == 26
#include "AppleUSBXHCI.hpp"
#elif RP1_MACOS == 27
#include "AppleUSBXHCI27.hpp"
#else
#error "RP1_MACOS has to be 26 or 27"
#endif
#include "RP1DMAMapper.hpp"
#include "RP1Hardware.hpp"
#include "USBController.hpp"

/// The controller's registers and the time, for USBController.hpp. A read or write reaches RP1 in its order with memory.
class ControllerAccess
{
public:
    explicit ControllerAccess(IOMemoryMap *map) : _base(reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress())) { }
    uint32_t read32(uint32_t at) const { return *reinterpret_cast<volatile uint32_t *>(_base + at); }
    void write32(uint32_t at, uint32_t value) const { *reinterpret_cast<volatile uint32_t *>(_base + at) = value; }
    void write8(uint32_t at, uint8_t value) const { _base[at] = value; }
    uint64_t microseconds() const;
    void waitMicroseconds(uint32_t microseconds) const;

private:
    volatile uint8_t *_base;
};

class RP1XHCI : public AppleUSBXHCI
{
    OSDeclareDefaultStructors(RP1XHCI)

public:
    // IOService
    bool start(IOService *provider) override;
    void free() override;

    // AppleUSBHostController
    IOMapper *copyMapper() override;
#if RP1_MACOS == 26
    IODMACommand *getDMACommand(unsigned int alignment, unsigned int length) override;
    void returnDMACommand(IODMACommand *command) override;
#endif
    void hardwareException(unsigned int exception) override;
    IOUSBHostDevice *createDevice(tInternalUSBHostConnectionSpeed speed, unsigned int location, unsigned int options) override;

    // AppleUSBXHCI
#if RP1_MACOS == 27
    AppleUSBRequestPool *createRequestPool(IOWorkLoop *workLoop, IOUSBHostIOSource *source) override;
#endif
    IOReturn reset() override;
    IOReturn lowerOnePowerStateTo(unsigned long state) override;
    IOReturn raiseOnePowerStateTo(unsigned long state) override;
    UInt16 regRead16(unsigned long long base, unsigned int offset) override;
    UInt32 regRead32(unsigned long long base, unsigned int offset) override;
    UInt64 regRead64(unsigned long long base, unsigned int offset) override;
    void regWrite32(unsigned long long base, unsigned int offset, unsigned int value) override;
    void regWrite64(unsigned long long base, unsigned int offset, unsigned long long value) override;

private:
    static constexpr unsigned kEventRings = 3;

    bool prepareMemory(IOService *provider);
    bool prepareHardware(IOService *provider);
    bool mapRegisters(IOService *provider);
    void publishWhatIsRead();
    static bool serializePorts(void *target, void *, OSSerialize *serializer);
    static bool serializeEnumerations(void *target, void *, OSSerialize *serializer);
    static bool serializeFailures(void *target, void *, OSSerialize *serializer);
    static UInt32 lookForKey(void *driver);
    bool askInSleep(bool on);
    void endLooking();
    static void cyclePower(thread_call_param_t self, thread_call_param_t);

    OSSharedPtr<IOMemoryMap> _registers;
    OSSharedPtr<RP1DMAMapper> _dmaMapper;
#if RP1_MACOS == 26
    OSSharedPtr<IOWorkLoop> _commandWorkLoop;
    OSSharedPtr<AppleUSBHostDMACommandPool> _commandPool;
#endif
    IOLock *_countLock;                                     ///< of the next three
    RP1Chip::Enumerations<32> _enumerations;
    RP1Chip::Failures<8> _failures;
    uint32_t _hangs;                                        ///< The location ID for cyclePower()
    thread_call_t _powerCall;
    /// Made in _controllerMemory once the registers are mapped, as it refers to them
    struct Prepared {
        explicit Prepared(IOMemoryMap *map, const RP1USB::Chip &chip) : access(map), usb(access, map->getLength(), chip) { }
        ControllerAccess access;
        RP1USB::Controller<ControllerAccess> usb;
    };
    alignas(Prepared) uint8_t _controllerMemory[sizeof(Prepared)];
    Prepared *_prepared;
    RP1Chip::SleepingPorts _sleepingPorts;
    bool _looking;                                          ///< The kernel calls lookForKey() while the machine sleeps
    uint32_t _operational, _ports;                          ///< Where the operational registers start, and how many ports there are
    bool _isDWC3;
};

#endif /* RP1XHCI_hpp */
