//
//  PWM.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  RP1's first PWM controller: four channels, which make their signals by themselves. Which pin has one is in Pins.hpp, with whose lock all of this runs.
//
//  A channel that nobody uses is off, and its last cycle was a short one. The document leaves open whether a channel that is switched on begins with the values in its
//  registers or first ends the cycle that it had when it was switched off, and that one can be 80 seconds long. So nothing here depends on it.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac against a model. A block of registers has read(offset) and write(offset, value).
//
//  Source: RP1 Peripherals, 3.4; the clock's registers from OpenBSD's rpiclock.c (ISC).
//

#ifndef PWM_hpp
#define PWM_hpp

#include <stddef.h>
#include <stdint.h>
#include "HeaderCalls.h"

namespace PWM {

constexpr uint32_t kRegisters = 0x98000, kChannels = 4;
constexpr uint64_t kTick = 20;                      ///< Nanoseconds. The node sets the clock to the crystal's 50 MHz

/// GPIO 12 to 15 have the four channels, and 18 and 19 the last two once more.
constexpr uint32_t kPins = 0xf << 12 | 3 << 18;
constexpr uint32_t channelOf(uint32_t pin) { return pin - (pin < 16 ? 12 : 16); }
constexpr uint32_t functionOf(uint32_t pin) { return pin < 16 ? 0 : 3; }

/// Of the controller, then of each channel
constexpr uint32_t kGlobal = 0x00, kUpdate = 1u << 31, kRaw = 0x54;
constexpr uint32_t reloaded(uint32_t channel) { return 1u << (5 + channel); }
constexpr uint32_t control(uint32_t channel) { return 0x14 + 16 * channel; }
constexpr uint32_t range(uint32_t channel) { return 0x18 + 16 * channel; }
constexpr uint32_t rangeOf(uint32_t ticks) { return ticks - 1; }       // the counter goes from 0 up to the range, and that tick is one of the cycle too (seen on a Pi)
constexpr uint32_t ticksOf(uint32_t range) { return range == ~0u ? range : range + 1; }
constexpr uint32_t phase(uint32_t channel) { return 0x1c + 16 * channel; }
constexpr uint32_t duty(uint32_t channel) { return 0x20 + 16 * channel; }
constexpr uint32_t kPulseFirst = 1 << 8 | 1, kInvert = 1 << 3;         // the first with the bit that is on after a reset
constexpr uint32_t kShort = kPWMShortest / kTick, kAlways = ~0u;       // the counter never gets there: a high level without a gap

struct Signal {
    uint32_t cycle = 0, duty = 0;                   ///< In ticks
    bool inverted = false;

    bool operator==(const Signal &) const = default;

    bool set(const PWMSignal &wanted)
    {
        if (wanted.cycle < kPWMShortest || wanted.cycle > kPWMLongest || wanted.pulse > wanted.cycle || wanted.inverted > 1) {
            return false;
        }
        for (uint8_t one : wanted.reserved) {
            if (one != 0) {
                return false;
            }
        }
        cycle = static_cast<uint32_t>((wanted.cycle + kTick / 2) / kTick);
        const uint32_t ticks = static_cast<uint32_t>((wanted.pulse + kTick / 2) / kTick);
        // Only the two ends are a steady level
        duty = wanted.pulse == wanted.cycle ? kAlways : wanted.pulse == 0 ? 0 : ticks == 0 ? 1 : ticks >= cycle ? cycle - 1 : ticks;
        inverted = wanted.inverted != 0;
        return true;
    }
};

/// What a call wants: pins, and for each channel its signal. False for what can never be.
inline bool parse(const PWMSignal *wanted, size_t count, uint32_t &pins, Signal (&signals)[kChannels])
{
    if (count == 0 || count > kChannels) {
        return false;
    }
    uint32_t used = 0;
    pins = 0;
    for (size_t i = 0; i < count; i++) {
        const uint32_t pin = wanted[i].pin;
        if (pin >= kHeaderPins || (kPins & 1u << pin) == 0 || (used & 1u << channelOf(pin)) != 0 || !signals[channelOf(pin)].set(wanted[i])) {
            return false;
        }
        used |= 1u << channelOf(pin);
        pins |= 1u << pin;
    }
    return true;
}

template <class Registers>
class Channels
{
public:
    explicit Channels(const Registers &registers) : _registers(registers) { }

    /// Switches all off, whatever they were. False if they do not run: then the controller has no clock.
    bool begin()
    {
        update();
        for (uint32_t channel = 0; channel < kChannels; channel++) {
            _signals[channel].cycle = ticksOf(_registers.read(range(channel)));
        }
        return quiet((1u << kChannels) - 1);
    }

    /// Those that were off, all in the same moment.
    void start(uint32_t channels, const Signal (&signals)[kChannels])
    {
        each(channels, [&](uint32_t channel) { write(channel, signals[channel]); });
        _on |= channels;
        update();
    }

    /// A running one. It takes the new values at the end of its cycle. If cycle and pulse change just when one ends, the next one has only what was written first:
    /// so that is what gives the shorter of the two pulses.
    void change(uint32_t channel, const Signal &signal)
    {
        const Signal old = _signals[channel];
        if (signal == old) {
            return;
        }
        if (signal.duty < old.duty) {
            _registers.write(duty(channel), signal.duty);
        }
        if (signal.cycle != old.cycle) {
            _registers.write(range(channel), rangeOf(signal.cycle));
        }
        if (signal.duty > old.duty) {
            _registers.write(duty(channel), signal.duty);
        }
        if (signal.inverted != old.inverted) {
            _registers.write(control(channel), kPulseFirst | (signal.inverted ? kInvert : 0));
        }
        _signals[channel] = signal;
        update();
    }

    /// When their pins are not theirs any more.
    void stop(uint32_t channels)
    {
        if (channels != 0) {
            _on &= ~channels;
            update();
            quiet(channels);
        }
    }

    const Signal &signal(uint32_t channel) const { return _signals[channel]; }

private:
    template <class Function> static void each(uint32_t channels, Function function)
    {
        for (uint32_t channel = 0; channel < kChannels; channel++) {
            if ((channels & 1u << channel) != 0) {
                function(channel);
            }
        }
    }

    void write(uint32_t channel, const Signal &signal)
    {
        _registers.write(control(channel), kPulseFirst | (signal.inverted ? kInvert : 0));
        _registers.write(range(channel), rangeOf(signal.cycle));
        _registers.write(duty(channel), signal.duty);
        _signals[channel] = signal;
    }

    /// Which channels run, and what was written to their control registers: all in the same moment. RP1 is behind PCIe: it has arrived when the read returns.
    void update()
    {
        _registers.write(kGlobal, kUpdate | _on);
        (void)_registers.read(kGlobal);
    }

    /// Lets channels that are off run through a cycle of a microsecond, so that no long one is left in them.
    bool quiet(uint32_t channels)
    {
        uint32_t old[kChannels];
        each(channels, [&](uint32_t channel) {
            old[channel] = _signals[channel].cycle;
            write(channel, { kShort, 0, false });
        });
        uint32_t late = run(channels);
        if (late != 0) {                            // they still have the old cycle: then they begin at its end
            each(late, [&](uint32_t channel) { _registers.write(phase(channel), old[channel] != 0 ? old[channel] - 1 : 0); });
            const uint32_t still = run(late);
            each(late, [&](uint32_t channel) { _registers.write(phase(channel), 0); });
            late = still;
        }
        return late == 0;
    }

    /// Lets them run for some microseconds, and says which ones have not come to the end of a cycle.
    uint32_t run(uint32_t channels)
    {
        uint32_t flags = 0;
        each(channels, [&](uint32_t channel) { flags |= reloaded(channel); });
        _on |= channels;
        update();
        _registers.write(kRaw, flags);                  // now, as being switched on may count as an end too
        uint32_t left = flags;
        for (int i = 0; i < 30 && left != 0; i++) {     // a read takes about a microsecond
            left &= ~_registers.read(kRaw);
        }
        _on &= ~channels;
        update();
        uint32_t late = 0;
        each(channels, [&](uint32_t channel) { late |= (left & reloaded(channel)) != 0 ? 1u << channel : 0; });
        return late;
    }

    const Registers _registers;
    uint32_t _on = 0;
    Signal _signals[kChannels];
};

} // namespace PWM

#endif /* PWM_hpp */
