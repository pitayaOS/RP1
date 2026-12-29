//
//  RP1SPIBus.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  One of RP1's SPI controllers for apps. One connection is one device. The bus has the pins that its connections need, from each one's kSPISetUp on.
//
//  One transfer runs at a time, on its caller's thread; the others stand in line. Opening, closing and setting up never wait for somebody else's transfer. A close, the
//  end of the app and the end of the driver end those that run or wait.
//

#ifndef RP1SPIBus_hpp
#define RP1SPIBus_hpp

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include "RP1Header.hpp"
#include "SPI.hpp"

class RP1SPIBusUserClient;

class RP1SPIBus : public IOService
{
    OSDeclareDefaultStructors(RP1SPIBus)

public:
    using Wires = SPIBus::Wires<RP1Header::Table>;
    static constexpr uint32_t kFlash = 0x50000;     ///< SPI0, where a board may have the NVRAM flash
    static constexpr SPIBus::Wiring kBuses[] = {
        { kFlash, "SPI0", 0, 11, 10, 9, { 8, 7, 0 }, 2 },
        { 0x54000, "SPI1", 0, 21, 20, 19, { 18, 17, 16 }, 3 },
    };
    static const SPIBus::Wiring *find(uint32_t registers);

    /// `nub`: RP1's, which has the controller's registers and its interrupt at these places.
    static OSSharedPtr<RP1SPIBus> withBus(const SPIBus::Wiring &wiring, IOService *nub, unsigned memory, int interrupt);
    /// Only a name that says why there is no bus. It is not started.
    static OSSharedPtr<RP1SPIBus> heldBack(const SPIBus::Wiring &wiring, const char *why);

    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;

    /// For the clients.
    IOReturn open(RP1SPIBusUserClient *client);
    void close(RP1SPIBusUserClient *client);
    /// Nobody begins anything any more, and who runs or waits is told.
    void end();
    IOReturn setUp(RP1SPIBusUserClient *client, uint64_t select, const SPIBus::Settings &settings);
    IOReturn transfer(RP1SPIBusUserClient *client, const SPIPart *parts, uint64_t count, size_t writes, size_t reads, const uint8_t *in, uint8_t *out, SPIBus::Result &result);
    bool isKnown(uint64_t select) const { return _wiring->hasSelect(select); }

private:
    struct Waiting { Waiting *next; };
    /// What SPI.hpp asks of the kernel
    struct Host {
        RP1SPIBus *bus;
        uint64_t nanoseconds() const;
        void pause(uint64_t nanoseconds) const;
        void sleep(uint64_t until) const;
        void wake() const;
        bool ending() const;
        void select(bool on) const;
        template <class Function> void whole(Function function) const
        {
            const IOInterruptState interrupts = IOSimpleLockLockDisableInterrupt(bus->_whole);
            function();
            IOSimpleLockUnlockEnableInterrupt(bus->_whole, interrupts);
        }
    };
    using Controller = SPIBus::Controller<HeaderRegisters, Host>;

    static bool filter(OSObject *owner, IOFilterInterruptEventSource *source);
    static void occurred(OSObject *owner, IOInterruptEventSource *source, int count);
    static OSSharedPtr<RP1SPIBus> withWiring(const SPIBus::Wiring &wiring);
    void wakeAll();
    void leave(Waiting *waiting);

    const SPIBus::Wiring *_wiring;
    OSSharedPtr<IOService> _nub;
    unsigned _memoryIndex;
    int _interruptIndex;
    OSSharedPtr<RP1Header> _header;
    OSSharedPtr<IOMemoryMap> _map;
    HeaderRegisters _registers;
    OSSharedPtr<IOWorkLoop> _workLoop;
    OSSharedPtr<IOFilterInterruptEventSource> _source;
    Host _host;
    Controller *_controller;
    IOSimpleLock *_whole;                           ///< Of the controller, between the thread of the transfer and the interrupt

    IOLock *_lock;                                  ///< Of all below. Never held during a transfer. The table's lock and `_whole` may be taken inside it
    Wires *_wires;
    bool _started;                                  ///< It can be opened. Before that it is in the registry already
    bool _heldBack;
    bool _ending;
    bool _rang;                                     ///< The interrupt has moved everything
    bool _killed;                                   ///< The running transfer's thread is being ended
    RP1SPIBusUserClient *_running;
    Waiting *_first;
};

class RP1SPIBusUserClient : public RP1HeaderClient
{
    OSDeclareDefaultStructors(RP1SPIBusUserClient)

public:
    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

    // All under the bus's lock
    RP1SPIBus::Wires::User wires;
    SPIBus::Settings settings;                      ///< Divider 0: not set up
    bool isOpen = false, isClosing = false;

private:
    static IOReturn interface(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn setUp(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn transfer(OSObject *target, void *reference, IOExternalMethodArguments *arguments);

    OSSharedPtr<RP1SPIBus> _bus;                    // held, as in RP1GPIO
};

#endif /* RP1SPIBus_hpp */
