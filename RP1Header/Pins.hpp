//
//  Pins.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The table of the header's 28 pins: what each one does, who has it, and what it was before.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac against a model. Whoever uses a table holds one lock for it, except for write()
//  and levels(), and in Lines. A block of registers has read(offset) and write(offset, value), offsets in bytes. A host has whole(function), which runs the
//  function without interrupts and alone: a few accesses at most.
//
//  A pin's control register belongs to two: its lower half to this table, its interrupts to Edges.hpp. So both change only their own bits, by RP1's aliases.
//
//  Source: RP1 Peripherals (7 November 2023), 2.4 (p. 11: the aliases that change, set and clear), 3.1, 3.2 and 3.3 (p. 34: RIO's registers); RIO's offsets from Raspberry Pi's
//  `utils`, pinctrl/gpiochip_rp1.c, see Documents/RP1Header.md.
//

#ifndef Pins_hpp
#define Pins_hpp

#include <stdint.h>
#include "HeaderCalls.h"
#include "PWM.hpp"

namespace Pins {

constexpr uint32_t kAll = (1u << kHeaderPins) - 1;

/// Each register is there four times: to write it, and to change, set or clear only the bits that are written as 1.
constexpr uint32_t kChange = 0x1000, kSet = 0x2000, kClear = 0x3000;

/// GPIOn_STATUS and GPIOn_CTRL
constexpr uint32_t kFunction = 0x1f, kGPIO = 5, kFilter = 0x7f << 5, kOutputLow = 2 << 12, kEnableOff = 2 << 14, kEnableOn = 3 << 14;
constexpr uint32_t kOutputOverride = 3 << 12, kEnableOverride = 3 << 14;
constexpr uint32_t kStatusEnabled = 1 << 13, kStatusLevel = 1 << 17;
constexpr uint32_t status(uint32_t pin) { return 8 * pin; }
constexpr uint32_t control(uint32_t pin) { return 8 * pin + 4; }
/// Of the control register: function, filter and overrides. Above are the interrupts.
constexpr uint32_t kSettings = 0x3ffff;
/// The pads
constexpr uint32_t pad(uint32_t pin) { return 4 + 4 * pin; }
constexpr uint32_t kPadOff = 1 << 7, kPadInput = 1 << 6, kPadUp = 1 << 3, kPadDown = 1 << 2;
/// RIO: what the pins drive as GPIO outputs, which ones do, and what is on the wires (0 for a pin whose input is off)
constexpr uint32_t kOut = 0, kEnable = 4, kIn = 8;

/// SDA and SCL as a controller of I2C needs them: 12 mA to pull a line down that many devices share, pull-up, Schmitt trigger, slow edges.
constexpr uint32_t kI2CPad = kPadInput | 3 << 4 | kPadUp | 1 << 1;
/// What SPI sends: 12 mA, fast edges, as the flash's pins have; the chip select with a pull-up; what it receives: never driven, with a pull-up.
constexpr uint32_t kSPIOutPad = kPadInput | 3 << 4 | 1 << 1 | 1 << 0, kSPISelectPad = kPadInput | 3 << 4 | kPadUp | 1 << 1, kSPIInPad = kPadOff | kPadInput | kPadUp | 1 << 1;

enum class Result { ok, badArgument, notOpen, taken, closed };

/// One connection of a process. Its pins are the process's: another connection of the same process may use them too.
struct Claimer {
    int32_t process = 0;
    char name[16] = {};
    uint32_t claims = 0;                            ///< This connection's own
    uint32_t owned = 0;                             ///< All of the process. Changes only with the table's lock and in whole(), so either is enough to read it
    bool closed = false;
    Claimer *next = nullptr;
};

template <class Registers, class Host>
class Table
{
public:
    /// `io`, `rio` and `pads`: the three blocks of bank 0.
    Table(const Registers &io, const Registers &rio, const Registers &pads, const Host &host) :
        _io(io), _rio(rio), _pads(pads), _host(host), _out(rio.read(kOut)) { }

    /// Pins that are never ours: another driver's, or the console's.
    void reserve(uint32_t mask, bool console, const char *name)
    {
        each(mask, [&](uint32_t, Pin &one) { one.now.set(console ? kPinConsole : kPinDriver, 0, name); });
    }

    bool areFree(uint32_t mask) const
    {
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            if ((mask & 1u << pin) != 0 && !_pins[pin].now.isFree()) {
                return false;
            }
        }
        return true;
    }

    // MARK: For a bus

    /// All or none. Each pin gets this function and pad; what it was is written down.
    bool take(uint32_t mask, uint32_t function, uint32_t padValue, const char *name)
    {
        if ((mask & ~kAll) != 0 || !areFree(mask)) {
            return false;
        }
        begin(mask, kPinBus, 0, name);
        each(mask, [&](uint32_t pin, Pin &one) {
            pullFirst(pin, padValue);
            // The function first: the pad may drive already, and then with the controller, which is quiet, and not with what was there
            control(pin, (one.before.control & kFilter) | function);
            _pads.write(pad(pin), padValue);
        });
        forget(mask);
        arrive();
        return true;
    }

    /// A free pin for a bus that moves it by itself, as SPI its chip select: an output, at this level from the first moment on.
    void takeOutput(uint32_t mask, bool high, uint32_t padValue, const char *name)
    {
        begin(mask, kPinBus, 0, name);
        _host.whole([&] { drive(mask, high ? mask : 0); });
        enable(mask, true);
        each(mask, [&](uint32_t pin, Pin &one) {
            pullFirst(pin, padValue);
            control(pin, (one.before.control & kFilter) | kGPIO);
            _pads.write(pad(pin), padValue);
        });
        forget(mask);
        arrive();
    }

    /// Such a pin's level. Without the table's lock.
    void level(uint32_t mask, bool high)
    {
        _host.whole([&] { drive(mask, high ? mask : 0); });
        arrive();
    }

    /// Back to what they were.
    void giveBack(uint32_t mask)
    {
        uint32_t mine = 0;
        each(mask & kAll, [&](uint32_t pin, Pin &one) { mine |= one.now.holder == kPinBus ? 1u << pin : 0; });
        restore(mine);
        each(mine, [](uint32_t, Pin &one) { one.end(); });
    }

    // MARK: For apps

    void add(Claimer &claimer)
    {
        claimer.next = _claimers;
        _claimers = &claimer;
        const uint32_t owned = claimsOf(claimer.process);
        _host.whole([&] { claimer.owned = owned; });
    }

    /// How many connections there are, and how many of them are this process's.
    void count(int32_t process, uint32_t &all, uint32_t &own) const
    {
        all = own = 0;
        for (const Claimer *one = _claimers; one != nullptr; one = one->next) {
            all++;
            own += one->process == process;
        }
    }

    /// Only when it has no claims any more.
    void remove(Claimer &claimer)
    {
        for (Claimer **link = &_claimers; *link != nullptr; link = &(*link)->next) {
            if (*link == &claimer) {
                *link = claimer.next;
                break;
            }
        }
        _host.whole([&] { claimer.owned = 0; });
    }

    /// Whether the process has all of these pins.
    Result check(const Claimer &claimer, uint32_t pins) const
    {
        return pins == 0 || (pins & ~kAll) != 0 ? Result::badArgument : claimer.closed ? Result::closed : (pins & ~claimer.owned) != 0 ? Result::notOpen : Result::ok;
    }

    /// All or none. Writes nothing to the chip.
    Result claim(Claimer &claimer, uint32_t pins)
    {
        if (pins == 0 || (pins & ~kAll) != 0) {
            return Result::badArgument;
        }
        if (claimer.closed) {
            return Result::closed;
        }
        const uint32_t fresh = pins & ~claimer.owned;
        if (!areFree(fresh)) {
            return Result::taken;
        }
        begin(fresh, kPinApp, claimer.process, claimer.name);
        claimer.claims |= pins;
        own(claimer.process);
        return Result::ok;
    }

    /// Ends this connection's claims on these pins, and says which ones nobody of the process has any more. Nobody can write to those from here on. Then the caller
    /// switches their edges off, and calls end().
    uint32_t release(Claimer &claimer, uint32_t pins)
    {
        const uint32_t mine = claimer.claims & pins;
        claimer.claims &= ~mine;
        own(claimer.process);
        return mine & ~claimsOf(claimer.process);
    }

    /// The pins of release(): each goes back to what it was, or stays as it is if the process wanted that.
    void end(uint32_t gone)
    {
        uint32_t back = 0;
        each(gone, [&](uint32_t pin, Pin &one) {
            if (one.keep) {
                one.now.holder = kPinLeft;          // and as whose it is known
                one.keep = false;
            } else {
                back |= 1u << pin;
            }
        });
        restore(back);
        each(back, [](uint32_t, Pin &one) { one.end(); });
    }

    Result setUp(const Claimer &claimer, uint32_t pins, uint64_t direction, uint64_t pull, uint64_t levels)
    {
        if (const Result result = check(claimer, pins); result != Result::ok) {
            return result;
        }
        if (direction > kGPIOAsIs || pull > kGPIOPullAsIs || (levels & ~static_cast<uint64_t>(direction == kGPIOAsIs ? 0 : pins)) != 0) {
            return Result::badArgument;
        }
        const auto setPads = [&](uint32_t which, uint32_t off, uint32_t on) {
            each(which, [&](uint32_t pin, Pin &) {
                const uint32_t old = _pads.read(pad(pin)), value = (old & ~off) | on;
                if (value != old) {
                    _pads.write(pad(pin), value);
                }
            });
        };
        const uint32_t pulls = pull == kGPIOPullAsIs ? 0 : kPadUp | kPadDown, wanted = pull == kGPIOPullUp ? kPadUp : pull == kGPIOPullDown ? kPadDown : 0;
        uint32_t driving = 0;
        if (direction != kGPIOAsIs) {
            each(pins, [&](uint32_t pin, Pin &) { driving |= drives(pin) ? 1u << pin : 0; });
        }
        // A pull changes while the pin drives, before or afterwards, and never in between: else the wire would hang on the wrong one for a moment
        setPads(direction == kGPIOAsIs ? pins : driving, pulls, wanted);
        if (direction == kGPIOOutput) {
            // The level before anything drives it. Whoever drives already, by whatever function, goes on; the others begin together, at the end
            _host.whole([&] { drive(pins, static_cast<uint32_t>(levels)); });
            enable(driving, true);
            enable(pins & ~driving, false);
            each(pins, [&](uint32_t pin, Pin &one) { control(pin, (one.before.control & kFilter) | kGPIO); });
            setPads(pins, kPadOff, kPadInput);
            enable(pins & ~driving, true);
            setPads(pins & ~driving, pulls, wanted);
        } else if (direction == kGPIOInput) {
            // First it lets go: the new level is not for the wire
            enable(pins, false);
            _host.whole([&] { drive(pins, static_cast<uint32_t>(levels)); });
            each(pins, [&](uint32_t pin, Pin &one) { control(pin, (one.before.control & kFilter) | kGPIO); });
            setPads(pins, kPadOff | pulls, kPadInput | wanted);
        }
        if (direction != kGPIOAsIs) {
            forget(pins);
        }
        arrive();
        return Result::ok;
    }

    /// Without the table's lock, so that it never waits for somebody who looks at all pins.
    Result write(const Claimer &claimer, uint32_t pins, uint64_t levels)
    {
        if (pins == 0 || (pins & ~kAll) != 0) {
            return Result::badArgument;
        }
        Result result = Result::ok;
        _host.whole([&] {
            if ((pins & ~claimer.owned) != 0) {
                result = claimer.closed ? Result::closed : Result::notOpen;     // `closed` comes before the pins go
            } else if ((levels & ~static_cast<uint64_t>(pins)) != 0) {
                result = Result::badArgument;
            } else {
                drive(pins, static_cast<uint32_t>(levels));
            }
        });
        return result;
    }

    Result keep(const Claimer &claimer, uint32_t pins, uint64_t value)
    {
        if (const Result result = check(claimer, pins); result != Result::ok) {
            return result;
        }
        if (value > 1) {
            return Result::badArgument;
        }
        each(pins, [&](uint32_t, Pin &one) { one.keep = value != 0; });
        return Result::ok;
    }

    /// After check(), and when their edges are off: to what they were before anybody took them.
    void putBack(uint32_t pins)
    {
        each(pins, [](uint32_t, Pin &one) { one.before = one.first; });
        restore(pins);
    }

    /// Switches on the inputs of those that are blind.
    void openInputs(uint32_t pins)
    {
        each(pins, [&](uint32_t pin, Pin &) {
            const uint32_t old = _pads.read(pad(pin));
            if ((old & kPadInput) == 0) {
                _pads.write(pad(pin), old | kPadInput);
            }
        });
        arrive();
    }

    // MARK: PWM. A signal belongs to the claim of its pin

    /// The controller, when there is one, or nullptr: then all signals end, as with stopSignals().
    void setChannels(PWM::Channels<Registers> *channels)
    {
        endSignals(_signals);
        _channels = channels;
    }

    /// `signals`: for the channel of each of these pins, of which no two have the same one. All or none.
    Result signal(int32_t process, uint32_t pins, const PWM::Signal (&signals)[PWM::kChannels])
    {
        if (_channels == nullptr) {
            return Result::closed;
        }
        if ((pins & ~claimsOf(process)) != 0) {
            return Result::notOpen;
        }
        if ((channelsOf(pins) & channelsOf(_signals & ~pins)) != 0) {
            return Result::taken;
        }
        const uint32_t fresh = pins & ~_signals;
        each(pins & _signals, [&](uint32_t pin, Pin &) { _channels->change(PWM::channelOf(pin), signals[PWM::channelOf(pin)]); });
        uint32_t setting[PWM::kChannels] = {};
        each(fresh, [&](uint32_t pin, Pin &one) {               // all that has to be read, so that the first pulse is nearly whole
            setting[PWM::channelOf(pin)] = _pads.read(pad(pin));
            one.plain = { _io.read(Pins::control(pin)), (setting[PWM::channelOf(pin)] & kPadOff) != 0 };
        });
        if (fresh != 0) {
            _channels->start(channelsOf(fresh), signals);       // before the pins have them
        }
        each(fresh, [&](uint32_t pin, Pin &one) {
            const uint32_t was = setting[PWM::channelOf(pin)], wanted = (was & ~kPadOff) | kPadInput;
            _io.write(Pins::control(pin) + kChange, (one.plain.control ^ ((one.plain.control & kFilter) | PWM::functionOf(pin))) & kSettings);
            if (was != wanted) {
                _pads.write(pad(pin), wanted);
            }
        });
        _signals |= fresh;
        arrive();
        return Result::ok;
    }

    /// To what the pins were before their signals; one without a signal stays as it is.
    Result stopSignals(int32_t process, uint32_t pins)
    {
        if (pins == 0 || (pins & ~kAll) != 0) {
            return Result::badArgument;
        }
        if ((pins & ~claimsOf(process)) != 0) {
            return _channels == nullptr ? Result::closed : Result::notOpen;
        }
        endSignals(pins & _signals);
        return Result::ok;
    }

    // MARK: Looking

    /// Only reads, also the pins of others. The levels and the latches of all pins are of one moment.
    void look(HeaderPin (&pins)[kHeaderPins]) const
    {
        uint32_t out = 0, in = 0;
        _host.whole([&] {
            out = _rio.read(kOut);
            in = _rio.read(kIn);
        });
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            const uint32_t now = _io.read(status(pin)), setting = _pads.read(pad(pin));
            const Pin &holder = _pins[pin];
            HeaderPin &one = pins[pin];
            one = { };
            one.function = _io.read(Pins::control(pin)) & kFunction;
            one.output = (now & kStatusEnabled) != 0 && (setting & kPadOff) == 0;
            one.blind = (setting & kPadInput) == 0;
            one.level = !one.blind && (in >> pin & 1) != 0;
            one.pull = (setting & kPadUp) != 0 ? kGPIOPullUp : (setting & kPadDown) != 0 ? kGPIOPullDown : kGPIOPullNone;
            one.latch = out >> pin & 1;
            one.holder = holder.now.holder;
            one.keep = holder.keep;
            one.process = holder.now.process;
            for (unsigned i = 0; i < sizeof(one.name); i++) {
                one.name[i] = holder.now.name[i];
            }
        }
    }

    /// All at one moment, 0 for a pin that is blind. Without any lock.
    uint32_t levels() const { return _rio.read(kIn) & kAll; }

    // MARK: For signals with exact times (Timed.hpp)

    /// Whether they may have one now: `data` is an input, and `clock`, if there is one, an output that is low. One pin each.
    Result ready(const Claimer &claimer, uint32_t data, uint32_t clock) const
    {
        if (const Result result = check(claimer, data | clock); result != Result::ok) {
            return result;
        }
        const uint32_t enabled = _rio.read(kEnable);
        bool good = (enabled & (data | clock)) == clock && (clock == 0 || (_rio.read(kOut) & clock) == 0);
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            if (((data | clock) & 1u << pin) != 0) {
                const uint32_t setting = _pads.read(pad(pin));
                good = good && (_io.read(Pins::control(pin)) & kSettings & ~kFilter) == kGPIO && (setting & kPadOff) == 0 && (setting & kPadInput) != 0;
            }
        }
        return good ? Result::ok : Result::badArgument;
    }

    /// Pulls an input low, or lets go of it. By the overrides, not by RIO: so it can never be driven high, whatever somebody writes to its latch meanwhile.
    /// The level first, then the output, and back the other way round.
    void pull(uint32_t mask) const
    {
        _io.write(Pins::control(numberOf(mask)) + kSet, kOutputLow);
        _io.write(Pins::control(numberOf(mask)) + kSet, kEnableOn);
    }
    void letGo(uint32_t mask) const
    {
        _io.write(Pins::control(numberOf(mask)) + kClear, kEnableOn);
        _io.write(Pins::control(numberOf(mask)) + kClear, kOutputLow);
    }
    void raise(uint32_t mask, bool high) { _host.whole([&] { drive(mask, high ? mask : 0); }); }

    /// RP1 is behind PCIe: what is written has arrived when a read returns.
    void arrive() const { (void)_pads.read(pad(0)); }

private:
    static uint32_t numberOf(uint32_t mask) { return static_cast<uint32_t>(__builtin_ctz(mask)); }

    struct Holder {
        uint8_t holder = kPinFree;
        int32_t process = 0;
        char name[16] = {};

        bool isFree() const { return holder == kPinFree || holder == kPinLeft; }
        void set(uint8_t newHolder, int32_t newProcess, const char *text)
        {
            holder = newHolder;
            process = newProcess;
            bool end = false;
            for (unsigned i = 0; i < sizeof(name); i++) {
                end = end || i + 1 == sizeof(name) || text[i] == 0;
                name[i] = end ? 0 : text[i];
            }
        }
    };
    /// What a pin with a signal was without it: its pull and its output register may change meanwhile, and stay.
    struct Plain {
        uint32_t control = 0;
        bool off = false;
    };
    struct State {
        uint32_t control = 0, pad = 0;
        bool out = false, enable = false;
        bool hasSignal = false;                     // that somebody has left
        PWM::Signal signal;
        Plain plain;
        Holder holder;                              // nobody, or who left it
    };
    struct Pin {
        Holder now;
        bool keep = false;
        State before;                               // when it was taken
        State first;                                // when nobody had taken it yet, or left it
        Plain plain;                                // of one with a signal

        void end()
        {
            now = before.holder;
            keep = false;
        }
    };

    template <class Function> void each(uint32_t mask, Function function)
    {
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            if ((mask & 1u << pin) != 0) {
                function(pin, _pins[pin]);
            }
        }
    }

    /// Writes down what they are, and who has them now.
    void begin(uint32_t mask, uint8_t holder, int32_t process, const char *name)
    {
        if (mask == 0) {
            return;
        }
        _host.whole([&] { _out = _rio.read(kOut); });
        const uint32_t out = _out, enabled = _rio.read(kEnable);
        each(mask, [&](uint32_t pin, Pin &one) {
            one.before.control = _io.read(Pins::control(pin));
            one.before.pad = _pads.read(pad(pin));
            one.before.out = out >> pin & 1;
            one.before.enable = enabled >> pin & 1;
            one.before.holder = one.now;
            one.before.hasSignal = (_signals & 1u << pin) != 0;
            if (one.before.hasSignal) {
                one.before.signal = _channels->signal(PWM::channelOf(pin));
                one.before.plain = one.plain;
            }
            if (one.now.holder == kPinFree) {
                one.first = one.before;
            }
            one.now.set(holder, process, name);
            one.keep = false;
        });
    }

    /// To `before`. Those that had a signal come last: by then the others have let go of their channels.
    void restore(uint32_t mask)
    {
        uint32_t signals = 0;
        each(mask, [&](uint32_t pin, Pin &one) { signals |= one.before.hasSignal ? 1u << pin : 0; });
        restoreTogether(mask & ~signals);
        restoreTogether(signals);
    }

    /// On a wire there is never another level on the way than the old and the new one.
    void restoreTogether(uint32_t mask)
    {
        if (mask == 0) {
            return;
        }
        const uint32_t enabled = _rio.read(kEnable);
        bool resumed = false;
        each(mask, [&](uint32_t pin, Pin &one) {
            State to = one.before;
            const uint32_t bit = 1u << pin;
            if (to.hasSignal) {
                if (_channels != nullptr && (channelsOf(bit) & channelsOf(_signals & ~bit)) == 0) {
                    resume(pin, to.signal);
                    one.plain = to.plain;
                    resumed = true;
                } else {                            // somebody else has the channel now, or nobody can have it
                    to.control = to.plain.control;
                    to.pad = (to.pad & ~kPadOff) | (to.plain.off ? kPadOff : 0);
                }
            }
            const bool off = (to.pad & kPadOff) != 0;
            // RIO's registers change while they do not reach the wire, if that is possible: before or after the function and the overrides
            const bool byRIO = (to.control & kFunction) == kGPIO && ((to.control & kOutputOverride) == 0 || (to.control & kEnableOverride) == 0);
            const auto rio = [&] {
                if (!to.enable && (enabled & bit) != 0) {
                    enable(bit, false);
                }
                _host.whole([&] { drive(bit, to.out ? bit : 0); });
                if (to.enable && (enabled & bit) == 0) {
                    enable(bit, true);
                }
            };
            if (off) {
                _pads.write(pad(pin), to.pad);      // nothing is driven from here on
            } else {
                pullFirst(pin, to.pad);
            }
            if (byRIO) {
                rio();
            }
            control(pin, to.control);
            if (!byRIO) {
                rio();
            }
            if (!off) {
                _pads.write(pad(pin), to.pad);
            }
        });
        if (!resumed) {
            forget(mask);
        }
        arrive();
    }

    static uint32_t channelsOf(uint32_t pins)
    {
        uint32_t channels = 0;
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            channels |= (pins & PWM::kPins & 1u << pin) != 0 ? 1u << PWM::channelOf(pin) : 0;
        }
        return channels;
    }

    /// Pins that have another function now: whatever signal they had is over.
    void forget(uint32_t pins)
    {
        const uint32_t gone = pins & _signals;
        _signals &= ~gone;
        if (gone != 0) {
            _channels->stop(channelsOf(gone));
        }
    }

    void endSignals(uint32_t pins)
    {
        each(pins, [&](uint32_t pin, Pin &one) {
            if (one.plain.off) {
                _pads.write(pad(pin), _pads.read(pad(pin)) | kPadOff);      // nothing is driven from here on
            }
            control(pin, one.plain.control);
        });
        forget(pins);
        arrive();
    }

    /// A signal that a pin had before: on its channel, which runs for this pin or for none.
    void resume(uint32_t pin, const PWM::Signal &signal)
    {
        const uint32_t channel = PWM::channelOf(pin);
        if ((_signals & 1u << pin) != 0) {
            _channels->change(channel, signal);
            return;
        }
        PWM::Signal signals[PWM::kChannels];
        signals[channel] = signal;
        _channels->start(1u << channel, signals);
        _signals |= 1u << pin;
    }

    /// Whether it is on the wire, by whatever function.
    bool drives(uint32_t pin) const { return (_io.read(status(pin)) & kStatusEnabled) != 0 && (_pads.read(pad(pin)) & kPadOff) == 0; }

    /// For a pin that may let go of its wire: with the pull that it is to have then. One that does not drive gets it with all the rest.
    void pullFirst(uint32_t pin, uint32_t to) const
    {
        constexpr uint32_t pulls = kPadUp | kPadDown;
        const uint32_t now = _pads.read(pad(pin));
        if (((now ^ to) & pulls) != 0 && drives(pin)) {
            _pads.write(pad(pin), (now & ~pulls) | (to & pulls));
        }
    }

    void control(uint32_t pin, uint32_t value) const
    {
        const uint32_t change = (_io.read(Pins::control(pin)) ^ value) & kSettings;
        if (change != 0) {
            _io.write(Pins::control(pin) + kChange, change);
        }
    }

    void enable(uint32_t mask, bool on) const
    {
        if (mask != 0) {
            _rio.write(kEnable + (on ? kSet : kClear), mask);
        }
    }

    /// In whole(). One access, so all of them change in the same moment.
    void drive(uint32_t mask, uint32_t levels)
    {
        const uint32_t change = (_out ^ levels) & mask;
        if (change != 0) {
            _rio.write(kOut + kChange, change);
            _out ^= change;
        }
    }

    uint32_t claimsOf(int32_t process) const
    {
        uint32_t claims = 0;
        for (const Claimer *one = _claimers; one != nullptr; one = one->next) {
            claims |= one->process == process ? one->claims : 0;
        }
        return claims;
    }

    void own(int32_t process)
    {
        const uint32_t owned = claimsOf(process);
        _host.whole([&] {
            for (Claimer *one = _claimers; one != nullptr; one = one->next) {
                if (one->process == process) {
                    one->owned = owned;
                }
            }
        });
    }

    const Registers _io, _rio, _pads;
    const Host _host;
    uint32_t _out;                                  ///< RIO's output register, so that a write needs no read. Only in whole()
    Claimer *_claimers = nullptr;
    PWM::Channels<Registers> *_channels = nullptr;
    uint32_t _signals = 0;                          ///< Pins with a signal. While there is one there is `_channels`
    Pin _pins[kHeaderPins];
};

/// Two pins that a bus has taken, moved by hand while its controller is off. No lock: they are the bus's.
template <class Registers>
class Lines
{
public:
    Lines(const Registers &io, uint32_t data, uint32_t clock) : _io(io), _data(data), _clock(clock) { }

    bool data() const { return (_io.read(status(_data)) & kStatusLevel) != 0; }
    bool clock() const { return (_io.read(status(_clock)) & kStatusLevel) != 0; }

    /// Pulls these low and lets go of the others; nobody ever drives them high.
    void hold(bool dataLow, bool clockLow)
    {
        set(_data, kOutputLow | (dataLow ? kEnableOn : kEnableOff));
        set(_clock, kOutputLow | (clockLow ? kEnableOn : kEnableOff));
        (void)_io.read(control(_clock));
    }

    /// The controller's again.
    void release()
    {
        set(_data, 0);
        set(_clock, 0);
        (void)_io.read(control(_clock));
    }

private:
    void set(uint32_t pin, uint32_t overrides) const
    {
        _io.write(control(pin), (_io.read(control(pin)) & (kFunction | kFilter)) | overrides);
    }

    const Registers _io;
    const uint32_t _data, _clock;
};

} // namespace Pins

#endif /* Pins_hpp */
