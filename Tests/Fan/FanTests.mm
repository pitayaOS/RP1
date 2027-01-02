//
//  FanTests.mm
//  RP1Fan
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs FanControl.hpp and Fan.hpp on the Mac, the latter against a model of the registers.
//

#import <XCTest/XCTest.h>
#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <random>
#include <thread>
#include <vector>
#include "../../RP1Fan/Fan.hpp"
#include "../../RP1Fan/FanCurve.hpp"

using Fault = FanControl::Fault;

namespace {

constexpr uint32_t kRunning = 2400;                     // rpm
constexpr int kSlow = 251;                              // the least speed as Board::duty() has it: 502 of 2000 ticks

/// The speed at a temperature, with nothing wrong.
uint32_t at(FanControl &control, Temperature temperature)
{
    return control.update(temperature, kRunning);
}

/// A simple curve to compare with: the numbers of the Pi's device tree, but never stopping.
struct SimpleCurve {
    unsigned step = 0;
    uint32_t update(int t)
    {
        static const struct { int from; uint32_t speed; } steps[] = { { 0, 60 }, { 50000, 90 }, { 60000, 140 }, { 67500, 190 }, { 75000, 255 } };
        while (step + 1 < 5 && t >= steps[step + 1].from) {
            step++;
        }
        while (step > 0 && t < steps[step].from - 5000) {
            step--;
        }
        return steps[step].speed;
    }
};

/// The board: four blocks of registers, and the fan as it follows from them.
struct Board {
    enum Block { pwm, pin, pad, monitor };
    struct Write { Block block; uint32_t offset, value; };

    std::map<uint32_t, uint32_t> values[4];
    std::map<uint32_t, uint32_t> taken;                 // what PWM1 works with: its registers as they were at the last update. Until then a new value is only written
    std::vector<Write> writes;
    std::vector<uint32_t> temperatures;                 // what the monitor reads as; the last one stays
    unsigned reads = 0;                                 // of the monitor
    uint32_t waited = 0;
    std::function<void()> beforeWrite;
    bool stuck = false;                                 // PWM1's output stays high, whatever is written
    unsigned looks = 0;
    unsigned alive = 0, dead = 0;                       // after so many more reads of RP1, so many are all ones; what is written between them is lost

    struct Registers {
        Board *board;
        Block block;
        uint32_t read(uint32_t offset) const
        {
            if (block == monitor) {
                return board->temperatures[std::min<size_t>(board->reads++, board->temperatures.size() - 1)];
            }
            if (board->alive > 0) {
                board->alive--;
            } else if (board->dead > 0) {
                board->dead--;
                return UINT32_MAX;
            }
            if (block == pin && offset == 0) {                          // what PWM1 puts out: low all the time only with a duty that the count never reaches
                auto &p = board->taken;
                const bool on = (p[0x00] & 1 << 3) && (p[0x44] & 0xf) == 9;
                const bool low = !board->stuck && on && (p[0x50] > p[0x48] || (p[0x50] != 0 && board->looks++ % 2 == 0));
                return low ? 0 : 1 << 8;
            }
            return board->values[block][offset];
        }
        void write(uint32_t offset, uint32_t value) const
        {
            XCTAssertNotEqual(block, monitor);
            if (const auto call = board->beforeWrite) {
                call();
            }
            if (board->alive == 0 && board->dead > 0) {
                return;
            }
            board->writes.push_back({ block, offset, value });
            const bool update = block == pwm && offset == 0 && value >> 31;
            board->values[block][offset] = update ? value & ~(1u << 31) : value;
            if (update) {
                // A duty counts when the channel is switched on, as on a Pi, and later only with FIFO_POP_MASK and an update: whether RP1 asks for both is not known
                const bool on = !(board->taken[0x00] & 1 << 3) && (value & 1 << 3);
                const uint32_t duty = on || (board->values[pwm][0x44] & 1 << 8) ? board->values[pwm][0x50] : board->taken[0x50];
                board->taken = board->values[pwm];
                board->taken[0x50] = duty;
            }
        }
    };

    Board() { setTemperature(45'000); setRotation(kRunning); values[pin][4] = 0x9f; values[pad][0] = 0x96; }       // the chip's values after a reset

    /// PWM1 has its clock from RP1.
    Fan<Registers> fan()
    {
        return Fan<Registers>(RP1Chip::FanRegisters<Registers> { { this, pwm }, { this, pin }, { this, pad }, { this, monitor } });
    }
    Fan<Registers>::State update(Fan<Registers> &fan) { reads = 0; return fan.update([this](uint32_t us) { waited += us; }); }

    void setTemperature(Temperature t) { setMonitor(1 << 10 | static_cast<uint32_t>((450'000 - t) / 550)); }
    void setMonitor(uint32_t value) { temperatures = { value }; }
    void setRotation(uint32_t rpm) { values[pwm][0x3c] = rpm; }

    /// The part of the time, in thousandths, that the fan sees as "on"; -1 if the registers do not make a signal.
    int duty()
    {
        auto &p = taken;
        const uint32_t control = values[pin][4], off = values[pad][0] & 1 << 7;
        if (off || (control >> 14 & 3) == 2 || ((control >> 14 & 3) == 0 && (control & 0x1f) != 0)) {
            return (values[pad][0] & 0xc) == 4 ? 1000 : -1;                                 // nobody drives the pin: pulled down is full speed
        }
        if ((control >> 12 & 3) >= 2) {
            return (control >> 12 & 3) == 2 ? 1000 : 0;                                     // held low, or high
        }
        const bool runs = (p[0x00] & 1 << 3) && (p[0x44] & 0xf) == 9 && p[0x48] > 0;        // enabled; inverted, trailing edge
        return runs && !stuck && (control & 0x1f) == 0 ? std::min(1000, static_cast<int>(1000ull * p[0x50] / p[0x48])) : -1;
    }
};

} // namespace

@interface FanTests : XCTestCase
@end

@implementation FanTests

// MARK: - The speeds

- (void)testTheCurveOnlyRisesAndNeverStops
{
    XCTAssertEqual(FanControl::kSteps[0].speed, 64u);
    for (unsigned i = 1; i < FanControl::kStepCount; i++) {
        XCTAssertGreaterThan(FanControl::kSteps[i].from, FanControl::kSteps[i - 1].from);
        XCTAssertGreaterThan(FanControl::kSteps[i].speed, FanControl::kSteps[i - 1].speed);
        // Otherwise a step would end below where the one before it began.
        XCTAssertGreaterThan(FanControl::kSteps[i].from - FanControl::kHysteresis, FanControl::kSteps[i - 1].from);
    }
    XCTAssertEqual(FanControl::kSteps[FanControl::kStepCount - 1].speed, FanControl::kFull);
    XCTAssertLessThanOrEqual(FanControl::kSteps[FanControl::kStepCount - 1].from, 80'000);
}

- (void)testEveryStepUpAndDown
{
    const struct { Temperature up, down; uint32_t below, above; } edges[] = {
        { 50'000, 45'000, 64, 102 }, { 57'000, 52'000, 102, 153 }, { 64'000, 59'000, 153, 204 }, { 70'000, 65'000, 204, 255 },
    };
    XCTAssertEqual(sizeof(edges) / sizeof(edges[0]), FanControl::kStepCount - 1);
    FanControl control;
    for (const auto &edge : edges) {
        XCTAssertEqual(at(control, edge.up - 1), edge.below);
        XCTAssertEqual(at(control, edge.up), edge.above);
        XCTAssertEqual(at(control, edge.up - 1), edge.above, @"no hysteresis");
        XCTAssertEqual(at(control, edge.down), edge.above);
        XCTAssertEqual(at(control, edge.down - 1), edge.below);
        XCTAssertEqual(at(control, edge.up - 1), edge.below, @"no hysteresis on the way up");
        XCTAssertEqual(at(control, edge.up), edge.above);
    }
    for (unsigned i = FanControl::kStepCount - 1; i-- > 0;) {
        XCTAssertEqual(at(control, edges[i].down), edges[i].above);
        XCTAssertEqual(at(control, edges[i].down - 1), edges[i].below);
    }
}

- (void)testJumpsOverSeveralSteps
{
    FanControl control;
    XCTAssertEqual(at(control, 40'000), 64u);
    XCTAssertEqual(at(control, 90'000), 255u);
    XCTAssertEqual(at(control, 55'000), 153u);
    XCTAssertEqual(at(control, 20'000), 64u);
}

- (void)testIsNeverSlowerThanASimpleCurve
{
    FanControl control;
    SimpleCurve simple;
    uint32_t random = 1;
    Temperature temperature = 45'000;
    for (int i = 0; i < 200'000; i++) {
        random = random * 1103515245 + 12345;
        temperature = std::clamp(temperature + static_cast<Temperature>(random >> 16) % 6001 - 3000, 20'000, 95'000);
        const uint32_t before = simple.update(temperature), now = control.update(temperature, kRunning);
        XCTAssertGreaterThanOrEqual(now, before, @"at %d", temperature);
        if (now < before) {
            return;
        }
    }
}

// MARK: - Faults

- (void)testEveryFaultMeansFullSpeedAtOnceAndForAWhile
{
    const struct { Temperature temperature; uint32_t rpm; Fault fault; } cases[] = {
        { kNoTemperature, kRunning, Fault::noTemperature }, { -1, kRunning, Fault::badTemperature }, { -112'650, kRunning, Fault::badTemperature },
        { 125'001, kRunning, Fault::badTemperature },       { 450'000, kRunning, Fault::badTemperature }, { INT32_MAX, kRunning, Fault::badTemperature },
        { 45'000, 0, Fault::noRotation },                   { 45'000, 20'001, Fault::badRotation },   { 45'000, UINT32_MAX, Fault::badRotation },
        { kNoTemperature, 0, Fault::noTemperature },
    };
    for (const auto &c : cases) {
        FanControl control;
        XCTAssertEqual(control.update(40'000, kRunning), 64u);
        XCTAssertTrue(control.fault() == Fault::none);
        for (int i = 0; i < 100; i++) {
            XCTAssertEqual(control.update(c.temperature, c.rpm), 255u);
            XCTAssertTrue(control.fault() == c.fault, @"%s", FanControl::describe(control.fault()));
        }
        for (unsigned i = 0; i < FanControl::kRecovery; i++) {
            XCTAssertEqual(control.update(40'000, kRunning), 255u, @"slower after %u good updates", i);
            XCTAssertTrue(control.fault() == Fault::none);
        }
        XCTAssertEqual(control.update(40'000, kRunning), 64u);
    }
}

/// It is known from the first look on that says anything of a fan, and one that has turned once is there for good.
- (void)testWhetherThereIsAFan
{
    using Presence = FanControl::Presence;
    FanControl nobody;
    XCTAssert(nobody.presence() == Presence::unknown);
    nobody.update(45'000, FanControl::kFastest + 1);            // a dead link says nothing of a fan
    XCTAssert(nobody.presence() == Presence::unknown);
    nobody.update(45'000, 0);
    XCTAssert(nobody.presence() == Presence::no);
    nobody.update(45'000, FanControl::kFastest + 1);
    XCTAssert(nobody.presence() == Presence::no);
    nobody.update(45'000, FanControl::kFastest);                // plugged in, or started late
    XCTAssert(nobody.presence() == Presence::yes);

    FanControl fails;
    fails.update(kNoTemperature, 1);                            // the temperature has no say in it
    XCTAssert(fails.presence() == Presence::yes);
    for (uint32_t rpm : { 0u, FanControl::kFastest + 1, 0u }) {
        fails.update(45'000, rpm);
        XCTAssert(fails.presence() == Presence::yes, @"%u", rpm);
    }
    FanControl hot;
    hot.update(kNoTemperature, 0);
    XCTAssert(hot.presence() == Presence::no);
    XCTAssert(int(Fault::none) == 0 && int(Fault::noTemperature) == 1 && int(Fault::badTemperature) == 2 && int(Fault::noRotation) == 3 && int(Fault::badRotation) == 4, "others read them");
}

- (void)testAFaultDuringTheRecoveryStartsItAgain
{
    FanControl control;
    control.update(40'000, 0);
    for (unsigned i = 0; i + 1 < FanControl::kRecovery; i++) {
        control.update(40'000, kRunning);
    }
    control.update(kNoTemperature, kRunning);
    for (unsigned i = 0; i < FanControl::kRecovery; i++) {
        XCTAssertEqual(control.update(40'000, kRunning), 255u);
    }
    XCTAssertEqual(control.update(40'000, kRunning), 64u);
}

- (void)testFollowsTheTemperatureDuringTheRecovery
{
    FanControl control;
    control.update(kNoTemperature, kRunning);
    for (unsigned i = 0; i < FanControl::kRecovery; i++) {
        control.update(58'000, kRunning);
    }
    XCTAssertEqual(control.update(58'000, kRunning), 153u);
}

- (void)testNoInputMakesTheFanSlowerThanItsLeastSpeed
{
    FanControl control;
    for (int64_t t = INT32_MIN; t <= INT32_MAX; t += 999'983) {
        XCTAssertGreaterThanOrEqual(control.update(static_cast<Temperature>(t), kRunning), 64u);
    }
}

// MARK: - An app's curve

using Curve = FanControl::Curve;

- (void)testAnAppsCurveMakesTheFanFasterStepByStep
{
    const Curve curve = { 3, { { 0, 80 }, { 40'000, 120 }, { 48'000, 200 } } };
    FanControl control;
    XCTAssertEqual(at(control, 30'000), 64u);
    XCTAssertTrue(control.setCurve(&curve));
    XCTAssertEqual(at(control, 30'000), 80u);
    XCTAssertEqual(at(control, 39'999), 80u);
    XCTAssertEqual(at(control, 40'000), 120u);
    XCTAssertEqual(at(control, 35'000), 120u, @"no hysteresis");
    XCTAssertTrue(control.setCurve(&curve));
    XCTAssertEqual(at(control, 35'000), 120u, @"the same curve again has begun anew");
    XCTAssertEqual(at(control, 34'999), 80u);
    XCTAssertEqual(at(control, 48'000), 200u);
    XCTAssertEqual(at(control, 63'000), 200u);
    XCTAssertEqual(at(control, 74'999), 200u, @"ours is higher, and the lowest is not yet");
    XCTAssertEqual(at(control, 75'000), 255u);
    XCTAssertEqual(at(control, 44'000), 200u);
    XCTAssertTrue(control.setCurve(nullptr));
    XCTAssertEqual(at(control, 44'000), 64u);
    XCTAssertFalse(control.hasCurve());
}

- (void)testAnotherCurveBeginsAtItsFirstStep
{
    const Curve one = { 2, { { 0, 80 }, { 40'000, 200 } } }, other = { 2, { { 0, 80 }, { 40'000, 201 } } }, third = { 2, { { 0, 80 }, { 39'000, 201 } } };
    FanControl control;
    control.setCurve(&one);
    XCTAssertEqual(at(control, 41'000), 200u);
    control.setCurve(&other);
    XCTAssertEqual(at(control, 38'000), 80u);
    XCTAssertEqual(at(control, 41'000), 201u);
    control.setCurve(&third);
    XCTAssertEqual(at(control, 38'000), 80u);
    // The same steps and one more
    const Curve longer = { 3, { { 0, 80 }, { 39'000, 201 }, { 45'000, 230 } } };
    control.setCurve(&longer);
    XCTAssertEqual(at(control, 46'000), 230u);
    control.setCurve(&third);
    XCTAssertEqual(at(control, 46'000), 201u);
}

- (void)testWhichCurvesAreValid
{
    const Curve good = { 3, { { 0, 64 }, { 5'001, 64 }, { 85'000, 255 } } };
    const Curve most = { 8, { { 0, 64 }, { 10'000, 70 }, { 20'000, 80 }, { 30'000, 90 }, { 40'000, 100 }, { 50'000, 110 }, { 60'000, 120 }, { 70'000, 255 } } };
    const Curve one = { 1, { { 0, 255 } } };
    XCTAssertTrue(FanControl::isValid(good) && FanControl::isValid(most) && FanControl::isValid(one));
    const struct { const char *what; std::function<void(Curve &)> change; } bad[] = {
        { "no step", [](Curve &c) { c.count = 0; } },
        { "nothing at all", [](Curve &c) { c = {}; } },
        { "one step fewer, and its place is not empty", [](Curve &c) { c.count = 2; } },
        { "a step too many", [](Curve &c) { c.count = 4; } },
        { "more than there is room for", [&](Curve &c) { c = most; c.count = 9; } },
        { "a huge count", [&](Curve &c) { c = most; c.count = UINT32_MAX; } },
        { "a temperature after the last", [](Curve &c) { c.steps[3].from = 1; } },
        { "a speed in the last place", [](Curve &c) { c.steps[7].speed = 1; } },
        { "does not begin at 0", [](Curve &c) { c.steps[0].from = 1; } },
        { "begins below 0", [](Curve &c) { c.steps[0].from = -1; } },
        { "too slow", [](Curve &c) { c.steps[0].speed = 63; } },
        { "standing still", [](Curve &c) { c.steps[0].speed = 0; } },
        { "faster than full", [](Curve &c) { c.steps[2].speed = 256; } },
        { "wraps in the register", [](Curve &c) { c.steps[2].speed = 2'147'484; } },
        { "the largest number", [](Curve &c) { c.steps[2].speed = UINT32_MAX; } },
        { "as near as the hysteresis", [](Curve &c) { c.steps[1].from = 5'000; } },
        { "the same place", [](Curve &c) { c.steps[1].from = 0; } },
        { "backwards", [](Curve &c) { c.steps[1].from = INT32_MIN; } },
        { "so far backwards that the difference wraps", [](Curve &c) { c.steps[2].from = INT32_MIN; } },
        { "too late", [](Curve &c) { c.steps[2].from = 85'001; } },
        { "far too late", [](Curve &c) { c.steps[2].from = INT32_MAX; } },
        { "slower when it is warmer", [](Curve &c) { c.steps[1].speed = 200; c.steps[2].speed = 199; } },
    };
    for (const auto &b : bad) {
        Curve curve = good;
        b.change(curve);
        XCTAssertFalse(FanControl::isValid(curve), @"%s", b.what);
        FanControl control;
        XCTAssertTrue(control.setCurve(&one));
        XCTAssertEqual(at(control, 30'000), 255u);
        XCTAssertFalse(control.setCurve(&curve), @"%s", b.what);
        XCTAssertFalse(control.hasCurve(), @"%s", b.what);
        XCTAssertEqual(at(control, 30'000), 64u, @"an older curve stays: %s", b.what);
    }
}

/// It is a curve that an app may set, and nowhere faster than our own.
- (void)testTheLowestCurve
{
    Curve lowest = { FanControl::kLowestCount, {} };
    std::copy(std::begin(FanControl::kLowest), std::end(FanControl::kLowest), lowest.steps);
    XCTAssertTrue(FanControl::isValid(lowest));
    const struct { Temperature up, down; uint32_t below, above; } edges[] = { { 50'000, 45'000, 64, 77 }, { 60'000, 55'000, 77, 128 }, { 67'500, 62'500, 128, 179 }, { 75'000, 70'000, 179, 255 } };
    const Curve least = { 1, { { 0, 64 } } };
    for (const Curve &curve : { least, lowest }) {              // an app that asks for too little, and one that asks for just this
        FanControl control;
        control.setCurve(&curve);
        for (const auto &edge : edges) {
            XCTAssertEqual(at(control, edge.up - 1), edge.below);
            XCTAssertEqual(at(control, edge.up), edge.above);
            XCTAssertEqual(at(control, edge.down), edge.above);
            XCTAssertEqual(at(control, edge.down - 1), edge.below);
        }
    }
    FanControl own, app;
    app.setCurve(&least);
    for (Temperature t = 20'000; t <= 95'000; t += 100) { XCTAssertLessThanOrEqual(at(app, t), at(own, t), @"%d", t); }
    for (Temperature t = 95'000; t >= 20'000; t -= 100) { XCTAssertLessThanOrEqual(at(app, t), at(own, t), @"%d", t); }
}

/// Without an app all is as it was, also right after one: the driver's own step went on meanwhile.
- (void)testAfterAnAppsCurveOurOwnIsWhereItWouldBe
{
    const Curve least = { 1, { { 0, 64 } } };
    FanControl control;
    XCTAssertEqual(at(control, 58'000), 153u);
    control.setCurve(&least);
    XCTAssertEqual(at(control, 58'000), 77u);
    XCTAssertEqual(at(control, 53'000), 77u);
    control.setCurve(nullptr);
    XCTAssertEqual(at(control, 53'000), 153u, @"the step from 57 ends at 52");
    XCTAssertFalse(control.stalled());
}

/// The rule that all of it rests on: beside a driver whose app asks for as little as it can, at the same readings, never slower.
- (void)testNoCurveMakesTheFanSlowerThanTheLowest
{
    uint32_t random = 7;
    const auto dice = [&](uint32_t most) { random = random * 1103515245 + 12345; return (random >> 8) % most; };
    const Curve least = { 1, { { 0, 64 } } };
    FanControl with, without, lowest;
    Temperature temperature = 45'000;
    unsigned faster = 0, slower = 0, set = 0, taken = 0, stalls = 0;
    for (int i = 0; i < 400'000; i++) {
        if (dice(20) == 0) {
            Curve curve = {};
            curve.count = dice(10);                             // 0 and 9 are not allowed
            Temperature from = 0;
            uint32_t speed = 60 + dice(80);
            for (unsigned k = 0; k < std::min(curve.count, FanControl::kMostSteps); k++) {
                curve.steps[k] = { from, speed };
                from += 4'900 + static_cast<Temperature>(dice(12'000));
                speed = std::min(speed + dice(60), 256u);
            }
            set++;
            taken += with.setCurve(&curve);
        } else if (dice(100) == 0) {
            with.setCurve(nullptr);
        }
        temperature = std::clamp(temperature + static_cast<Temperature>(dice(6001)) - 3000, 20'000, 95'000);
        const bool blind = dice(400) == 0, still = dice(400) == 0;
        const Temperature seen = blind ? kNoTemperature : temperature;
        const uint32_t a = with.update(seen, still ? 0 : kRunning), b = without.update(seen, still ? 0 : kRunning);
        lowest.setCurve(&least);
        const uint32_t c = lowest.update(seen, still ? 0 : kRunning);
        if (a < c || a > 255) {
            XCTFail(@"%u instead of %u at %d", a, c, temperature);
            return;
        }
        faster += a > b;
        slower += a < b;
        stalls += with.stalled();
        if (blind || still) {
            XCTAssertEqual(a, 255u);
        }
        if (!with.hasCurve()) {
            XCTAssertEqual(a, b, @"what the app left behind");
        }
    }
    XCTAssertGreaterThan(faster, 10'000u);                      // or this has tried nothing
    XCTAssertGreaterThan(slower, 10'000u);
    XCTAssertGreaterThan(taken, 1'000u);
    XCTAssertGreaterThan(set - taken, 1'000u);
    XCTAssertGreaterThan(stalls, 100u);
}

- (void)testACurveDoesNotShortenTheFullSpeedAfterAFault
{
    const Curve curve = { 1, { { 0, 100 } } };
    FanControl control;
    control.update(kNoTemperature, kRunning);
    for (unsigned i = 0; i < FanControl::kRecovery; i++) {
        control.setCurve(i % 2 ? &curve : nullptr);
        XCTAssertEqual(at(control, 40'000), 255u, @"after %u", i);
    }
    control.setCurve(&curve);
    XCTAssertEqual(at(control, 40'000), 100u);
    control.update(kNoTemperature, kRunning);                   // the sensor's fault is not the curve's
    XCTAssertTrue(control.hasCurve() && !control.stalled());
}

- (void)testACurveWithWhichTheFanStandsStillIsGivenUp
{
    const Curve faster = { 1, { { 0, 100 } } }, slower = { 1, { { 0, 64 } } };
    FanControl control;
    control.setCurve(&faster);
    XCTAssertEqual(at(control, 40'000), 100u);
    XCTAssertEqual(control.update(40'000, 0), 255u);
    XCTAssertTrue(control.stalled() && !control.hasCurve());
    for (unsigned i = 0; i < FanControl::kRecovery; i++) {
        XCTAssertEqual(at(control, 40'000), 255u);
    }
    XCTAssertEqual(at(control, 40'000), 64u);
    XCTAssertTrue(control.stalled(), @"the app has to see it, whenever it looks");
    control.setCurve(&faster);
    XCTAssertFalse(control.stalled());
    XCTAssertEqual(at(control, 40'000), 100u);
    // At our own speed it is not the curve's doing
    control.setCurve(&slower);
    XCTAssertEqual(at(control, 40'000), 64u);
    control.update(40'000, 0);
    XCTAssertTrue(control.hasCurve() && !control.stalled());
    // At a slower one it is
    for (unsigned i = 0; i <= FanControl::kRecovery; i++) {
        at(control, 58'000);
    }
    XCTAssertEqual(at(control, 58'000), 77u);
    XCTAssertEqual(control.update(58'000, 0), 255u);
    XCTAssertTrue(control.stalled() && !control.hasCurve());
    for (unsigned i = 0; i < FanControl::kRecovery; i++) {
        XCTAssertEqual(at(control, 58'000), 255u);
    }
    XCTAssertEqual(at(control, 58'000), 153u);
    XCTAssertEqual(at(control, 40'000), 64u);
    // Nor at the full speed after a fault, which the curve has not asked for
    control.setCurve(&faster);
    for (unsigned i = 0; i <= FanControl::kRecovery; i++) {
        at(control, 40'000);
    }
    XCTAssertEqual(at(control, 40'000), 100u);
    control.update(kNoTemperature, kRunning);
    control.update(40'000, 0);
    XCTAssertTrue(control.hasCurve() && !control.stalled());
}

- (void)testACurveReachesTheRegistersAndNotPastAHalt
{
    const Curve curve = { 1, { { 0, 128 } } };
    Board board;
    auto fan = board.fan();
    fan.start();
    board.update(fan);
    XCTAssertTrue(fan.setCurve(&curve));
    XCTAssertEqual(board.duty(), kSlow, @"it waits for the update");
    auto state = board.update(fan);
    XCTAssertTrue(state.speed == 128 && state.hasCurve && !state.stalled);
    XCTAssertEqual(board.values[Board::pwm][0x50], 1004u);
    board.setRotation(0);
    state = board.update(fan);
    XCTAssertTrue(state.speed == 255 && !state.hasCurve && state.stalled);
    board.setRotation(kRunning);
    fan.holdFullSpeed();
    XCTAssertTrue(fan.setCurve(&curve));
    for (int i = 0; i < 20; i++) {
        XCTAssertEqual(board.update(fan).speed, 255u);
        XCTAssertEqual(board.duty(), 1000);
    }
}

// MARK: - Quiet

- (void)testQuietIsTheLowestCurveWhateverElseIsAskedFor
{
    const Curve curves[] = { { 0, {} }, { 1, { { 0, 200 } } }, { 1, { { 0, 64 } } }, { 2, { { 0, 80 }, { 40'000, 120 } } } };
    for (const Curve &curve : curves) {
        FanControl loud, quiet, lowest;
        const Curve least = { 1, { { 0, 64 } } };
        XCTAssertTrue(lowest.setCurve(&least));
        if (curve.count > 0) {
            XCTAssertTrue(loud.setCurve(&curve) && quiet.setCurve(&curve));
        }
        std::mt19937 random(5);
        Temperature t = 45'000;
        for (int i = 0; i < 20'000; i++) {
            t = std::clamp<Temperature>(t + static_cast<int>(random() % 6'001) - 3'000, 0, 90'000);
            const bool wish = random() % 8 != 0;
            const uint32_t without = loud.update(t, kRunning), with = quiet.update(t, kRunning, wish), least = lowest.update(t, kRunning);
            XCTAssertEqual(with, wish ? least : without, @"at %d", t);
            XCTAssertLessThanOrEqual(with, without);
            XCTAssertEqual(quiet.isQuiet(), wish);
        }
        XCTAssertEqual(at(quiet, 45'000), at(loud, 45'000));
        XCTAssertEqual(quiet.hasCurve(), curve.count > 0, @"a wish takes no app's curve away");
    }
    FanControl control;
    XCTAssertEqual(control.update(76'000, kRunning, true), 255u, @"full speed from 75 degrees");
}

- (void)testAWishEndsByItselfOrWhenItIsTakenBack
{
    QuietWish wish;
    XCTAssertFalse(wish.update());
    const auto lasts = [&] { unsigned n = 0; while (n < 1'000 && wish.update()) { n++; } return n; };
    wish.ask(true);
    XCTAssertEqual(lasts(), 60u, @"two minutes of updates");
    XCTAssertFalse(wish.update());
    wish.ask(true);
    for (int i = 0; i < 59; i++) {
        XCTAssertTrue(wish.update());
    }
    wish.ask(true);
    XCTAssertEqual(lasts(), 60u, @"from the last one on");
    wish.ask(true);
    XCTAssertTrue(wish.update());
    wish.ask(false);
    XCTAssertFalse(wish.update());
    XCTAssertFalse(wish.update());
    wish.ask(true), wish.ask(false);
    XCTAssertFalse(wish.update());
    wish.ask(false), wish.ask(true);
    XCTAssertEqual(lasts(), 60u, @"the last one counts");
}

- (void)testAFaultIsLouderThanAWish
{
    const struct { Temperature t; uint32_t rpm; } faults[] = { { kNoTemperature, kRunning }, { 126'000, kRunning }, { 40'000, 0 }, { 40'000, 30'000 } };
    for (const auto &fault : faults) {
        FanControl control;
        XCTAssertEqual(control.update(40'000, kRunning, true), 64u);
        XCTAssertEqual(control.update(fault.t, fault.rpm, true), 255u);
        XCTAssertTrue(control.isQuiet(), @"64 is our own speed at 40 degrees, so the fan did not stand still for the wish");
        for (unsigned i = 0; i < FanControl::kRecovery; i++) {
            XCTAssertEqual(control.update(40'000, kRunning, true), 255u);
        }
        XCTAssertEqual(control.update(52'000, kRunning, true), 77u);
    }
}

- (void)testAFanThatStandsStillForAWishEndsAllWishes
{
    const Curve app = { 1, { { 0, 200 } } }, same = { 1, { { 0, 64 } } };
    const auto recover = [&](FanControl &control, Temperature t) {
        for (unsigned i = 0; i < FanControl::kRecovery; i++) {
            XCTAssertEqual(control.update(t, kRunning, true), 255u);
        }
    };
    FanControl control;
    control.setCurve(&app);
    XCTAssertEqual(control.update(52'000, kRunning, true), 77u);
    XCTAssertFalse(control.quietEnded());
    XCTAssertEqual(control.update(52'000, 0, true), 255u);
    XCTAssertTrue(control.quietEnded() && !control.isQuiet());
    XCTAssertTrue(control.hasCurve() && !control.stalled(), @"the app's curve had no part in it");
    recover(control, 52'000);
    XCTAssertEqual(control.update(52'000, kRunning, true), 200u);
    control.setCurve(nullptr);
    XCTAssertEqual(control.update(52'000, kRunning, true), 102u);
    XCTAssertFalse(control.isQuiet());
    control.update(kNoTemperature, kRunning, true);
    recover(control, 52'000);
    XCTAssertEqual(control.update(52'000, kRunning, true), 102u, @"another fault does not bring them back");

    // The app's curve asks for the same speed: then it is that one's doing, as without a wish
    FanControl other;
    other.setCurve(&same);
    XCTAssertEqual(other.update(52'000, kRunning, true), 77u);
    other.update(52'000, 0, true);
    XCTAssertTrue(other.stalled() && !other.hasCurve() && !other.quietEnded());
    recover(other, 52'000);
    XCTAssertEqual(other.update(52'000, kRunning, true), 77u, @"now it is the wish");
    other.update(52'000, 0, true);
    XCTAssertTrue(other.quietEnded());

    // At the full speed after a fault it is nobody's
    FanControl third;
    third.update(52'000, kRunning, true);
    third.update(kNoTemperature, kRunning, true);
    third.update(52'000, 0, true);
    XCTAssertFalse(third.quietEnded());
    recover(third, 52'000);
    XCTAssertEqual(third.update(52'000, kRunning, true), 77u);
    XCTAssertEqual(third.update(52'000, kRunning, false), 102u);
}

- (void)testAFanThatComesToAStandstillSomeSecondsAfterAWish
{
    // It has turned on for a while: until the fifth update after the last slower speed it is the wish's doing, and never the app's
    const Curve app = { 1, { { 0, 200 } } };
    for (const bool hasApp : { false, true }) {
        for (unsigned later = 0; later < 10; later++) {
            FanControl control;
            control.setCurve(hasApp ? &app : nullptr);
            XCTAssertEqual(control.update(52'000, kRunning, true), 77u);
            for (unsigned i = 0; i < later; i++) {
                XCTAssertEqual(control.update(52'000, kRunning, false), hasApp ? 200u : 102u);
            }
            XCTAssertEqual(control.update(52'000, 0, false), 255u);
            XCTAssertEqual(control.quietEnded(), later < 5, @"%u", later);
            XCTAssertEqual(control.stalled(), hasApp && later >= 5, @"%u", later);
            XCTAssertEqual(control.hasCurve(), hasApp && later < 5);
        }
    }
    // Short wishes again and again end with the first standstill
    FanControl control;
    QuietWish wish;
    unsigned stills = 0, coasting = 0;
    for (unsigned i = 0; i < 1'800; i++) {
        if (i % 30 == 5) {
            wish.ask(true);
        } else if (i % 30 == 6) {
            wish.ask(false);
        }
        const uint32_t rpm = coasting == 1 ? 0 : kRunning;
        coasting -= coasting > 0;
        stills += rpm == 0;
        if (control.update(52'000, rpm, wish.update()) == 77) {
            coasting = 3;
        }
    }
    XCTAssertEqual(stills, 1u);
}

- (void)testAStandstillAtAnotherSpeedThanWasAskedForIsNobodys
{
    const Curve app = { 1, { { 0, 200 } } };
    FanControl quiet, curve;
    quiet.update(52'000, kRunning, true);
    XCTAssertEqual(quiet.update(52'000, 0, true, false), 255u);
    XCTAssertFalse(quiet.quietEnded());
    curve.setCurve(&app);
    curve.update(52'000, kRunning);
    XCTAssertEqual(curve.update(52'000, 0, false, false), 255u);
    XCTAssertTrue(curve.hasCurve() && !curve.stalled());

    // In the registers: something had switched the fan off, or it was held at full speed
    Board board;
    board.setTemperature(52'000);
    auto fan = board.fan();
    fan.start();
    board.update(fan);
    fan.askQuiet(true);
    XCTAssertEqual(board.update(fan).speed, 77u);
    board.values[Board::pin][4] = 0x9f;
    board.setRotation(0);
    auto state = board.update(fan);
    XCTAssertTrue(state.restarted && state.speed == 255 && !state.quietEnded && state.quiet);
    board.setRotation(kRunning);
    for (unsigned i = 0; i < FanControl::kRecovery; i++) {
        XCTAssertEqual(board.update(fan).speed, 255u);
    }
    XCTAssertEqual(board.update(fan).speed, 77u);
    fan.holdFullSpeed();
    board.setRotation(0);
    state = board.update(fan);
    XCTAssertFalse(state.quietEnded);
    // And when it has obeyed, it is the wish's
    Board other;
    other.setTemperature(52'000);
    auto obeys = other.fan();
    obeys.start();
    other.update(obeys);
    obeys.askQuiet(true);
    other.update(obeys);
    other.setRotation(0);
    XCTAssertTrue(other.update(obeys).quietEnded);
}

- (void)testAWishReachesTheRegistersAndNotPastAHalt
{
    Board board;
    board.setTemperature(52'000);
    auto fan = board.fan();
    fan.start();
    XCTAssertEqual(board.update(fan).speed, 102u);
    fan.askQuiet(true);
    XCTAssertEqual(board.duty(), 400, @"it waits for the update");
    auto state = board.update(fan);
    XCTAssertTrue(state.quiet && !state.quietEnded && state.speed == 77);
    XCTAssertEqual(board.values[Board::pwm][0x50], 604u);
    for (int i = 0; i < 59; i++) {
        XCTAssertEqual(board.update(fan).speed, 77u);
    }
    state = board.update(fan);
    XCTAssertTrue(!state.quiet && state.speed == 102);
    fan.askQuiet(true);
    XCTAssertEqual(board.update(fan).speed, 77u);
    fan.askQuiet(false);
    XCTAssertEqual(board.update(fan).speed, 102u);
    fan.holdFullSpeed();
    fan.askQuiet(true);
    for (int i = 0; i < 20; i++) {
        XCTAssertEqual(board.update(fan).speed, 255u);
        XCTAssertEqual(board.duty(), 1000);
    }
}

- (void)testWishesFromManyThreads
{
    QuietWish wish;
    std::atomic<bool> ends { false };
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; i++) {
        threads.emplace_back([&, i] {
            for (int n = 0; n < 200'000; n++) {
                wish.ask((n + i) % 2 == 0);
            }
        });
    }
    std::thread updates([&] { while (!ends) { wish.update(); } });
    for (auto &thread : threads) {
        thread.join();
    }
    wish.ask(false);
    ends = true;
    updates.join();
    XCTAssertFalse(wish.update());
    wish.ask(true);
    XCTAssertTrue(wish.update());
}

// MARK: - Whose curve

- (void)testTheLastOneThatIsSetCountsAndEndsWithItsConnection
{
    const FanCurve one = { 1, 0, { { 0, 100 } } }, other = { 2, 0, { { 0, 80 }, { 40'000, 120 } } };
    CurveHolder curves;
    CurveHolder::Client a = {}, b = {};
    FanLook look;
    XCTAssertTrue(curves.open(a, "a") && curves.open(b, "b"));
    XCTAssertTrue(curves.curve() == nullptr);
    XCTAssertTrue(curves.set(a, one) == CurveHolder::Result::ok);
    XCTAssertEqual(curves.curve()->steps[0].speed, 100u);
    curves.look(a, look);
    XCTAssertTrue(look.state == kFanMine && memcmp(&look.set, &one, sizeof(one)) == 0);
    curves.look(b, look);
    XCTAssertEqual(look.state, (uint32_t)kFanOther);
    uint64_t number = curves.number();
    XCTAssertTrue(curves.set(b, other) == CurveHolder::Result::ok);
    XCTAssertNotEqual(curves.number(), number);
    XCTAssertTrue(curves.curve()->count == 2 && curves.curve()->steps[1].from == 40'000 && curves.curve()->steps[1].speed == 120);
    // Whatever the loser does now changes nothing for the winner
    number = curves.number();
    const FanCurve bad = { 1, 0, { { 0, 63 } } }, reserved = { 1, 1, { { 0, 100 } } };
    XCTAssertTrue(curves.set(a, bad) == CurveHolder::Result::bad);
    curves.reset(a);
    curves.close(a);
    XCTAssertTrue(curves.set(a, one) == CurveHolder::Result::closed, @"a call that was under way");
    XCTAssertEqual(curves.number(), number);
    curves.look(b, look);
    XCTAssertTrue(look.state == kFanMine && memcmp(&look.set, &other, sizeof(other)) == 0);
    // The winner's own bad call, reset and close do
    XCTAssertTrue(curves.set(b, reserved) == CurveHolder::Result::bad);
    XCTAssertTrue(curves.curve() == nullptr && curves.number() != number);
    curves.look(b, look);
    const FanCurve none = {};
    XCTAssertTrue(look.state == kFanNobody && memcmp(&look.set, &none, sizeof(none)) == 0);
    curves.set(b, other);
    curves.reset(b);
    XCTAssertTrue(curves.curve() == nullptr);
    curves.set(b, other);
    number = curves.number();
    curves.close(b);
    XCTAssertTrue(curves.curve() == nullptr && curves.number() != number);
    curves.close(b);
}

- (void)testAStalledCurveIsToldUntilTheNextOne
{
    const FanCurve one = { 1, 0, { { 0, 100 } } };
    CurveHolder curves;
    CurveHolder::Client a = {}, b = {};
    FanLook look;
    curves.open(a, "a");
    curves.open(b, "b");
    curves.stalled(curves.number());
    curves.look(a, look);
    XCTAssertEqual(look.state, (uint32_t)kFanNobody, @"nobody had one");
    curves.set(a, one);
    const uint64_t old = curves.number();
    curves.set(b, one);
    curves.stalled(old);
    XCTAssertTrue(curves.curve() != nullptr, @"this one has not been tried yet");
    curves.stalled(curves.number());
    XCTAssertTrue(curves.curve() == nullptr);
    curves.close(b);
    curves.look(a, look);
    XCTAssertEqual(look.state, (uint32_t)kFanStalled);
    curves.set(a, one);
    curves.reset(a);
    curves.look(a, look);
    XCTAssertEqual(look.state, (uint32_t)kFanNobody);
}

- (void)testShowsTheDriversOwnCurve
{
    CurveHolder curves;
    CurveHolder::Client a = {};
    curves.open(a, "a");
    FanLook look;
    memset(&look, 0xff, sizeof(look));
    curves.look(a, look);
    const FanCurve own = { 5, 0, { { 0, 64 }, { 50'000, 102 }, { 57'000, 153 }, { 64'000, 204 }, { 70'000, 255 } } };
    XCTAssertTrue(memcmp(&look.own, &own, sizeof(own)) == 0);
    const FanCurve lowest = { 5, 0, { { 0, 64 }, { 50'000, 77 }, { 60'000, 128 }, { 67'500, 179 }, { 75'000, 255 } } };
    XCTAssertTrue(memcmp(&look.lowest, &lowest, sizeof(lowest)) == 0);
    XCTAssertTrue(curves.set(a, look.lowest) == CurveHolder::Result::ok);
    XCTAssertEqual(look.hysteresis, 5'000);
    XCTAssertTrue(curves.set(a, look.own) == CurveHolder::Result::ok, @"what an app reads it may set");
}

- (void)testHowManyConnections
{
    CurveHolder curves;
    CurveHolder::Client clients[9] = {};
    const char *tasks[] = { "a", "b", "c", "d", "e" };
    XCTAssertTrue(curves.open(clients[0], tasks[0]) && curves.open(clients[1], tasks[0]));
    XCTAssertFalse(curves.hasPlace(tasks[0]));
    XCTAssertFalse(curves.open(clients[2], tasks[0]));
    XCTAssertFalse(clients[2].open);
    for (int i = 2; i < 8; i++) {
        XCTAssertTrue(curves.open(clients[i], tasks[i / 2]));
    }
    XCTAssertFalse(curves.open(clients[8], tasks[4]));
    curves.close(clients[8]);                                   // as one that did not start is closed too
    XCTAssertFalse(curves.hasPlace(tasks[4]));
    curves.close(clients[3]);
    XCTAssertTrue(curves.open(clients[8], tasks[4]));
    XCTAssertFalse(curves.open(clients[3], tasks[1]));
}

// MARK: - The registers

- (void)testStartsAtFullSpeedWithThePinLast
{
    Board board;
    auto fan = board.fan();
    // As bad as the firmware could leave it: inverted, and no duty. Connected like this, the fan would stand still.
    board.values[Board::pwm][0x00] = 1 << 3;
    board.values[Board::pwm][0x44] = 0x109;
    board.values[Board::pwm][0x48] = 2000;
    board.beforeWrite = [&] { XCTAssertNotEqual(board.duty(), 0); };
    XCTAssertTrue(fan.start());
    XCTAssertEqual(board.duty(), 1000);
    XCTAssertEqual(board.writes.back().block, Board::pin);
    XCTAssertEqual(board.values[Board::pwm][0x48], 1999u);                 // 25 kHz
    XCTAssertEqual(board.values[Board::pwm][0x44], 0x109u);
    XCTAssertEqual(board.values[Board::pad][0], 0x16u);
    XCTAssertEqual(board.values[Board::pin][4], 0x80u);
}

- (void)testSetsTheSpeedInTheRegisters
{
    Board board;
    auto fan = board.fan();
    fan.start();
    auto state = board.update(fan);
    XCTAssertEqualWithAccuracy(state.temperature, 45'000, 550);
    XCTAssertEqual(state.rpm, kRunning);
    XCTAssertEqual(state.before, 255u, "the rotation is that at full speed");
    XCTAssertEqual(state.speed, 64u);
    XCTAssertEqual(board.duty(), kSlow);
    board.setTemperature(75'000);
    state = board.update(fan);
    XCTAssertEqual(state.before, 64u);
    XCTAssertEqual(state.speed, 255u);
    XCTAssertEqual(board.duty(), 1000);
    board.setTemperature(40'000);
    board.update(fan);
    XCTAssertEqual(board.duty(), kSlow);
}

- (void)testStandsStillInSleepUntilItIsWarm
{
    Board board;
    auto fan = board.fan();
    fan.start();
    SleepWatch sleep;
    XCTAssertEqual(sleep.take().updates, 0u);
    const auto look = [&](Temperature temperature, uint32_t rpm) {
        board.setTemperature(temperature);
        board.setRotation(rpm);
        for (unsigned i = 0; i < SleepWatch::kEvery; i++) {
            if (sleep.isDue()) {
                board.reads = 0;
                const auto state = fan.updateInSleep(sleep.control, [&](uint32_t us) { board.waited += us; });
                sleep.count(state.temperature, state.speed, state.fault);
            }
        }
        return board.duty();
    };
    board.setTemperature(51'000);
    board.update(fan);
    XCTAssertEqual(look(51'000, kRunning), 0, "at once");
    XCTAssertEqual(look(64'000, 0), 0);
    XCTAssertEqual(look(66'000, 0), 502, "128 of 255");
    XCTAssertEqual(look(66'000, kRunning), 502);
    XCTAssertEqual(look(56'000, kRunning), 502, "the lowest curve's hysteresis");
    XCTAssertEqual(look(54'000, kRunning), 0);
    XCTAssertEqual(look(64'000, 0), 0);
    XCTAssertEqual(look(69'000, 0), 702);
    XCTAssertEqual(look(76'000, kRunning), 1000);
    XCTAssertEqual(look(50'000, kRunning), 0);
    const auto report = sleep.take();
    XCTAssertEqual(report.updates, 10u);
    XCTAssertEqual(report.turning, 5u);
    XCTAssertEqual(report.faults, 0u);
    XCTAssertEqualWithAccuracy(report.first, 51'000, 550);
    XCTAssertEqualWithAccuracy(report.last, 50'000, 550);
    XCTAssertEqual(report.coldest, report.last);
    XCTAssertEqualWithAccuracy(report.hottest, 76'000, 550);
    XCTAssertEqual(report.slowest, 0u);
    XCTAssertEqual(report.fastest, 255u);
    XCTAssertEqual(sleep.take().updates, 0u);
    XCTAssert(sleep.isDue(), "the next sleep begins anew");
}

- (void)testAFaultInSleepMeansFullSpeed
{
    SleepControl control;
    XCTAssertEqual(control.update(45'000, 0), 0u);
    XCTAssert(control.fault() == Fault::none, "a fan that is off does not turn");
    for (const Temperature wrong : { kNoTemperature, -1, 125'001 }) {
        XCTAssertEqual(control.update(wrong, 0), 255u);
        XCTAssert(control.fault() == (wrong == kNoTemperature ? Fault::noTemperature : Fault::badTemperature));
        XCTAssertNotEqual(control.update(60'000, kRunning), 0u, "right again, but not cold");
        XCTAssertEqual(control.update(54'000, kRunning), 0u);
    }
    // It does not start: full speed after three looks, and the curve again when it turns
    XCTAssertEqual(control.update(66'000, 0), 128u);
    XCTAssertEqual(control.update(66'000, 0), 128u);
    XCTAssertEqual(control.update(66'000, 0), 255u);
    XCTAssert(control.fault() == Fault::noRotation);
    XCTAssertEqual(control.update(66'000, 0), 255u);
    XCTAssertEqual(control.update(66'000, kRunning), 128u);
    XCTAssert(control.fault() == Fault::none);
    XCTAssertEqual(control.update(66'000, 30'000), 255u);
    XCTAssert(control.fault() == Fault::badRotation);
    // From 75 degrees on it is at full speed, whatever was before
    for (Temperature from = 20'000; from < 75'000; from += 500) {
        SleepControl another;
        another.update(from, kRunning);
        XCTAssertEqual(another.update(75'000, kRunning), 255u);
    }
    // Never off from 65 degrees on
    SleepControl walk;
    std::mt19937 random(1);
    for (int i = 0; i < 100'000; i++) {
        const Temperature temperature = 30'000 + static_cast<Temperature>(random() % 60'000);
        const uint32_t speed = walk.update(temperature, kRunning);
        XCTAssert(temperature < SleepControl::kOn || speed >= 128);
        XCTAssert(temperature >= SleepControl::kOff || speed == 0);
    }
}

/// It has stood still, and that is no fault, or it is still running down. But it has to turn again soon.
- (void)testAfterASleepTheFanStartsWithoutNoise
{
    for (const std::vector<uint32_t> &after : { std::vector<uint32_t> { 0, 0, 0 }, { 0, 1500, kRunning }, { 900, 0, 0 }, { kRunning, kRunning, kRunning } }) {
        for (const bool turns : { true, false }) {
            Board board;
            auto fan = board.fan();
            fan.start();
            board.update(fan);
            XCTAssertEqual(board.duty(), kSlow);
            SleepControl sleep;
            fan.updateInSleep(sleep, [](uint32_t) { });
            XCTAssertEqual(board.duty(), 0);
            for (const uint32_t rpm : after) {
                board.setRotation(rpm);
                const auto state = board.update(fan);
                XCTAssert(state.fault == Fault::none);
                XCTAssertEqual(state.speed, 102u, "enough to start it");
                XCTAssert(state.presence == FanControl::Presence::yes);
            }
            board.setRotation(turns ? kRunning : 0);
            const auto state = board.update(fan);
            XCTAssertEqual(state.speed, turns ? 64u : 255u);
            XCTAssert(state.fault == (turns ? Fault::none : Fault::noRotation));
        }
    }
    // Warm after the wake: the curve counts. A fault does too
    Board board;
    auto fan = board.fan();
    fan.start();
    SleepControl sleep;
    fan.updateInSleep(sleep, [](uint32_t) { });
    board.setRotation(0);
    board.setTemperature(65'000);
    XCTAssertEqual(board.update(fan).speed, 204u);
    board.setMonitor(0);
    XCTAssertEqual(board.update(fan).speed, 255u);
}

- (void)testAHaltInSleepIsLouder
{
    Board board;
    auto fan = board.fan();
    fan.start();
    SleepControl sleep;
    fan.updateInSleep(sleep, [](uint32_t) { });
    XCTAssertEqual(board.duty(), 0);
    fan.holdFullSpeed();                                // a panic
    XCTAssertEqual(board.duty(), 1000);
    fan.updateInSleep(sleep, [](uint32_t) { });
    XCTAssertEqual(board.duty(), 1000);
}

/// The machine may fall asleep in the middle of an update, which goes on after the wake.
- (void)testSleepsWhereverAnUpdateIs
{
    for (const bool changed : { false, true }) {        // with the fan's settings gone, an update starts it again and writes the most
        for (unsigned at = 1, met = 1; met != 0; at++) {
            Board board;
            auto fan = board.fan();
            fan.start();
            board.setTemperature(51'000);
            board.update(fan);
            if (changed) {
                board.values[Board::pwm][0x44] = 0;
            }
            unsigned writes = 0;
            met = 0;
            SleepControl sleep;
            board.beforeWrite = [&] {
                if (++writes == at) {
                    met++;
                    board.beforeWrite = nullptr;
                    fan.updateInSleep(sleep, [](uint32_t) { });
                    XCTAssertEqual(board.duty(), 0, "in sleep, at write %u", at);
                    board.setRotation(0);
                }
            };
            board.update(fan);
            board.beforeWrite = nullptr;
            if (met == 0) {
                XCTAssertGreaterThan(at, 2u);           // the update had fewer writes than that: each of them has been met
                break;
            }
            const auto state = board.update(fan);       // until now it may stand still, for two seconds
            XCTAssertEqual(state.speed, 102u, "at write %u", at);
            XCTAssertEqual(board.duty(), 400, "at write %u", at);
            XCTAssert(state.fault == Fault::none, "at write %u", at);
            XCTAssertLessThan(at, 50u);
        }
    }
}

- (void)testHoldsFullSpeed
{
    Board board;
    auto fan = board.fan();
    fan.start();
    board.update(fan);
    XCTAssertEqual(board.duty(), kSlow);
    fan.holdFullSpeed();
    XCTAssertEqual(board.duty(), 1000);
    for (int i = 0; i < 20; i++) {                                          // a timer that still fires changes nothing
        const auto state = board.update(fan);
        XCTAssertEqual(state.before, 255u);
        XCTAssertEqual(state.speed, 255u);
        XCTAssertEqual(board.duty(), 1000);
    }
}

- (void)testHoldsFullSpeedWhereverAnUpdateIs
{
    // The other processor's call comes just before the n-th write of an update.
    for (int n = 1; n <= 6; n++) {
        Board board;
        auto fan = board.fan();
        fan.start();
        board.update(fan);
        int left = n;
        board.beforeWrite = [&] {
            if (--left == 0) {
                board.beforeWrite = nullptr;
                fan.holdFullSpeed();
            }
        };
        board.update(fan);
        if (board.beforeWrite) {                                            // an update has two writes: the call comes after it
            board.beforeWrite = nullptr;
            fan.holdFullSpeed();
        }
        XCTAssertEqual(board.duty(), 1000, @"before write %d", n);
    }
}

- (void)testShowsWhatThePWMPutsOut
{
    Board board;
    auto fan = board.fan();
    XCTAssertEqual(fan.on(), 0u, @"nothing set up: high");
    fan.start();
    XCTAssertEqual(fan.on(), 1000u);
    XCTAssertEqual(fan.mode(), 0x109u);
    board.update(fan);
    XCTAssertEqual(fan.on(), 500u, @"the model is low at every other look");
}

- (void)testNoticesAFanThatStaysFast
{
    Board board;
    auto fan = board.fan();
    fan.start();
    board.setRotation(9'300);
    XCTAssertFalse(board.update(fan).tooFast, @"at full speed until now");
    for (int i = 1; i <= 7; i++) {
        XCTAssertEqual(board.update(fan).tooFast, i >= 5, @"look %d at speed 64", i);
    }
    board.setRotation(2'400);
    XCTAssertFalse(board.update(fan).tooFast);
    board.setRotation(9'300);
    board.setTemperature(80'000);                                           // now it has to be fast
    for (int i = 0; i < 10; i++) {
        XCTAssertFalse(board.update(fan).tooFast);
    }
}

- (void)testSetsTheSpeedAgainIfSomethingChangedIt
{
    Board board;
    auto fan = board.fan();
    fan.start();
    board.update(fan);
    board.values[Board::pwm][0x50] = 0;
    board.values[Board::pwm][0x00] = 0;
    board.update(fan);
    XCTAssertEqual(board.duty(), kSlow);
}

- (void)testFaultsReachTheRegisters
{
    const uint32_t code = 1 << 10 | 736;                                    // 45.2 degrees
    const struct { uint32_t monitor, rpm; Fault fault; } cases[] = {
        { 0, kRunning, Fault::noTemperature },                      // never valid
        { 736, kRunning, Fault::noTemperature },
        { UINT32_MAX, kRunning, Fault::noTemperature },             // a dead bus
        { 1 << 10, kRunning, Fault::noTemperature },                // 450 degrees
        { 1 << 10 | 570, kRunning, Fault::badTemperature },         // 136 degrees: the sensor's own limits have it, the control's do not
        { code, 0, Fault::noRotation },
        { code, UINT32_MAX, Fault::noRotation },                    // no link to RP1
        { code, 60'000, Fault::badRotation },
    };
    for (const auto &c : cases) {
        Board board;
        auto fan = board.fan();
        fan.start();
        board.update(fan);
        XCTAssertEqual(board.duty(), kSlow);
        board.setMonitor(c.monitor);
        board.setRotation(c.rpm);
        const auto state = board.update(fan);
        XCTAssertTrue(state.fault == c.fault, @"%s", FanControl::describe(state.fault));
        XCTAssertEqual(state.speed, 255u);
        XCTAssertEqual(board.duty(), 1000);
        XCTAssertLessThanOrEqual(board.waited, 10'000u);
    }
}

- (void)testWaitsForAValidTemperature
{
    Board board;
    auto fan = board.fan();
    board.temperatures = { 0, 0, 0, 1 << 10 | 736 };
    const auto state = board.update(fan);
    XCTAssertEqual(state.temperature, 450'000 - 550 * 736);
    XCTAssertEqual(board.waited, 3'000u);
}

- (void)testSaysThatFullSpeedStays
{
    Board board;
    auto fan = board.fan();
    board.stuck = true;                                                     // the pin must not get this signal
    XCTAssertFalse(fan.start());
    for (int i = 0; i < 3; i++) {
        const auto state = board.update(fan);
        XCTAssertTrue(!state.follows && state.restarted);
        XCTAssertTrue(state.before == 255 && state.speed == 255, @"what an app is shown");
        XCTAssertEqual(board.duty(), 1000);
    }
    board.stuck = false;                                                    // each update tries again
    const auto state = board.update(fan);
    XCTAssertTrue(state.follows && state.restarted && state.before == 255 && state.speed == 64);
    XCTAssertEqual(board.duty(), kSlow);
    XCTAssertFalse(board.update(fan).restarted);
}

- (void)testFollowsAgainAfterRP1DidNotAnswer
{
    for (const bool changed : { false, true }) {                            // true: the look goes through a whole start, some 420 reads
        for (const unsigned dead : { 1, 2, 3, 5, 10, 50, 1200 }) {
            for (unsigned alive = 0; alive < (changed ? 430 : 12); alive++) {
                Board board;
                auto fan = board.fan();
                fan.start();
                board.update(fan);
                if (changed) {
                    board.values[Board::pwm][0x44] = 1;
                }
                board.alive = alive;
                board.dead = dead;
                auto state = board.update(fan);
                const bool answers = board.dead == 0;
                board.alive = board.dead = 0;
                if (answers && !state.follows) {                            // with changed settings there may be no signal until the next look, and isFull() knows it
                    XCTAssertTrue(state.speed == 255 && fan.isFull() == (board.duty() == 1000) && (changed || fan.isFull()), @"%u dead reads after %u: %d", dead, alive, board.duty());
                }
                for (int i = 0; i < 20; i++) {
                    state = board.update(fan);
                }
                XCTAssertTrue(state.follows && !state.restarted && state.speed == 64, @"%u dead reads after %u: %u", dead, alive, state.speed);
                XCTAssertEqual(board.duty(), kSlow, @"%u dead reads after %u", dead, alive);
            }
        }
    }
}

- (void)testHoldsFullSpeedThoughRP1DoesNotAnswerAtOnce
{
    for (unsigned dead = 1; dead <= 9; dead++) {
        Board board;
        board.values[Board::pwm][0x00] = 1 << 1;                            // another channel is on
        auto fan = board.fan();
        fan.start();
        board.update(fan);
        board.dead = dead;
        fan.holdFullSpeed();
        XCTAssertEqual(board.duty(), 1000, @"%u dead reads", dead);
        XCTAssertEqual(board.values[Board::pwm][0x00], 1u << 3 | 1 << 1);
    }
}

- (void)testLeavesTheOtherChannelsAlone
{
    for (unsigned alive = 0; alive < 30; alive++) {
        Board board;
        board.values[Board::pwm][0x00] = 1 << 1;
        auto fan = board.fan();
        board.alive = alive;
        board.dead = 1;
        fan.start();
        XCTAssertEqual(board.values[Board::pwm][0x00] & ~(1u << 3), 1u << 1, @"one dead read after %u", alive);
    }
}

- (void)testFullSpeedNeedsThePad
{
    Board board;
    auto fan = board.fan();
    board.stuck = true;
    XCTAssertFalse(fan.start());
    XCTAssertTrue(fan.isFull());
    const uint32_t pad = board.values[Board::pad][0];
    for (const uint32_t wrong : { pad | 1 << 7, pad & ~(1u << 2), pad | 1 << 3 }) {      // off, not pulled down, pulled up as well
        board.values[Board::pad][0] = wrong;
        XCTAssertFalse(fan.isFull());
    }
}

- (void)testEndsAtFullSpeedOrSaysThatItDoesNot
{
    const auto end = [](Board &board, Fan<Board::Registers> &fan) {
        board.waited = 0;
        return fan.endAtFullSpeed([&](unsigned ms) { board.waited += ms; });
    };
    for (const unsigned dead : { 0, 1, 9, 10, 11, 12, 13, 14, 15, 20, 50, 90 }) {
        Board board;
        board.values[Board::pwm][0x00] = 1 << 1;
        auto fan = board.fan();
        fan.start();
        board.update(fan);
        board.dead = dead;
        XCTAssertTrue(end(board, fan), @"%u dead reads", dead);
        XCTAssertEqual(board.duty(), 1000, @"%u dead reads", dead);
        XCTAssertEqual(board.values[Board::pwm][0x00], 1u << 3 | 1 << 1);
        XCTAssertEqual(board.waited == 0, dead < 10, @"%u dead reads: %u ms", dead, board.waited);
    }
    {
        Board board;                                                        // RP1 did not even answer at the start: the pin is not ours yet
        auto fan = board.fan();
        board.dead = 1;
        XCTAssertFalse(fan.start());
        XCTAssertFalse(fan.isFull());
        XCTAssertTrue(end(board, fan));
        XCTAssertEqual(board.duty(), 1000);
    }
    {
        Board board;
        auto fan = board.fan();
        board.stuck = true;
        XCTAssertFalse(fan.start());
        XCTAssertTrue(fan.isFull(), @"the pin is held low");
        XCTAssertTrue(end(board, fan));
        XCTAssertEqual(board.duty(), 1000);
    }
    Board board;
    auto fan = board.fan();
    fan.start();
    XCTAssertTrue(fan.isFull());
    board.update(fan);
    XCTAssertFalse(fan.isFull());
    board.dead = UINT32_MAX;
    XCTAssertFalse(end(board, fan), @"it never answers");
    XCTAssertLessThanOrEqual(board.waited, 100u);
    board.dead = 0;
    XCTAssertEqual(board.duty(), kSlow);
}

- (void)testStartsTheFanAgainWhateverHadChanged
{
    const struct { Board::Block block; uint32_t offset, value; } changes[] = {
        { Board::pwm, 0x00, 0 }, { Board::pwm, 0x44, 1 }, { Board::pwm, 0x48, 100 }, { Board::pwm, 0x4c, 7 }, { Board::pwm, 0x50, 0 }, { Board::pin, 4, 0x9f }, { Board::pin, 4, 0xf080 }, { Board::pad, 0, 0x96 },
        { Board::pad, 0, 0x1a },
    };
    for (const auto &change : changes) {
        Board board;
        auto fan = board.fan();
        fan.start();
        board.update(fan);
        board.values[change.block][change.offset] = change.value;
        XCTAssertTrue(board.update(fan).follows);
        XCTAssertEqual(board.duty(), kSlow, @"%d, %#x", change.block, change.offset);
    }
}

@end
