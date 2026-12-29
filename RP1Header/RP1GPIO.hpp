//
//  RP1GPIO.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The header's pins for apps: claiming, setting up, reading, writing and edges. What the calls do is in Pins.hpp and Edges.hpp; here are the locks, the interrupt,
//  waiting, and the end of a connection.
//
//  Locks, from the outside in: the table's (RP1Header::locked()), then the edges' spin lock. The table's own short lock for the output register is never held together
//  with the edges'. _lock is for waiting; the edges' lock may be taken inside it, the table's never.
//

#ifndef RP1GPIO_hpp
#define RP1GPIO_hpp

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include "Edges.hpp"
#include "RP1Header.hpp"

class RP1GPIOUserClient;

class RP1GPIO : public IOService
{
    OSDeclareDefaultStructors(RP1GPIO)

public:
    /// `nub`: RP1's; its interrupt at this place is the pins'. A node without `interrupts` has none: then there are no edges.
    static OSSharedPtr<RP1GPIO> withNub(IOService *nub, int interrupt);

    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;

    /// For the clients. open() says no if there are too many already.
    bool open(RP1GPIOUserClient *client);
    void close(RP1GPIOUserClient *client);
    /// Nobody begins anything any more, and who waits is told.
    void end();
    bool isEnding() const { return __atomic_load_n(&_ending, __ATOMIC_RELAXED) || isInactive(); }
    RP1Header *header() const { return _header.get(); }

    IOReturn release(RP1GPIOUserClient *client, uint32_t pins);
    IOReturn putBack(RP1GPIOUserClient *client, uint32_t pins);
    IOReturn watch(RP1GPIOUserClient *client, uint32_t pins, uint64_t edges);
    IOReturn wait(RP1GPIOUserClient *client, uint64_t limit, HeaderEvent *events, uint32_t room, uint32_t &count, uint64_t &lost);
    void stopWaiting(RP1GPIOUserClient *client);
    /// kGPIOTimed's five numbers, and its four.
    IOReturn timed(RP1GPIOUserClient *client, const uint64_t *in, uint64_t *out);
    IOReturn code(Pins::Result result) const;

private:
    /// Connections: of one process, and of all. Who may not take pins is refused earlier. The interrupt goes through all of them.
    static constexpr uint32_t kMostOfOne = 32, kMost = 128;
    using PinEdges = Edges::Edges<HeaderRegisters>;

    static bool filter(OSObject *owner, IOFilterInterruptEventSource *source);
    static void news(OSObject *owner, IOInterruptEventSource *source, int count);
    static void timeIsOver(OSObject *owner, IOTimerEventSource *source);
    /// With the edges' lock: function(edges, now). Says whether there are news.
    template <class Function> bool withEdges(Function function)
    {
        const IOInterruptState interrupts = IOSimpleLockLockDisableInterrupt(_edgeLock);
        function(*_edges, mach_absolute_time());                // the time after the lock
        const bool news = _edges->takeNews();
        IOSimpleLockUnlockEnableInterrupt(_edgeLock, interrupts);
        return news;
    }
    void tell();
    void spread();
    static uint32_t placesFor(task_t task);
    static bool hasPlace(const RP1Header::Table &table, uint32_t places);

    OSSharedPtr<RP1Header> _header;                 // held: a call may still run when all is being ended
    OSSharedPtr<IOService> _nub;
    int _interruptIndex;
    OSSharedPtr<IOWorkLoop> _workLoop;
    OSSharedPtr<IOFilterInterruptEventSource> _source;
    OSSharedPtr<IOInterruptEventSource> _news;      ///< From the filter, which never disables its line, to the work loop
    OSSharedPtr<IOTimerEventSource> _timer;         ///< For the ends of pauses
    IOSimpleLock *_edgeLock;
    PinEdges *_edges;
    IOSimpleLock *_timedLock;                       ///< Only to switch interrupts off. Whoever takes it has the table's lock, so nobody ever waits for it
    IOSimpleLock *_steadyLock;                      ///< Only to keep the processor, with interrupts on. The same is true of it, and _timedLock is taken inside it
    IOLock *_lock;                                  ///< Of the clients' waiting, and of _ending
    bool _ending;
    bool _started;
};

class RP1GPIOUserClient : public RP1HeaderClient
{
    OSDeclareDefaultStructors(RP1GPIOUserClient)

public:
    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

private:
    static IOReturn interface(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn look(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn claim(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn release(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn setUp(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn read(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn write(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn edges(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn wait(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn stopWaiting(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn keep(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn putBack(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn timed(OSObject *target, void *reference, IOExternalMethodArguments *arguments);

    friend class RP1GPIO;
    static constexpr size_t kQueue = kGPIOEventsKept * sizeof(HeaderEvent);

    OSSharedPtr<RP1GPIO> _gpio;
    Pins::Claimer _claimer;                         ///< With the table's lock
    bool _isOpen;                                   ///< Also
    Edges::Listener _listener;                      ///< With the edges' lock
    bool _waits, _stopped, _closing;                ///< With the service's lock
};

#endif /* RP1GPIO_hpp */
