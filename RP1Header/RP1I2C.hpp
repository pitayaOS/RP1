//
//  RP1I2C.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  One of RP1's I2C controllers for apps. It has its pins while somebody has it open.
//
//  One transfer runs at a time, on its caller's thread; the others stand in line. Opening, closing and setting up never wait for a transfer. A close, the end of
//  the app and the end of the driver end those that run or wait.
//

#ifndef RP1I2C_hpp
#define RP1I2C_hpp

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include "I2C.hpp"
#include "RP1Header.hpp"

class RP1I2CUserClient;

class RP1I2C : public IOService
{
    OSDeclareDefaultStructors(RP1I2C)

public:
    struct Bus { uint32_t registers; const char *name; uint32_t data, clock, function; };
    static constexpr Bus kBuses[] = { { 0x74000, "I2C1", 2, 3, 3 } };

    /// `nub`: RP1's, which has the controller's registers and its interrupt at these places.
    static OSSharedPtr<RP1I2C> withBus(const Bus &bus, IOService *nub, unsigned memory, int interrupt);

    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;

    /// For the clients. open() takes the pins for the first, close() gives them back after the last, or after its transfer.
    IOReturn open();
    void close(RP1I2CUserClient *client);
    /// Nobody begins anything any more, and who runs or waits is told.
    void end();
    IOReturn transfer(RP1I2CUserClient *client, uint32_t address, const I2C::List &list, const uint8_t *in, uint8_t *out, I2C::Result &result);
    bool knowsAddressOnly() const { return _controller->knowsAddressOnly(); }

private:
    struct Waiting { Waiting *next; };
    /// What I2C.hpp asks of the kernel
    struct Host {
        RP1I2C *bus;
        uint64_t nanoseconds() const;
        void pause(uint64_t nanoseconds) const;
        void sleep(uint64_t until) const;
        bool ending() const;
        template <class Function> void whole(Function function) const
        {
            const IOInterruptState interrupts = IOSimpleLockLockDisableInterrupt(bus->_whole);
            function();
            IOSimpleLockUnlockEnableInterrupt(bus->_whole, interrupts);
        }
    };
    using Lines = Pins::Lines<HeaderRegisters>;
    using Controller = I2C::Controller<HeaderRegisters, Lines, Host>;

    static bool filter(OSObject *owner, IOFilterInterruptEventSource *source);
    static void occurred(OSObject *owner, IOInterruptEventSource *source, int count);
    bool isEnding();
    void wakeAll();
    void leave(Waiting *waiting);
    void giveBackIfUnused();
    uint32_t pins() const { return 1u << _bus->data | 1u << _bus->clock; }

    const Bus *_bus;
    OSSharedPtr<IOService> _nub;
    unsigned _memoryIndex;
    int _interruptIndex;
    OSSharedPtr<RP1Header> _header;
    OSSharedPtr<IOMemoryMap> _map;
    HeaderRegisters _registers;
    OSSharedPtr<IOWorkLoop> _workLoop;
    OSSharedPtr<IOFilterInterruptEventSource> _source;
    Host _host;
    Lines *_lines;
    Controller *_controller;
    IOSimpleLock *_whole;

    IOLock *_lock;                                  ///< Of all below. Never held during a transfer. The table's lock may be taken inside it
    uint32_t _opens;
    bool _hasPins;
    bool _started;                                  ///< It can be opened. Before that it is in the registry already
    bool _ending;
    bool _rang;                                     ///< The interrupt has come
    bool _killed;                                   ///< The running transfer's thread is being ended
    RP1I2CUserClient *_running;
    Waiting *_first;
};

class RP1I2CUserClient : public RP1HeaderClient
{
    OSDeclareDefaultStructors(RP1I2CUserClient)

public:
    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

    bool isOpen = false;                            ///< Both under the bus's lock
    bool isClosing = false;

private:
    static IOReturn interface(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn setUp(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn transfer(OSObject *target, void *reference, IOExternalMethodArguments *arguments);

    friend class RP1I2C;
    OSSharedPtr<RP1I2C> _i2c;                       // held, as in RP1GPIO
    IOLock *_settingsLock;
    I2C::Timing _timing;
    uint32_t _limit;
};

#endif /* RP1I2C_hpp */
