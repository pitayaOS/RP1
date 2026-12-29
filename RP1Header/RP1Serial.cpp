//
//  RP1Serial.cpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/proc.h>
#include "HeaderCalls.h"
#include "RP1Serial.hpp"
#define PI_LOG_NAME "RP1Serial"
#define PI_LOG_SHORT "rp1header"
#include "../RP1/PiLog.h"

#define super IOSerialDriverSync
OSDefineMetaClassAndStructors(RP1Serial, IOSerialDriverSync)

using namespace AppleSerial;

namespace {

/// Whether the port is taken and active is told by acquirePort() and executeEvent(), not by setState().
constexpr uint32_t kOurs = PD_S_ACQUIRED | PD_S_ACTIVE;
/// What we say about the queues, and the inputs. There is no pin for carrier, DSR and ring; an app that waits for the first two must not wait for ever.
constexpr uint32_t kQueues = PD_S_TX_BUSY | PD_S_TXQ_EMPTY | PD_S_TXQ_LOW_WATER | PD_S_TXQ_HIGH_WATER | PD_S_TXQ_FULL | PD_S_RX_BUSY | PD_S_RXQ_EMPTY | PD_S_RXQ_LOW_WATER | PD_S_RXQ_HIGH_WATER | PD_S_RXQ_FULL;
constexpr uint32_t kInputs = TIOCM_CTS | TIOCM_CAR | TIOCM_DSR | TIOCM_RNG;
constexpr uint32_t kAtOpen = PD_S_TXQ_EMPTY | PD_S_TXQ_LOW_WATER | PD_S_RXQ_EMPTY | PD_S_RXQ_LOW_WATER | TIOCM_CTS | TIOCM_CAR | TIOCM_DSR;

constexpr uint32_t kPad = Pins::kPadInput | 1 << 4 | Pins::kPadUp | 1 << 1;     // 4 mA, a pull-up: an input with nothing on it is quiet, and does not say that we may send
constexpr uint32_t kSettles = 20;                                              // us, for a pull-up on a cable
constexpr uint32_t kWorthwhile = 256;                                          // with less room macOS is to wait, and not to come for each byte
constexpr uint32_t kLookAgain = 100;                                           // ms, see watchState()

} // namespace

uint64_t RP1Serial::Time::nanoseconds() const
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

// MARK: - The service

const RP1Serial::Wiring *RP1Serial::find(uint32_t registers)
{
    for (const Wiring &wiring : kPorts) {
        if (wiring.registers == registers) {
            return &wiring;
        }
    }
    return nullptr;
}

OSSharedPtr<RP1Serial> RP1Serial::withPort(const Wiring &wiring, IOService *nub, unsigned memory, int interrupt)
{
    OSSharedPtr<RP1Serial> service(OSTypeAlloc(RP1Serial), OSNoRetain);
    if (!service || !service->init()) {
        return nullptr;
    }
    service->_wiring = &wiring;
    service->_nub.reset(nub, OSRetain);
    service->_memoryIndex = memory;
    service->_interruptIndex = interrupt;
    return service;
}

OSSharedPtr<RP1Serial> RP1Serial::heldBack(const Wiring &wiring, const char *why)
{
    auto service = withPort(wiring, nullptr, 0, 0);
    if (service) {
        service->setProperty(kHeaderNameProperty, wiring.name);
        service->setProperty(kHeaderHeldBackProperty, why);
    }
    return service;
}

bool RP1Serial::start(IOService *provider)
{
    _header.reset(OSDynamicCast(RP1Header, provider), OSRetain);
    if (!_header || !super::start(provider)) {
        return false;
    }
    _lock = IOLockAlloc();
    _short = IOSimpleLockAlloc();
    _port = IONew(Port, 1);
    _map.reset(_nub->mapDeviceMemoryWithIndex(_memoryIndex, kIOMapInhibitCache), OSNoRetain);
    if (_lock == nullptr || _short == nullptr || _port == nullptr || !_map || _map->getLength() < 0x100) {
        if (_port != nullptr) {
            IODelete(_port, Port, 1);
            _port = nullptr;
        }
        PiError("%s: no memory: not started", _wiring->name);
        stop(provider);
        return false;
    }
    new (_port) Port(HeaderRegisters { reinterpret_cast<volatile uint8_t *>(_map->getVirtualAddress()) });
    const Serial::Examination seen = _port->examine(Time());
    if (!seen.there || seen.clock == 0) {
        PiError("%s: %s: not started", _wiring->name, seen.there ? "its clock cannot be measured" : "nothing comes back in loopback: its clock stands still, or it is not there");
        stop(provider);
        return false;
    }
    _clock = seen.clock;
    _port->setClock(_clock);
    _workLoop.reset(IOWorkLoop::workLoop(), OSNoRetain);
    _source.reset(IOFilterInterruptEventSource::filterInterruptEventSource(this, &RP1Serial::occurred, &RP1Serial::filter, _nub.get(), _interruptIndex), OSNoRetain);
    _timer.reset(IOTimerEventSource::timerEventSource(this, &RP1Serial::rang), OSNoRetain);
    if (!_workLoop || !_source || _workLoop->addEventSource(_source.get()) != kIOReturnSuccess) {
        _source.reset();
        _timer.reset();
    } else if (!_timer || _workLoop->addEventSource(_timer.get()) != kIOReturnSuccess) {
        _timer.reset();
    }
    if (!_timer) {
        PiError("%s: no interrupt or no timer: not started", _wiring->name);
        stop(provider);
        return false;
    }
    setProperty(kHeaderNameProperty, _wiring->name);
    setProperty("Clock", _clock, 32);
    if (!publish()) {
        PiError("%s: macOS has no serial stream: not started", _wiring->name);
        stop(provider);
        return false;
    }
    PiDetail("%s: started: clock %u.%03u MHz%s", _wiring->name, _clock / 1'000'000, _clock / 1000 % 1000, seen.lines ? "" : ", CTS does not follow RTS in loopback");
    registerService();
    return true;
}

/// From here on it can be opened: macOS makes the nodes in /dev.
bool RP1Serial::publish()
{
    OSSharedPtr<OSObject> made(OSMetaClass::allocClassWithName("IORS232SerialStreamSync"), OSNoRetain);
    auto stream = OSDynamicCast(IOSerialStreamSync, made.get());
    if (stream == nullptr || !stream->init(static_cast<OSDictionary *>(nullptr), static_cast<void *>(nullptr))) {
        return false;
    }
    stream->setProperty("IOTTYBaseName", "Serial");
    stream->setProperty("IOTTYSuffix", _wiring->number);
    if (!stream->attach(this)) {
        return false;
    }
    stream->setName(_wiring->name);
    _stream.reset(stream, OSRetain);
    stream->registerService();
    return true;
}

bool RP1Serial::willTerminate(IOService *provider, IOOptionBits options)
{
    if (_lock != nullptr) {
        IOLockLock(_lock);
        _ending = true;
        IOLockWakeup(_lock, &_state, false);
        IOLockUnlock(_lock);
    }
    return super::willTerminate(provider, options);
}

/// Also after a start that failed halfway.
void RP1Serial::stop(IOService *provider)
{
    if (_lock != nullptr) {
        IOLockLock(_lock);
        _ending = true;
        if ((_state & PD_S_ACQUIRED) != 0) {
            close();
        }
        IOLockWakeup(_lock, &_state, false);
        IOLockUnlock(_lock);
    }
    if (_timer) {
        _timer->cancelTimeout();
        _workLoop->removeEventSource(_timer.get());
        _timer.reset();
    }
    if (_source) {
        _source->disable();
        _workLoop->removeEventSource(_source.get());
        _source.reset();
    }
    _stream.reset();
    super::stop(provider);
}

void RP1Serial::free()
{
    if (_port != nullptr) {
        IODelete(_port, Port, 1);
        _port = nullptr;
    }
    if (_short != nullptr) {
        IOSimpleLockFree(_short);
        _short = nullptr;
    }
    if (_lock != nullptr) {
        IOLockFree(_lock);
        _lock = nullptr;
    }
    _stream.reset();
    _timer.reset();
    _source.reset();
    _workLoop.reset();
    _map.reset();
    _header.reset();
    _nub.reset();
    super::free();
}

// MARK: - The interrupt, the timer, and the state that others sleep on

/// At interrupt level, and only while the port is open. True: IOKit keeps the line off until the thread has run. That is only wanted when the interrupt does not end.
bool RP1Serial::filter(OSObject *owner, IOFilterInterruptEventSource *source)
{
    auto self = static_cast<RP1Serial *>(owner);
    IOSimpleLockLock(self->_short);
    const bool good = self->_port->isOpen() && self->_port->service(Time().nanoseconds());
    if (good && self->_port->events() != 0) {
        source->signalInterrupt();              // with the lock: it only counts, and two that count at once could lose one
    }
    IOSimpleLockUnlock(self->_short);
    return !good;
}

void RP1Serial::occurred(OSObject *owner, IOInterruptEventSource *, int)
{
    auto self = static_cast<RP1Serial *>(owner);
    IOLockLock(self->_lock);
    const bool open = (self->_state & PD_S_ACQUIRED) != 0;
    if (open) {
        self->update();
    }
    const bool breaks = open && !self->_broken && self->_port->failed();
    self->_broken = self->_broken || breaks;
    IOLockUnlock(self->_lock);
    if (breaks) {
        // As if it had been unplugged: whoever has it open gets an error, and the nodes in /dev go
        self->_source->disable();
        PiError("%s: its interrupt does not end, or it does not answer any more: the port is taken away", self->_wiring->name);
        self->setProperty(kHeaderHeldBackProperty, "it has failed");
        self->_stream->terminate();
    }
}

void RP1Serial::rang(OSObject *owner, IOTimerEventSource *)
{
    auto self = static_cast<RP1Serial *>(owner);
    IOLockLock(self->_lock);
    if ((self->_state & PD_S_ACQUIRED) != 0) {
        self->update(true);
    }
    IOLockUnlock(self->_lock);
}

template <class Work>
auto RP1Serial::with(Work work)
{
    struct Guard {
        IOSimpleLock *lock;
        IOInterruptState state;
        explicit Guard(IOSimpleLock *one) : lock(one), state(IOSimpleLockLockDisableInterrupt(one)) { }
        ~Guard() { IOSimpleLockUnlockEnableInterrupt(lock, state); }
    } guard(_short);
    return work(*_port);
}

/// With the lock, after everything that may have changed something: takes the port's events, and tells those who sleep.
void RP1Serial::update(bool look)
{
    uint64_t next = 0;
    uint32_t received = 0, waiting = 0;
    bool sending = false, clear = false, failed = false;
    with([&](Port &port) {
        const uint32_t events = port.takeEvents();
        if (look || (events & Port::kLook) != 0) {
            next = port.look(Time().nanoseconds());
            (void)port.takeEvents();            // whatever they are, all is looked at now
        }
        received = port.received();
        waiting = port.waiting();
        sending = port.isSending();
        clear = !port.flow().cts || port.clearToSend();
        failed = port.failed();
        if (failed && !_broken) {
            _source->signalInterrupt();         // the work loop's thread takes the port away
        }
    });
    if (next != 0) {
        _timer->setTimeout(static_cast<UInt32>(next), kNanosecondScale);
    }
    if (failed) {
        waiting = 0;                            // nobody has to wait for what does not leave any more
        sending = false;
    }
    constexpr uint32_t receiveSize = Port::kReceiveSize, sendSize = Port::kSendSize;
    change((waiting == 0 ? PD_S_TXQ_EMPTY : 0) | (waiting <= Port::kSendLow ? PD_S_TXQ_LOW_WATER : 0) | (waiting >= sendSize / 4 * 3 ? PD_S_TXQ_HIGH_WATER : 0) | (waiting == sendSize ? PD_S_TXQ_FULL : 0)
               | (sending ? PD_S_TX_BUSY : 0) | (received == 0 ? PD_S_RXQ_EMPTY : 0) | (received <= receiveSize / 4 ? PD_S_RXQ_LOW_WATER : 0) | (received >= receiveSize / 4 * 3 ? PD_S_RXQ_HIGH_WATER : 0)
               | (received == receiveSize ? PD_S_RXQ_FULL : 0) | (clear ? TIOCM_CTS : 0) | (failed ? 0 : TIOCM_CAR) | TIOCM_DSR,
        kQueues | kInputs);
}

/// With the lock.
void RP1Serial::change(uint32_t state, uint32_t mask)
{
    const uint32_t before = _state;
    _state = (_state & ~mask) | (state & mask);
    if (_state != before) {
        IOLockWakeup(_lock, &_state, false);
    }
}

IOReturn RP1Serial::isUsable() const { return _ending ? kIOReturnOffline : (_state & PD_S_ACQUIRED) == 0 ? kIOReturnNotOpen : kIOReturnSuccess; }

/// With the lock, which is free meanwhile.
IOReturn RP1Serial::sleepForChange()
{
    return IOLockSleep(_lock, &_state, THREAD_ABORTSAFE) == THREAD_AWAKENED ? kIOReturnSuccess : kIOReturnIOError;
}

/// Everybody may try to open the port, as often as they like: at most one line a second.
bool RP1Serial::mayLog()
{
    const uint64_t now = Time().nanoseconds();
    const bool may = _logged == 0 || now - _logged >= 1'000'000'000;
    _logged = may ? now : _logged;
    return may;
}

// MARK: - Opening and closing

/// On the thread of whoever opens the node in /dev.
IOReturn RP1Serial::acquirePort(bool sleep, void *)
{
    IOLockLock(_lock);
    IOReturn result = kIOReturnSuccess;
    while (!_ending && result == kIOReturnSuccess && (_state & PD_S_ACQUIRED) != 0) {
        result = sleep ? sleepForChange() : kIOReturnExclusiveAccess;
    }
    if (_ending || _broken) {
        result = kIOReturnOffline;
    }
    if (result == kIOReturnSuccess) {
        result = open();
    }
    IOLockUnlock(_lock);
    return result;
}

IOReturn RP1Serial::open()
{
    const IOReturn may = RP1Header::mayTake(current_task());
    const bool taken = may == kIOReturnSuccess && _header->take(mainPins(), _wiring->function, kPad, _wiring->name);
    if (!taken) {
        if (mayLog()) {
            char name[32] = {};
            proc_selfname(name, sizeof(name));
            PiDetail("%s: not opened for %s: %s", _wiring->name, name, may != kIOReturnSuccess ? "only root and whoever is logged in at the screen may" : "somebody has its pins");
        }
        return may != kIOReturnSuccess ? may : kIOReturnExclusiveAccess;    // macOS makes EBUSY of both
    }
    IODelay(kSettles);
    with([](Port &port) { port.open(); });
    _flow = _flowPins = 0;
    _flushed = false;
    change(kAtOpen | PD_S_ACQUIRED, ~0u);
    _source->enable();
    return kIOReturnSuccess;
}

/// With the lock. macOS has waited before until all has left, but not if the port was opened with O_NONBLOCK, or its program was killed.
void RP1Serial::close()
{
    _source->disable();
    _timer->cancelTimeout();
    Serial::Counters counters;
    const uint64_t leaves = with([](Port &port) { return port.stop(); });
    if (leaves > 100'000) {
        IOSleep(static_cast<unsigned>(leaves / 1'000'000 + 2));     // the last byte: 1 ms at 9600 baud, 0.2 s at 50
    } else if (leaves != 0) {
        IODelay(static_cast<unsigned>(leaves / 1000 + 1));
    }
    with([&](Port &port) {
        counters = port.counters();
        port.close();
    });
    _header->giveBack(mainPins() | _flowPins);
    _flowPins = 0;
    change(0, ~0u);
    setProperty("Received", counters.received, 64);
    setProperty("Sent", counters.sent, 64);
    setProperty("Overruns", counters.overruns, 32);
    setProperty("Dropped", counters.dropped, 32);
    setProperty("FramingErrors", counters.framing, 32);
    setProperty("ParityErrors", counters.parity, 32);
    setProperty("Breaks", counters.breaks, 32);
    setProperty("Freed", counters.freed, 32);
    if (counters.overruns != 0 || counters.dropped != 0 || counters.freed != 0) {
        PiDetail("%s: closed after %llu bytes in, %llu out: %u times bytes were lost in the controller, %u bytes came that nobody read, %u times sending did not go on by itself after CTS", _wiring->name,
            counters.received, counters.sent, counters.overruns, counters.dropped, counters.freed);
    }
}

IOReturn RP1Serial::releasePort(void *)
{
    IOLockLock(_lock);
    const bool was = (_state & PD_S_ACQUIRED) != 0;
    if (was) {
        close();
    }
    IOLockUnlock(_lock);
    return was ? kIOReturnSuccess : kIOReturnNotOpen;
}

// MARK: - What macOS's terminal layer calls

IOReturn RP1Serial::setState(UInt32 state, UInt32 mask, void *)
{
    if ((mask & kOurs) != 0) {
        return kIOReturnBadArgument;
    }
    IOLockLock(_lock);
    const IOReturn result = isUsable();
    if (result == kIOReturnSuccess) {
        mask &= ~(kQueues | kInputs);
        // At a close macOS switches both off and then waits until all has left: that has to go on, also after a tcflow(), which means the sender and names it alone
        if ((mask & (PD_S_TX_ENABLE | PD_S_RX_ENABLE)) == (PD_S_TX_ENABLE | PD_S_RX_ENABLE)) {
            state |= PD_S_TX_ENABLE;
        }
        change(state, mask);
        with([&](Port &port) {
            if ((mask & PD_S_RX_ENABLE) != 0) {
                port.enableReceive((state & PD_S_RX_ENABLE) != 0);
            }
            if ((mask & (TIOCM_RTS | TIOCM_DTR)) != 0) {
                port.setLines((_state & TIOCM_RTS) != 0, (_state & TIOCM_DTR) != 0);
            }
            if ((mask & PD_S_TX_ENABLE) != 0) {
                port.enableSend((state & PD_S_TX_ENABLE) != 0, Time().nanoseconds());
            }
        });
        update();
    }
    IOLockUnlock(_lock);
    return result;
}

UInt32 RP1Serial::getState(void *)
{
    IOLockLock(_lock);
    if (isUsable() == kIOReturnSuccess) {
        update();                               // CTS has no interrupt
    }
    const uint32_t state = _state;
    IOLockUnlock(_lock);
    return state;
}

/// Returns when one of the bits in `mask` is as in `state`, or with an error when the port is closed or no longer active.
///
/// macOS waits for PD_S_RX_EVENT alone when the terminal is full. It sets that bit when a program has read, but not when it has flushed the terminal, and its next read would
/// never end. So we set it ourselves, every now and then. Not for a mark in a terminal that may be full: that one would take it all the same, and then lose bytes.
IOReturn RP1Serial::watchState(UInt32 *state, UInt32 mask, void *)
{
    if (state == nullptr) {
        return kIOReturnBadArgument;
    }
    IOLockLock(_lock);
    IOReturn result = isUsable();
    const bool ends = (mask & kOurs) == 0;      // the caller did not ask for the end, but must hear of it
    AbsoluteTime until;
    clock_interval_to_deadline(kLookAgain, kMillisecondScale, &until);
    while (result == kIOReturnSuccess && (mask & ~(_state ^ *state)) == 0) {
        if (ends && (_state & PD_S_ACTIVE) == 0) {
            result = kIOReturnIOError;
            break;
        }
        const wait_result_t woken = mask == PD_S_RX_EVENT ? IOLockSleepDeadline(_lock, &_state, until, THREAD_ABORTSAFE) : IOLockSleep(_lock, &_state, THREAD_ABORTSAFE);
        if (woken == THREAD_TIMED_OUT) {
            if (_flushed || with([](Port &port) { return port.next(); }) == Port::Next::bytes) {
                change(PD_S_RX_EVENT, PD_S_RX_EVENT);
            }
            clock_interval_to_deadline(kLookAgain, kMillisecondScale, &until);
        }
        result = woken == THREAD_AWAKENED || woken == THREAD_TIMED_OUT ? isUsable() : kIOReturnIOError;
    }
    *state = _state;
    IOLockUnlock(_lock);
    return result;
}

UInt32 RP1Serial::nextEvent(void *)
{
    IOLockLock(_lock);
    uint32_t event = PD_E_EOQ;
    if (isUsable() == kIOReturnSuccess) {
        const Port::Next next = with([](Port &port) { return port.next(); });
        event = next == Port::Next::nothing ? PD_E_EOQ : next == Port::Next::bytes ? PD_E_VALID_DATA : PD_E_FRAMING_ERROR;     // dequeueEvent() says which one it is
    }
    IOLockUnlock(_lock);
    return event;
}

IOReturn RP1Serial::dequeueEvent(UInt32 *event, UInt32 *data, bool, void *)
{
    if (event == nullptr || data == nullptr) {
        return kIOReturnBadArgument;
    }
    *event = PD_E_EOQ;
    *data = 0;
    IOLockLock(_lock);
    const IOReturn result = isUsable();
    if (result == kIOReturnSuccess) {
        const uint32_t mark = with([](Port &port) { return port.takeMark(Time().nanoseconds()); });
        *event = (mark & Serial::kBreakMark) != 0 ? kLineBreak : (mark & Serial::kFramingMark) != 0 ? PD_E_FRAMING_ERROR : (mark & Serial::kParityMark) != 0 ? PD_E_INTEGRITY_ERROR : PD_E_EOQ;
        *data = (mark & Serial::kBreakMark) != 0 ? 1 : mark & 0xff;
        _flushed = _flushed && mark == 0;
        update();
    }
    IOLockUnlock(_lock);
    return result;
}

IOReturn RP1Serial::dequeueData(UInt8 *buffer, UInt32 size, UInt32 *count, UInt32 min, void *)
{
    if (buffer == nullptr || count == nullptr || min > size) {
        return kIOReturnBadArgument;
    }
    *count = 0;
    IOLockLock(_lock);
    IOReturn result;
    while ((result = isUsable()) == kIOReturnSuccess) {
        bool mark = false;
        // In pieces, as no interrupt comes to this processor meanwhile
        for (uint32_t given = 1; given != 0 && *count < size;) {
            const uint32_t piece = size - *count < 256 ? size - *count : 256;
            with([&](Port &port) {
                given = port.receive(buffer + *count, piece, Time().nanoseconds());
                mark = port.next() == Port::Next::mark;
            });
            *count += given;
        }
        update();
        if (*count >= min || mark) {            // a mark has to be taken with dequeueEvent() first
            break;
        }
        if ((_state & PD_S_ACTIVE) == 0) {
            result = kIOReturnIOError;
            break;
        }
        if ((_state & PD_S_RXQ_EMPTY) != 0 && (result = sleepForChange()) != kIOReturnSuccess) {
            break;
        }
    }
    _flushed = _flushed && *count == 0;
    IOLockUnlock(_lock);
    return result;
}

IOReturn RP1Serial::enqueueData(UInt8 *buffer, UInt32 size, UInt32 *count, bool sleep, void *)
{
    if (buffer == nullptr || count == nullptr) {
        return kIOReturnBadArgument;
    }
    *count = 0;
    IOLockLock(_lock);
    IOReturn result;
    while ((result = isUsable()) == kIOReturnSuccess) {
        for (uint32_t taken = 1; taken != 0 && *count < size;) {
            const uint32_t piece = size - *count < 256 ? size - *count : 256;
            taken = with([&](Port &port) { return port.send(buffer + *count, piece, Time().nanoseconds()); });
            *count += taken;
        }
        update();
        if (*count == size || !sleep) {
            break;
        }
        if ((_state & PD_S_TXQ_LOW_WATER) == 0 && (result = sleepForChange()) != kIOReturnSuccess) {
            break;
        }
        if (_broken) {
            result = kIOReturnIOError;
            break;
        }
    }
    IOLockUnlock(_lock);
    return result;
}

/// Only breaks and pauses stand in line with the bytes.
IOReturn RP1Serial::enqueueEvent(UInt32 event, UInt32 data, bool sleep, void *refCon)
{
    if (event != kLineBreak && event != PD_E_DELAY) {
        return executeEvent(event, data, refCon);
    }
    IOLockLock(_lock);
    IOReturn result;
    while ((result = isUsable()) == kIOReturnSuccess) {
        const bool done = with([&](Port &port) {
            const uint64_t now = Time().nanoseconds();
            return port.failed() || (event == PD_E_DELAY ? port.sendPause(data / 1000 + (data % 1000 != 0), now)
                : (data == 0 && !port.hasBreak()) || port.sendBreak(data != 0, now));
        });
        update();
        if (done) {
            break;
        }
        if (!sleep) {
            result = kIOReturnNoSpace;
            break;
        }
        if ((_state & PD_S_TXQ_LOW_WATER) == 0 && (result = sleepForChange()) != kIOReturnSuccess) {
            break;
        }
    }
    IOLockUnlock(_lock);
    return result;
}

IOReturn RP1Serial::executeEvent(UInt32 event, UInt32 data, void *)
{
    IOLockLock(_lock);
    IOReturn result = isUsable();
    if (result == kIOReturnSuccess) {
        Serial::Format format;
        Serial::Flow flow;
        with([&](Port &port) {
            format = port.format();
            flow = port.flow();
        });
        switch (event) {
        case PD_E_ACTIVE:
            change(data != 0 ? PD_S_ACTIVE : 0, PD_S_ACTIVE);
            break;
        case PD_E_TXQ_FLUSH:
            with([](Port &port) { port.flushSend(Time().nanoseconds()); });
            break;
        case PD_E_RXQ_FLUSH:
            with([](Port &port) { port.flushReceived(Time().nanoseconds()); });
            _flushed = true;
            break;
        case PD_E_DATA_RATE:
            if (data != 0) {                    // B0: hang up, which is a matter of RTS and DTR
                format.rate = data;
                result = setFormat(format);
            }
            break;
        case PD_E_DATA_SIZE:
            format.bits = data % 2 == 0 && data <= 16 ? static_cast<uint8_t>(data / 2) : 0;
            result = setFormat(format);
            break;
        case PD_E_DATA_INTEGRITY:
            format.parity = data == kOddParity ? Serial::Parity::odd : data == kEvenParity ? Serial::Parity::even : Serial::Parity::none;
            result = data >= kNoParity && data <= kEvenParity ? setFormat(format) : kIOReturnBadArgument;
            break;
        case kStopBits:
            format.stops = data == 2 ? 1 : data == 4 ? 2 : 0;
            result = setFormat(format);
            break;
        case PD_E_FLOW_CONTROL:
            result = setFlow(data, flow.on, flow.off);
            break;
        case kXON:
            result = setFlow(_flow, static_cast<uint8_t>(data), flow.off);
            break;
        case kXOFF:
            result = setFlow(_flow, flow.on, static_cast<uint8_t>(data));
            break;
        case PD_E_VALID_DATA_BYTE: case PD_E_SPECIAL_BYTE: case PD_E_DATA_LATENCY: case kMinimumLatency: case PD_E_TXQ_SIZE: case PD_E_RXQ_SIZE: case PD_E_TXQ_LOW_WATER: case PD_E_RXQ_LOW_WATER: case PD_E_TXQ_HIGH_WATER:
        case PD_E_RXQ_HIGH_WATER:
            break;                              // wishes that change nothing here: what has come is told at once
        default:
            result = kIOReturnBadArgument;      // an external clock, for example
        }
        update();
    }
    IOLockUnlock(_lock);
    return result;
}

IOReturn RP1Serial::requestEvent(UInt32 event, UInt32 *data, void *)
{
    if (data == nullptr) {
        return kIOReturnBadArgument;
    }
    *data = 0;
    IOLockLock(_lock);
    IOReturn result = isUsable();
    if (result == kIOReturnSuccess) {
        Serial::Format format;
        Serial::Flow flow;
        uint32_t room = 0, received = 0;
        with([&](Port &port) {
            format = port.format();
            flow = port.flow();
            room = port.roomForBytes();
            received = port.received();
        });
        switch (event) {
        case PD_E_ACTIVE: *data = (_state & PD_S_ACTIVE) != 0; break;
        case PD_E_TXQ_SIZE: *data = Port::kSendSize; break;
        case PD_E_RXQ_SIZE: *data = Port::kReceiveSize; break;
        case PD_E_TXQ_LOW_WATER: *data = Port::kSendLow; break;
        case PD_E_RXQ_LOW_WATER: *data = Port::kReceiveSize / 4; break;
        case PD_E_TXQ_HIGH_WATER: *data = Port::kSendSize / 4 * 3; break;
        case PD_E_RXQ_HIGH_WATER: *data = Port::kReceiveSize / 4 * 3; break;
        case PD_E_TXQ_AVAILABLE: *data = room < kWorthwhile ? 0 : room; break;
        case PD_E_RXQ_AVAILABLE: *data = received; break;
        case PD_E_DATA_RATE: *data = format.rate; break;
        case PD_E_DATA_SIZE: *data = 2u * format.bits; break;
        case PD_E_DATA_INTEGRITY: *data = format.parity == Serial::Parity::none ? kNoParity : format.parity == Serial::Parity::odd ? kOddParity : kEvenParity; break;
        case kStopBits: *data = 2u * format.stops; break;
        case PD_E_FLOW_CONTROL: *data = _flow; break;
        case kXON: *data = flow.on; break;
        case kXOFF: *data = flow.off; break;
        case PD_E_DELAY: case PD_E_DATA_LATENCY: case kMinimumLatency: break;
        default: result = kIOReturnBadArgument;
        }
    }
    IOLockUnlock(_lock);
    return result;
}

// MARK: - Settings, with the lock

/// What is in the controller already leaves in the old format, unless the other side does not let it.
IOReturn RP1Serial::setFormat(const Serial::Format &format)
{
    if (!Port::isPossible(_clock, format)) {
        return kIOReturnBadArgument;
    }
    uint64_t frame = 0;
    const bool same = with([&](Port &port) {
        frame = port.format().nanoseconds();
        const bool same = port.format() == format || port.failed();
        if (!same) {
            port.pause(true, Time().nanoseconds());
        }
        return same;
    });
    if (same) {
        return kIOReturnSuccess;
    }
    const uint64_t start = Time().nanoseconds(), limit = (Serial::kDepth + 4) * frame + 2'000'000;
    for (;;) {
        bool idle = false, held = false;
        with([&](Port &port) {
            idle = port.isIdle();
            held = port.flow().cts && !port.clearToSend();
        });
        const uint64_t now = Time().nanoseconds();
        if (idle || now - start > (held ? 20'000'000 : limit) || isUsable() != kIOReturnSuccess) {
            break;
        }
        AbsoluteTime deadline;
        nanoseconds_to_absolutetime(now + (frame < 1'000'000 ? 1'000'000 : frame), &deadline);
        IOLockSleepDeadline(_lock, &_flowPins, deadline, THREAD_UNINT);     // nobody wakes it
    }
    if (isUsable() != kIOReturnSuccess) {
        return isUsable();
    }
    with([&](Port &port) {
        port.setFormat(format);
        port.pause(false, Time().nanoseconds());
    });
    return kIOReturnSuccess;
}

IOReturn RP1Serial::setFlow(uint32_t data, uint8_t on, uint8_t off)
{
    if ((data & ~(TIOCM_RTS | TIOCM_CTS | kFlowStopsUs | kFlowStopsThem | kFlowAnyByte)) != 0) {
        return kIOReturnBadArgument;            // by DTR, for which there is no pin
    }
    const uint32_t wanted = ((data & TIOCM_RTS) != 0 ? 1u << _wiring->rts : 0) | ((data & TIOCM_CTS) != 0 ? 1u << _wiring->cts : 0);
    const uint32_t missing = wanted & ~_flowPins, surplus = _flowPins & ~wanted;
    if (missing != 0) {
        if (!_header->take(missing, _wiring->function, kPad, _wiring->name)) {
            if (mayLog()) {
                PiDetail("%s: no flow control with RTS and CTS: somebody has GPIO %u or %u", _wiring->name, _wiring->cts, _wiring->rts);
            }
            return kIOReturnExclusiveAccess;    // macOS makes EINVAL of it
        }
        _flowPins |= missing;
        IODelay(kSettles);
    }
    with([&](Port &port) {
        port.setFlow({ .rts = (data & TIOCM_RTS) != 0, .cts = (data & TIOCM_CTS) != 0, .stopsUs = (data & kFlowStopsUs) != 0, .anyByte = (data & kFlowAnyByte) != 0,
                         .stopsThem = (data & kFlowStopsThem) != 0, .on = on, .off = off },
            Time().nanoseconds());
    });
    if (surplus != 0) {
        _header->giveBack(surplus);
        _flowPins &= ~surplus;
    }
    _flow = data;
    return kIOReturnSuccess;
}
