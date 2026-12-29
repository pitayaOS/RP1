// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// FanHardwareOwn.hpp: runs FanHardware.hpp against a model of PWM1, GPIO45 and the sensor, clock by clock.
// The model follows RP1 Peripherals 3.1 and 3.4: an update is needed for enable, control and phase; range counts from the next overflow.
// What makes a new duty count is not certain, so there is a chip of each kind, and all tests run on all of them.
#include "../../RP1Fan/FanHardware.hpp"
#include <cstdio>
#include <string>
#include <vector>

using namespace RP1Chip;

namespace {

int failed = 0;
void check(bool good, const std::string &what)
{
    if (!good) { failed++; }
    printf("%s %s\n", good ? "ok    " : "FAILED", what.c_str());
}

enum Kind { byItself, whenTold, whenStrobed, whenToldAndStrobed, atOnce, kinds };      // the duty counts: from the next overflow; only after an update; only with FIFO_POP_MASK; both; in mid-period
const char *const kindNames[] = { "by itself", "when told", "when strobed", "when told and strobed", "at once" };
Kind kind = byItself;
struct Cut {};                                      // thrown where a caller is interrupted for good

struct Model {
    // PWM channel 3: what was written, and what it works with
    uint32_t global = 0, control = 0x100, range = 0, phase = 0, duty = 0;
    bool on = false;
    uint32_t mode = 0, useRange = 0, useDuty = 0, count = 0, toldDuty = 0;
    struct { uint32_t left = 0, global = 0, control = 0, phase = 0, duty = 0; } running;     // an update takes 10 clocks, and one that comes meanwhile is lost
    std::vector<uint32_t> periods;                  // for how many clocks the pin was high, period by period
    uint32_t highNow = 0;
    int cutAfter = -1;
    uint32_t others[32] = {};
    // pin and pad
    uint32_t pin = 0x9f, pad = 0x96;
    bool pullUpOutside = false;
    // sensor
    std::vector<uint32_t> sensor;
    size_t sensorAt = 0;
    // faults
    bool dead = false, updateStuck = false, pwmStuckHigh = false;

    uint64_t clocks = 0, high = 0;                  // for how many clocks the pin was high, which slows the fan
    unsigned dutyWrites = 0, otherWrites = 0, reads = 0, writes = 0;

    bool peripheral() const { return pwmStuckHigh || ((on && (mode & 7) == 1 && count < useDuty) != ((mode >> 3 & 1) != 0)); }
    bool level() const
    {
        const uint32_t function = pin & 0x1f, output = pin >> 12 & 3, enable = pin >> 14 & 3;
        const bool selected = function == 0;
        const bool enabled = !(pad & 0x80) && (enable == 3 || (enable == 0 && selected));
        if (!enabled) { return pad & 8 ? true : pad & 4 ? false : pullUpOutside; }
        const bool out = selected && peripheral();
        return output == 0 ? out : output == 1 ? !out : output == 3;
    }
    void run(uint32_t n)
    {
        for (; n != 0; n--) {
            if (level()) { high++; highNow++; }
            clocks++;
            if (on && count++ >= useRange) {
                count = 0; useRange = range;
                const bool strobed = mode >> 8 & 1;
                if (kind == byItself || (kind == whenStrobed && strobed)) { useDuty = duty; }
                if (kind == whenTold || (kind == whenToldAndStrobed && strobed)) { useDuty = toldDuty; }
                periods.push_back(highNow); highNow = 0;
            }
            if (running.left != 0 && --running.left == 0) { global &= ~(1u << 31); take(running.global, running.control, running.phase, running.duty); }
        }
    }
    void take(uint32_t newGlobal, uint32_t newControl, uint32_t newPhase, uint32_t newDuty)
    {
        const bool enable = newGlobal >> 3 & 1;
        mode = newControl;
        toldDuty = newDuty;
        if (enable && !on) { count = newPhase; useRange = range; useDuty = newDuty; }
        if (kind == atOnce) { useDuty = newDuty; }
        on = enable;
    }
    void update() { take(global, control, phase, duty); }
    void access() { if (cutAfter >= 0 && cutAfter-- == 0) { throw Cut(); } }
};
enum Block { pwm, pin, pad, monitor };
struct Registers {
    Model *m;
    Block block;
    uint32_t read(uint32_t at) const
    {
        m->access();
        m->run(50);
        m->reads++;
        if (m->dead && block != monitor) { return ~0u; }
        switch (block) {
        case pwm: return at == 0 ? m->global : at == 0x44 ? m->control : at == 0x48 ? m->range : at == 0x4c ? m->phase : at == 0x50 ? m->duty : m->others[at / 4];
        case pin: return at == 4 ? m->pin : uint32_t(m->peripheral()) << 8 | uint32_t(m->level()) << 9;
        case pad: return m->pad;
        case monitor: return at != 0x200 || m->sensor.empty() ? 0 : m->sensor[m->sensorAt < m->sensor.size() - 1 ? m->sensorAt++ : m->sensorAt];
        }
        return 0;
    }
    void write(uint32_t at, uint32_t value) const
    {
        m->access();
        m->run(5);
        m->writes++;
        if (m->dead) { return; }
        if (block == pin && at == 4) { m->pin = value & ~(1u << 28); return; }
        if (block == pad) { m->pad = value; return; }
        if (block != pwm) { m->otherWrites++; return; }
        switch (at) {
        case 0x00:
            m->global = (value & 0xf) | (m->global & 1u << 31);
            if (value >> 31 && m->running.left == 0) {
                m->global |= 1u << 31;
                if (!m->updateStuck) { m->running = { 10, value & 0xf, m->control, m->phase, m->duty }; }
            }
            break;
        case 0x44: m->control = value; break;
        case 0x48: m->range = value; break;
        case 0x4c: m->phase = value; break;
        case 0x50: m->duty = value; m->dutyWrites++; if (kind == atOnce) { m->useDuty = value; } break;
        default: m->otherWrites++;
        }
    }
};
FanHardware<Registers> fan(Model &m) { return FanHardware<Registers>({ { &m, pwm }, { &m, pin }, { &m, pad }, { &m, monitor } }); }

uint64_t highIn(Model &m, uint32_t clocks) { const uint64_t before = m.high; m.run(clocks); return m.high - before; }

void all()
{
    struct { const char *what; uint32_t global, control, range, duty, pin, pad; bool up; } const leftovers[] = {
        { "nothing set up", 0, 0x100, 0, 0, 0x9f, 0x96, false }, { "nothing set up, pulled up", 0, 0x100, 0, 0, 0x9f, 0x9a, true },
        { "firmware's PWM at half speed", 8, 0x9, 2077, 1039, 0x80, 0x56, false }, { "a period of 86 seconds, standing still", 8, 0x9, 0xffffffff, 0, 0x80, 0x56, false },
        { "not inverted, other channels on", 0xf, 0x1, 2077, 500, 0x80, 0x56, false }, { "driven high as a plain output", 0, 0x100, 0, 0, 0xf085, 0x56, false } };
    for (const auto &l : leftovers) {
        const std::string what = std::string(l.what) + ": ";
        Model m;
        m.global = l.global; m.control = l.control; m.range = l.range; m.duty = l.duty; m.pin = l.pin; m.pad = l.pad; m.pullUpOutside = l.up;
        m.update();
        m.run(777);
        Model unchanged = m;
        check(!fan(m).inOrder() && fan(m).start() && fan(m).inOrder(), what + "not in order before, start() works, in order after");
        // The pin may be high only as long as the firmware had it so: until the override (one read, one write), or with the pad off until that is on (one more of each).
        const uint64_t until = 300 + (l.pad & 0x80 ? 110 : 55);     // 300: the reads of the first inOrder()
        check(m.high - unchanged.high <= highIn(unchanged, uint32_t(until)), what + "never slower than the firmware had it");
        check((m.pin & 0xf01f) == 0 && (m.pin & 0xfe0) == (l.pin & 0xfe0), what + "the pin is the PWM's, its other bits are as they were");
        check((m.pad & 0x8c) == 0x04, what + "the pad is on and pulled down");
        check((m.global & 7) == (l.global & 7) && m.otherWrites == 0, what + "the other channels are as they were");
        check(fan(m).isFull() && highIn(m, 100'000) == 0, what + "full speed without a gap");
        const uint64_t before = m.high;
        fan(m).start();
        check(m.high == before, what + "a second start() shows no gap");
        m.pin |= 0x1f;
        check(highIn(m, 5'000) == 0, what + "nobody drives the pin: full speed");
    }
    {
        Model m;
        fan(m).start();
        bool right = true, rising = true;
        uint64_t last = ~0ull;
        for (uint32_t speed = 0; speed <= 255; speed++) {
            fan(m).setSpeed(speed);
            m.run(2'000);                                           // the old period ends
            const uint64_t off = highIn(m, 2'000 * 10);
            right = right && off % 10 == 0 && off / 10 == 2'000 - (speed * 2'000 + 254) / 255;
            rising = rising && off < last;
            last = off;
        }
        check(right, "every speed has its share of a period of 2000 clocks, 25 kHz");
        check(rising && last == 0, "each speed is faster than the one below, and 255 has no gap");
        fan(m).setSpeed(0);
        m.run(2'000);
        check(highIn(m, 2'000) == 2'000, "0 stands still");
        fan(m).setSpeed(4'000'000'000u);
        m.run(2'000);
        check(highIn(m, 2'000) == 0, "too large a speed is full speed");
        const unsigned reads = m.reads, writes = m.writes;
        fan(m).setSpeed(100);
        check(m.reads - reads <= 2 && m.writes - writes == 2, "a change is a read or two and two writes");

        const auto off = [](uint32_t speed) { return 2'000 - (speed * 2'000 + 254) / 255; };
        const struct { uint32_t from, to; } changes[] = { { 200, 50 }, { 50, 200 }, { 0, 255 }, { 255, 0 }, { 102, 255 }, { 254, 255 } };
        bool clean = true, soon = true;                             // changes at any point of a period: each period is either the old or the new one
        for (const auto &c : changes) {
            for (uint32_t at = 0; at < 2'000; at += 7) {
                fan(m).setSpeed(c.from);
                m.run(6'000);
                while (m.count != 0) { m.run(1); }
                m.periods.clear();
                m.run(at);
                fan(m).setSpeed(c.to);
                m.run(10'000);
                bool changed = false;
                for (size_t i = 0; i < m.periods.size(); i++) {
                    changed = changed || m.periods[i] == off(c.to);
                    clean = clean && m.periods[i] == (changed ? off(c.to) : off(c.from));
                    soon = soon && (i < 2 || m.periods[i] == off(c.to));
                }
            }
        }
        check(soon, "a change at any moment counts after two periods at most");
        if (kind != atOnce) { check(clean, "a change at any moment gives no wrong pulse"); }

        bool fullSpeed = true;                                          // a timer's call is cut off after any number of its accesses, and a panic wants full speed
        for (int accesses = 0; accesses <= 3; accesses++) {
            for (uint32_t at = 0; at < 2'000; at += 7) {
                fan(m).setSpeed(200);
                m.run(6'000 + at);
                m.cutAfter = accesses;
                try { fan(m).setSpeed(20); } catch (Cut) {}
                m.cutAfter = -1;
                fan(m).setSpeed(255);
                m.run(4'200);
                fullSpeed = fullSpeed && highIn(m, 6'000) == 0;
            }
        }
        check(fullSpeed, "full speed right after another change, whole or cut off anywhere");
    }
    {
        bool kept = true;                                           // the other channels, on or off
        for (uint32_t others = 0; others < 8; others++) {
            Model m;
            m.global = others;
            m.update();
            fan(m).start();
            for (uint32_t speed : { 30, 200, 255 }) { fan(m).setSpeed(speed); m.run(100); kept = kept && m.global == (others | 8) && m.otherWrites == 0; }
        }
        check(kept, "setSpeed() leaves the other channels on or off as they are");
        // Somebody writes without an update of his own, and setSpeed()'s update makes it count.
        Model m;
        fan(m).start();
        m.global &= ~8u;
        fan(m).setSpeed(50);
        m.run(4'200);
        check(fan(m).inOrder() && highIn(m, 2'000) == 2'000 - (50 * 2'000 + 254) / 255, "the channel written as off: setSpeed() has it on, and inOrder() says so");
        m.control = 1;
        fan(m).setSpeed(60);
        m.run(4'200);
        check(!fan(m).inOrder() && fan(m).start() && fan(m).inOrder(), "the control changed: setSpeed() does not hide it from inOrder(), and start() puts it right");
        m.updateStuck = true;
        fan(m).setSpeed(70);
        const unsigned reads = m.reads;
        fan(m).setSpeed(255);
        check(m.duty == 2'000 && m.reads - reads <= 10, "an update that never ends: the speed is written all the same");
        check(!fan(m).isFull(), "but it may not count, and isFull() says so");
    }
    for (int fault = 0; fault < 2; fault++) {
        Model m;
        (fault ? m.pwmStuckHigh : m.updateStuck) = true;
        const bool works = fan(m).start();
        fan(m).setSpeed(0);
        check(!works && !fan(m).inOrder() && fan(m).isFull() && highIn(m, 50'000) == 0, fault ? "the PWM's output is stuck: full speed stays" : "the PWM takes no update: full speed stays");
    }
    {
        Model m;
        m.dead = true;
        const uint32_t before = m.pin;
        const bool works = fan(m).start();
        fan(m).setSpeed(10);
        check(!works && !fan(m).inOrder() && !fan(m).isFull() && m.pin == before && fan(m).rpm() == 0, "a dead link: it comes back, and there is no rotation");
        m.dead = false;
        m.others[0x3c / 4] = 3'217;
        check(fan(m).rpm() == 3'217, "the rotation");
    }
    {
        struct { const char *what; void (*change)(Model &); } const changes[] = {
            { "the pin has another function", [](Model &m) { m.pin |= 5; } }, { "the pin is overridden", [](Model &m) { m.pin |= 3u << 12; } },
            { "the pin's output is off", [](Model &m) { m.pin |= 2u << 14; } }, { "the pad is off", [](Model &m) { m.pad |= 0x80; } },
            { "the pad is pulled up", [](Model &m) { m.pad = (m.pad & ~4u) | 8; } }, { "the channel is off", [](Model &m) { m.global &= ~8u; m.update(); } },
            { "the signal is not inverted", [](Model &m) { m.control = 1; m.update(); } }, { "another period", [](Model &m) { m.range = 0xffffffff; m.run(4'000); } },
            { "another phase", [](Model &m) { m.phase = 100; m.update(); } } };
        for (const auto &c : changes) {
            const std::string what = std::string("changed later, ") + c.what + ": ";
            Model m;
            fan(m).start();
            fan(m).setSpeed(50);
            m.run(5'000);
            const unsigned writes = m.writes, reads = m.reads;
            const bool before = fan(m).inOrder();
            check(before && m.writes == writes && m.reads - reads <= 10, what + "in order at a low speed, seen by a few reads alone");
            c.change(m);
            const bool after = fan(m).inOrder();
            const uint64_t high = m.high, clocks = m.clocks;
            const bool works = fan(m).start();
            check(!after && works && m.high - high <= 110 && m.clocks - clocks > 10'000, what + "seen, and start() brings it to full speed at once");
            fan(m).setSpeed(50);
            m.run(2'000);
            check(fan(m).inOrder() && highIn(m, 2'000) == 2'000 - (50 * 2'000 + 254) / 255, what + "it follows setSpeed() again");
        }
        Model m;
        fan(m).start();
        fan(m).setSpeed(20);
        m.run(5'000);
        const uint64_t high = m.high;
        check(fan(m).start() && m.high - high <= 55 && highIn(m, 10'000) == 0, "start() while it runs slowly: full speed from the first write on");
    }
    {
        unsigned waited = 0;
        const auto delay = [&](uint32_t us) { waited += us; };
        const auto read = [&](std::vector<uint32_t> values) { Model m; m.sensor = values; waited = 0; return fan(m).temperature(delay); };
        check(read({ 0x400 | 700 }) == 65'000 && waited == 0, "65 degrees, at once");
        check(read({ 700, 700, 0x400 | 720 }) == 54'000, "it waits for a valid reading and takes no other");
        check(read({ 700 }) == kNoTemperature && waited <= 10'000, "never valid: no temperature, after 10 ms at most");
        check(read({ ~0u }) == kNoTemperature, "all ones: no temperature");
        check(read({ 0x400 }) == kNoTemperature && read({ 0x7ff }) == kNoTemperature, "450 and -113 degrees are no temperatures");
    }
}

} // namespace

int FanHardwareOwn()
{
    for (int k = 0; k < kinds; k++) {
        kind = Kind(k);
        printf("-- a chip that takes a new duty %s\n", kindNames[k]);
        all();
    }
    printf(failed ? "%d FAILED\n" : "all right\n", failed);
    return failed != 0;
}
