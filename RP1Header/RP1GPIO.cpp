//
//  RP1GPIO.cpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include "RP1GPIO.hpp"
#include "Timed.hpp"
#define PI_LOG_NAME "RP1GPIO"
#define PI_LOG_SHORT "rp1header"
#include "../RP1/PiLog.h"

#define super IOService
OSDefineMetaClassAndStructors(RP1GPIO, IOService)

OSSharedPtr<RP1GPIO> RP1GPIO::withNub(IOService *nub, int interrupt)
{
    OSSharedPtr<RP1GPIO> service(OSTypeAlloc(RP1GPIO), OSNoRetain);
    if (!service || !service->init()) {
        return nullptr;
    }
    service->_lock = IOLockAlloc();                 // before anybody can find it, as in RP1I2C
    service->_edgeLock = IOSimpleLockAlloc();
    service->_timedLock = IOSimpleLockAlloc();
    service->_steadyLock = IOSimpleLockAlloc();
    if (service->_lock == nullptr || service->_edgeLock == nullptr || service->_timedLock == nullptr || service->_steadyLock == nullptr) {
        return nullptr;
    }
    service->_nub.reset(nub, OSRetain);
    service->_interruptIndex = interrupt;
    return service;
}

bool RP1GPIO::start(IOService *provider)
{
    _header.reset(OSDynamicCast(RP1Header, provider), OSRetain);
    if (!_header || !super::start(provider)) {
        return false;
    }
    uint64_t second;
    nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
    _edges = IONew(PinEdges, 1);
    if (_edges == nullptr) {
        stop(provider);
        return false;
    }
    uint32_t limit = Edges::kEachSecond;
    if (PE_parse_boot_argn("rp1header-edges", &limit, sizeof(limit)) && limit >= 100 && limit < Edges::kEachSecond) {
        PiDetail("rp1header-edges: a pin pauses after %u edges a second", limit);
    } else {
        limit = Edges::kEachSecond;
    }
    new (_edges) PinEdges(_header->pins(), second, limit);
    if (const uint32_t found = _header->pins().read(Edges::kInterrupts); found != 0) {
        PiDetail("pins 0x%x were interrupting: switched off", found);
    }
    withEdges([](PinEdges &edges, uint64_t) { edges.allOff(); });

    _workLoop.reset(IOWorkLoop::workLoop(), OSNoRetain);
    _news.reset(IOInterruptEventSource::interruptEventSource(this, &RP1GPIO::news), OSNoRetain);
    _timer.reset(IOTimerEventSource::timerEventSource(this, &RP1GPIO::timeIsOver), OSNoRetain);
    if (!_workLoop || !_news || !_timer || _workLoop->addEventSource(_news.get()) != kIOReturnSuccess) {
        PiError("no memory: not started");
        _news.reset();
        _timer.reset();
        stop(provider);
        return false;
    }
    _news->enable();
    if (_workLoop->addEventSource(_timer.get()) != kIOReturnSuccess) {
        _timer.reset();
        stop(provider);
        return false;
    }
    int type;
    if (_nub->getInterruptType(_interruptIndex, &type) == kIOReturnSuccess) {
        _source.reset(IOFilterInterruptEventSource::filterInterruptEventSource(this, &RP1GPIO::news, &RP1GPIO::filter, _nub.get(), _interruptIndex), OSNoRetain);
        if (_source && _workLoop->addEventSource(_source.get()) != kIOReturnSuccess) {
            _source.reset();
        }
    }
    if (_source) {
        _source->enable();
    }
    setProperty(kIOUserClientClassKey, "RP1GPIOUserClient");
    PiDetail("started%s", _source ? "" : ", without edges: the device tree has no interrupt for the pins");
    IOLockLock(_lock);
    _started = true;
    IOLockUnlock(_lock);
    registerService();
    return true;
}

void RP1GPIO::end()
{
    IOLockLock(_lock);
    __atomic_store_n(&_ending, true, __ATOMIC_RELAXED);
    IOLockWakeup(_lock, &_news, false);
    IOLockUnlock(_lock);
}

bool RP1GPIO::willTerminate(IOService *provider, IOOptionBits options)
{
    end();
    return super::willTerminate(provider, options);
}

void RP1GPIO::stop(IOService *provider)
{
    end();                                          // from here on nobody but the filter signals _news
    if (_edges != nullptr) {
        withEdges([](PinEdges &edges, uint64_t) { edges.allOff(); });
    }
    if (_source) {
        _source->disable();                         // waits for a filter that runs
        _workLoop->removeEventSource(_source.get());
        _source.reset();
    }
    if (_timer) {
        _timer->cancelTimeout();
        _workLoop->removeEventSource(_timer.get());
        _timer.reset();
    }
    if (_news) {
        _workLoop->removeEventSource(_news.get());
        _news.reset();
    }
    super::stop(provider);
}

void RP1GPIO::free()
{
    if (_edges != nullptr) {
        IODelete(_edges, PinEdges, 1);
        _edges = nullptr;
    }
    if (_edgeLock != nullptr) {
        IOSimpleLockFree(_edgeLock);
        _edgeLock = nullptr;
    }
    if (_timedLock != nullptr) {
        IOSimpleLockFree(_timedLock);
        _timedLock = nullptr;
    }
    if (_steadyLock != nullptr) {
        IOSimpleLockFree(_steadyLock);
        _steadyLock = nullptr;
    }
    if (_lock != nullptr) {
        IOLockFree(_lock);
        _lock = nullptr;
    }
    _workLoop.reset();
    _header.reset();
    _nub.reset();
    super::free();
}

IOReturn RP1GPIO::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (type != 0) {
        return kIOReturnUnsupported;
    }
    IOLockLock(_lock);
    const bool ready = _started && !_ending;
    IOLockUnlock(_lock);
    if (!ready) {
        return kIOReturnNotReady;
    }
    const auto isFull = [places = placesFor(task)](RP1Header::Table &table) { return !hasPlace(table, places); };
    if (_header->locked(isFull)) {
        return kIOReturnNoResources;
    }
    const IOReturn result = super::newUserClient(task, security, type, properties, handler);
    if (result != kIOReturnSuccess && !isEnding() && _header->locked(isFull)) {
        return kIOReturnNoResources;                // others came at the same time: IOService only knows that the client did not start
    }
    return result != kIOReturnSuccess && isEnding() ? kIOReturnNotReady : result;
}

/// IOService has a limit too, but whoever comes after it waits for 15 seconds. And nobody without the right to take a pin may use up the places of the others.
uint32_t RP1GPIO::placesFor(task_t task)
{
    return RP1Header::mayTake(task) == kIOReturnSuccess ? kMost : kMostOfOne;
}

/// For another connection of the process that calls.
bool RP1GPIO::hasPlace(const RP1Header::Table &table, uint32_t places)
{
    uint32_t all, own;
    table.count(proc_selfpid(), all, own);
    return own < kMostOfOne && all < places;
}

IOReturn RP1GPIO::code(Pins::Result result) const
{
    switch (result) {
    case Pins::Result::ok: return kIOReturnSuccess;
    case Pins::Result::badArgument: return kIOReturnBadArgument;
    case Pins::Result::notOpen: return kIOReturnNotOpen;
    case Pins::Result::taken: return kIOReturnExclusiveAccess;
    case Pins::Result::closed: break;
    }
    return isEnding() ? kIOReturnNotReady : kIOReturnAborted;
}

// MARK: - The interrupt

/// At interrupt level. It has served the pins itself, so the line stays enabled, whatever happens afterwards: true would switch it off until the work loop has run, and
/// all edges of that time would be one.
bool RP1GPIO::filter(OSObject *owner, IOFilterInterruptEventSource *)
{
    auto self = static_cast<RP1GPIO *>(owner);
    if (self->withEdges([](PinEdges &edges, uint64_t now) { edges.interrupt(now); })) {
        self->_news->interruptOccurred(nullptr, nullptr, 0);
    }
    return false;
}

void RP1GPIO::news(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<RP1GPIO *>(owner)->spread();
}

void RP1GPIO::timeIsOver(OSObject *owner, IOTimerEventSource *)
{
    auto self = static_cast<RP1GPIO *>(owner);
    self->withEdges([](PinEdges &edges, uint64_t now) { edges.resume(now); });
    self->spread();
}

/// In the work loop: wakes who waits, and sets the clock for the next end of a pause.
void RP1GPIO::spread()
{
    uint64_t next = 0;
    withEdges([&](PinEdges &edges, uint64_t) { next = edges.nextEnd(); });
    if (next != 0) {
        _timer->wakeAtTime(next);
    }
    IOLockLock(_lock);
    IOLockWakeup(_lock, &_news, false);
    IOLockUnlock(_lock);
}

/// From a call that has found news itself.
void RP1GPIO::tell()
{
    IOLockLock(_lock);
    if (!_ending) {
        _news->interruptOccurred(nullptr, nullptr, 0);
    }
    IOLockUnlock(_lock);
}

// MARK: - Connections

bool RP1GPIO::open(RP1GPIOUserClient *client)
{
    const uint32_t places = placesFor(current_task());
    return _header->locked([&](RP1Header::Table &table) {
        if (__atomic_load_n(&_ending, __ATOMIC_RELAXED) || !hasPlace(table, places)) {
            return false;
        }
        table.add(client->_claimer);
        client->_isOpen = true;
        withEdges([&](PinEdges &edges, uint64_t) { edges.add(client->_listener); });
        return true;
    });
}

/// Also twice.
void RP1GPIO::close(RP1GPIOUserClient *client)
{
    IOLockLock(_lock);
    client->_closing = true;
    IOLockWakeup(_lock, &_news, false);
    IOLockUnlock(_lock);
    _header->locked([&](RP1Header::Table &table) {
        if (!client->_isOpen) {
            return;
        }
        client->_isOpen = false;
        client->_claimer.closed = true;             // a claim that comes later is refused
        const uint32_t gone = table.release(client->_claimer, Pins::kAll);
        withEdges([&](PinEdges &edges, uint64_t) {
            edges.offForAll(gone);                  // before the pins change: that is no edge for anybody
            edges.remove(client->_listener);
        });
        table.end(gone);
        table.remove(client->_claimer);
    });
}

IOReturn RP1GPIO::release(RP1GPIOUserClient *client, uint32_t pins)
{
    return _header->locked([&](RP1Header::Table &table) {
        const Pins::Result result = table.check(client->_claimer, pins);
        if (result == Pins::Result::ok) {
            const uint32_t mine = client->_claimer.claims & pins, gone = table.release(client->_claimer, pins);
            withEdges([&](PinEdges &edges, uint64_t) {
                edges.off(client->_listener, mine);
                edges.offForAll(gone);
            });
            table.end(gone);
        }
        return code(result);
    });
}

IOReturn RP1GPIO::putBack(RP1GPIOUserClient *client, uint32_t pins)
{
    return _header->locked([&](RP1Header::Table &table) {
        const Pins::Result result = table.check(client->_claimer, pins);
        if (result == Pins::Result::ok) {
            withEdges([&](PinEdges &edges, uint64_t) { edges.offForAll(pins); });
            table.putBack(pins);
        }
        return code(result);
    });
}

IOReturn RP1GPIO::watch(RP1GPIOUserClient *client, uint32_t pins, uint64_t kind)
{
    // The queue comes with the first edges, and outside all locks
    HeaderEvent *queue = nullptr;
    bool needsQueue = false;
    withEdges([&](PinEdges &, uint64_t) { needsQueue = kind != kGPIOEdgesNone && client->_listener.queue == nullptr; });
    if (needsQueue && (queue = static_cast<HeaderEvent *>(IOMallocZeroData(RP1GPIOUserClient::kQueue))) == nullptr) {
        return kIOReturnNoMemory;
    }
    bool news = false;
    const IOReturn result = _header->locked([&](RP1Header::Table &table) {
        const Pins::Result result = table.check(client->_claimer, pins);
        if (result != Pins::Result::ok) {
            return code(result);
        }
        if (kind == kGPIOEdgesNone) {
            withEdges([&](PinEdges &edges, uint64_t) { edges.off(client->_listener, pins); });
            return kIOReturnSuccess;
        }
        if (!_source) {
            return kIOReturnUnsupported;
        }
        table.openInputs(pins);
        withEdges([&](PinEdges &, uint64_t) {
            if (client->_listener.queue == nullptr) {
                client->_listener.queue = queue;    // the client's from here on
                queue = nullptr;
            }
        });
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {      // each by itself, so that no interrupt waits for all of them
            if ((pins & 1u << pin) != 0) {
                news |= withEdges([&](PinEdges &edges, uint64_t now) { edges.watch(client->_listener, 1u << pin, static_cast<uint32_t>(kind), now); });
            }
        }
        return kIOReturnSuccess;
    });
    if (queue != nullptr) {
        IOFreeData(queue, RP1GPIOUserClient::kQueue);
    }
    if (news) {
        tell();
    }
    return result;
}

IOReturn RP1GPIO::wait(RP1GPIOUserClient *client, uint64_t limit, HeaderEvent *events, uint32_t room, uint32_t &count, uint64_t &lost)
{
    AbsoluteTime deadline = 0;
    bool endless = limit > UINT64_MAX / 4;
    if (!endless) {
        nanoseconds_to_absolutetime(limit, &deadline);
        endless = __builtin_add_overflow(deadline, mach_absolute_time(), &deadline);
    }
    IOLockLock(_lock);
    IOReturn result = _ending ? kIOReturnNotReady : client->_closing ? kIOReturnAborted : client->_waits ? kIOReturnBusy : kIOReturnSuccess;
    if (result != kIOReturnSuccess) {
        IOLockUnlock(_lock);
        return result;
    }
    client->_waits = true;
    Edges::Listener &listener = client->_listener;
    for (bool isOver = limit == 0;;) {
        if (_ending || client->_closing) {
            result = kIOReturnAborted;
            break;
        }
        bool some = false;
        const bool stopped = client->_stopped;
        // With _lock, which whoever wakes us takes first: so nothing comes between this look and the sleep
        withEdges([&](PinEdges &edges, uint64_t now) {
            some = listener.count != 0;
            listener.sleeping = !some && !stopped && !isOver;
            if (!listener.sleeping) {
                count = edges.fetch(listener, events, stopped ? 0 : room, lost, now);
            }
        });
        if (stopped || some || isOver) {
            client->_stopped = false;
            break;
        }
        // Only the end of the thread ends this sleep, not a signal that the app handles
        const int woken = endless ? IOLockSleep(_lock, &_news, THREAD_INTERRUPTIBLE) : IOLockSleepDeadline(_lock, &_news, deadline, THREAD_INTERRUPTIBLE);
        if (woken == THREAD_INTERRUPTED) {
            result = kIOReturnAborted;
            break;
        }
        isOver = woken == THREAD_TIMED_OUT;
    }
    withEdges([&](PinEdges &, uint64_t) { listener.sleeping = false; });
    client->_waits = false;
    IOLockUnlock(_lock);
    return result;
}

void RP1GPIO::stopWaiting(RP1GPIOUserClient *client)
{
    IOLockLock(_lock);
    client->_stopped = true;
    IOLockWakeup(_lock, &_news, false);
    IOLockUnlock(_lock);
}

// MARK: - Exact times

namespace {

struct TimedHost {
    IOSimpleLock *lock, *steadyLock;

    /// The counter may be read before a register's value has come, and a write may leave before the counter is read, unless they are told to wait for each other.
    uint64_t now() const
    {
        __builtin_arm_dsb(0xf);
        const uint64_t time = mach_absolute_time();
        __builtin_arm_isb(0xf);
        uint64_t nanoseconds;
        absolutetime_to_nanoseconds(time, &nanoseconds);
        return nanoseconds;
    }
    void rest() const { __builtin_arm_yield(); }
    template <class Function> void held(Function function) const
    {
        const IOInterruptState interrupts = IOSimpleLockLockDisableInterrupt(lock);
        function();
        IOSimpleLockUnlockEnableInterrupt(lock, interrupts);
    }
    /// A thread that has a simple lock is not put aside.
    template <class Function> void steady(Function function) const
    {
        IOSimpleLockLock(steadyLock);
        function();
        IOSimpleLockUnlock(steadyLock);
    }
};

} // namespace

/// Between two pieces the table's lock is free: for others, and for who closes this connection.
IOReturn RP1GPIO::timed(RP1GPIOUserClient *client, const uint64_t *in, uint64_t *out)
{
    Timed::Call call;
    if (!call.set(in[0], in[1], in[2], in[3], in[4])) {
        return kIOReturnBadArgument;
    }
    const TimedHost host = { _timedLock, _steadyLock };
    while (!call.over) {
        if (isEnding()) {
            return call.done != 0 ? kIOReturnAborted : kIOReturnNotReady;      // the second says that nothing was sent
        }
        const Pins::Result result = _header->locked([&](RP1Header::Table &table) { return call.step(table, client->_claimer, host); });
        if (result != Pins::Result::ok) {
            return result == Pins::Result::closed && call.done != 0 ? kIOReturnAborted : code(result);
        }
        if (call.over || call.mayRest()) {
            _header->letOthers();
        }
    }
    out[0] = call.outcome;
    out[1] = call.done;
    out[2] = call.seen;
    out[3] = call.longest;
    return kIOReturnSuccess;
}

// MARK: - The user client

#undef super
#define super RP1HeaderClient
OSDefineMetaClassAndStructors(RP1GPIOUserClient, RP1HeaderClient)

/// On the thread of the app that opens.
bool RP1GPIOUserClient::start(IOService *provider)
{
    _gpio.reset(OSDynamicCast(RP1GPIO, provider), OSRetain);
    if (!_gpio || !super::start(provider)) {
        return false;
    }
    _claimer = Pins::Claimer();
    _listener = Edges::Listener();
    _claimer.process = proc_selfpid();
    proc_selfname(_claimer.name, sizeof(_claimer.name));
    if (!_gpio->open(this)) {
        super::stop(provider);
        return false;
    }
    return true;
}

IOReturn RP1GPIOUserClient::clientClose()
{
    _gpio->close(this);                             // before all else: it ends the call that waits
    return super::clientClose();
}

/// The service itself is not told when it is the first that ends, only its clients are.
bool RP1GPIOUserClient::willTerminate(IOService *provider, IOOptionBits options)
{
    if (_gpio && provider->isInactive()) {              // it is attached before its start(), and may be told of the end in between
        _gpio->end();
    }
    return super::willTerminate(provider, options);
}

/// Also when the driver ends, and nobody has closed.
void RP1GPIOUserClient::stop(IOService *provider)
{
    if (_gpio) {
        _gpio->close(this);
    }
    super::stop(provider);
}

void RP1GPIOUserClient::free()
{
    if (_listener.queue != nullptr) {
        IOFreeData(_listener.queue, kQueue);
        _listener.queue = nullptr;
    }
    _gpio.reset();
    super::free();
}

IOReturn RP1GPIOUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *, OSObject *, void *)
{
    // The function; scalars in, bytes in, scalars out, bytes out
    static const IOExternalMethodDispatch calls[] = {
        { interface, 0, 0, 2, 0 },
        { look, 0, 0, 0, kHeaderPins * sizeof(HeaderPin) },
        { claim, 1, 0, 0, 0 },
        { release, 1, 0, 0, 0 },
        { setUp, 4, 0, 0, 0 },
        { read, 0, 0, 1, 0 },
        { write, 2, 0, 0, 0 },
        { edges, 3, 0, 1, 0 },
        { wait, 1, 0, 2, kIOUCVariableStructureSize },
        { stopWaiting, 0, 0, 0, 0 },
        { keep, 2, 0, 0, 0 },
        { putBack, 1, 0, 0, 0 },
        { timed, 5, 0, 4, 0 },
    };
    static_assert(sizeof(calls) / sizeof(calls[0]) == kGPIOSelectors);
    if (selector >= kGPIOSelectors) {
        return kIOReturnUnsupported;
    }
    // Everything here fits into the message itself: memory of the app is never needed
    if (arguments->asyncWakePort != MACH_PORT_NULL || arguments->structureInputDescriptor != nullptr || arguments->structureOutputDescriptor != nullptr) {
        return kIOReturnBadArgument;
    }
    IOExternalMethodDispatch call = calls[selector];
    if (arguments->scalarInputCount != call.checkScalarInputCount || arguments->scalarOutputCount != call.checkScalarOutputCount) {
        return kIOReturnBadArgument;                // first: a call that is wrong is wrong also when the driver has ended
    }
    if (selector != kHeaderInterface && _gpio->isEnding()) {
        return kIOReturnNotReady;
    }
    return super::externalMethod(selector, arguments, &call, this, nullptr);
}

/// The pins of a call. 0 is no set of pins anywhere, so what is not one becomes 0.
static uint32_t pinsOf(const IOExternalMethodArguments *arguments)
{
    const uint64_t pins = arguments->scalarInput[0];
    return (pins & ~static_cast<uint64_t>(Pins::kAll)) == 0 ? static_cast<uint32_t>(pins) : 0;
}

IOReturn RP1GPIOUserClient::interface(OSObject *, void *, IOExternalMethodArguments *arguments)
{
    arguments->scalarOutput[0] = kHeaderVersion;
    arguments->scalarOutput[1] = kGPIOSelectors;
    return kIOReturnSuccess;
}

IOReturn RP1GPIOUserClient::look(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    HeaderPin pins[kHeaderPins];
    static_cast<RP1GPIOUserClient *>(target)->_gpio->header()->locked([&](RP1Header::Table &table) { table.look(pins); });
    memcpy(arguments->structureOutput, pins, sizeof(pins));
    return kIOReturnSuccess;
}

IOReturn RP1GPIOUserClient::claim(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    const uint32_t pins = pinsOf(arguments);
    if (pins == 0) {
        return kIOReturnBadArgument;
    }
    if (const IOReturn result = RP1Header::mayTake(current_task()); result != kIOReturnSuccess) {
        return result;
    }
    return self->_gpio->header()->locked([&](RP1Header::Table &table) { return self->_gpio->code(table.claim(self->_claimer, pins)); });
}

IOReturn RP1GPIOUserClient::release(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    return self->_gpio->release(self, pinsOf(arguments));
}

IOReturn RP1GPIOUserClient::setUp(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    const uint64_t *in = arguments->scalarInput;
    return self->_gpio->header()->locked([&](RP1Header::Table &table) { return self->_gpio->code(table.setUp(self->_claimer, pinsOf(arguments), in[1], in[2], in[3])); });
}

IOReturn RP1GPIOUserClient::read(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    arguments->scalarOutput[0] = static_cast<RP1GPIOUserClient *>(target)->_gpio->header()->table().levels();
    return kIOReturnSuccess;
}

IOReturn RP1GPIOUserClient::write(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    return self->_gpio->code(self->_gpio->header()->table().write(self->_claimer, pinsOf(arguments), arguments->scalarInput[1]));
}

IOReturn RP1GPIOUserClient::edges(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    const uint32_t pins = pinsOf(arguments);
    if (pins == 0 || arguments->scalarInput[1] > kGPIOEdgesBoth) {
        return kIOReturnBadArgument;
    }
    if (arguments->scalarInput[2] != 0) {
        return kIOReturnUnsupported;                // RP1's filter: how fast its clock is has still to be found out
    }
    arguments->scalarOutput[0] = 0;
    return self->_gpio->watch(self, pins, arguments->scalarInput[1]);
}

IOReturn RP1GPIOUserClient::wait(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    uint32_t room = arguments->structureOutputSize / sizeof(HeaderEvent), count = 0;
    if (room == 0) {
        return kIOReturnBadArgument;
    }
    room = room < kGPIOEventsAtOnce ? room : static_cast<uint32_t>(kGPIOEventsAtOnce);
    uint64_t lost = 0;
    const IOReturn result = self->_gpio->wait(self, arguments->scalarInput[0], static_cast<HeaderEvent *>(arguments->structureOutput), room, count, lost);
    arguments->structureOutputSize = count * sizeof(HeaderEvent);
    arguments->scalarOutput[0] = count;
    arguments->scalarOutput[1] = lost;
    return result;
}

IOReturn RP1GPIOUserClient::stopWaiting(OSObject *target, void *, IOExternalMethodArguments *)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    self->_gpio->stopWaiting(self);
    return kIOReturnSuccess;
}

IOReturn RP1GPIOUserClient::keep(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    return self->_gpio->header()->locked([&](RP1Header::Table &table) {
        return self->_gpio->code(table.keep(self->_claimer, pinsOf(arguments), arguments->scalarInput[1]));
    });
}

IOReturn RP1GPIOUserClient::putBack(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    return self->_gpio->putBack(self, pinsOf(arguments));
}

IOReturn RP1GPIOUserClient::timed(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1GPIOUserClient *>(target);
    return self->_gpio->timed(self, arguments->scalarInput, arguments->scalarOutput);
}
