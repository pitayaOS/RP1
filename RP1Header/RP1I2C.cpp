//
//  RP1I2C.cpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include "RP1I2C.hpp"
#define PI_LOG_NAME "RP1I2C"
#define PI_LOG_SHORT "rp1header"
#include "../RP1/PiLog.h"

#define super IOService
OSDefineMetaClassAndStructors(RP1I2C, IOService)

// MARK: - What the controller's code asks of the kernel

uint64_t RP1I2C::Host::nanoseconds() const
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

/// Waited out here: IODelay() may let the thread sleep for half a millisecond and more.
void RP1I2C::Host::pause(uint64_t length) const
{
    for (const uint64_t start = nanoseconds(); nanoseconds() - start < length;) {
    }
}

void RP1I2C::Host::sleep(uint64_t until) const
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

bool RP1I2C::Host::ending() const
{
    IOLockLock(bus->_lock);
    const bool ending = bus->_ending || bus->_running->isClosing || bus->_killed;
    IOLockUnlock(bus->_lock);
    return ending;
}

/// At interrupt level. The line stays up until its cause is gone or masked.
bool RP1I2C::filter(OSObject *owner, IOFilterInterruptEventSource *)
{
    static_cast<RP1I2C *>(owner)->_registers.write(I2C::kMask, 0);
    return true;
}

void RP1I2C::occurred(OSObject *owner, IOInterruptEventSource *, int)
{
    auto self = static_cast<RP1I2C *>(owner);
    IOLockLock(self->_lock);
    self->_rang = true;
    IOLockWakeup(self->_lock, &self->_rang, true);
    IOLockUnlock(self->_lock);
}

// MARK: - The service

OSSharedPtr<RP1I2C> RP1I2C::withBus(const Bus &bus, IOService *nub, unsigned memory, int interrupt)
{
    OSSharedPtr<RP1I2C> service(OSTypeAlloc(RP1I2C), OSNoRetain);
    if (!service || !service->init()) {
        return nullptr;
    }
    service->_lock = IOLockAlloc();                 // before anybody can find it: it can be opened, in vain, from attach() on
    if (service->_lock == nullptr) {
        return nullptr;
    }
    service->_bus = &bus;
    service->_nub.reset(nub, OSRetain);
    service->_memoryIndex = memory;
    service->_interruptIndex = interrupt;
    return service;
}

bool RP1I2C::start(IOService *provider)
{
    _header.reset(OSDynamicCast(RP1Header, provider), OSRetain);
    if (!_header || !super::start(provider)) {
        return false;
    }
    _whole = IOSimpleLockAlloc();
    _map.reset(_nub->mapDeviceMemoryWithIndex(_memoryIndex, kIOMapInhibitCache), OSNoRetain);
    _lines = IONew(Lines, 1);
    _controller = IONew(Controller, 1);
    if (_whole == nullptr || !_map || _map->getLength() < 0x100 || _lines == nullptr || _controller == nullptr) {
        PiError("%s: no memory: not started", _bus->name);
        stop(provider);
        return false;
    }
    _registers.base = reinterpret_cast<volatile uint8_t *>(_map->getVirtualAddress());
    _host = { this };
    new (_lines) Lines(_header->pins(), _bus->data, _bus->clock);
    new (_controller) Controller(_registers, *_lines, _host);
    if (!_controller->begin()) {
        PiError("%s: the controller does not answer as it should (type 0x%08x): not started", _bus->name, _registers.read(I2C::kType));
        stop(provider);
        return false;
    }
    _workLoop.reset(IOWorkLoop::workLoop(), OSNoRetain);
    _source.reset(IOFilterInterruptEventSource::filterInterruptEventSource(this, &RP1I2C::occurred, &RP1I2C::filter, _nub.get(), _interruptIndex), OSNoRetain);
    if (!_workLoop || !_source || _workLoop->addEventSource(_source.get()) != kIOReturnSuccess) {
        PiError("%s: no interrupt: not started", _bus->name);
        _source.reset();
        stop(provider);
        return false;
    }
    _source->enable();
    setProperty(kHeaderNameProperty, _bus->name);
    setProperty(kIOUserClientClassKey, "RP1I2CUserClient");
    PiDetail("%s: started: %u places in the queues, an address alone %s", _bus->name, _controller->depth(), _controller->knowsAddressOnly() ? "works" : "is not known");
    IOLockLock(_lock);
    _started = true;
    IOLockUnlock(_lock);
    registerService();
    return true;
}

void RP1I2C::end()
{
    IOLockLock(_lock);
    _ending = true;
    wakeAll();
    IOLockUnlock(_lock);
}

bool RP1I2C::isEnding()
{
    IOLockLock(_lock);
    const bool ending = _ending;
    IOLockUnlock(_lock);
    return ending || isInactive();
}

bool RP1I2C::willTerminate(IOService *provider, IOOptionBits options)
{
    end();
    return super::willTerminate(provider, options);
}

void RP1I2C::stop(IOService *provider)
{
    end();
    IOLockLock(_lock);
    while (_running != nullptr || _first != nullptr) {
        IOLockSleep(_lock, &_running, THREAD_UNINT);
    }
    IOLockUnlock(_lock);
    if (_source) {
        _controller->end();
        _source->disable();
        _workLoop->removeEventSource(_source.get());
        _source.reset();
    }
    if (_hasPins) {
        _header->giveBack(pins());
        _hasPins = false;
    }
    super::stop(provider);
}

void RP1I2C::free()
{
    if (_controller != nullptr) {
        IODelete(_controller, Controller, 1);
        _controller = nullptr;
    }
    if (_lines != nullptr) {
        IODelete(_lines, Lines, 1);
        _lines = nullptr;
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

// MARK: - Opening and closing

IOReturn RP1I2C::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (type != 0) {
        return kIOReturnUnsupported;
    }
    IOReturn result = RP1Header::mayTake(task);
    if (result == kIOReturnSuccess) {
        result = open();                            // here, as a client that does not start cannot say why
    }
    if (result == kIOReturnSuccess) {
        result = super::newUserClient(task, security, type, properties, handler);
        close(nullptr);                             // the client has opened it for itself
        if (result != kIOReturnSuccess && isEnding()) {
            result = kIOReturnNotReady;             // IOService only knows that the client did not start
        }
    }
    return result;
}

IOReturn RP1I2C::open()
{
    IOReturn result = kIOReturnSuccess;
    IOLockLock(_lock);
    if (_ending || !_started) {
        result = kIOReturnNotReady;
    } else if (!_hasPins && !_header->take(pins(), _bus->function, Pins::kI2CPad, _bus->name)) {
        result = kIOReturnExclusiveAccess;
    } else {
        _hasPins = true;
        _opens++;
    }
    IOLockUnlock(_lock);
    return result;
}

void RP1I2C::close(RP1I2CUserClient *client)
{
    IOLockLock(_lock);
    if (client != nullptr) {
        client->isClosing = true;
        wakeAll();
    }
    if (client == nullptr || client->isOpen) {
        if (client != nullptr) {
            client->isOpen = false;
        }
        _opens--;
        giveBackIfUnused();
    }
    IOLockUnlock(_lock);
}

/// With the lock. A transfer that still runs does it at its end.
void RP1I2C::giveBackIfUnused()
{
    if (_opens == 0 && _running == nullptr && _hasPins && !_ending) {
        _header->giveBack(pins());
        _hasPins = false;
    }
}

/// With the lock.
void RP1I2C::wakeAll()
{
    IOLockWakeup(_lock, &_rang, false);
    for (Waiting *waiting = _first; waiting != nullptr; waiting = waiting->next) {
        IOLockWakeup(_lock, waiting, false);
    }
}

// MARK: - A transfer

/// With the lock: out of the line. The next one looks whether it is its turn, and stop() whether nobody is left.
void RP1I2C::leave(Waiting *waiting)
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

IOReturn RP1I2C::transfer(RP1I2CUserClient *client, uint32_t address, const I2C::List &list, const uint8_t *in, uint8_t *out, I2C::Result &result)
{
    IOLockLock(client->_settingsLock);
    const I2C::Timing timing = client->_timing;
    const uint32_t limit = client->_limit;
    IOLockUnlock(client->_settingsLock);

    IOLockLock(_lock);
    Waiting me = { nullptr };
    Waiting **link = &_first;
    while (*link != nullptr) {
        link = &(*link)->next;
    }
    *link = &me;
    IOReturn refused = kIOReturnSuccess;
    while (true) {
        if (_ending) {                              // first: the driver's end closes the clients too
            refused = kIOReturnNotReady;            // a promise: nothing was sent
        } else if (client->isClosing) {
            refused = kIOReturnAborted;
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
    }
    leave(&me);
    IOLockUnlock(_lock);
    if (refused != kIOReturnSuccess) {
        return refused;
    }

    result = _controller->transfer(address, list, in, out, timing, limit);

    IOLockLock(_lock);
    _running = nullptr;
    giveBackIfUnused();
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
OSDefineMetaClassAndStructors(RP1I2CUserClient, RP1HeaderClient)

bool RP1I2CUserClient::start(IOService *provider)
{
    _i2c.reset(OSDynamicCast(RP1I2C, provider), OSRetain);
    _settingsLock = IOLockAlloc();
    _timing = I2C::Timing::of(I2C::kUsualSpeed);
    _limit = I2C::kUsualLimit;
    if (!_i2c || _settingsLock == nullptr || !super::start(provider)) {
        return false;
    }
    if (_i2c->open() != kIOReturnSuccess) {
        super::stop(provider);
        return false;
    }
    isOpen = true;
    return true;
}

IOReturn RP1I2CUserClient::clientClose()
{
    _i2c->close(this);                              // before all else: it ends the calls that run
    return super::clientClose();
}

/// The bus itself is not told when it is the first that ends, only its clients are.
bool RP1I2CUserClient::willTerminate(IOService *provider, IOOptionBits options)
{
    if (_i2c && provider->isInactive()) {              // it is attached before its start(), and may be told of the end in between
        _i2c->end();
    }
    return super::willTerminate(provider, options);
}

/// Also when the driver ends, and nobody has closed.
void RP1I2CUserClient::stop(IOService *provider)
{
    if (_i2c) {
        _i2c->close(this);
    }
    super::stop(provider);
}

void RP1I2CUserClient::free()
{
    if (_settingsLock != nullptr) {
        IOLockFree(_settingsLock);
        _settingsLock = nullptr;
    }
    _i2c.reset();
    super::free();
}

IOReturn RP1I2CUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *, OSObject *, void *)
{
    // The function; scalars in, bytes in, scalars out, bytes out
    static const IOExternalMethodDispatch calls[] = {
        { interface, 0, 0, 2, 0 },
        { setUp, 2, 0, 1, 0 },
        { transfer, 2, kIOUCVariableStructureSize, 3, kIOUCVariableStructureSize },
    };
    static_assert(sizeof(calls) / sizeof(calls[0]) == kI2CSelectors);
    if (selector >= kI2CSelectors) {
        return kIOReturnUnsupported;
    }
    if (arguments->asyncWakePort != MACH_PORT_NULL) {
        return kIOReturnBadArgument;
    }
    IOExternalMethodDispatch call = calls[selector];
    return super::externalMethod(selector, arguments, &call, this, nullptr);
}

IOReturn RP1I2CUserClient::interface(OSObject *, void *, IOExternalMethodArguments *arguments)
{
    arguments->scalarOutput[0] = kHeaderVersion;
    arguments->scalarOutput[1] = kI2CSelectors;
    return kIOReturnSuccess;
}

IOReturn RP1I2CUserClient::setUp(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1I2CUserClient *>(target);
    const uint64_t speed = arguments->scalarInput[0], limit = arguments->scalarInput[1];
    if (speed == 0 || speed > I2C::kFastest || limit > I2C::kLongestLimit) {
        return kIOReturnBadArgument;
    }
    if (!I2C::Timing::possible(speed)) {
        return kIOReturnUnsupported;
    }
    const I2C::Timing timing = I2C::Timing::of(static_cast<uint32_t>(speed));
    IOLockLock(self->_settingsLock);
    self->_timing = timing;
    self->_limit = limit != 0 ? static_cast<uint32_t>(limit) : I2C::kUsualLimit;
    IOLockUnlock(self->_settingsLock);
    arguments->scalarOutput[0] = timing.speed();
    return kIOReturnSuccess;
}

IOReturn RP1I2CUserClient::transfer(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    // More than 4096 bytes come as memory of the app, which it may change meanwhile: so it is read once, before anything is checked
    constexpr size_t kMostIn = kI2CMessages * sizeof(I2CMessage) + kI2CBytes;
    IOMemoryDescriptor *memoryIn = arguments->structureInputDescriptor, *memoryOut = arguments->structureOutputDescriptor;
    const uint64_t address = arguments->scalarInput[0], count = arguments->scalarInput[1];
    const size_t size = memoryIn != nullptr ? memoryIn->getLength() : arguments->structureInputSize;
    const size_t room = memoryOut != nullptr ? memoryOut->getLength() : arguments->structureOutputSize;
    if (address > 0x7f || count == 0 || count > kI2CMessages || size > kMostIn || size < count * sizeof(I2CMessage)) {
        return kIOReturnBadArgument;
    }
    struct Buffer {
        uint8_t in[kMostIn], out[kI2CBytes];
    };
    static_assert(alignof(I2CMessage) <= 8);
    Buffer *buffer = static_cast<Buffer *>(IOMallocZeroData(sizeof(Buffer)));
    if (buffer == nullptr) {
        return kIOReturnNoMemory;
    }
    IOReturn result = kIOReturnSuccess;
    if (memoryIn != nullptr) {
        result = memoryIn->prepare(kIODirectionOut);
        if (result == kIOReturnSuccess) {
            result = memoryIn->readBytes(0, buffer->in, size) == size ? kIOReturnSuccess : kIOReturnVMError;
            memoryIn->complete(kIODirectionOut);
        }
    } else {
        memcpy(buffer->in, arguments->structureInput, size);
    }
    I2C::List list;
    const size_t head = count * sizeof(I2CMessage);
    if (result == kIOReturnSuccess && !list.check(reinterpret_cast<const I2CMessage *>(buffer->in), count, size - head, room)) {
        result = kIOReturnBadArgument;
    }
    auto self = static_cast<RP1I2CUserClient *>(target);
    if (result == kIOReturnSuccess && list.addressOnly() && !self->_i2c->knowsAddressOnly()) {
        result = kIOReturnUnsupported;
    }
    I2C::Result said = {};
    if (result == kIOReturnSuccess) {
        result = self->_i2c->transfer(self, static_cast<uint32_t>(address), list, buffer->in + head, buffer->out, said);
    }
    if (result == kIOReturnSuccess && list.reads != 0) {
        if (memoryOut != nullptr) {
            result = memoryOut->prepare(kIODirectionIn);
            if (result == kIOReturnSuccess) {
                result = memoryOut->writeBytes(0, buffer->out, list.reads) == list.reads ? kIOReturnSuccess : kIOReturnVMError;
                memoryOut->complete(kIODirectionIn);
            }
        } else {
            memcpy(arguments->structureOutput, buffer->out, list.reads);
        }
    }
    IOFreeData(buffer, sizeof(Buffer));
    if (result == kIOReturnSuccess) {
        (memoryOut != nullptr ? arguments->structureOutputDescriptorSize : arguments->structureOutputSize) = list.reads;
        arguments->scalarOutput[0] = said.outcome;
        arguments->scalarOutput[1] = said.message;
        arguments->scalarOutput[2] = said.bytes;
    }
    return result;
}
