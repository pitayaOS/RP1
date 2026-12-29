// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// FanHardware.hpp: the Pi 5's fan output (PWM1 channel 3 of RP1 on GPIO45) and the BCM2712's temperature sensor.
// Where every number and every order of steps comes from: Documents/RP1Fan.md, "Sources".
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace RP1Chip {

template <class Registers> struct FanRegisters { Registers pwm, pin, pad, monitor; };   // PWM1; GPIO45's status and control; GPIO45's pad; the sensor's block

constexpr int32_t kNoTemperature = INT32_MIN;

// The signal is inverted: a low pin is full speed, a high one is standstill. So a pin that nobody drives has to be pulled down.
template <class Registers> class FanHardware {
public:
    explicit FanHardware(const FanRegisters<Registers> &registers) : fan(registers) {}

    // To full speed. The pin is held low by its override while the PWM behind it is set up, and is given to the PWM only once that is seen to hold it low too.
    // true: the fan follows setSpeed() from now on. false: the override stays, and with it full speed, whatever setSpeed() says, until another start() works.
    // But if RP1 does not answer, perhaps nothing was written and the fan is as it was before, slow or standing still: isFull() tells.
    // It may come at any time, also while the fan runs slowly.
    bool start() const
    {
        const uint32_t control = fan.pin.read(kControl);
        if (control == kNoAnswer) { return false; }
        const uint32_t ours = control & ~(kFunction | kOutput | kOutputEnable | kEdgeReset);      // function 0 is the PWM
        fan.pin.write(kControl, ours | kOutputLow | kOutputEnabled);

        const uint32_t pad = fan.pad.read(0);
        if (pad == kNoAnswer) { return false; }
        fan.pad.write(0, (pad & ~(kPadOff | kPadStrength | kPadUp | kPadFast)) | kPad4mA | kPadDown);

        // Switched off and on again the channel begins a new period. Otherwise the new values would wait for the end of the old one, which may be 86 seconds long.
        const uint32_t global = fan.pwm.read(kGlobal);
        if (global == kNoAnswer) { return false; }                                  // else all channels would be switched on
        const uint32_t channels = global & kAllChannels;
        fan.pwm.write(kGlobal, (channels & ~kChannel3) | kUpdate);
        if (!updated()) { return false; }
        fan.pwm.write(kChannelControl, kMode);
        fan.pwm.write(kRange, kPeriod - 1);
        fan.pwm.write(kPhase, 0);
        fan.pwm.write(kDuty, kPeriod);
        fan.pwm.write(kGlobal, channels | kChannel3 | kUpdate);
        if (!updated() || !pwmIsLow()) { return false; }

        fan.pin.write(kControl, ours);
        return inOrder();
    }

    // Whether everything that start() set is still so, and the fan thus follows setSpeed(). Six reads at most, no write.
    // The duty is not looked at: the next setSpeed() puts it right.
    bool inOrder() const
    {
        const auto holds = [](const Registers &registers, uint32_t offset, uint32_t mask, uint32_t wanted) {
            const uint32_t value = registers.read(offset);
            return value != kNoAnswer && (value & mask) == wanted;
        };
        return holds(fan.pin, kControl, kFunction | kOutput | kOutputEnable, 0) && holds(fan.pad, 0, kPadOff | kPadUp | kPadDown, kPadDown)
            && holds(fan.pwm, kGlobal, kChannel3, kChannel3) && holds(fan.pwm, kChannelControl, ~0u, kMode)
            && holds(fan.pwm, kRange, ~0u, kPeriod - 1) && holds(fan.pwm, kPhase, ~0u, 0);
    }

    // Whether full speed is certain: the pin is held low, or everything is in order with the full duty and no update is left over. Not for a panic: up to 1000 reads.
    bool isFull() const
    {
        const bool held = (fan.pin.read(kControl) & (kOutput | kOutputEnable)) == (kOutputLow | kOutputEnabled)
            && (fan.pad.read(0) & (kPadOff | kPadUp | kPadDown)) == kPadDown;                               // all ones are neither
        return held || (inOrder() && updated() && fan.pwm.read(kDuty) == kPeriod);
    }

    // After start(). The new duty and then an update, without which the PWM may keep the old one. No lock, and nothing that has to happen first: ten reads at most,
    // to let an update end that is still under way, or RP1 answer again, as all ones have the update's bit too. Then the writes, but none without an answer: it alone
    // says which other channels are on. Whoever is interrupted here is followed by a whole call with its own update.
    void setSpeed(uint32_t of255) const
    {
        const uint32_t speed = of255 < 255 ? of255 : 255;
        uint32_t global = fan.pwm.read(kGlobal);
        for (uint32_t reads = 1; reads < 10 && (global & kUpdate); reads++) { global = fan.pwm.read(kGlobal); }
        if (global == kNoAnswer) { return; }
        fan.pwm.write(kDuty, (speed * kPeriod + 254) / 255);                        // rounded up, to the faster side
        fan.pwm.write(kGlobal, (global & kAllChannels) | kChannel3 | kUpdate);      // the other channels as they are; ours on, should somebody have switched it off
    }

    // What RP1's firmware counted; 0 if RP1 does not answer.
    uint32_t rpm() const
    {
        const uint32_t value = fan.pwm.read(kRotation);
        return value == kNoAnswer ? 0 : value;
    }

    // `delay(microseconds)`. In thousandths of a degree; kNoTemperature after 9 ms without a valid reading.
    template <class Delay> int32_t temperature(Delay delay) const
    {
        for (uint32_t tries = 10;;) {
            const uint32_t value = fan.monitor.read(kSensor);
            if (value != kNoAnswer && (value & kSensorValid)) {
                const int32_t degrees = 450'000 - 550 * int32_t(value & kSensorCode);
                if (degrees >= kColdest && degrees <= kHottest) { return degrees; }
            }
            if (--tries == 0) { return kNoTemperature; }
            delay(1'000);
        }
    }

private:
    static constexpr uint32_t kNoAnswer = ~0u;                                                              // the link to RP1 is dead

    static constexpr uint32_t kPeriod = 50'000'000 / 25'000;                                                // 2000 counts, 0 to 1999
    static constexpr uint32_t kGlobal = 0x00, kRotation = 0x3c, kChannelControl = 0x44, kRange = 0x48, kPhase = 0x4c, kDuty = 0x50;
    static constexpr uint32_t kUpdate = 1u << 31, kChannel3 = 1u << 3, kAllChannels = 0xf;
    static constexpr uint32_t kMode = 1u << 8 | 1u << 3 | 1;                                                // the duty's strobe passes on, inverted, trailing edge

    static constexpr uint32_t kStatus = 0x0, kControl = 0x4;
    static constexpr uint32_t kFromPeripheral = 1u << 8;                                                    // status: what the PWM puts out, before the override
    static constexpr uint32_t kFunction = 0x1f, kOutput = 3u << 12, kOutputEnable = 3u << 14, kEdgeReset = 1u << 28, kOutputLow = 2u << 12, kOutputEnabled = 3u << 14;

    static constexpr uint32_t kPadOff = 1u << 7, kPadStrength = 3u << 4, kPad4mA = 1u << 4, kPadUp = 1u << 3, kPadDown = 1u << 2, kPadFast = 1u << 0;

    static constexpr uint32_t kSensor = 0x200, kSensorValid = 1u << 10, kSensorCode = 0x3ff;
    static constexpr int32_t kColdest = -40'000, kHottest = 150'000;                                        // beyond these the sensor is wrong, not the room

    bool updated() const                                                                                    // the PWM has taken the update: its bit clears itself
    {
        for (uint32_t reads = 0; reads < 1'000; reads++) {
            const uint32_t value = fan.pwm.read(kGlobal);
            if (value == kNoAnswer) { return false; }
            if (!(value & kUpdate)) { return true; }
        }
        return false;
    }

    // Low in 400 reads one after the other. A read takes about a microsecond and a period 40, so a signal with gaps shows them.
    bool pwmIsLow() const
    {
        for (uint32_t reads = 0, low = 0; reads < 4'000; reads++) {
            const uint32_t value = fan.pin.read(kStatus);
            if (value == kNoAnswer) { return false; }
            low = value & kFromPeripheral ? 0 : low + 1;
            if (low == 400) { return true; }
        }
        return false;
    }

    const FanRegisters<Registers> fan;
};

} // namespace RP1Chip
