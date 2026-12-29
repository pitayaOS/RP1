//
//  RP1Header.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The header's pins of a Raspberry Pi 5 for apps: HeaderCalls.h is their interface, Documents/RP1Header.md says how and why. The driver has the pins
//  (RP1GPIO), I2C1 (RP1I2C), the serial ports Serial4 and, without a console there, Serial0 (RP1Serial), SPI1 and, without a flash, SPI0 (RP1SPIBus), and PWM (RP1PWM).
//
//  The node, a child of RP1's:
//    compatible          "xcr,rp1-header"
//    header-pins         there, so that RP1 gives us the pins' registers, and `pin-holders`: whose pins we must not touch
//    reg                 io_bank0, sys_rio0, pads_bank0, then a controller for each bus and port: 0x74000 is I2C1, 0x40000 Serial4, 0x54000 SPI1, 0x50000 SPI0,
//                        0x98000 PWM
//    clocks              PWM's, for the crystal's 50 MHz
//    interrupts          one for each of these controllers, in the same order; then the pins' own, <0 1>
//
//  Boot argument rp1header-root=1: only root may take a bus, and not whoever is logged in at the screen.
//

#ifndef RP1Header_hpp
#define RP1Header_hpp

#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSSharedPtr.h>
#include "Pins.hpp"

/// Device memory, mapped uncached.
struct HeaderRegisters {
    volatile uint8_t *base = nullptr;

    uint32_t read(uint32_t offset) const { return *reinterpret_cast<volatile uint32_t *>(base + offset); }
    void write(uint32_t offset, uint32_t value) const { *reinterpret_cast<volatile uint32_t *>(base + offset) = value; }
};

class RP1Header : public IOService
{
    OSDeclareDefaultStructors(RP1Header)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    /// The table's short lock: no interrupts, some accesses to registers at most.
    struct Host {
        IOSimpleLock *lock;
        template <class Function> void whole(Function function) const
        {
            const IOInterruptState interrupts = IOSimpleLockLockDisableInterrupt(lock);
            function();
            IOSimpleLockUnlockEnableInterrupt(lock, interrupts);
        }
    };
    using Table = Pins::Table<HeaderRegisters, Host>;

    /// For the header's services, from any thread that may sleep: function(table), and its result.
    template <class Function> auto locked(Function function)
    {
        struct Guard {
            IOLock *lock;
            Guard(IOLock *one, volatile SInt32 &waiting) : lock(one)
            {
                OSIncrementAtomic(&waiting);
                IOLockLock(lock);
                OSDecrementAtomic(&waiting);
            }
            ~Guard() { IOLockUnlock(lock); }
        } guard(_lock, _waiting);
        return function(*_table);
    }
    /// For who takes the lock again and again. The kernel's lock goes to whoever is there first, and that is always the one who has just had it.
    void letOthers() const
    {
        if (_waiting != 0) {
            IOSleep(1);
        }
    }
    /// Without the lock, only for write() and levels().
    Table &table() { return *_table; }
    bool take(uint32_t mask, uint32_t function, uint32_t pad, const char *name);
    void giveBack(uint32_t mask);
    const HeaderRegisters &pins() const { return _registers[0]; }

    /// Whether this task may take a pin or a bus.
    static IOReturn mayTake(task_t task);

private:
    static constexpr unsigned kBlocks = 3;

    bool map(IOService *provider, unsigned index, OSSharedPtr<IOMemoryMap> &map, HeaderRegisters &registers);
    void reserve(IOService *provider);
    void holdBackFlash();
    static bool flashSpoke(void *target, void *reference, IOService *driver, IONotifier *notifier);

    OSSharedPtr<IOMemoryMap> _maps[kBlocks];
    HeaderRegisters _registers[kBlocks];
    Table *_table;
    IOSimpleLock *_outLock;
    IOLock *_lock;                                  ///< Of the table. Held for accesses to registers, some hundred at most, or for one piece of kGPIOTimed: a bit, or 1 ms for a reset
    volatile SInt32 _waiting;                       ///< Who wants it now
    OSSharedPtr<OSArray> _services;
    bool _consoles;                                 ///< The kernel's console has its pins
    OSSharedPtr<IOService> _flash;                  ///< The name of SPI0 while the flash has it
    IONotifier *_flashNotifier;                     ///< Its driver has come
};

/// What our user clients have in common: they do their own locking, so that a close can end a call that runs.
class RP1HeaderClient : public IOUserClient
{
    OSDeclareAbstractStructors(RP1HeaderClient)

public:
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
};

#endif /* RP1Header_hpp */
