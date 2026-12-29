//
//  RP1.hpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The base driver for RP1, the Raspberry Pi 5's I/O chip. It owns what RP1's devices share and publishes a nub for each device, which
//  is a child of RP1's node in the device tree. Documents/RP1.md says how and why; RP1Chip.hpp has the registers and the rules.
//
//  The node:
//    compatible          "raspberrypi,rp1"
//    registers           <address size>, physical, 64 bits each: RP1's peripherals, its MSI-X table, the PCIe bridge, the MIP. Not
//                        `reg`: IOKit cannot resolve that in this device tree
//    interrupts          the GIC's, 61: RP1's line n is the n-th. Edges
//    AAPL,phandle, interrupt-controller, #interrupt-cells = <2>
//                        so that the children's `interrupts` come to us
//    dma-devices         <offset kind>, 32 bits each: what in RP1 can write to memory. 1 is an xHCI, 2 the GEM
//    uart0-free          only in a tree in which the kernel has no console on UART0: a device may have it, its line 25 and GPIO 14 and 15
//
//  A child, all numbers 32 bits:
//    compatible          what its driver matches
//    reg                 <offset length> in RP1. The nub's device memory has them in this order
//    clocks              <register value>, offsets in clocks_main. Written in this order before the nub exists
//    pins                <GPIO control pad>. Written after the clocks
//    replaces            the names of the nodes beside RP1's that other drivers use for the same device. No nub while one of them exists
//    interrupts          <line type>: RP1's line; 0 is an edge, 1 a level. `interrupt-parent` must be RP1's node
//    needs-dma           there if the device reads or writes memory
//    header-pins         there for the header's driver alone: its `reg` may have the blocks of GPIO 0 to 27. Published after all others
//
//  The nub's properties are the child's, and:
//    rp1-nub             there, which tells a driver that it is not on a node outside of RP1's
//    dma-window          <base size>, 64 bits each, if it has `needs-dma`: the bus address of physical address 0, and how much memory is
//                        there. RP1 does not look into the caches
//    pin-holders         if it has `header-pins`: a dictionary, each device that has pins of the header, by its `pins-name` or else its own name, or "console", and a number
//                        whose bit n is GPIO n. Its driver must not write to these pins
//
//  Boot arguments:
//    rp1-test=1          administrators can make a false over-current and take the USB ports' power away, see setProperties()
//    rp1-usb-off=<ms>    how long the USB ports are without power at the start, and when a device hangs. 0: never
//    rp1-usb-ignore=<n>  see _portsIgnored
//
//  Nothing of RP1 is switched off at shutdown: the kernel saves the NVRAM late. The console (UART0, GPIO 14 and 15) is never
//  touched, but for a pull-up on its input, GPIO 15, unless the tree says `uart0-free`.
//

#ifndef RP1_hpp
#define RP1_hpp

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSSharedPtr.h>
#include "DeviceRegisters.hpp"
#include "RP1InterruptController.hpp"

class RP1 : public IOService
{
    OSDeclareDefaultStructors(RP1)

public:
    bool start(IOService *provider) override;
    void free() override;
    /// For a test, only with the boot argument rp1-test=1 and for administrators: { "TestOverCurrent" = milliseconds, 1 to 2000 } lets RP1's USB
    /// controllers see an over-current for so long. Returns when it is over. macOS then switches ports off: no USB disk may be mounted
    /// Under the same conditions { "TestPortPower" = milliseconds, 1 to 5000 } takes the power of all USB ports away for so long, whatever is plugged in.
    IOReturn setProperties(OSObject *properties) override;
    /// "rp1-cycle-usb-power", for the USB controllers' driver, through its nub: the USB ports lose their power for a moment, to cure a device that hangs. p1: the physical address of the
    /// controller's registers, p2: the port's number, from 1. All ports have one switch: kIOReturnBusy, and nothing is done, if anything is plugged in elsewhere. Sleeps.
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    using IOService::callPlatformFunction;

private:
    enum Block { peripherals, messageTable, bridge, mip, kBlocks };
    struct PhysicalRange { uint64_t address, size; };

    bool mapRegisters(IOService *provider);
    void findMasters(IOService *provider);
    void logState() const;
    void logMasters(const char *when) const;
    void prepareInterrupts(IOService *provider);
    void publishDevices(IOService *provider);
    bool publish(IORegistryEntry *entry, IORegistryEntry *neighbours, uint32_t phandle);
    bool hold(const char *name, uint32_t pins);
    bool openMemory();
    bool isUSB(IORegistryEntry *entry) const;
    IOReturn cyclePortPower(uint32_t milliseconds, bool forDevice);
    static constexpr size_t kControllers = 2;               ///< For USB
    void readPorts(RP1Chip::PortStates (&states)[kControllers]) const;
    void logCut(const RP1Chip::PortStates (&before)[kControllers]) const;

    PhysicalRange _ranges[kBlocks];
    OSSharedPtr<IOMemoryMap> _maps[kBlocks];
    RP1Chip::Claims *_claims;
    DeviceLink *_link;                                      ///< None without the bridge, the MIP or the MSI-X table
    IOLock *_linkLock;
    OSSharedPtr<OSDictionary> _pinHolders;
    OSSharedPtr<RP1InterruptController> _interrupts;     ///< None without the GIC's interrupts
    RP1Chip::Master _masters[RP1InterruptController::kMaxMasters];
    size_t _masterCount;
    enum { untried, open, failed } _memory;
    bool _uart0Free;                                        ///< `uart0-free`
    bool _testing;                                          ///< rp1-test=1
    UInt32 _testRuns;                                       ///< Also while the ports are without power
    uint32_t _portsOff;                                     ///< How long the USB ports are without power, in milliseconds: rp1-usb-off
    RP1Chip::PowerCuts _powerCuts;                          ///< For devices that hang. Whoever has _testRuns may use it
    uint32_t _portsIgnored;                                 ///< rp1-usb-ignore, for tests: what is plugged in there does not count. Bit n is port n of the first controller, bit 16 + n of the second. A socket has two ports, one for USB 2 and one for USB 3
};

#endif /* RP1_hpp */
