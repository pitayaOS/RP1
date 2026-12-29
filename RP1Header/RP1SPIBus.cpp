//
//  RP1SPIBus.cpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include "RP1SPIBus.hpp"
#define PI_LOG_NAME "RP1SPIBus"
#define PI_LOG_SHORT "rp1header"
#include "../RP1/PiLog.h"

#define super IOService
OSDefineMetaClassAndStructors(RP1SPIBus, IOService)

// MARK: - What the controller's code asks of the kernel

uint64_t RP1SPIBus::Host::nanoseconds() const
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

/// Waited out here: IODelay() may let the thread sleep for half a millisecond and more.
void RP1SPIBus::Host::pause(uint64_t length) const
{
    for (const uint64_t start = nanoseconds(); nanoseconds() - start < length;) {
    }
}

void RP1SPIBus::Host::sleep(uint64_t until) const
{
    AbsoluteTime deadline;
    nanoseconds_to_absolutetime(until, &deadline);
    IOLockLock(bus->_lock);
    while (!bus->_rang && !bus->_ending && !bus->_running->isClosing && !bus->_killed) {
        // Only the end of the thread ends this sleep, not a signal that the app handles
        const int result = IOLockSleepDeadline(bus->_lock, &bus->_rang, deadline, THREAD_INTERRUPTIBLE);
        if (result == THREAD_TIMED_OUT) {
            break;
        }
        bus->_killed = result == THREAD_INTERRUPTED;
    }
    bus->_rang = false;
    IOLockUnlock(bus->_lock);
}

/// Also at interrupt level: occurred() does the rest on the work loop.
void RP1SPIBus::Host::wake() const { bus->_source->signalInterrupt(); }

bool RP1SPIBus::Host::ending() const
{
    IOLockLock(bus->_lock);
    const bool ending = bus->_ending || bus->_running->isClosing || bus->_killed;
    IOLockUnlock(bus->_lock);
    return ending;
}

/// Only the thread of the transfer comes here, and nobody changes whose it is meanwhile.
void RP1SPIBus::Host::select(bool on) const { bus->_wires->select(bus->_header->table(), on); }

/// The work is done here. If it said yes, IOKit would switch the line off until a thread has run, and the queue could run empty.
bool RP1SPIBus::filter(OSObject *owner, IOFilterInterruptEventSource *)
{
    auto self = static_cast<RP1SPIBus *>(owner);
    self->_host.whole([&] { self->_controller->service(); });
    return false;
}

void RP1SPIBus::occurred(OSObject *owner, IOInterruptEventSource *, int)
{
    auto self = static_cast<RP1SPIBus *>(owner);
    IOLockLock(self->_lock);
    self->_rang = true;
    IOLockWakeup(self->_lock, &self->_rang, true);
    IOLockUnlock(self->_lock);
}

// MARK: - The service

const SPIBus::Wiring *RP1SPIBus::find(uint32_t registers)
{
    for (const SPIBus::Wiring &wiring : kBuses) {
        if (wiring.registers == registers) {
            return &wiring;
        }
    }
    return nullptr;
}

OSSharedPtr<RP1SPIBus> RP1SPIBus::withWiring(const SPIBus::Wiring &wiring)
{
    OSSharedPtr<RP1SPIBus> service(OSTypeAlloc(RP1SPIBus), OSNoRetain);
    if (!service || !service->init()) {
        return nullptr;
    }
    service->_wiring = &wiring;
    service->_lock = IOLockAlloc();                 // before anybody can find it: it can be opened, in vain, from attach() on
    if (service->_lock == nullptr) {
        return nullptr;
    }
    service->setProperty(kHeaderNameProperty, wiring.name);
    return service;
}

OSSharedPtr<RP1SPIBus> RP1SPIBus::withBus(const SPIBus::Wiring &wiring, IOService *nub, unsigned memory, int interrupt)
{
    auto service = withWiring(wiring);
    if (service) {
        service->_nub.reset(nub, OSRetain);
        service->_memoryIndex = memory;
        service->_interruptIndex = interrupt;
    }
    return service;
}

OSSharedPtr<RP1SPIBus> RP1SPIBus::heldBack(const SPIBus::Wiring &wiring, const char *why)
{
    auto service = withWiring(wiring);
    if (service) {
        service->_heldBack = true;
        service->setProperty(kHeaderHeldBackProperty, why);
    }
    return service;
}

bool RP1SPIBus::start(IOService *provider)
{
    _header.reset(OSDynamicCast(RP1Header, provider), OSRetain);
    if (!_header || !super::start(provider)) {
        return false;
    }
    _whole = IOSimpleLockAlloc();
    _map.reset(_nub->mapDeviceMemoryWithIndex(_memoryIndex, kIOMapInhibitCache), OSNoRetain);
    _wires = IONew(Wires, 1);
    _controller = IONew(Controller, 1);
    if (_whole == nullptr || !_map || _map->getLength() < 0x100 || _wires == nullptr || _controller == nullptr) {
        PiError("%s: no memory: not started", _wiring->name);
        stop(provider);
        return false;
    }
    _registers.base = reinterpret_cast<volatile uint8_t *>(_map->getVirtualAddress());
    _host = { this };
    new (_wires) Wires(*_wiring);
    new (_controller) Controller(_registers, _host);
    if (!_controller->begin()) {
        PiError("%s: the controller does not answer as it should: not started", _wiring->name);
        stop(provider);
        return false;
    }
    _workLoop.reset(IOWorkLoop::workLoop(), OSNoRetain);
    _source.reset(IOFilterInterruptEventSource::filterInterruptEventSource(this, &RP1SPIBus::occurred, &RP1SPIBus::filter, _nub.get(), _interruptIndex), OSNoRetain);
    if (!_workLoop || !_source || _workLoop->addEventSource(_source.get()) != kIOReturnSuccess) {
        PiError("%s: no interrupt: not started", _wiring->name);
        _source.reset();
        stop(provider);
        return false;
    }
    _source->enable();
    setProperty(kIOUserClientClassKey, "RP1SPIBusUserClient");
    PiDetail("%s: started: %u places in the queues, of %u bytes", _wiring->name, _controller->places(), _controller->hasWords() ? 4 : 1);
    IOLockLock(_lock);
    _started = true;
    IOLockUnlock(_lock);
    registerService();
    return true;
}

void RP1SPIBus::end()
{
    IOLockLock(_lock);
    _ending = true;
    wakeAll();
    IOLockUnlock(_lock);
}

bool RP1SPIBus::willTerminate(IOService *provider, IOOptionBits options)
{
    end();
    return super::willTerminate(provider, options);
}

/// The clients have closed before: the pins are back.
void RP1SPIBus::stop(IOService *provider)
{
    end();
    IOLockLock(_lock);
    while (_running != nullptr || _first != nullptr) {
        IOLockSleep(_lock, &_running, THREAD_UNINT);
    }
    IOLockUnlock(_lock);
    if (_source) {
        _source->disable();
        _workLoop->removeEventSource(_source.get());
        _source.reset();
    }
    super::stop(provider);
}

void RP1SPIBus::free()
{
    if (_controller != nullptr) {
        IODelete(_controller, Controller, 1);
        _controller = nullptr;
    }
    if (_wires != nullptr) {
        IODelete(_wires, Wires, 1);
        _wires = nullptr;
    }
    if (_whole != nullptr) {
        IOSimpleLockFree(_whole);
        _whole = nullptr;
    }
    if (_lock != nullptr) {
        IOLockFree(_lock);
        _lock = nullptr;
    }
    _source.reset();
    _workLoop.reset();
    _map.reset();
    _header.reset();
    _nub.reset();
    super::free();
}

// MARK: - Opening, setting up and closing

IOReturn RP1SPIBus::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (type != 0) {
        return kIOReturnUnsupported;
    }
    IOReturn result = RP1Header::mayTake(task);
    if (result == kIOReturnSuccess) {
        result = open(nullptr);                     // here, as a client that does not start cannot say why
    }
    if (result == kIOReturnSuccess) {
        result = super::newUserClient(task, security, type, properties, handler);
        if (result != kIOReturnSuccess && open(nullptr) != kIOReturnSuccess) {
            result = kIOReturnNotReady;             // IOService only knows that the client did not start
        }
    }
    return result;
}

/// Without a client it only says whether one could.
IOReturn RP1SPIBus::open(RP1SPIBusUserClient *client)
{
    IOLockLock(_lock);
    const IOReturn result = _heldBack ? kIOReturnExclusiveAccess : _ending || !_started ? kIOReturnNotReady : kIOReturnSuccess;
    if (result == kIOReturnSuccess && client != nullptr) {
        _wires->add(client->wires);
        client->isOpen = true;
    }
    IOLockUnlock(_lock);
    return result;
}

void RP1SPIBus::close(RP1SPIBusUserClient *client)
{
    IOLockLock(_lock);
    client->isClosing = true;
    if (client->isOpen) {
        client->isOpen = false;
        wakeAll();
        _header->locked([&](RP1Header::Table &table) { _wires->remove(table, client->wires); });
    }
    IOLockUnlock(_lock);
}

IOReturn RP1SPIBus::setUp(RP1SPIBusUserClient *client, uint64_t select, const SPIBus::Settings &settings)
{
    IOReturn result = kIOReturnSuccess;
    IOLockLock(_lock);
    while (_running == client && !_ending && !client->isClosing) {              // its own transfer, on another thread
        if (IOLockSleep(_lock, &_running, THREAD_INTERRUPTIBLE) == THREAD_INTERRUPTED) {
            result = kIOReturnAborted;
            break;
        }
    }
    if (_ending) {
        result = kIOReturnNotReady;
    } else if (client->isClosing) {
        result = kIOReturnAborted;
    }
    if (result == kIOReturnSuccess) {
        if (_running == nullptr && !_wires->hasClock()) {
            _controller->prepare(settings);         // so that the clock rests where the mode wants it, from the first moment on
        }
        if (_header->locked([&](RP1Header::Table &table) { return _wires->setUp(table, client->wires, select, settings); })) {
            client->settings = settings;
            if (_running == nullptr && _wires->isAlone(client->wires)) {
                _controller->prepare(settings);     // another mode: the clock moves now, before the app selects its device by a pin of its own
            }
        } else {
            result = kIOReturnExclusiveAccess;
        }
    }
    IOLockUnlock(_lock);
    return result;
}

/// With the lock.
void RP1SPIBus::wakeAll()
{
    IOLockWakeup(_lock, &_rang, false);
    IOLockWakeup(_lock, &_running, false);
    for (Waiting *waiting = _first; waiting != nullptr; waiting = waiting->next) {
        IOLockWakeup(_lock, waiting, false);
    }
}

// MARK: - A transfer

/// With the lock: out of the line. The next one looks whether it is its turn, and stop() whether nobody is left.
void RP1SPIBus::leave(Waiting *waiting)
{
    Waiting **link = &_first;
    while (*link != waiting) {
        link = &(*link)->next;
    }
    *link = waiting->next;
    if (_first != nullptr) {
        IOLockWakeup(_lock, _first, false);
    }
    IOLockWakeup(_lock, &_running, false);
}

IOReturn RP1SPIBus::transfer(RP1SPIBusUserClient *client, const SPIPart *parts, uint64_t count, size_t writes, size_t reads, const uint8_t *in, uint8_t *out, SPIBus::Result &result)
{
    SPIBus::List list;
    SPIBus::Settings settings;
    IOLockLock(_lock);
    Waiting me = { nullptr };
    Waiting **link = &_first;
    while (*link != nullptr) {
        link = &(*link)->next;
    }
    *link = &me;
    IOReturn refused = kIOReturnSuccess;
    while (true) {
        settings = client->settings;                // another thread may have changed them meanwhile: those of our turn count
        if (_ending) {                              // first: the driver's end closes the clients too
            refused = kIOReturnNotReady;            // a promise: nothing was sent
        } else if (client->isClosing) {
            refused = kIOReturnAborted;
        } else if (settings.divider == 0) {
            refused = kIOReturnNotOpen;
        } else if (!list.check(parts, count, writes, reads, settings)) {
            refused = kIOReturnBadArgument;
        }
        if (refused != kIOReturnSuccess || (_first == &me && _running == nullptr)) {
            break;
        }
        if (IOLockSleep(_lock, &me, THREAD_INTERRUPTIBLE) == THREAD_INTERRUPTED) {
            refused = kIOReturnAborted;
            break;
        }
    }
    if (refused == kIOReturnSuccess) {
        _running = client;
        _killed = _rang = false;
        _wires->begin(client->wires);
    }
    leave(&me);
    IOLockUnlock(_lock);
    if (refused != kIOReturnSuccess) {
        return refused;
    }

    result = _controller->transfer(list, in, out, settings);

    IOLockLock(_lock);
    _running = nullptr;
    _header->locked([&](RP1Header::Table &table) { _wires->end(table); });
    if (_first != nullptr) {
        IOLockWakeup(_lock, _first, false);
    }
    IOLockWakeup(_lock, &_running, false);
    IOLockUnlock(_lock);
    return result.aborted ? kIOReturnAborted : kIOReturnSuccess;
}

// MARK: - The user client

#undef super
#define super RP1HeaderClient
OSDefineMetaClassAndStructors(RP1SPIBusUserClient, RP1HeaderClient)

bool RP1SPIBusUserClient::start(IOService *provider)
{
    _bus.reset(OSDynamicCast(RP1SPIBus, provider), OSRetain);
    if (!_bus || !super::start(provider)) {
        return false;
    }
    if (_bus->open(this) != kIOReturnSuccess) {
        super::stop(provider);
        return false;
    }
    return true;
}

IOReturn RP1SPIBusUserClient::clientClose()
{
    _bus->close(this);                              // before all else: it ends the calls that run
    return super::clientClose();
}

/// The bus itself is not told when it is the first that ends, only its clients are.
bool RP1SPIBusUserClient::willTerminate(IOService *provider, IOOptionBits options)
{
    if (_bus && provider->isInactive()) {              // it is attached before its start(), and may be told of the end in between
        _bus->end();
    }
    return super::willTerminate(provider, options);
}

/// Also when the driver ends, and nobody has closed.
void RP1SPIBusUserClient::stop(IOService *provider)
{
    if (_bus) {
        _bus->close(this);
    }
    super::stop(provider);
}

void RP1SPIBusUserClient::free()
{
    _bus.reset();
    super::free();
}

IOReturn RP1SPIBusUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *, OSObject *, void *)
{
    // The function; scalars in, bytes in, scalars out, bytes out
    static const IOExternalMethodDispatch calls[] = {
        { interface, 0, 0, 2, 0 },
        { setUp, 4, 0, 1, 0 },
        { transfer, 1, kIOUCVariableStructureSize, 3, kIOUCVariableStructureSize },
    };
    static_assert(sizeof(calls) / sizeof(calls[0]) == kSPISelectors);
    if (selector >= kSPISelectors) {
        return kIOReturnUnsupported;
    }
    if (arguments->asyncWakePort != MACH_PORT_NULL) {
        return kIOReturnBadArgument;
    }
    IOExternalMethodDispatch call = calls[selector];
    return super::externalMethod(selector, arguments, &call, this, nullptr);
}

IOReturn RP1SPIBusUserClient::interface(OSObject *, void *, IOExternalMethodArguments *arguments)
{
    arguments->scalarOutput[0] = kHeaderVersion;
    arguments->scalarOutput[1] = kSPISelectors;
    return kIOReturnSuccess;
}

IOReturn RP1SPIBusUserClient::setUp(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1SPIBusUserClient *>(target);
    const uint64_t select = arguments->scalarInput[0], mode = arguments->scalarInput[1], speed = arguments->scalarInput[2], flags = arguments->scalarInput[3];
    SPIBus::Settings settings;
    if (!self->_bus->isKnown(select) || speed == 0 || !settings.set(mode, speed < SPIBus::kSlowest ? SPIBus::kSlowest : speed, flags)) {
        return kIOReturnBadArgument;
    }
    if (speed < SPIBus::kSlowest) {
        return kIOReturnUnsupported;
    }
    const IOReturn result = self->_bus->setUp(self, select, settings);
    if (result == kIOReturnSuccess) {
        arguments->scalarOutput[0] = SPIBus::Settings::speedOf(settings.divider);
    }
    return result;
}

IOReturn RP1SPIBusUserClient::transfer(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    // More than 4096 bytes come as memory of the app, which it may change meanwhile: so it is read once, before anything is checked
    IOMemoryDescriptor *memoryIn = arguments->structureInputDescriptor, *memoryOut = arguments->structureOutputDescriptor;
    const uint64_t count = arguments->scalarInput[0];
    const size_t size = memoryIn != nullptr ? memoryIn->getLength() : arguments->structureInputSize;
    const size_t room = memoryOut != nullptr ? memoryOut->getLength() : arguments->structureOutputSize;
    const size_t head = count <= kSPIParts ? count * sizeof(SPIPart) : 0;
    if (head == 0 || size < head || size > head + kSPIBytes || room > kSPIBytes) {
        return kIOReturnBadArgument;
    }
    static_assert(alignof(SPIPart) <= 8);
    uint8_t *in = static_cast<uint8_t *>(IOMallocZeroData(size + room)), *out = in + size;
    if (in == nullptr) {
        return kIOReturnNoMemory;
    }
    IOReturn result = kIOReturnSuccess;
    if (memoryIn != nullptr) {
        result = memoryIn->prepare(kIODirectionOut);
        if (result == kIOReturnSuccess) {
            result = memoryIn->readBytes(0, in, size) == size ? kIOReturnSuccess : kIOReturnVMError;
            memoryIn->complete(kIODirectionOut);
        }
    } else {
        memcpy(in, arguments->structureInput, size);
    }
    auto self = static_cast<RP1SPIBusUserClient *>(target);
    SPIBus::Result said;
    if (result == kIOReturnSuccess) {
        result = self->_bus->transfer(self, reinterpret_cast<const SPIPart *>(in), count, size - head, room, in + head, out, said);
    }
    if (result == kIOReturnSuccess && room != 0) {
        if (memoryOut != nullptr) {
            result = memoryOut->prepare(kIODirectionIn);
            if (result == kIOReturnSuccess) {
                result = memoryOut->writeBytes(0, out, room) == room ? kIOReturnSuccess : kIOReturnVMError;
                memoryOut->complete(kIODirectionIn);
            }
        } else {
            memcpy(arguments->structureOutput, out, room);
        }
    }
    IOFreeData(in, size + room);
    if (result == kIOReturnSuccess) {
        (memoryOut != nullptr ? arguments->structureOutputDescriptorSize : arguments->structureOutputSize) = static_cast<uint32_t>(room);
        arguments->scalarOutput[0] = said.outcome;
        arguments->scalarOutput[1] = said.bytes;
        arguments->scalarOutput[2] = said.gaps;
    }
    return result;
}
