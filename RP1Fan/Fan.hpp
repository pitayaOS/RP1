//
//  Fan.hpp
//  RP1Fan
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The fan as the driver uses it: how fast it turns follows from FanControl.hpp, how that is done from FanHardware.hpp, and here is what holds both together. No kernel
//  dependencies, so the unit tests run it on the Mac against a model of the registers. A block of registers is any type with `uint32_t read(uint32_t offset) const`
//  and `void write(uint32_t offset, uint32_t value) const`, offsets in bytes.
//

#ifndef Fan_hpp
#define Fan_hpp

#include "FanControl.hpp"
#include "FanHardware.hpp"

static_assert(kNoTemperature == RP1Chip::kNoTemperature);

/// What the fan did while the machine slept. The kernel asks every 30 ms then whether somebody wants the machine, and the fan uses every 67th of those calls, one in two
/// seconds, for an updateInSleep(). Nothing can be logged meanwhile, so this keeps it for afterwards.
class SleepWatch
{
public:
    static constexpr uint32_t kEvery = 67;

    struct Report {
        uint32_t updates = 0;                           ///< 0: the machine did not sleep
        uint32_t turning = 0;                           ///< So many of them let the fan turn
        uint32_t faults = 0;                            ///< So many of them found one
        Temperature first = kNoTemperature, last = kNoTemperature, coldest = kNoTemperature, hottest = kNoTemperature;      ///< Of those that had one
        uint32_t slowest = FanControl::kFull, fastest = 0;
    };

    /// Once with each call. The first is due at once.
    bool isDue() { return _calls++ % kEvery == 0; }

    void count(Temperature temperature, uint32_t speed, FanControl::Fault fault)
    {
        _report.updates++;
        _report.turning += speed != 0;
        _report.faults += fault != FanControl::Fault::none;
        _report.slowest = speed < _report.slowest ? speed : _report.slowest;
        _report.fastest = speed > _report.fastest ? speed : _report.fastest;
        if (fault == FanControl::Fault::noTemperature || fault == FanControl::Fault::badTemperature) {
            return;
        }
        if (_report.first == kNoTemperature) {
            _report.first = _report.coldest = _report.hottest = temperature;
        }
        _report.last = temperature;
        _report.coldest = temperature < _report.coldest ? temperature : _report.coldest;
        _report.hottest = temperature > _report.hottest ? temperature : _report.hottest;
    }

    /// The speeds of this sleep
    SleepControl control;

    /// After the wake. The next sleep begins anew.
    Report take()
    {
        const Report report = _report;
        *this = SleepWatch();
        return report;
    }

private:
    uint32_t _calls = 0;
    Report _report;
};

template <class Registers>
class Fan
{
public:
    explicit Fan(const RP1Chip::FanRegisters<Registers> &registers) : _registers(registers), _hardware(registers) { }

    /// What the PWM's third channel is set to: its control register. For the log
    uint32_t mode() const { return _registers.pwm.read(0x44); }

    /// For how many of 1000 looks the PWM's output is low, which is "on" for the fan: some 1000 * speed / 255. A look takes about a microsecond, a period 40. For the log
    uint32_t on() const
    {
        uint32_t low = 0;
        for (int i = 0; i < 1000; i++) {
            low += (_registers.pin.read(0) & 1u << 8) == 0;         // GPIO45's status, OUTFROMPERI: before any override
        }
        return low;
    }

    /// Takes the fan over from the firmware, at full speed. PWM1 must have its clock. False: full speed stays, whatever the curve says, but only if
    /// isFull(): without an answer from RP1 the fan stays as it was. update() tries again.
    bool start()
    {
        _speed = FanControl::kFull;
        return _follows = _hardware.start();
    }

    /// Full speed from now on: an update() that is under way, or comes later, does not change it. From any thread or a panic; it
    /// takes no lock. It writes nothing if RP1 does not answer.
    void holdFullSpeed()
    {
        _held = true;
        barrier();
        _hardware.setSpeed(FanControl::kFull);
    }

    /// Whether the registers say full speed. Not in a panic.
    bool isFull() const { return _hardware.isFull(); }

    /// holdFullSpeed() when no update() comes any more: it tries for a while, until isFull(). `pause` sleeps for some milliseconds. False: the fan may be slow or stand still.
    template <class Pause>
    bool endAtFullSpeed(Pause pause)
    {
        for (unsigned tries = 10;;) {
            holdFullSpeed();
            if (isFull()) {
                return true;
            }
            if (--tries == 0) {
                return false;
            }
            pause(10);
            _hardware.start();                                      // should the settings be wrong too
        }
    }

    /// Full speed for good: no curve counts any more.
    bool isHeld() const { return _held; }

    /// A wish for quiet, or its end. From any thread; it takes no lock. The next update() looks at it.
    void askQuiet(bool quiet) { _wish.ask(quiet); }

    /// Only from where update() is called too. See FanControl.
    bool setCurve(const FanControl::Curve *curve) { return _control.setCurve(curve); }

    struct State {
        Temperature temperature;
        uint32_t rpm;                   ///< At the speed `before`
        uint32_t before, speed;         ///< Of 255: until now, and from now on. Full speed while the fan does not follow
        FanControl::Fault fault;
        FanControl::Presence presence;
        bool hasCurve, stalled;         ///< An app's curve is in force; or it is gone, as the fan stood still with it
        bool quiet, quietEnded;         ///< A wish for quiet is granted; or there is none any more, as the fan stood still with it
        bool follows, restarted;        ///< The settings are right; they were not before this look, and the fan was started again
        bool tooFast;                   ///< It turns as at full speed, though it has been told to be slow for kLooks looks: whatever the settings say, it does not follow
    };

    /// Measures and sets the speed. `delay` waits for some microseconds. If something has changed the fan's settings, it starts it again first.
    template <class Delay>
    State update(Delay delay)
    {
        State state;
        state.temperature = _hardware.temperature(delay);
        state.rpm = _hardware.rpm();
        const bool starting = _starting > 0;                        // it has stood still in sleep
        _starting -= starting;                                      // here, before any write: a sleep that comes in the middle of this sets it anew, and that has to stay
        state.before = _held || !_follows ? FanControl::kFull : _speed;
        state.restarted = !_hardware.inOrder();
        _follows = !state.restarted || _hardware.start();
        state.follows = _follows;
        state.speed = _control.update(state.temperature, state.rpm, _wish.update(), state.before != FanControl::kFull && !state.restarted, starting);
        state.fault = _control.fault();
        state.presence = _control.presence();
        _fast = state.before <= kSlow && state.rpm >= kFast && state.fault == FanControl::Fault::none ? _fast + (_fast < kLooks) : 0;
        state.tooFast = _fast == kLooks;
        state.hasCurve = _control.hasCurve();
        state.stalled = _control.stalled();
        state.quiet = _control.isQuiet();
        state.quietEnded = _control.quietEnded();
        if (!_follows) {
            state.speed = FanControl::kFull;
        }
        _hardware.setSpeed(state.speed);                            // even if it is the same: should anything have changed it, it heals
        barrier();
        if (_held) {                                                // set before the line above or after it, full speed is written last
            state.speed = FanControl::kFull;
            _hardware.setSpeed(state.speed);
        }
        _speed = state.speed;
        return state;
    }

    /// The same while the machine sleeps, where the fan may stand still. It is called although an update() may stand still in the middle: that one goes on after the wake, and at
    /// worst sets its older speed until the next. That next one knows that the fan has stood still.
    struct Asleep {
        Temperature temperature;
        uint32_t speed;
        FanControl::Fault fault;
    };
    template <class Delay>
    Asleep updateInSleep(SleepControl &control, Delay delay)
    {
        const Temperature temperature = _hardware.temperature(delay);
        uint32_t speed = control.update(temperature, _hardware.rpm());
        if (!_hardware.inOrder()) {
            (void)_hardware.start();                                // if that does not work, full speed stays
        }
        if (_held) {
            speed = FanControl::kFull;
        }
        _hardware.setSpeed(speed);
        barrier();
        if (_held) {
            _hardware.setSpeed(FanControl::kFull);
        }
        _speed = speed;
        _starting = kStarts;
        return { temperature, speed, control.fault() };
    }

    template <class Delay>
    Temperature temperature(Delay delay) const { return _hardware.temperature(delay); }

private:
    /// Between memory and device registers, as other processors see them.
    static void barrier() { __asm__ volatile ("dmb sy" ::: "memory"); }

    static constexpr uint32_t kSlow = 128, kFast = 7'000;   ///< The Active Cooler turns with 9000 to 9900 rpm at 255, and with some 4000 at 102
    static constexpr unsigned kLooks = 5;                   ///< It needs some seconds to get slower
    static constexpr unsigned kStarts = 3;                  ///< After a sleep, so many looks until it has to turn again

    const RP1Chip::FanRegisters<Registers> _registers;
    RP1Chip::FanHardware<Registers> _hardware;
    FanControl _control;
    QuietWish _wish;
    uint32_t _speed = FanControl::kFull;    // as start() leaves it
    bool _follows = false;
    unsigned _fast = 0;                     // looks one after the other
    unsigned _starting = 0;                 // looks that are left for the fan to turn again
    volatile bool _held = false;
};

#endif /* Fan_hpp */
