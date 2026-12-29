//
//  PWMModel.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  RP1's first PWM controller, for the unit tests and for the test in QEMU, after RP1 Peripherals, 3.4. What it does not say has a switch here.
//  A channel counts from 0 until it reaches its range, so its cycle has range + 1 ticks: measured on a Pi, on four pins.
//

#ifndef PWMModel_hpp
#define PWMModel_hpp

#include <stdint.h>
#include <functional>
#include <string>
#include <vector>

struct PWMModel
{
    static constexpr uint32_t kBase = 0x98000, kChannels = 4;

    // Switches for what the document leaves open
    bool takesWhenSwitchedOn = true;                ///< A channel that is switched on has the values in its registers at once; else it first ends the cycle that it had
    bool flagsWhenSwitchedOn = false;               ///< Its first count is noted like the end of a cycle
    bool hasClock = true;

    struct Channel {
        uint32_t control = 0x100, range = 0, phase = 0, duty = 0;       // the registers
        uint32_t setControl = 0x100, setRange = 0, setDuty = 0;         // what works now
        uint64_t began = 0;                                             // the cycle, in ticks
        bool on = false;

        bool level(uint64_t now) const { return on && (((setControl & 7) == 1 && now - began < setDuty) != ((setControl & 8) != 0)); }
    };
    Channel channels[kChannels];
    uint64_t now = 0;                               ///< In ticks of 20 ns
    uint32_t readCost = 50, writeCost = 5;          ///< Ticks: a microsecond, and a tenth
    uint32_t global = 0, raw = 0, updates = 0;
    std::vector<std::string> wrong;
    std::function<void()> changed;                  ///< The time has gone on, or something was written

    /// To this time, from one end of a cycle to the next. Says each moment in which a level may change if `everything`.
    void pass(uint64_t ticks, bool everything = true)
    {
        const uint64_t end = now + ticks;
        while (hasClock) {
            uint64_t next = end + 1;
            for (const Channel &one : channels) {
                if (one.on) {
                    const uint64_t falls = one.began + one.setDuty, over = one.began + one.setRange + 1;
                    next = falls > now && falls < next && falls < over ? falls : next;
                    next = over < next ? over : next;
                }
            }
            if (next > end) {
                break;
            }
            now = next > now ? next : now;
            for (uint32_t i = 0; i < kChannels; i++) {
                Channel &one = channels[i];
                if (one.on && one.began + one.setRange < now) {
                    one.began = now;
                    one.setRange = one.range;
                    one.setDuty = one.duty;
                    raw |= 1u << (5 + i);
                }
            }
            if (everything && changed) {
                changed();
            }
        }
        now = end;
        if (changed) {
            changed();
        }
    }

    bool level(uint32_t channel) const { return channels[channel].level(now); }

    uint32_t peek(uint32_t at) const
    {
        if (at >= 0x14 && at < 0x54) {
            const Channel &one = channels[(at - 0x14) / 16];
            const uint32_t all[] = { one.control, one.range, one.phase, one.duty };
            return all[(at - 0x14) / 4 % 4];
        }
        return at == 0 ? global : at == 0x54 ? raw : 0;
    }
    uint32_t read(uint32_t at)
    {
        pass(readCost);
        return peek(at);
    }

    void write(uint32_t at, uint32_t value)
    {
        pass(writeCost);
        if (at >= 0x14 && at < 0x54) {
            Channel &one = channels[(at - 0x14) / 16];
            uint32_t *const all[] = { &one.control, &one.range, &one.phase, &one.duty };
            *all[(at - 0x14) / 4 % 4] = value;
            if ((at - 0x14) / 4 % 4 == 0 && (value & ~0x1ffu) != 0) {
                wrong.push_back("bits of a channel's control that the driver has no use for");
            }
        } else if (at == 0x54) {
            raw &= ~(value & 0x1e3);
        } else if (at == 0) {
            global = value & 0xf;
            if ((value & 1u << 31) != 0) {
                update();
            } else {
                wrong.push_back("the global control without an update");
            }
        } else {
            wrong.push_back("a write to a register that is not known");
        }
        if (changed) {
            changed();
        }
    }

    struct Registers {
        PWMModel *model;
        uint32_t read(uint32_t at) const { return model->read(at); }
        void write(uint32_t at, uint32_t value) const { model->write(at, value); }
    };
    Registers registers() { return { this }; }

private:
    void update()
    {
        updates++;
        for (uint32_t i = 0; i < kChannels; i++) {
            Channel &one = channels[i];
            const bool on = (global >> i & 1) != 0;
            one.setControl = one.control;
            if (on && !one.on) {
                if (takesWhenSwitchedOn) {
                    one.setRange = one.range;
                    one.setDuty = one.duty;
                }
                one.began = now - one.phase;        // the counter begins there
                if (flagsWhenSwitchedOn) {
                    raw |= 1u << (5 + i);
                }
            }
            one.on = on;
        }
    }
};

#endif /* PWMModel_hpp */
