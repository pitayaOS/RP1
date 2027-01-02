//
//  FanControl.hpp
//  RP1Fan
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  How fast the fan turns: a speed from the temperature and from what the fan reports. Logic only, no registers and no kernel.
//
//  Nothing else cools the board, so there are two rules. The fan never stops while the machine is awake. And whatever cannot be right means full speed, until
//  everything has been right for a while.
//
//  An app may have a curve of its own instead of the driver's. It may be a slower one: many who want a curve want less noise. But below it
//  is a third curve, the lowest: the higher of the two speeds counts, whatever the app's says. All three go on by themselves.
//
//  While the machine sleeps the fan stands still, as a sleeping Mac is silent, unless the processor gets warm: SleepControl, at the end.
//
//  While somebody listens with a microphone, another driver may wish for quiet. Then the lowest curve counts alone, for about two minutes if there is no other wish.
//

#ifndef FanControl_hpp
#define FanControl_hpp

#include <stdint.h>

/// Thousandths of a degree Celsius.
using Temperature = int32_t;
constexpr Temperature kNoTemperature = INT32_MIN;

/// A wish for quiet, from whoever knows that a microphone is listening. It ends by itself, should nobody take it back.
class QuietWish
{
public:
    static constexpr unsigned kUpdates = 60;            ///< So long it holds: about two minutes

    /// From any thread. It takes no lock and does not wait. The last one counts.
    void ask(bool quiet) { __atomic_store_n(&_asked, quiet ? kQuiet : kNoLonger, __ATOMIC_RELAXED); }

    /// Once with each update of the fan: whether one holds now.
    bool update()
    {
        const uint32_t asked = __atomic_exchange_n(&_asked, kNothing, __ATOMIC_RELAXED);
        if (asked != kNothing) {
            _left = asked == kQuiet ? kUpdates : 0;
        }
        if (_left == 0) {
            return false;
        }
        _left--;
        return true;
    }

private:
    enum : uint32_t { kNothing, kQuiet, kNoLonger };
    uint32_t _asked = kNothing;
    unsigned _left = 0;
};

class FanControl
{
public:
    static constexpr uint32_t kFull = 255;              ///< Speeds are parts of 255

    struct Step {
        Temperature from;
        uint32_t speed;
    };
    /// A quarter of full speed at least, then about a fifth more every 7 degrees. Full speed comes 10 degrees before 80, where the
    /// firmware begins to slow the processor down.
    static constexpr Step kSteps[] = { { 0, 64 }, { 50'000, 102 }, { 57'000, 153 }, { 64'000, 204 }, { 70'000, kFull } };
    static constexpr unsigned kStepCount = sizeof(kSteps) / sizeof(kSteps[0]);
    /// With an app's curve the fan is never slower than this. From 50 degrees on it is what Raspberry Pi gives its own fan for the Pi 5
    /// (documentation, "Raspberry Pi 5 fans"); below that theirs stands still, and ours turns, or nobody could tell it from a broken one.
    static constexpr Step kLowest[] = { { 0, 64 }, { 50'000, 77 }, { 60'000, 128 }, { 67'500, 179 }, { 75'000, kFull } };
    static constexpr unsigned kLowestCount = sizeof(kLowest) / sizeof(kLowest[0]);
    /// A step ends this much below where it began, so that the fan does not change its mind all the time.
    static constexpr Temperature kHysteresis = 5'000;

    /// What a running BCM2712 can have. Above, the curve would ask for full speed anyway; below, the sensor is wrong.
    static constexpr Temperature kColdest = 0, kHottest = 125'000;
    /// The Pi's own fan turns at 8000 rpm at most. A dead link to RP1 reads as ones.
    static constexpr uint32_t kFastest = 20'000;
    /// So many good updates in a row end the full speed after a fault. A fan that only starts at full speed would stall again at once.
    static constexpr unsigned kRecovery = 15;
    /// A fan that is too slow to go on needs some seconds to stand still. So many updates after a wish for quiet has made it slower, a standstill is still the wish's doing.
    static constexpr unsigned kCoasting = 5;

    /// What surely gets a fan going that stands still. Raspberry Pi's own curve starts it with 75.
    static constexpr uint32_t kStarting = 102;

    /// An app's curve: speeds from 64 to kFull that never fall, the first step from 0.
    static constexpr unsigned kMostSteps = 8;
    static constexpr Temperature kLatest = 85'000;
    struct Curve {
        uint32_t count;                                 ///< 0: none
        Step steps[kMostSteps];
    };

    static constexpr bool isValid(const Curve &curve)
    {
        if (curve.count == 0 || curve.count > kMostSteps || curve.steps[0].from != 0) {
            return false;
        }
        for (unsigned i = 0; i < kMostSteps; i++) {
            const Step &step = curve.steps[i];
            if (i >= curve.count) {
                if (step.from != 0 || step.speed != 0) {
                    return false;
                }
            } else if (step.speed < kSteps[0].speed || step.speed > kFull) {
                return false;
            } else if (i > 0 && (step.from > kLatest || step.from <= curve.steps[i - 1].from || step.from - curve.steps[i - 1].from <= kHysteresis
                                 || step.speed < curve.steps[i - 1].speed)) {
                return false;
            }
        }
        return true;
    }

    /// From the next update on; nullptr for none. False, and none, if it is not valid. The same one again changes nothing: it would
    /// begin at its first step, and in the hysteresis that is a slower one.
    bool setCurve(const Curve *curve)
    {
        _stalled = false;
        if (curve == nullptr || !isValid(*curve)) {
            _app.count = 0;
            return curve == nullptr;
        }
        if (!isSame(*curve)) {
            _app = *curve;
            _appStep = 0;
        }
        return true;
    }

    bool hasCurve() const { return _app.count > 0; }
    /// The fan stood still at a speed that only the app's curve brought about, so that curve is gone. Until the next setCurve().
    bool stalled() const { return _stalled; }

    /// The numbers are published, as FanFaultCode.
    enum class Fault : uint8_t { none, noTemperature, badTemperature, noRotation, badRotation };

    /// Whether there is a fan. One that has never turned since the start is most likely not plugged in; nobody can tell it from here from one that only fails.
    enum class Presence : uint8_t { unknown, no, yes };
    Presence presence() const { return _presence; }

    /// Whether a wish for quiet was granted at the last update. With a fault the fan is at full speed all the same.
    bool isQuiet() const { return _quiet; }
    /// The fan stood still at a speed that only quiet brought about, so there is none any more, for as long as this object lives.
    bool quietEnded() const { return _quietEnded; }

    /// The speed from now on. `obeyed`: until now the fan has had the speed that the last update asked for. If it was at full speed instead, or its settings were wrong,
    /// it says nothing about that speed when it stands still. `starting`: the fan was told to stand still until just now. It may do so for a moment more, or may still be
    /// running down; it gets a speed with which it starts.
    uint32_t update(Temperature temperature, uint32_t rpm, bool quiet = false, bool obeyed = true, bool starting = false)
    {
        if (starting) {
            const uint32_t speed = update(temperature, rpm != 0 ? rpm : 1, quiet, false);       // as if it turned
            return speed > kStarting ? speed : kStarting;
        }
        if (rpm > 0 && rpm <= kFastest) {
            _presence = Presence::yes;
        } else if (rpm == 0 && _presence == Presence::unknown) {
            _presence = Presence::no;
        }
        _fault = judge(temperature, rpm);
        if (_fault != Fault::none) {
            if (_fault == Fault::noRotation && obeyed) {
                if (_quietLately > 0) {
                    _quietEnded = true;                 // and not the app's curve, which had no part in it
                } else if (_appAsked) {
                    _app.count = 0;                     // or it would stall again after each recovery
                    _stalled = true;
                }
            }
            _quiet = quiet && !_quietEnded;
            _appAsked = false;
            _quietLately = 0;
            _recovery = kRecovery;
            return kFull;
        }
        const uint32_t own = follow(kSteps, kStepCount, _step, temperature);
        const uint32_t lowest = follow(kLowest, kLowestCount, _lowestStep, temperature);
        const uint32_t app = hasCurve() ? follow(_app.steps, _app.count, _appStep, temperature) : 0;
        _quiet = quiet && !_quietEnded;
        if (_recovery > 0) {
            _recovery--;
            return kFull;
        }
        const uint32_t loud = !hasCurve() ? own : app > lowest ? app : lowest;
        const uint32_t speed = _quiet ? lowest : loud;
        _appAsked = loud != own;                        // while the wish is to blame, below, this does not count
        _quietLately = speed != loud ? kCoasting : _quietLately > 0 ? _quietLately - 1 : 0;
        return speed;
    }

    Fault fault() const { return _fault; }

    static constexpr const char *describe(Fault fault)
    {
        switch (fault) {
        case Fault::none: return "none";
        case Fault::noTemperature: return "the temperature cannot be read";
        case Fault::badTemperature: return "the temperature makes no sense";
        case Fault::noRotation: return "the fan does not turn";
        case Fault::badRotation: return "the fan's speed makes no sense";
        }
        return "unknown";
    }

private:
    static uint32_t follow(const Step *steps, unsigned count, unsigned &step, Temperature temperature)
    {
        while (step + 1 < count && temperature >= steps[step + 1].from) {
            step++;
        }
        while (step > 0 && temperature < steps[step].from - kHysteresis) {
            step--;
        }
        return steps[step].speed;
    }

    bool isSame(const Curve &curve) const
    {
        bool same = curve.count == _app.count;
        for (unsigned i = 0; same && i < curve.count; i++) {
            same = curve.steps[i].from == _app.steps[i].from && curve.steps[i].speed == _app.steps[i].speed;
        }
        return same;
    }

    static constexpr Fault judge(Temperature temperature, uint32_t rpm)
    {
        if (temperature == kNoTemperature) {
            return Fault::noTemperature;
        }
        if (temperature < kColdest || temperature > kHottest) {
            return Fault::badTemperature;
        }
        if (rpm == 0) {
            return Fault::noRotation;
        }
        return rpm > kFastest ? Fault::badRotation : Fault::none;
    }

    unsigned _step = 0, _lowestStep = 0;
    unsigned _recovery = 0;
    Curve _app = {};
    unsigned _appStep = 0;
    bool _appAsked = false;                             // without a wish the speed until now would be the app's and not our own
    bool _stalled = false;
    bool _quiet = false, _quietEnded = false;
    unsigned _quietLately = 0;                          // for so many updates more a standstill is the wish's doing
    Fault _fault = Fault::none;
    Presence _presence = Presence::unknown;
    friend class SleepControl;
};

/// The speed while the machine sleeps, 0 as the rule. From kOn degrees on the lowest curve counts, which then begins with 128, until it is colder than kOff.
class SleepControl
{
public:
    static constexpr Temperature kOn = 65'000, kOff = 55'000;
    static constexpr unsigned kPatience = 3;            ///< So many looks a fan may need until it turns

    /// A look. `rpm`: what the fan reports for the speed of the last one.
    uint32_t update(Temperature temperature, uint32_t rpm)
    {
        _fault = temperature == kNoTemperature ? FanControl::Fault::noTemperature
            : temperature < FanControl::kColdest || temperature > FanControl::kHottest ? FanControl::Fault::badTemperature
            : rpm > FanControl::kFastest ? FanControl::Fault::badRotation : FanControl::Fault::none;
        if (_fault == FanControl::Fault::noTemperature || _fault == FanControl::Fault::badTemperature) {
            _turns = true;                              // and when the sensor is right again, until it is cold
            _still = 0;
            return FanControl::kFull;
        }
        if (temperature >= kOn) {
            _turns = true;
        } else if (temperature < kOff) {
            _turns = false;
        }
        const uint32_t lowest = FanControl::follow(FanControl::kLowest, FanControl::kLowestCount, _step, temperature);
        if (!_turns) {
            _still = 0;
            _fault = FanControl::Fault::none;           // nobody asks a fan that is off how fast it is
            return 0;
        }
        _still = rpm == 0 ? _still + (_still < kPatience) : 0;
        if (_still == kPatience) {
            _fault = FanControl::Fault::noRotation;
        }
        return _fault != FanControl::Fault::none ? FanControl::kFull : lowest;
    }

    FanControl::Fault fault() const { return _fault; }

private:
    unsigned _step = 0, _still = 0;
    bool _turns = false;
    FanControl::Fault _fault = FanControl::Fault::none;
};

#endif /* FanControl_hpp */
