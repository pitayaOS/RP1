//
//  RP1PWM.cpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <sys/proc.h>
#include "RP1PWM.hpp"
#define PI_LOG_NAME "RP1PWM"
#define PI_LOG_SHORT "rp1header"
#include "../RP1/PiLog.h"

#define super IOService
OSDefineMetaClassAndStructors(RP1PWM, IOService)

OSSharedPtr<RP1PWM> RP1PWM::withNub(IOService *nub, unsigned memory)
{
    OSSharedPtr<RP1PWM> service(OSTypeAlloc(RP1PWM), OSNoRetain);
    if (!service || !service->init()) {
        return nullptr;
    }
    service->_nub.reset(nub, OSRetain);
    service->_memoryIndex = memory;
    return service;
}

bool RP1PWM::start(IOService *provider)
{
    _header.reset(OSDynamicCast(RP1Header, provider), OSRetain);
    if (!_header || !super::start(provider)) {
        return false;
    }
    _map.reset(_nub->mapDeviceMemoryWithIndex(_memoryIndex, kIOMapInhibitCache), OSNoRetain);
    _channels = _map && _map->getLength() >= 0x64 ? IONew(PWM::Channels<HeaderRegisters>, 1) : nullptr;
    if (_channels == nullptr) {
        PiError("no memory: not started");
        stop(provider);
        return false;
    }
    new (_channels) PWM::Channels<HeaderRegisters>({ reinterpret_cast<volatile uint8_t *>(_map->getVirtualAddress()) });
    _runs = _header->locked([&](RP1Header::Table &table) {
        const bool runs = _channels->begin();
        if (runs) {
            table.setChannels(_channels);
        }
        return runs;
    });
    if (!_runs) {
        PiError("the channels do not count, so the controller has no clock: not started");
        stop(provider);
        return false;
    }
    setProperty(kIOUserClientClassKey, "RP1PWMUserClient");
    PiDetail("started");
    registerService();
    return true;
}

void RP1PWM::end()
{
    if (_header) {
        _header->locked([&](RP1Header::Table &table) {
            if (_runs) {
                _runs = false;
                table.setChannels(nullptr);
            }
        });
    }
}

bool RP1PWM::willTerminate(IOService *provider, IOOptionBits options)
{
    end();
    return super::willTerminate(provider, options);
}

void RP1PWM::stop(IOService *provider)
{
    end();
    super::stop(provider);
}

void RP1PWM::free()
{
    if (_channels != nullptr) {
        IODelete(_channels, PWM::Channels<HeaderRegisters>, 1);
        _channels = nullptr;
    }
    _map.reset();
    _header.reset();
    _nub.reset();
    super::free();
}

IOReturn RP1PWM::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (type != 0) {
        return kIOReturnUnsupported;
    }
    const auto ready = [&] { return _header && _header->locked([&](RP1Header::Table &) { return _runs; }); };
    if (!ready()) {
        return kIOReturnNotReady;
    }
    IOReturn result = RP1Header::mayTake(task);
    if (result == kIOReturnSuccess) {
        result = super::newUserClient(task, security, type, properties, handler);
        if (result != kIOReturnSuccess && !ready()) {
            result = kIOReturnNotReady;             // IOService only knows that the client did not start
        }
    }
    return result;
}

IOReturn RP1PWM::code(Pins::Result result) const
{
    switch (result) {
    case Pins::Result::ok: return kIOReturnSuccess;
    case Pins::Result::badArgument: return kIOReturnBadArgument;
    case Pins::Result::notOpen: return kIOReturnNotOpen;
    case Pins::Result::taken: return kIOReturnExclusiveAccess;
    case Pins::Result::closed: break;
    }
    return kIOReturnNotReady;
}

IOReturn RP1PWM::set(int32_t process, const PWMSignal *wanted, size_t count)
{
    uint32_t pins;
    PWM::Signal signals[PWM::kChannels];
    if (!PWM::parse(wanted, count, pins, signals)) {
        return kIOReturnBadArgument;
    }
    return code(_header->locked([&](RP1Header::Table &table) { return table.signal(process, pins, signals); }));
}

IOReturn RP1PWM::stop(int32_t process, uint64_t pins)
{
    if (pins > Pins::kAll) {
        return kIOReturnBadArgument;
    }
    return code(_header->locked([&](RP1Header::Table &table) { return table.stopSignals(process, static_cast<uint32_t>(pins)); }));
}

// MARK: - The user client. Its end changes nothing: the signals belong to the claims

#undef super
#define super RP1HeaderClient
OSDefineMetaClassAndStructors(RP1PWMUserClient, RP1HeaderClient)

bool RP1PWMUserClient::start(IOService *provider)
{
    _pwm.reset(OSDynamicCast(RP1PWM, provider), OSRetain);
    return _pwm && super::start(provider);
}

/// The service itself is not told when it is the first that ends, only its clients are.
bool RP1PWMUserClient::willTerminate(IOService *provider, IOOptionBits options)
{
    if (_pwm && provider->isInactive()) {              // it is attached before its start(), and may be told of the end in between
        _pwm->end();
    }
    return super::willTerminate(provider, options);
}

void RP1PWMUserClient::free()
{
    _pwm.reset();
    super::free();
}

IOReturn RP1PWMUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *, OSObject *, void *)
{
    // The function; scalars in, bytes in, scalars out, bytes out
    static const IOExternalMethodDispatch calls[] = {
        { interface, 0, 0, 2, 0 },
        { set, 0, kIOUCVariableStructureSize, 0, 0 },
        { stop, 1, 0, 0, 0 },
    };
    static_assert(sizeof(calls) / sizeof(calls[0]) == kPWMSelectors);
    if (selector >= kPWMSelectors) {
        return kIOReturnUnsupported;
    }
    if (arguments->asyncWakePort != MACH_PORT_NULL) {
        return kIOReturnBadArgument;
    }
    IOExternalMethodDispatch call = calls[selector];
    return super::externalMethod(selector, arguments, &call, this, nullptr);
}

IOReturn RP1PWMUserClient::interface(OSObject *, void *, IOExternalMethodArguments *arguments)
{
    arguments->scalarOutput[0] = kHeaderVersion;
    arguments->scalarOutput[1] = kPWMSelectors;
    return kIOReturnSuccess;
}

IOReturn RP1PWMUserClient::set(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    PWMSignal wanted[PWM::kChannels];
    const size_t size = arguments->structureInputSize;
    if (arguments->structureInputDescriptor != nullptr || size == 0 || size > sizeof(wanted) || size % sizeof(PWMSignal) != 0) {
        return kIOReturnBadArgument;
    }
    memcpy(wanted, arguments->structureInput, size);
    return static_cast<RP1PWMUserClient *>(target)->_pwm->set(proc_selfpid(), wanted, size / sizeof(PWMSignal));
}

IOReturn RP1PWMUserClient::stop(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    return static_cast<RP1PWMUserClient *>(target)->_pwm->stop(proc_selfpid(), arguments->scalarInput[0]);
}
