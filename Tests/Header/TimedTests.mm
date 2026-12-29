// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  TimedTests.mm: Timed.hpp against pins with a clock of their own, a DS18B20 and an HX711 as strict as their sheets
//
#import <XCTest/XCTest.h>
#include <deque>
#include <random>
#include <string>
#include "../../RP1Header/Timed.hpp"
#include "../../Tools/Header/sensors.h"
#include "../../Tools/Pico/lines.hpp"
#include "PinsModel.hpp"
#include "SensorModel.hpp"

namespace {

constexpr uint64_t us = 1000, never = UINT64_MAX;
constexpr uint32_t kData = 2, kClock = 18, kDataPin = 1u << kData, kClockPin = 1u << kClock;

/// Time goes on with each access, each look at the clock and each rest. A write arrives later, a read brings all writes before it along, as over PCIe.
struct World {
    PinsModel pins;
    uint64_t time = 1000 * us;
    struct Posted { uint64_t due; uint32_t at, value; };
    std::deque<Posted> posted;
    uint64_t readTakes = 1200, writeTakes = 100, writeArrives = 700, clockTakes = 40, restTakes = 50, rise = 1 * us;
    bool held = false, steady = false;
    uint64_t heldMost = 0, steadyMost = 0;
    std::function<uint64_t()> sampling;                     // how far into a read the chip looks, else in the middle
    unsigned moment = 0;                                    // counts the places where a thread can be stopped
    std::function<uint64_t(unsigned, bool)> stop;           // for how long, there; whether interrupts are off
    std::vector<std::string> wrong;                         // against a sheet

    // The line of 1-Wire: who pulls it, and since when nobody does
    bool sensorPulls = false, shorted = false, noPullUp = false;
    uint64_t freeSince = 0;
    bool level = true;

    // The DS18B20. `says`: for each slot -1 if it listens, or the bit that it says
    bool there = true;
    std::vector<int> says;
    std::vector<int> heard;
    size_t slot = 0;
    uint64_t answerAfter = 15 * us, answerFor = 60 * us, listensAt = 15 * us, holds = 15 * us;
    uint64_t fell = 0, rose = 0, pullsFrom = never, pullsUntil = 0, looksAt = never;
    unsigned resets = 0;
    uint64_t letGo = 0;                                     // when the driver ended a reset
    uint64_t resetRose = 0;                                 // the line, after one: 480 us belong to the answer
    bool mastered = false;

    // Or real ones, that speak
    std::vector<OneWireSensor> sensors;
    uint64_t masterFree = 0;
    ScalesModel *weighs = nullptr;
    // Or the Pico's, which looks at its pins now and then
    Lines *pico = nullptr;
    bool picoWeighs = false;
    uint64_t picoEvery = 900, picoNext = 0;

    // The HX711
    bool scales = false;
    uint32_t word = 0;
    unsigned pulses = 0;
    uint64_t clockRose = 0, clockFell = 0;
    bool clockHigh = false;

    World()
    {
        pins.outside[kData] = PinsModel::high;
        pins.settle();
    }

    bool masterPulls() const { return pins.drivesWire(kData) && !pins.drivenLevel(kData); }

    /// The world at this moment.
    void turn()
    {
        if (pico != nullptr) {
            const bool pulled = picoWeighs ? pico->pullsData : masterPulls() || pico->pullsWire;
            if (pulled) { freeSince = never; } else if (freeSince == never) { freeSince = time; }
            const bool high = !pulled && time >= freeSince + rise;
            outside(high);
            if (time >= picoNext) {
                picoNext = time + picoEvery;
                pico->step(uint32_t(time * 150 / 1000), picoWeighs || high, pins.drivesWire(kClock) && pins.drivenLevel(kClock));
                if (pico->isDue(uint32_t(time * 150 / 1000))) { pico->rest(uint32_t(time * 150 / 1000)); }
            }
            return;
        }
        if (weighs != nullptr) {
            weighs->run(time, pins.drivesWire(kClock) && pins.drivenLevel(kClock));
            outside(weighs->data());
            return;
        }
        if (!sensors.empty()) {
            if (pins.drivesWire(kData) && pins.drivenLevel(kData)) { wrong.push_back("1-Wire is driven high"); }
            bool pulled = masterPulls();
            masterFree = pulled ? never : masterFree == never ? time : masterFree;
            const bool low = pulled || time < masterFree + rise;
            for (auto &sensor : sensors) { sensor.run(time, low); pulled = pulled || sensor.pulls(); }
            if (pulled) { freeSince = never; } else if (freeSince == never) { freeSince = time; }
            outside(!pulled && time >= freeSince + rise);
            return;
        }
        if (scales) {
            const bool high = pins.drivesWire(kClock) && pins.drivenLevel(kClock);
            if (high && !clockHigh) {
                if (clockFell != 0 && time - clockFell < 200) { wrong.push_back("the clock was low too short"); }
                clockRose = time;
                pulses++;
            } else if (!high && clockHigh) {
                if (time - clockRose > 50 * us) { wrong.push_back("the clock was high for " + std::to_string(time - clockRose)); }
                if (time - clockRose < 200) { wrong.push_back("the clock was high too short"); }
                clockFell = time;
            }
            clockHigh = high;
            if (pulses > 0 && time >= clockRose + 100) {
                outside(pulses > 24 || (word >> (24 - pulses) & 1) != 0);
            }
            return;
        }
        if (pins.drivesWire(kData) && pins.drivenLevel(kData)) { wrong.push_back("1-Wire is driven high"); }
        const bool master = masterPulls();
        if (mastered && !master && fell != 0 && time - fell >= 480 * us) { letGo = time; }
        mastered = master;
        sensorPulls = time >= pullsFrom && time < pullsUntil;
        const bool pulled = masterPulls() || sensorPulls || shorted;
        if (pulled) { freeSince = never; } else if (freeSince == never) { freeSince = time; }
        const bool now = !pulled && !noPullUp && time >= freeSince + rise;
        if (time >= looksAt) {                              // it listens at this moment
            heard.push_back(level);
            looksAt = never;
        }
        if (level && !now && masterPulls()) {
            if (fell != 0 && resets > 0 && slot > 0 && time - fell < 60 * us) { wrong.push_back("a slot of " + std::to_string(time - fell)); }
            if (rose != 0 && time - rose < 1 * us) { wrong.push_back("no pause between slots"); }
            if (resetRose != 0 && time - resetRose < 480 * us) { wrong.push_back("into the answer, after " + std::to_string(time - resetRose)); }
            fell = time;
            if (there && slot < says.size()) {
                if (says[slot] < 0) {
                    looksAt = time + listensAt;
                } else if (says[slot] == 0) {
                    pullsFrom = time;
                    pullsUntil = time + holds;
                }
            }
            slot++;
        }
        if (!level && now) {
            rose = time;
            if (fell != 0 && time - rise - fell >= 480 * us) {
                resets++;
                resetRose = time - rise;
                slot = 0;
                looksAt = never;
                if (!heard.empty()) { heard.pop_back(); }   // what it took for a bit was the reset's beginning
                if (time - rise - fell > 960 * us) { wrong.push_back("a reset of " + std::to_string(time - rise - fell)); }
                if (there) {
                    pullsFrom = time + answerAfter;         // it sees the line rise only now
                    pullsUntil = pullsFrom + answerFor;
                }
                fell = 0;
            } else if (fell != 0 && time - rise - fell > 120 * us) {
                wrong.push_back("low for " + std::to_string(time - rise - fell));
            } else if (fell != 0 && time - rise - fell < 1 * us) {
                wrong.push_back("low for only " + std::to_string(time - rise - fell));
            }
        }
        level = now;
        outside(now);
    }
    void outside(bool high)
    {
        if ((pins.outside[kData] == PinsModel::high) != high) { pins.setOutside(kData, high ? PinsModel::high : PinsModel::low); }
    }

    void run(uint64_t length)
    {
        for (const uint64_t end = time + length; time < end;) {
            uint64_t next = end;                            // whatever happens next
            for (uint64_t event : { posted.empty() ? never : posted.front().due, freeSince == never ? never : freeSince + rise, pullsFrom, pullsUntil, looksAt, clockRose + 100 }) {
                next = event > time && event < next ? event : next;
            }
            if (!sensors.empty() && masterFree != never && masterFree + rise > time) { next = std::min(next, masterFree + rise); }
            if (pico != nullptr && picoNext > time) { next = std::min(next, picoNext); }
            for (const auto &sensor : sensors) { next = std::min(next, sensor.next(time)); }
            time = next;
            while (!posted.empty() && posted.front().due <= time) {
                pins.write(posted.front().at, posted.front().value);
                posted.pop_front();
            }
            turn();
        }
    }
    void maybe()
    {
        moment++;
        if (stop) {
            if (const uint64_t length = stop(moment, held); length != 0) { run(length); }
        }
    }
    uint32_t read(uint32_t at)
    {
        maybe();
        const uint64_t until = sampling ? sampling() : readTakes / 2, start = time;
        run(until);
        while (!posted.empty()) { run(posted.back().due > time ? posted.back().due - time : 1); }
        const uint32_t value = pins.read(at);
        run(time < start + readTakes ? start + readTakes - time : 0);
        maybe();
        return value;
    }
    void write(uint32_t at, uint32_t value)
    {
        maybe();
        run(writeTakes);
        posted.push_back({ time + writeArrives, at, value });
    }
};

struct Registers {
    World *world;
    uint32_t base;
    uint32_t read(uint32_t at) const { return world->read(base + at); }
    void write(uint32_t at, uint32_t value) const { world->write(base + at, value); }
};
struct Short { template <class Function> void whole(Function function) const { function(); } };
struct Host {
    World *world;
    uint64_t now() const { world->run(world->clockTakes); const uint64_t time = world->time; world->maybe(); return time; }
    void rest() const { world->run(world->restTakes); world->maybe(); }
    template <class Function> void held(Function function) const
    {
        XCTAssertFalse(world->held);
        world->held = true;
        const uint64_t start = world->time;
        function();
        world->heldMost = std::max(world->heldMost, world->time - start);
        world->held = false;
    }
    template <class Function> void steady(Function function) const
    {
        XCTAssertFalse(world->held || world->steady);
        world->steady = true;
        const uint64_t start = world->time;
        function();
        world->steadyMost = std::max(world->steadyMost, world->time - start);
        world->steady = false;
    }
};
using Table = Pins::Table<Registers, Short>;

struct Test {
    World world;
    Table table { { &world, PinsModel::kIO }, { &world, PinsModel::kRIO }, { &world, PinsModel::kPads }, Short() };
    Pins::Claimer app;
    Host host { &world };
    Timed::Call call;
    std::function<void()> between;                          // two pieces

    explicit Test(bool scales = false)
    {
        app.process = 7;
        table.add(app);
        XCTAssertEqual(int(table.claim(app, kDataPin | kClockPin)), int(Pins::Result::ok));
        table.setUp(app, kDataPin, kGPIOInput, kGPIOPullUp, 0);
        table.setUp(app, kClockPin, kGPIOOutput, kGPIOPullNone, 0);
        world.scales = scales;
        world.run(10 * us);
        world.wrong.clear();
    }
    ~Test() { table.remove(app); }

    Pins::Result go(uint32_t kind, uint32_t count = 0, uint64_t bits = 0)
    {
        call = Timed::Call();
        if (!call.set(kind, kDataPin, kind == kTimedClocked ? kClockPin : 0, count, bits)) { return Pins::Result::badArgument; }
        for (unsigned pieces = 0; !call.over; pieces++) {
            XCTAssertLessThan(pieces, 65u);
            if (pieces == 0) { world.heldMost = 0; }
            if (const auto result = call.step(table, app, host); result != Pins::Result::ok) { return result; }
            asItShouldBe();
            if (between) { between(); }
        }
        return Pins::Result::ok;
    }
    /// After each piece: an input that nobody pulls, and a clock that is low.
    void asItShouldBe()
    {
        (void)table.levels();                               // all writes have arrived
        XCTAssertFalse(world.pins.drives(kData));
        XCTAssertEqual(world.pins.control[kData] & 0x3f01fu, 5u);
        XCTAssertEqual(world.pins.pad[kData] & 0xcc, 0x48u);
        XCTAssertTrue(world.pins.drives(kClock) && !world.pins.drivenLevel(kClock));
        XCTAssertTrue(world.pins.complaints.empty());
        XCTAssertFalse(world.held || world.steady);
        XCTAssertLessThanOrEqual(call.longest, world.heldMost);     // what it says is true, but for its own looks at the clock
        if (!world.stop) { XCTAssertLessThanOrEqual(world.heldMost, call.longest + 200); }
    }
    std::string wrong() const { return world.wrong.empty() ? "" : world.wrong[0]; }
};

/// As an app has it.
bool callOf(void *context, uint32_t kind, uint32_t count, uint64_t bits, TimedResult *result)
{
    auto test = static_cast<Test *>(context);
    const bool good = test->go(kind, count, bits) == Pins::Result::ok;
    *result = { test->call.outcome, test->call.done, test->call.seen, test->call.longest };
    return good;
}

std::vector<int> bitsOf(uint64_t bits, unsigned count) { std::vector<int> all; for (unsigned i = 0; i < count; i++) { all.push_back(int(bits >> i & 1)); } return all; }
uint64_t numberOf(const std::vector<int> &bits, size_t count) { uint64_t all = 0; for (size_t i = 0; i < count; i++) { all |= uint64_t(bits[i] > 0) << i; } return all; }

} // namespace

@interface TimedTests : XCTestCase
@end

@implementation TimedTests

- (void)testWhatIsNoCall
{
    const struct { uint64_t kind, data, clock, count, bits; bool good; } cases[] = {
        { kTimedReset, 4, 0, 0, 0, true }, { kTimedReset, 4, 0, 1, 0, false }, { kTimedReset, 4, 0, 0, 1, false }, { kTimedReset, 4, 8, 0, 0, false }, { kTimedReset, 0, 0, 0, 0, false },
        { kTimedReset, 6, 0, 0, 0, false }, { kTimedReset, 1u << 27, 0, 0, 0, true }, { kTimedReset, 1u << 28, 0, 0, 0, false }, { kTimedReset, 1ull << 34, 0, 0, 0, false },
        { kTimedOneWire, 4, 0, 1, 1, true }, { kTimedOneWire, 4, 0, 0, 0, false }, { kTimedOneWire, 4, 0, 64, ~0ull, true }, { kTimedOneWire, 4, 0, 65, 0, false }, { kTimedOneWire, 4, 0, 3, 8, false },
        { kTimedOneWire, 4, 0, 3, 7, true }, { kTimedOneWire, 4, 8, 3, 7, false }, { kTimedOneWire, 4, 0, 63, 1ull << 63, false }, { kTimedOneWire, 4, 0, 1ull << 32 | 1, 0, false },
        { kTimedClocked, 4, 8, 25, 0, true }, { kTimedClocked, 4, 8, 32, 0, true }, { kTimedClocked, 4, 8, 33, 0, false }, { kTimedClocked, 4, 8, 0, 0, false }, { kTimedClocked, 4, 8, 25, 1, false },
        { kTimedClocked, 4, 4, 25, 0, false }, { kTimedClocked, 4, 0, 25, 0, false }, { kTimedClocked, 4, 24, 25, 0, false }, { kTimedClocked, 4, 1u << 28, 25, 0, false }, { 0, 4, 0, 0, 0, false },
        { 4, 4, 0, 0, 0, false }, { 1ull << 32 | 1, 4, 0, 0, 0, false },
    };
    for (const auto &one : cases) {
        Timed::Call call;
        XCTAssertEqual(call.set(one.kind, one.data, one.clock, one.count, one.bits), one.good, @"%llu %llx %llx %llu %llx", one.kind, one.data, one.clock, one.count, one.bits);
    }
}

- (void)testPinsHaveToBeSetUp
{
    const auto refused = [](Pins::Result wanted, void (^change)(Test &), uint32_t kind = kTimedClocked) {
        Test test(kind == kTimedClocked);
        change(test);
        (void)test.table.levels();
        const size_t writes = test.world.pins.writes.size();
        XCTAssertEqual(int(test.go(kind, kind == kTimedReset ? 0 : 3)), int(wanted));
        (void)test.table.levels();
        XCTAssertEqual(test.world.pins.writes.size(), writes);
    };
    refused(Pins::Result::badArgument, ^(Test &test) { test.table.setUp(test.app, kDataPin, kGPIOOutput, kGPIOPullUp, 0); });
    refused(Pins::Result::badArgument, ^(Test &test) { test.table.setUp(test.app, kDataPin, kGPIOOutput, kGPIOPullUp, 0); }, kTimedReset);
    refused(Pins::Result::badArgument, ^(Test &test) { test.table.setUp(test.app, kClockPin, kGPIOInput, kGPIOPullUp, 0); });
    refused(Pins::Result::badArgument, ^(Test &test) { test.table.setUp(test.app, kClockPin, kGPIOOutput, kGPIOPullUp, kClockPin); });
    refused(Pins::Result::badArgument, ^(Test &test) { test.world.pins.control[kData] = 4; });
    refused(Pins::Result::badArgument, ^(Test &test) { test.world.pins.control[kClock] = 0; });
    refused(Pins::Result::badArgument, ^(Test &test) { test.world.pins.control[kClock] |= 1 << 12; });
    refused(Pins::Result::badArgument, ^(Test &test) { test.world.pins.pad[kData] &= ~0x40u; });
    refused(Pins::Result::badArgument, ^(Test &test) { test.world.pins.pad[kClock] |= 0x80; });
    refused(Pins::Result::notOpen, ^(Test &test) { test.table.end(test.table.release(test.app, kClockPin)); });
    refused(Pins::Result::notOpen, ^(Test &test) { test.table.end(test.table.release(test.app, kDataPin)); });
    refused(Pins::Result::closed, ^(Test &test) { test.app.closed = true; });
}

- (void)testResetFindsASensorAtBothEndsOfTheSheet
{
    for (uint64_t after : { 15, 30, 60 }) {
        for (uint64_t length : { 60, 120, 240 }) {
            Test test;
            test.world.answerAfter = after * us;
            test.world.answerFor = length * us;
            XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
            XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone));
            XCTAssertEqual(test.call.seen, 1u, @"%llu %llu", after, length);
            XCTAssertEqual(test.call.done, 0u);
            XCTAssertLessThanOrEqual(test.call.longest, 7 * us);    // only while the line rises
            XCTAssertEqual(test.world.resets, 1u);
            XCTAssertEqual(test.wrong(), "");
        }
    }
}

- (void)testNobody
{
    Test test;
    test.world.there = false;
    XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
    XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone));
    XCTAssertEqual(test.call.seen, 0u);
    XCTAssertEqual(int(test.go(kTimedOneWire, 8, 0xff)), int(Pins::Result::ok));
    XCTAssertEqual(test.call.seen, 0xffu);
}

- (void)testStuck
{
    Test shorted;
    shorted.world.shorted = true;
    shorted.world.run(100);
    for (uint32_t kind : { kTimedReset, kTimedOneWire }) {
        XCTAssertEqual(int(shorted.go(kind, kind == kTimedReset ? 0 : 8)), int(Pins::Result::ok));
        XCTAssertEqual(shorted.call.outcome, uint32_t(kTimedStuck));
        XCTAssertEqual(shorted.call.done, 0u);
        XCTAssertEqual(shorted.call.seen, 0u);
    }
    // The short comes during the reset
    Test later;
    later.world.stop = [&later](unsigned, bool) { later.world.shorted = later.world.shorted || (later.world.fell != 0 && later.world.time > later.world.fell + 100 * us); return 0; };
    XCTAssertEqual(int(later.go(kTimedReset)), int(Pins::Result::ok));
    XCTAssertEqual(later.call.outcome, uint32_t(kTimedStuck));
    // Or after it, when the line has been high
    Test after;
    after.world.there = false;
    after.world.stop = [&after](unsigned, bool) { after.world.shorted = after.world.letGo != 0 && after.world.time > after.world.letGo + 100 * us; return 0; };
    XCTAssertEqual(int(after.go(kTimedReset)), int(Pins::Result::ok));
    XCTAssertEqual(after.call.outcome, uint32_t(kTimedStuck));
    XCTAssertEqual(after.call.seen, 0u);
    // A sensor may still be at the end of a slot
    Test busy;
    busy.world.pullsFrom = busy.world.time;
    busy.world.pullsUntil = busy.world.time + 50 * us;
    busy.world.run(10);
    XCTAssertEqual(int(busy.go(kTimedOneWire, 1, 1)), int(Pins::Result::ok));
    XCTAssertEqual(busy.call.outcome, uint32_t(kTimedDone));
    // Hardly a pull-up, whether somebody is there or not. The bits need one that is quicker than 6 us, so nothing slower may pass
    for (uint64_t rise = 100; rise < 60 * us; rise += rise < 20 * us ? 100 : 3 * us) {
        for (bool there : { false, true }) {
            Test slow;
            slow.world.there = there;
            slow.world.rise = rise;
            XCTAssertEqual(int(slow.go(kTimedReset)), int(Pins::Result::ok));
            if (rise <= 3500) {
                XCTAssertEqual(slow.call.outcome, uint32_t(kTimedDone), @"%llu", rise);
                XCTAssertEqual(slow.call.seen, uint64_t(there));
            } else if (rise > 6000) {
                XCTAssertEqual(slow.call.outcome, uint32_t(kTimedStuck), @"%llu", rise);
                XCTAssertEqual(slow.call.seen, 0u);
            } else {
                XCTAssertNotEqual(slow.call.outcome, uint32_t(kTimedLate), @"%llu", rise);
            }
        }
    }
}

/// "Nobody" may only be said if nobody can have been missed.
- (void)testAnAnswerToALateResetIsNoWiringFault
{
    // Away until the reset is late; the sensor answers for as long as the sheet allows, and the app begins anew at once
    for (uint64_t from = 4; from < 60; from++) {
        Test test;
        test.world.answerAfter = 60 * us;
        test.world.answerFor = 240 * us;
        bool been = false;
        test.world.stop = [&](unsigned, bool) -> uint64_t {
            if (been || test.world.letGo == 0 || test.world.time < test.world.letGo + from * us / 10) { return 0; }
            been = true;
            return 61 * us;
        };
        XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
        if (test.call.outcome == kTimedLate) {
            XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
            XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone), @"away from %llu", from);
            XCTAssertEqual(test.call.seen, 1u);
        }
    }
}

- (void)testAMissedAnswerIsLateAndNotNobody
{
    unsigned late = 0, found = 0;
    for (uint64_t after : { 15, 33, 60 }) {
        for (uint64_t from = 0; from < 200; from++) {
            for (uint64_t away : { 20, 61, 63, 100, 230 }) {
                Test test;
                test.world.rise = away == 61 ? 3500 : from % 2 == 0 ? 1000 : 2500;
                test.world.answerAfter = after * us;
                bool been = false;
                test.world.stop = [&](unsigned, bool) -> uint64_t {
                    if (been || test.world.letGo == 0 || test.world.time < test.world.letGo + from * us) { return 0; }
                    been = true;
                    return away * us;
                };
                XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
                XCTAssertTrue(been || test.call.outcome == kTimedLate);
                XCTAssertTrue(test.call.outcome == kTimedLate || (test.call.outcome == kTimedDone && test.call.seen == 1), @"answer after %llu, away from %llu for %llu: %u %llu", after, from, away, test.call.outcome, test.call.seen);
                late += test.call.outcome == kTimedLate;
                found += test.call.outcome == kTimedDone;
                if (test.call.outcome == kTimedLate) { XCTAssertEqual(test.call.seen, 0u); }
                if (away <= 20 && from >= 15) { XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone)); }
            }
        }
    }
    XCTAssertGreaterThan(late, 50u);
    XCTAssertGreaterThan(found, 500u);
    // The latest answer on the slowest line: it begins when the line is high, not when it was let go
    for (uint64_t rise = 1500; rise <= 4900; rise += 400) {
        for (uint64_t from = 56; from < 67; from++) {
            for (uint64_t away = 54; away < 66; away++) for (uint64_t reads = 200; reads <= 1000; reads += 100) {
                Test test;
                test.world.rise = rise;
                test.world.readTakes = reads;                 // so that a look falls on each moment
                test.world.answerAfter = 60 * us;
                bool been = false;
                test.world.stop = [&](unsigned, bool) -> uint64_t {
                    if (been || test.world.letGo == 0 || test.world.time < test.world.letGo + from * us) { return 0; }
                    been = true;
                    return away * us;
                };
                XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
                XCTAssertTrue(test.call.outcome != kTimedDone || test.call.seen == 1, @"rise %llu, away from %llu for %llu", rise, from, away);
            }
        }
    }
    // A slow chip that looks first thing before the pause, and last thing after it
    uint64_t answered = 0;
    for (uint64_t after = 15; after <= 60; after++) {
        for (uint64_t from = 4 * (after - 7); from < 4 * (after + 3); from++) {
            Test test;
            test.world.rise = 500;
            test.world.answerAfter = after * us;
            bool been = false;
            test.world.sampling = [&]() -> uint64_t {
                if (test.world.letGo == 0 || test.world.time < test.world.letGo + 8 * us) { return 600; }     // the line's rise is measured with a quick one
                test.world.readTakes = 3 * us;
                return been ? 3 * us : 0;
            };
            test.world.stop = [&](unsigned, bool) -> uint64_t {
                if (been || test.world.letGo == 0 || test.world.time < test.world.letGo + from * us / 4) { return 0; }
                been = true;
                return 53 * us;
            };
            XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
            XCTAssertTrue(test.call.outcome == kTimedLate || test.call.seen == 1, @"answer after %llu, away from %llu", after, from);
            answered += test.call.seen;
        }
    }
    XCTAssertGreaterThan(answered, 100u);
    // And who is away when it does not matter hears that nobody is there
    Test test;
    test.world.there = false;
    test.world.stop = [&](unsigned, bool) -> uint64_t { return test.world.resets && test.world.time > test.world.rose + 200 * us && test.world.time < test.world.rose + 300 * us ? 150 * us : 0; };
    XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
    XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone));
}

- (void)testAResetThatIsTooLong
{
    for (uint64_t rise = 500; rise < 6000; rise += 250) {   // a slow line does not make a wiring fault of it
        Test test;
        test.world.rise = rise;
        test.world.stop = [&](unsigned, bool) -> uint64_t { return test.world.masterPulls() && test.world.time < test.world.fell + 400 * us && test.world.time > test.world.fell + 300 * us ? 700 * us : 0; };
        XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
        XCTAssertEqual(test.call.outcome, uint32_t(kTimedLate), @"rise %llu", rise);
        XCTAssertEqual(test.call.seen, 0u);
    }
}

- (void)testBitsWithEverySensorOfTheSheet
{
    std::mt19937_64 random(1);
    for (uint64_t listens : { 15, 30, 60 }) {
        for (uint64_t holds : { 15, 40, 60 }) {
            for (uint64_t rise : { 100, 1000, 2500, 3500 }) {
                Test test;
                if (rise == 1000) {                         // a chip much faster than RP1
                    test.world.readTakes = 200;
                    test.world.writeArrives = 50;
                }
                test.world.listensAt = listens * us;
                test.world.holds = holds * us;
                test.world.rise = rise;
                const uint64_t written = random(), said = random();
                test.world.says = std::vector<int>(64, -1);
                XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
                XCTAssertEqual(int(test.go(kTimedOneWire, 64, written)), int(Pins::Result::ok));
                XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone));
                XCTAssertEqual(test.call.done, 64u);
                XCTAssertEqual(test.call.seen, written);    // of a 1 it sees the 1
                test.world.run(70 * us);
                XCTAssertTrue(test.world.heard == bitsOf(written, 64), @"%llu %llu %llu", listens, holds, rise);
                XCTAssertLessThanOrEqual(test.call.longest, 15 * us);
                test.world.slot = 0;
                test.world.says = bitsOf(said, 64);
                XCTAssertEqual(int(test.go(kTimedOneWire, 64, ~0ull)), int(Pins::Result::ok));
                XCTAssertEqual(test.call.seen, said, @"%llu %llu %llu", listens, holds, rise);
                XCTAssertLessThanOrEqual(test.call.longest, 15 * us);
                XCTAssertEqual(test.wrong(), "");
            }
        }
    }
}

- (void)testOneBitAtATimeAsASearchDoes
{
    Test test;
    test.world.says = { 1, 0, -1, 0, 1, -1 };
    XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
    for (unsigned i = 0; i < 2; i++) {
        XCTAssertEqual(int(test.go(kTimedOneWire, 2, 3)), int(Pins::Result::ok));
        XCTAssertEqual(test.call.seen, i == 0 ? 1u : 2u);
        XCTAssertEqual(int(test.go(kTimedOneWire, 1, 1 - i)), int(Pins::Result::ok));
        test.world.run(3000 * us);                          // the app thinks
    }
    XCTAssertTrue(test.world.heard == (std::vector<int> { 1, 0 }));
    XCTAssertEqual(test.wrong(), "");
}

- (void)testScales
{
    for (uint32_t pulses : { 25u, 26u, 27u, 32u }) {
        Test test(true);
        test.world.word = 0x8a5c31;
        XCTAssertEqual(int(test.go(kTimedClocked, pulses)), int(Pins::Result::ok));
        XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone));
        XCTAssertEqual(test.call.done, pulses);
        XCTAssertEqual(test.world.pulses, pulses);
        uint32_t word = 0;
        for (unsigned i = 0; i < 24; i++) { word = word << 1 | uint32_t(test.call.seen >> i & 1); }
        XCTAssertEqual(word, 0x8a5c31u);
        XCTAssertEqual(test.call.seen >> 24, (1ull << (pulses - 24)) - 1);
        XCTAssertLessThanOrEqual(test.call.longest, 6 * us);
        XCTAssertEqual(test.wrong(), "");
    }
}

/// One delay, at every place, of every length: never a wrong bit as a right one.
- (void)testADelayAnywhere
{
    for (uint64_t length : { 2, 5, 7, 9, 14, 40, 56, 70, 200, 700, 20000 }) {
        for (int kind : { 0, 1, 2, 3 }) {                   // 3: as 1, and a write arrives almost at once
            bool more = true;
            for (unsigned at = 1; more; at++) {
                Test test(kind == 2);
                test.world.writeArrives = kind == 3 ? 50 : 700;
                const uint64_t truth = kind == 0 ? 0b0110 : 0b1001;
                test.world.says = kind == 0 ? std::vector<int>(4, -1) : bitsOf(truth, 4);
                test.world.restTakes = 400;
                test.world.rise = kind == 3 ? 100 : 3500;
                test.world.listensAt = at % 2 != 0 ? 15 * us : 60 * us;
                test.world.holds = 15 * us;                 // and what it says is over then
                test.world.word = 0x900000;                 // 1001
                const unsigned first = test.world.moment;
                more = false;
                test.world.stop = [&](unsigned moment, bool) -> uint64_t { if (moment - first != at) { return 0; } more = true; return length * us; };
                XCTAssertEqual(int(test.go(kind == 2 ? kTimedClocked : kTimedOneWire, 4, kind == 0 ? truth : kind == 2 ? 0 : 15)), int(Pins::Result::ok));
                test.world.run(70 * us);
                const uint32_t done = test.call.done;
                XCTAssertTrue(test.call.outcome == kTimedLate || (test.call.outcome == kTimedDone && done == 4), @"%u", test.call.outcome);
                XCTAssertEqual(test.call.seen, truth & ((1u << done) - 1), @"kind %d, %llu us at %u: %u bits, outcome %u", kind, length, at, done, test.call.outcome);
                if (kind == 0) {
                    XCTAssertGreaterThanOrEqual(test.world.heard.size(), done);
                    XCTAssertEqual(numberOf(test.world.heard, std::min<size_t>(done, test.world.heard.size())), truth & ((1u << done) - 1), @"%llu us at %u", length, at);
                }
                if (test.call.outcome == kTimedDone) { XCTAssertEqual(test.wrong(), "", @"kind %d, %llu us at %u", kind, length, at); }
            }
        }
    }
}

/// Seen on a Pi: a sensor takes a low that became too long for a reset, and answers. An app that begins anew at once must not pull into that answer: it would hear "nobody".
- (void)testAfterALateOneTheNextResetIsAnswered
{
    unsigned late = 0;
    for (uint64_t length : { 200, 500, 1000, 5000 }) {
        for (int kind : { 0, 1, 2 }) {                      // zeros, ones, a reset
            bool more = true;
            for (unsigned at = 1; more; at++) {
                Test test;
                test.world.restTakes = kind == 2 ? 3000 : 800;      // a place each time it rests
                test.world.answerAfter = at % 2 != 0 ? 15 * us : 60 * us;
                const unsigned first = test.world.moment;
                more = false;
                test.world.stop = [&](unsigned moment, bool) -> uint64_t { if (moment - first != at) { return 0; } more = true; return length * us; };
                XCTAssertEqual(int(kind == 2 ? test.go(kTimedReset) : test.go(kTimedOneWire, 2, kind == 1 ? 3 : 0)), int(Pins::Result::ok));
                if (test.call.outcome != kTimedLate) { continue; }
                late++;
                test.world.stop = nullptr;
                test.world.wrong.clear();
                XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
                XCTAssertTrue(test.call.outcome == kTimedDone && test.call.seen == 1, @"kind %d, %llu us at %u: outcome %u, seen %llu", kind, length, at, test.call.outcome, test.call.seen);
                XCTAssertTrue(test.world.wrong.empty(), @"kind %d, %llu us at %u: %s", kind, length, at, test.wrong().c_str());
            }
        }
    }
    XCTAssertGreaterThan(late, 100u);
}

/// All processors busy: the thread is put aside for milliseconds wherever it can be, and interrupts take their time. Nothing is late by that, and no low is too long.
- (void)testAThreadThatIsPutAsideIsNotLate
{
    std::mt19937 random(5);
    for (int round = 0; round < 60; round++) {
        Test test;
        test.world.restTakes = 400;
        test.world.answerAfter = round % 2 != 0 ? 15 * us : 60 * us;
        unsigned aside = 0;
        test.world.stop = [&](unsigned, bool held) -> uint64_t {
            if (held) { return 0; }
            if (!test.world.steady && random() % 10 == 0) { aside++; return 1000 * us + random() % 6000 * us; }
            return random() % 200 == 0 ? random() % 20 * us : 0;
        };
        XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
        XCTAssertTrue(test.call.outcome == kTimedDone && test.call.seen == 1, @"round %d: outcome %u, seen %llu", round, test.call.outcome, test.call.seen);
        test.world.says = std::vector<int>(16, -1);
        XCTAssertEqual(int(test.go(kTimedOneWire, 16, 0x44cc)), int(Pins::Result::ok));
        XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone), @"round %d", round);
        test.world.run(70 * us);
        XCTAssertEqual(numberOf(test.world.heard, 16), 0x44ccu, @"round %d", round);
        XCTAssertTrue(test.world.wrong.empty(), @"round %d: %s", round, test.wrong().c_str());
        XCTAssertGreaterThan(aside, 0u);
    }
}

/// The processor is ours for the low of a reset and until somebody answers, and for one zero; not for the rest.
- (void)testForHowLongItKeepsTheProcessor
{
    for (bool there : { true, false }) {
        Test test;
        test.world.there = there;
        XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
        XCTAssertEqual(test.call.seen, uint64_t(there));
        XCTAssertGreaterThan(test.world.steadyMost, 500 * us);
        XCTAssertLessThan(test.world.steadyMost, there ? 540 * us : 600 * us);
        test.world.steadyMost = 0;
        XCTAssertEqual(int(test.go(kTimedOneWire, 8, 0)), int(Pins::Result::ok));
        XCTAssertLessThan(test.world.steadyMost, 75 * us);
        test.world.steadyMost = 0;
        XCTAssertEqual(int(test.go(kTimedOneWire, 8, 0xff)), int(Pins::Result::ok));
        XCTAssertEqual(test.world.steadyMost, 0u);
    }
}

/// macOS can only be late where interrupts are on, and there a one is never late.
- (void)testLateOnlyWhereItMatters
{
    std::mt19937 random(3);
    Test test;
    test.world.says = bitsOf(0x5a5a5a5a, 32);
    XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
    test.world.stop = [&](unsigned, bool held) -> uint64_t { return !held && random() % 40 == 0 ? random() % 3000 * us : 0; };
    XCTAssertEqual(int(test.go(kTimedOneWire, 32, 0xffffffff)), int(Pins::Result::ok));
    XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone));
    XCTAssertEqual(test.call.seen, 0x5a5a5a5au);
    XCTAssertLessThanOrEqual(test.call.longest, 15 * us);
    Test scales(true);
    scales.world.word = 0x123456;
    scales.world.stop = [&](unsigned, bool held) -> uint64_t { return !held && random() % 20 == 0 ? random() % 30 * us : 0; };
    XCTAssertEqual(int(scales.go(kTimedClocked, 25)), int(Pins::Result::ok));
    XCTAssertEqual(scales.call.outcome, uint32_t(kTimedDone));
    XCTAssertEqual(scales.wrong(), "");
}

/// The sheet wants a word within one conversion. A late one is not given out.
- (void)testAWordThatTakesTooLong
{
    unsigned done = 0, late = 0;
    for (uint64_t length : { 500, 1500, 1990, 2500, 12000, 100000 }) {
        for (unsigned at = 0; at < 27; at++) {
            ScalesModel model;
            Test test;
            test.world.weighs = &model;
            test.world.run(1);
            test.world.run(55'000 * us);
            unsigned piece = 0;
            test.between = [&] { if (piece++ == at) { test.world.run(length * us); } };
            Sensor scales = { callOf, &test, 0, 0, 0, 0 };
            uint32_t word = 0, rest = 0;
            if (scales_read(&scales, 25, &word, &rest)) {
                done++;
                XCTAssertEqual(word, model.words[0], @"%llu at %u", length, at);
                XCTAssertTrue(length < 2000 || at >= 24);
            } else {
                late++;
                XCTAssertTrue(length > 1500, @"%llu at %u", length, at);
                XCTAssertEqual(test.call.seen & ~((1ull << test.call.done) - 1), 0u);
            }
            if (length < 2000) { XCTAssertTrue(model.wrong.empty()); }
        }
    }
    XCTAssertGreaterThan(done, 50u);
    XCTAssertGreaterThan(late, 50u);
}

/// Whatever pull-up there is: if the reset is content with it, no 1 becomes a 0, also when the chip is slower for a moment.
/// Late in the last of 27 pulses: the clock that rises next switches it off, and is no pulse. A 28th that is short is one too many.
- (void)testARestartAfterTheLastPulse
{
    for (const bool restarts : { true, false }) {
        ScalesModel model;
        uint64_t now = 1000;
        model.run(now, false);
        now += 1000 * us;
        while (model.data()) { model.run(now += 1000 * us, false); }
        for (int i = 0; i < 27; i++) {
            model.run(now += us, true);
            model.run(now += us, false);
        }
        XCTAssertEqual(model.wrong.count, 0u);
        model.run(now += us, true);
        model.run(now += (restarts ? 100 : 1) * us, false);
        XCTAssertEqual(model.wrong.count, restarts ? 0u : 1u);
        XCTAssertEqual(model.sleeps, restarts ? 1u : 0u);
    }
}

- (void)testBitsAfterAResetThatIsContent
{
    unsigned content = 0;
    for (uint64_t rise = 100; rise < 20 * us; rise += 100) {
        for (uint64_t slower : { 0, 1000, 2000, 4000 }) {
            Test test;
            test.world.rise = rise;
            test.world.says = bitsOf(0xa5, 8);
            XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
            if (test.call.outcome != kTimedDone) { continue; }
            content++;
            XCTAssertEqual(test.call.seen, 1u);
            unsigned reads = 0;
            const uint64_t takes = test.world.readTakes;
            test.world.sampling = [&] { test.world.readTakes = takes + (reads++ % 5 == 0 ? slower : 0); return test.world.readTakes / 2; };
            XCTAssertEqual(int(test.go(kTimedOneWire, 8, 0xff)), int(Pins::Result::ok));
            XCTAssertEqual(test.call.seen, 0xa5u & ((1u << test.call.done) - 1), @"rise %llu, slower by %llu, %u bits", rise, slower, test.call.done);
            XCTAssertTrue(slower >= 2000 || test.call.outcome == kTimedDone, @"rise %llu, slower by %llu", rise, slower);
        }
    }
    XCTAssertGreaterThan(content, 100u);
}

/// A chip that has become slow: it says late, and does not keep the processor for that.
- (void)testASlowChipHoldsNobody
{
    for (uint64_t takes : { 3000, 6000, 20000 }) {
        Test test;
        test.world.says = { 0, 0 };
        test.world.readTakes = takes;
        XCTAssertEqual(int(test.go(kTimedOneWire, 2, 3)), int(Pins::Result::ok));
        if (takes > 3000) { XCTAssertEqual(test.call.outcome, uint32_t(kTimedLate)); XCTAssertEqual(test.call.seen, 0u); }
        XCTAssertLessThanOrEqual(test.call.longest, 2 * takes + 11 * us);
    }
}

/// Three sensors on one wire, at both ends of the sheet: found, measured and read, also when macOS is late now and then.
- (void)testAWholeConversation
{
    std::mt19937 random(5);
    for (bool busy : { false, true }) {
        Test test;
        test.world.sensors = { OneWireSensor(0x1234), OneWireSensor(0x1235), OneWireSensor(0xabcdef012345) };
        const int16_t temperatures[] = { 0x0191, -0x0102, 0x07d0 };
        for (int i = 0; i < 3; i++) {
            OneWireSensor &sensor = test.world.sensors[size_t(i)];
            sensor.raw = temperatures[i];
            sensor.answerAfter = sensor.listensAt = sensor.holds = (i == 0 ? 15 : i == 1 ? 60 : 35) * us;
            sensor.answerFor = (i == 0 ? 60 : 240) * us;
            sensor.converts = 5000 * us;
        }
        if (busy) { test.world.stop = [&](unsigned, bool) -> uint64_t { return random() % 200000 == 0 ? random() % 2000 * us : 0; }; }
        Sensor wire = { callOf, &test, 0, 0, 0, 0 };
        uint64_t found[4] = {};
        int count = -1;
        for (int tries = 0; count == -1 && tries < 100; tries++) { count = wire_search(&wire, found, 4); }
        XCTAssertEqual(count, 3);
        int good = -1;
        for (int tries = 0; good == -1 && tries < 100; tries++) { good = wire_convert(&wire); }
        XCTAssertEqual(good, 1);
        test.world.run(6000 * us);
        for (int i = 0; i < 3; i++) {
            uint8_t bytes[9];
            int read = -1;
            for (int tries = 0; read == -1 && tries < 100; tries++) { read = wire_scratchpad(&wire, found[i], bytes); }
            XCTAssertEqual(read, 1);
            const auto who = std::find_if(test.world.sensors.begin(), test.world.sensors.end(), [&](const OneWireSensor &one) { return memcmp(one.rom, &found[i], 8) == 0; });
            XCTAssertTrue(who != test.world.sensors.end());
            if (who != test.world.sensors.end()) { XCTAssertEqual(int16_t(bytes[0] | bytes[1] << 8), who->raw); }
        }
        XCTAssertEqual(wire.failed + wire.stuck, 0u);
        if (busy) {
            XCTAssertGreaterThan(wire.late, 0u);
        } else {
            XCTAssertEqual(wire.late, 0u);
            for (const auto &sensor : test.world.sensors) { XCTAssertTrue(sensor.wrong.empty(), @"%s", sensor.wrong.empty() ? "" : sensor.wrong.list[0].what); }
        }
        XCTAssertEqual(test.wrong(), "");
    }
}

- (void)testWeighing
{
    ScalesModel model;
    Test test;
    test.world.weighs = &model;
    test.world.run(1);                                      // it is switched on
    test.world.run(60'000 * us);
    Sensor scales = { callOf, &test, 0, 0, 0, 0 };
    uint32_t last = 0;
    for (uint32_t pulses : { 26u, 27u, 25u, 25u }) {
        XCTAssertFalse(test.table.levels() & kDataPin);     // it is ready
        uint32_t word = 0, rest = 0;
        XCTAssertTrue(scales_read(&scales, pulses, &word, &rest));
        XCTAssertEqual(word, model.words[last]);
        XCTAssertEqual(rest, (1u << (pulses - 24)) - 1);
        last = pulses - 25;
        XCTAssertTrue(test.table.levels() & kDataPin);
        test.world.run(13'000 * us);
    }
    XCTAssertTrue(model.wrong.empty(), @"%s", model.wrong.empty() ? "" : model.wrong.list[0].what);
    XCTAssertEqual(model.sleeps, 0u);
}

/// What Tools/Pico/sensors.cpp plays on a Pi's header: it sees the lines only now and then.
- (void)testThePicoAsSensors
{
    for (uint64_t every : { 200, 400, 700 }) for (uint64_t reads : { 300, 450, 1200 }) {
        Lines lines;
        Test test;
        test.world.readTakes = reads;
        test.world.rise = 200;
        test.world.pico = &lines;
        test.world.picoEvery = every;
        test.world.run(100 * us);
        Sensor wire = { callOf, &test, 0, 0, 0, 0 };
        uint64_t found[4] = {};
        XCTAssertEqual(wire_search(&wire, found, 4), 2);
        XCTAssertEqual(wire_convert(&wire), 1);
        uint64_t bit = 0;
        XCTAssertTrue(wire_read(&wire, 1, &bit) && bit == 0);       // it measures
        test.world.run(110'000 * us);
        XCTAssertTrue(wire_read(&wire, 1, &bit) && bit == 1);
        for (int i = 0; i < 2; i++) {
            uint8_t bytes[9];
            XCTAssertEqual(wire_scratchpad(&wire, found[i], bytes), 1);
            const auto &who = lines.sensors[memcmp(lines.sensors[0].rom, &found[i], 8) == 0 ? 0 : 1];
            XCTAssertEqual(int16_t(bytes[0] | bytes[1] << 8), who.raw);
        }
        XCTAssertEqual(wire.failed + wire.stuck + wire.late, 0u);
        for (const auto *wrong : { &lines.wrong, &lines.sensors[0].wrong, &lines.sensors[1].wrong }) { XCTAssertTrue(wrong->empty(), @"%s", wrong->empty() ? "" : wrong->list[0].what); }
        XCTAssertLessThan(lines.ones.most, 15 * 150u);
        XCTAssertGreaterThan(lines.ones.least, 0u);
        XCTAssertGreaterThan(lines.zeros.least, 58 * 150u);
        XCTAssertLessThan(lines.zeros.most, 80 * 150u);
        XCTAssertGreaterThan(lines.resets.least, 480 * 150u);

        Lines weighs;
        Test second;
        second.world.rise = 200;
        second.world.pico = &weighs;
        second.world.picoWeighs = true;
        second.world.picoEvery = every;
        second.world.readTakes = reads;
        second.world.run(1);
        second.world.run(60'000 * us);
        Sensor scales = { callOf, &second, 0, 0, 0, 0 };
        uint32_t last = 0;
        for (uint32_t pulses : { 26u, 27u, 25u, 25u }) {
            XCTAssertFalse(second.table.levels() & kDataPin);
            uint32_t word = 0, rest = 0;
            XCTAssertTrue(scales_read(&scales, pulses, &word, &rest));
            XCTAssertEqual(word, weighs.words[last]);
            XCTAssertEqual(rest, (1u << (pulses - 24)) - 1);
            last = pulses - 25;
            second.world.run(13'000 * us);
        }
        XCTAssertTrue(weighs.wrong.empty(), @"%s", weighs.wrong.empty() ? "" : weighs.wrong.list[0].what);
        XCTAssertLessThan(weighs.pulses.most, 50 * 150u);
    }
}

/// The longest time, not the last one.
- (void)testItSaysHowLongItHeld
{
    Test test;
    test.world.there = false;
    test.world.readTakes = 2200;
    test.between = [&] { test.world.readTakes = 500; };
    XCTAssertEqual(int(test.go(kTimedOneWire, 3, 7)), int(Pins::Result::ok));
    XCTAssertEqual(test.call.outcome, uint32_t(kTimedDone));
    XCTAssertGreaterThan(test.call.longest, 11 * us);
    XCTAssertLessThanOrEqual(test.call.longest, 15 * us);
}

/// Another thread of the same process.
- (void)testSomebodyWritesMeanwhile
{
    Test test;
    test.world.says = std::vector<int>(16, -1);
    unsigned count = 0;
    test.world.stop = [&](unsigned, bool held) -> uint64_t {
        if (!held && ++count % 7 == 0) {                    // kGPIOWrite does not wait for the table's lock
            auto stop = std::move(test.world.stop);
            test.world.stop = nullptr;
            test.table.write(test.app, kDataPin, count % 2 != 0 ? kDataPin : 0);
            test.world.stop = std::move(stop);
        }
        return 0;
    };
    XCTAssertEqual(int(test.go(kTimedReset)), int(Pins::Result::ok));
    XCTAssertEqual(int(test.go(kTimedOneWire, 16, 0x0ff0)), int(Pins::Result::ok));
    XCTAssertEqual(test.wrong(), "");                       // it was never driven high

    Test gone;                                              // the pin goes, between two bits
    gone.between = [&] { if (gone.call.done == 3) { gone.table.end(gone.table.release(gone.app, kDataPin)); gone.between = nullptr; } };
    Timed::Call call;
    XCTAssertTrue(call.set(kTimedOneWire, kDataPin, 0, 8, 0xff));
    Pins::Result result = Pins::Result::ok;
    for (unsigned i = 0; !call.over && result == Pins::Result::ok; i++) {
        result = call.step(gone.table, gone.app, gone.host);
        if (i == 2) { gone.table.end(gone.table.release(gone.app, kDataPin)); (void)gone.table.levels(); gone.world.pins.writes.clear(); }
    }
    XCTAssertEqual(int(result), int(Pins::Result::notOpen));
    XCTAssertEqual(call.done, 3u);
    (void)gone.table.levels();
    XCTAssertTrue(gone.world.pins.writes.empty());
    XCTAssertEqual(gone.world.pins.control[kData], 0x9fu);
}

@end
