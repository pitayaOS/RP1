//
//  RP1Fan.cpp
//  RP1Fan
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include "RP1Fan.hpp"
#include "Log.hpp"

#define super IOService
OSDefineMetaClassAndStructors(RP1Fan, IOService)

PI_LOG_LEVEL;

/// The BCM2712's temperature sensor, if the node does not say it: physical, as it is not in RP1
static constexpr uint64_t kSensorAddress = 0x10'7d54'2000, kSensorSize = 0x1000;

// The kernel calls a service that has one of these properties, a priority, when it registers: see callPlatformFunction() below.
static constexpr char kHaltRestart[] = "IOPlatformHaltRestartAction", kPanic[] = "IOPlatformPanicAction";
static constexpr char kQuiet[] = "fan-quiet";           // our own, see RP1Fan.hpp

static void delay(uint32_t microseconds) { IODelay(microseconds); }

static constexpr char kMayBeSlow[] = "the fan cannot be set to full speed: IT MAY BE SLOW OR STAND STILL, and nobody looks after it any more";

/// For people: 0 if there is none.
static Temperature shown(Temperature temperature) { return temperature == kNoTemperature ? 0 : temperature; }

/// Root, and who is at the screen: "console" is kIOClientPrivilegeConsoleUser of IOKitKeysPrivate.h, logged in and with the session that is shown now.
static IOReturn maySet(task_t task)
{
    return IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess
        || IOUserClient::clientHasPrivilege(task, "console") == kIOReturnSuccess ? kIOReturnSuccess : kIOReturnNotPrivileged;
}

bool RP1Fan::init(OSDictionary *properties)
{
    if (!super::init(properties)) {
        return false;
    }
    new (&_curves) CurveHolder();
    new (&_sleep) SleepWatch();
    _lock = IOLockAlloc();
    return _lock != nullptr;
}

bool RP1Fan::start(IOService *provider)
{
    PiLogStart();
    // A node of the same name may also be in arm-io, outside of RP1's, where nobody hands us registers and a clock.
    if (provider->getProperty("rp1-nub") == nullptr) {
        PiError("%s: not on a nub of RP1: its node has to be below RP1's. THE FAN STAYS AS THE FIRMWARE LEFT IT, PROBABLY "
            "STANDING STILL", provider->getName());
        return false;
    }
    if (!super::start(provider)) {
        return false;
    }
    if (!mapRegisters(provider)) {
        PiError("the fan's registers cannot be mapped: IT STAYS AS THE FIRMWARE LEFT IT, PROBABLY STANDING STILL");
        stop(provider);
        return false;
    }
    _fan = IONew(Fan<DeviceRegisters>, 1);
    if (_fan == nullptr) {
        stop(provider);
        return false;
    }
    new (_fan) Fan<DeviceRegisters>({ DeviceRegisters(_maps[kPWM]), DeviceRegisters(_maps[kPin]), DeviceRegisters(_maps[kPad]),
                                      DeviceRegisters(_maps[kMonitor]) });
    uint32_t logAll = 0;
    _logAll = PE_parse_boot_argn("rp1fan-log", &logAll, sizeof(logAll)) && logAll != 0;
    const uint32_t mode = _fan->mode();
    _follows = _fan->start();   // at full speed
    PiDetail("found: the PWM's channel set to 0x%x; now 0x%x", mode, _fan->mode());
    if (!_follows) {
        const char *message = doesNotFollow();
        PiError("%s", message);
    }
    if (!startTimer()) {
        PiError("no timer: the driver ends");
        stop(provider);
        return false;
    }
    _asked = askInSleep(true);
    PiDetail("%s", _asked ? "it is looked after in sleep too" : "this kernel does not call in sleep: then it stays as it is");
    const Temperature temperature = shown(_fan->temperature(delay));
    PiBasic("started at %d.%d degrees, on RP1's nub", temperature / 1000, temperature % 1000 / 100);
    setProperty(kHaltRestart, 0ull, 32);
    setProperty(kPanic, 0ull, 32);
    setProperty("FanCurve", "own");
    setProperty("FanQuiet", false);
    setProperty("PitayaSensors", true);
    setProperty(kIOUserClientClassKey, "RP1FanUserClient");
    _ready = true;
    registerService();
    return true;
}

bool RP1Fan::willTerminate(IOService *provider, IOOptionBits options)
{
    end();
    return super::willTerminate(provider, options);
}

void RP1Fan::stop(IOService *provider)
{
    end();
    if (_asked) {
        _asked = false;
        askInSleep(false);
    }
    if (_timer) {
        _timer->cancelTimeout();
        _workLoop->removeEventSource(_timer.get());     // after this, update() does not run any more
        _timer.reset();
    }
    if (_fan != nullptr) {
        setProperty("FanQuiet", false);
        setProperty("FanLevel", FanControl::kFull, 32);
        if (_fan->endAtFullSpeed(IOSleep)) {
            PiBasic("stopped; the fan stays at full speed");
        } else {
            PiError("stopped; %s", kMayBeSlow);
        }
    }
    super::stop(provider);
}

/// The machine halts, restarts or panics, and the timer may not come again. In a panic nothing here may wait, allocate or log, and
/// the call must not go on to IOService.
IOReturn RP1Fan::callPlatformFunction(const OSSymbol *name, bool wait, void *priority, void *type, void *details, void *unused)
{
    if (name->isEqualTo(kHaltRestart) || name->isEqualTo(kPanic)) {
        _fan->holdFullSpeed();
        return kIOReturnSuccess;
    }
    if (name->isEqualTo(kQuiet)) {
        const auto quiet = reinterpret_cast<uintptr_t>(priority);
        if (quiet > 1) {
            return kIOReturnBadArgument;
        }
        if (!takesCurves()) {
            return kIOReturnNotReady;
        }
        _fan->askQuiet(quiet == 1);
        return kIOReturnSuccess;
    }
    return super::callPlatformFunction(name, wait, priority, type, details, unused);
}

void RP1Fan::free()
{
    if (_fan != nullptr) {
        IODelete(_fan, Fan<DeviceRegisters>, 1);
        _fan = nullptr;
    }
    _timer.reset();
    _workLoop.reset();
    for (auto &map : _maps) {
        map.reset();
    }
    if (_lock != nullptr) {
        IOLockFree(_lock);
        _lock = nullptr;
    }
    super::free();
}

/// Our registers are the nub's device memory, in the order of the node's `reg`. The sensor is not in RP1.
bool RP1Fan::mapRegisters(IOService *provider)
{
    const struct { unsigned block; IOByteCount least; } ranges[] = { { kPWM, 0x54 }, { kPin, 8 }, { kPad, 4 } };
    for (unsigned i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++) {
        auto &map = _maps[ranges[i].block];
        map.reset(provider->mapDeviceMemoryWithIndex(i, kIOMapInhibitCache), OSNoRetain);
        if (!map || map->getLength() < ranges[i].least) {
            return false;
        }
    }
    uint64_t monitor[] = { kSensorAddress, kSensorSize };
    auto other = OSDynamicCast(OSData, provider->getProperty("temperature-registers"));
    if (other != nullptr && other->getLength() == sizeof(monitor)) {
        memcpy(monitor, other->getBytesNoCopy(), sizeof(monitor));
    }
    if (monitor[1] >= kSensorSize) {
        OSSharedPtr<IOMemoryDescriptor> memory(IOMemoryDescriptor::withAddressRange(monitor[0], monitor[1], kIODirectionInOut, nullptr), OSNoRetain);
        _maps[kMonitor].reset(memory ? memory->map(kIOMapInhibitCache) : nullptr, OSNoRetain);
    }
    if (!_maps[kMonitor]) {
        PiError("the temperature sensor cannot be mapped");         // that must not keep the fan from starting
    }
    return true;
}

bool RP1Fan::startTimer()
{
    _workLoop.reset(IOWorkLoop::workLoop(), OSNoRetain);
    OSSharedPtr<IOTimerEventSource> timer(IOTimerEventSource::timerEventSource(this,
        OSMemberFunctionCast(IOTimerEventSource::Action, this, &RP1Fan::update)), OSNoRetain);
    if (!_workLoop || !timer || _workLoop->addEventSource(timer.get()) != kIOReturnSuccess) {
        return false;
    }
    _timer = timer;
    return _timer->setTimeoutMS(kMilliseconds) == kIOReturnSuccess;
}

const char *RP1Fan::doesNotFollow() const
{
    return _fan->isFull() ? "the fan's signal cannot be shown to be right: FULL SPEED STAYS, whatever the temperature"
                          : "RP1 does not answer, or not always: THE FAN MAY STAY AS IT WAS, SLOW OR STANDING STILL. Another try in two seconds";
}

/// In sleep, with interrupts off and all else standing still: registers and our own memory only, no lock and no log.
UInt32 RP1Fan::updateInSleep(void *driver)
{
    auto self = static_cast<RP1Fan *>(driver);
    if (self->_sleep.isDue()) {
        const auto state = self->_fan->updateInSleep(self->_sleep.control, delay);
        self->_sleep.count(state.temperature, state.speed, state.fault);
    }
    return 0;                                           // nobody wants the machine
}

/// False: this kernel does not call, or all its places are taken.
bool RP1Fan::askInSleep(bool on)
{
    OSSharedPtr<const OSSymbol> name(OSSymbol::withCStringNoCopy("bcm2712-wake-check"), OSNoRetain);
    return name && getPlatform()->callPlatformFunction(name.get(), false, reinterpret_cast<void *>(&RP1Fan::updateInSleep), this, reinterpret_cast<void *>(on ? 1ul : 0ul),
                                                       const_cast<char *>("fan")) == kIOReturnSuccess;
}

void RP1Fan::update(IOTimerEventSource *)
{
    if (const auto slept = _sleep.take(); slept.updates > 0) {
        const auto tenths = [](Temperature temperature) { return shown(temperature) / 100; };
        const int first = tenths(slept.first), last = tenths(slept.last), coldest = tenths(slept.coldest), hottest = tenths(slept.hottest);
        PiDetail("slept: %d.%d degrees at first, %d.%d at the wake, %d.%d to %d.%d between; the fan turned at %u of %u looks, speed %u to %u of 255", first / 10, first % 10, last / 10, last % 10,
            coldest / 10, coldest % 10, hottest / 10, hottest % 10, slept.turning, slept.updates, slept.slowest, slept.fastest);
        if (slept.faults > 0) {
            PiError("in sleep %u of %u looks found a fault: full speed then", slept.faults, slept.updates);
        }
    }
    FanControl::Curve curve;
    bool isNew = false, isThere = false;
    const uint64_t number = withCurves([&](CurveHolder &curves) {
        isNew = curves.number() != _number;
        isThere = curves.curve() != nullptr;
        if (isThere) {
            curve = *curves.curve();
        }
        return curves.number();
    });
    if (isNew) {
        _number = number;
        _fan->setCurve(isThere ? &curve : nullptr);
    }
    if (_changed) {                                                             // two seconds ago: long since in force
        _changed = false;
        PiDetail("the PWM's output is on for %u of 1000 looks at speed %u of 255", _fan->on(), _speed);
    }
    const auto state = _fan->update(delay);
    if (state.follows != _follows || (state.restarted && state.follows)) {
        _follows = state.follows;
        const char *message = _follows ? "something had changed the fan's settings, or they could not be read, or were not right before: they are now" : doesNotFollow();
        PiError("%s", message);
    }
    if (state.stalled) {
        withCurves([&](CurveHolder &curves) { curves.stalled(number); return 0; });
    }
    if (state.hasCurve != _hasCurve) {
        _hasCurve = state.hasCurve;
        setProperty("FanCurve", _hasCurve ? "app" : "own");
        PiDetail("%s", _hasCurve ? "an app's curve counts now, never slower than the lowest one" : state.stalled ? "the fan stood still with the app's curve: our own again" : "our own curve again");
    }
    if (state.quiet != _quiet) {
        _quiet = state.quiet;
        setProperty("FanQuiet", _quiet);
        PiDetail("%s", _quiet ? "quiet, please: only the lowest curve counts for a while" : "no longer quiet");
    }
    if (state.quietEnded != _quietEnded) {
        _quietEnded = state.quietEnded;
        PiBasic("the fan stood still while it was to be quiet: no more quiet until the next start");
    }
    const Temperature temperature = shown(state.temperature);
    // Others read these one by one and go by the code: so it comes first with a fault and last without one, and no wrong value is ever beside a code that calls it right.
    const auto showCode = [&](bool now) {
        if (now) {
            setProperty("FanFaultCode", static_cast<unsigned long long>(state.fault), 32);
        }
    };
    showCode(state.fault != FanControl::Fault::none);
    setProperty("Temperature", state.fault == FanControl::Fault::badTemperature ? 0ull : static_cast<unsigned long long>(temperature), 32);
    setProperty("FanLevel", state.speed, 32);
    setProperty("FanRPM", state.rpm, 32);
    setProperty("FanFault", FanControl::describe(state.fault));
    showCode(state.fault == FanControl::Fault::none);
    if (state.presence != FanControl::Presence::unknown) {
        setProperty("FanCount", state.presence == FanControl::Presence::yes, 32);
    }
    if (state.fault != _fault) {
        _fault = state.fault;
        if (_fault == FanControl::Fault::none) {
            PiBasic("all is well again: %d degrees, %u rpm", temperature / 1000, state.rpm);
        } else {
            const bool isFull = _fan->isFull();
            PiError("%s (%d, %u rpm): full speed%s", FanControl::describe(_fault), temperature, state.rpm, isFull ? "" : " cannot be set, RP1 does not answer as it should");
        }
    }
    _changed = state.speed != _speed;
    if (_logAll || state.speed != _speed) {
        _speed = state.speed;
        PiDetail("%d.%d degrees, %u rpm at speed %u: now %u of 255", temperature / 1000, temperature % 1000 / 100, state.rpm, state.before, state.speed);
    }
    if (state.tooFast != _tooFast) {
        _tooFast = state.tooFast;
        if (_tooFast) {
            PiError("THE FAN DOES NOT FOLLOW: %u rpm, though its speed is %u of 255. It cools, but it is loud", state.rpm, state.before);
        } else {
            PiBasic("the fan follows again: %u rpm at speed %u", state.rpm, state.before);
        }
    }
    const bool hot = temperature >= 82'000;
    if (hot != _hot) {
        _hot = hot;
        PiBasic("%d degrees%s", temperature / 1000, hot ? ", hot even at full speed" : "");
    }
    if (_timer->setTimeoutMS(kMilliseconds) != kIOReturnSuccess) {
        const bool isFull = _fan->endAtFullSpeed(IOSleep);
        setProperty("FanQuiet", false);
        setProperty("FanLevel", FanControl::kFull, 32);
        PiError("the timer failed; %s", isFull ? "the fan stays at full speed" : kMayBeSlow);
    }
}

// MARK: - An app's curve

IOReturn RP1Fan::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (type != 0) {
        return kIOReturnUnsupported;
    }
    if (!_ready) {
        return kIOReturnNotReady;
    }
    if (const IOReturn result = maySet(task); result != kIOReturnSuccess) {
        return result;
    }
    const auto hasPlace = [&] { return withCurves([&](CurveHolder &curves) { return curves.hasPlace(task); }); };
    if (!hasPlace()) {
        return kIOReturnNoResources;                    // IOService has a limit too, but whoever comes after it waits for 15 seconds
    }
    const IOReturn result = super::newUserClient(task, security, type, properties, handler);
    if (result == kIOReturnSuccess) {
        return result;
    }
    return !_ready ? kIOReturnNotReady : !hasPlace() ? kIOReturnNoResources : result;       // IOService only knows that the client did not start
}

#undef super
#define super IOUserClient
OSDefineMetaClassAndStructors(RP1FanUserClient, IOUserClient)

bool RP1FanUserClient::initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties)
{
    _task = task;
    return super::initWithTask(task, security, type, properties);
}

bool RP1FanUserClient::start(IOService *provider)
{
    _fan.reset(OSDynamicCast(RP1Fan, provider), OSRetain);
    if (!_fan || !super::start(provider)) {
        return false;
    }
    setProperty(kIOUserClientEntitlementsKey, kOSBooleanFalse);         // who may is asked by the driver
    setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse);       // the curves have their own lock
    setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanFalse);
    setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanFalse);
    return _fan->withCurves([&](CurveHolder &curves) { return curves.open(_client, _task); });
}

void RP1FanUserClient::close()
{
    if (_fan) {
        _fan->withCurves([&](CurveHolder &curves) { curves.close(_client); return 0; });
    }
}

/// Also when the app has ended, however it did.
IOReturn RP1FanUserClient::clientClose()
{
    close();
    terminate();
    return kIOReturnSuccess;
}

/// The driver itself is not told when it is the first that ends, only its clients are.
bool RP1FanUserClient::willTerminate(IOService *provider, IOOptionBits options)
{
    if (_fan && provider->isInactive()) {
        _fan->end();
    }
    return super::willTerminate(provider, options);
}

void RP1FanUserClient::stop(IOService *provider)
{
    close();
    super::stop(provider);
}

void RP1FanUserClient::free()
{
    close();                                            // if start() failed after it had a place
    _fan.reset();
    super::free();
}

IOReturn RP1FanUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *, OSObject *, void *)
{
    // The function; scalars in, bytes in, scalars out, bytes out
    static const IOExternalMethodDispatch calls[] = {
        { interface, 0, 0, 2, 0 },
        { look, 0, 0, 0, sizeof(FanLook) },
        { set, 0, sizeof(FanCurve), 0, 0 },
        { reset, 0, 0, 0, 0 },
    };
    static_assert(sizeof(calls) / sizeof(calls[0]) == kFanSelectors);
    if (selector >= kFanSelectors) {
        return kIOReturnUnsupported;
    }
    IOExternalMethodDispatch call = calls[selector];
    const IOReturn result = arguments->asyncWakePort != MACH_PORT_NULL ? kIOReturnBadArgument : super::externalMethod(selector, arguments, &call, this, nullptr);
    if (selector == kFanSet && result == kIOReturnBadArgument) {
        _fan->withCurves([&](CurveHolder &curves) { curves.reset(_client); return 0; });        // however wrong the call was, also if it never came to set()
    }
    return result;
}

IOReturn RP1FanUserClient::interface(OSObject *, void *, IOExternalMethodArguments *arguments)
{
    arguments->scalarOutput[0] = kFanVersion;
    arguments->scalarOutput[1] = kFanSelectors;
    return kIOReturnSuccess;
}

IOReturn RP1FanUserClient::look(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1FanUserClient *>(target);
    FanLook look;
    self->_fan->withCurves([&](CurveHolder &curves) { curves.look(self->_client, look); return 0; });
    memcpy(arguments->structureOutput, &look, sizeof(look));
    return kIOReturnSuccess;
}

IOReturn RP1FanUserClient::set(OSObject *target, void *, IOExternalMethodArguments *arguments)
{
    auto self = static_cast<RP1FanUserClient *>(target);
    if (const IOReturn result = maySet(current_task()); result != kIOReturnSuccess) {
        return result;                                  // somebody else is at the screen now; the curve set before stays until they set one
    }
    if (!self->_fan->takesCurves()) {
        return kIOReturnNotReady;
    }
    FanCurve curve;
    memcpy(&curve, arguments->structureInput, sizeof(curve));
    switch (self->_fan->withCurves([&](CurveHolder &curves) { return curves.set(self->_client, curve); })) {
    case CurveHolder::Result::ok: return kIOReturnSuccess;
    case CurveHolder::Result::bad: return kIOReturnBadArgument;
    case CurveHolder::Result::closed: break;
    }
    return kIOReturnAborted;
}

IOReturn RP1FanUserClient::reset(OSObject *target, void *, IOExternalMethodArguments *)
{
    auto self = static_cast<RP1FanUserClient *>(target);
    self->_fan->withCurves([&](CurveHolder &curves) { curves.reset(self->_client); return 0; });
    return kIOReturnSuccess;
}
