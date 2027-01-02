//
//  RP1Fan.hpp
//  RP1Fan
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The Raspberry Pi 5's fan, by the temperature of its processor. Fan.hpp has the registers, FanControl.hpp the speeds; this class
//  calls them every two seconds and shows the result in the registry:
//
//    Temperature         thousandths of a degree, 0 if it cannot be read or makes no sense
//    FanLevel            the speed asked for, of 255
//    FanRPM              the speed that the fan reported just before FanLevel was set
//    FanFault            why the fan is at full speed, or "none"
//    FanFaultCode        the same as a number, 0 for "none": FanControl::Fault
//    FanCount            1 if there is a fan, 0 if it has never turned since the start; not there while that is not known
//    FanCurve            "app" if an app's curve is in force, else "own"
//    FanQuiet            true while a wish for quiet is granted. The fan can be at full speed all the same: after a fault, or from 75 degrees on
//    PitayaSensors       true: whoever looks for temperature and fan, whatever the board, finds them by this
//
//  FanCalls.h has the calls with which an app sets a curve, FanCurve.hpp whose curve counts.
//
//  Another driver that knows of a listening microphone may call callPlatformFunction("fan-quiet", false, 1 or 0 as a pointer, nullptr, nullptr, nullptr): quiet for
//  about two minutes from the last 1 on, or no longer. Success says that the wish is noted, not that the fan is quiet: cooling comes first.
//
//  It runs only on a nub of the driver RP1 (the provider has the property `rp1-nub`), which hands it its registers and has set its
//  clock.
//
//  In sleep no timer runs, but this board's kernel asks its drivers every 30 ms whether somebody wants the machine. The answer here is always no; the call is used to look
//  at the temperature. The fan stands still meanwhile, unless the processor gets warm: see SleepControl.
//
//  The firmware leaves the fan standing still. So nothing but the fan's own registers can keep start() from switching it on; without the
//  sensor the driver runs on, at full speed. The fan is at full speed from start() to the first update, and again from stop(), a halt, a restart or a panic on.
//  All that only if RP1 answers: if not, the fan stays as it was, and the log says so.
//

#ifndef RP1Fan_hpp
#define RP1Fan_hpp

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSSharedPtr.h>
#include "Fan.hpp"
#include "FanCurve.hpp"

/// Device memory, mapped uncached. Without a map it reads as 0, which for the sensor means that there is no temperature.
class DeviceRegisters
{
public:
    explicit DeviceRegisters(const OSSharedPtr<IOMemoryMap> &map)
        : _base(map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr) { }
    uint32_t read(uint32_t offset) const { return _base ? *reinterpret_cast<volatile uint32_t *>(_base + offset) : 0; }
    void write(uint32_t offset, uint32_t value) const
    {
        if (_base) {
            *reinterpret_cast<volatile uint32_t *>(_base + offset) = value;
        }
    }

private:
    volatile uint8_t *_base;
};

class RP1Fan : public IOService
{
    OSDeclareDefaultStructors(RP1Fan)

public:
    bool init(OSDictionary *properties = nullptr) override;
    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *priority, void *type, void *details, void *unused) override;

    /// The curves, with their lock. Never from a halt or a panic, which take no lock.
    template <class Work>
    auto withCurves(Work work)
    {
        IOLockLock(_lock);
        const auto result = work(_curves);
        IOLockUnlock(_lock);
        return result;
    }
    /// Whether a curve can count at all.
    bool takesCurves() const { return _ready && !_fan->isHeld(); }
    /// The calls end, as the driver does.
    void end() { _ready = false; }

private:
    enum : unsigned { kPWM, kPin, kPad, kMonitor, kBlocks };
    static constexpr uint32_t kMilliseconds = 2000;

    bool mapRegisters(IOService *provider);
    bool startTimer();
    void update(IOTimerEventSource *);
    static UInt32 updateInSleep(void *driver);
    bool askInSleep(bool on);
    const char *doesNotFollow() const;

    OSSharedPtr<IOMemoryMap> _maps[kBlocks];
    OSSharedPtr<IOWorkLoop> _workLoop;
    OSSharedPtr<IOTimerEventSource> _timer;
    Fan<DeviceRegisters> *_fan;
    FanControl::Fault _fault;
    uint32_t _speed;            ///< As last logged
    bool _logAll;               ///< The boot argument rp1fan-log=1: a line for every update
    bool _hot;
    bool _tooFast;
    bool _changed;                      ///< The speed, at the last look
    bool _follows;              ///< As last logged: the fan does what it is told

    bool _asked;                ///< The kernel calls updateInSleep() in sleep
    SleepWatch _sleep;

    IOLock *_lock;
    CurveHolder _curves;        ///< With the lock
    volatile bool _ready;       ///< From start() to the end
    uint64_t _number;           ///< Of the curve that the fan has. Only the timer uses it, and the next two
    bool _hasCurve;             ///< As last shown
    bool _quiet, _quietEnded;   ///< As last shown
};

/// One connection of an app. Its curve ends with it.
class RP1FanUserClient : public IOUserClient
{
    OSDeclareDefaultStructors(RP1FanUserClient)

public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

private:
    static IOReturn interface(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn look(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn set(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn reset(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    void close();

    OSSharedPtr<RP1Fan> _fan;        // held: a call may still run when the driver has ended
    CurveHolder::Client _client;
    const void *_task;                          ///< Only to tell one from another
};

#endif /* RP1Fan_hpp */
