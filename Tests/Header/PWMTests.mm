//
//  PWMTests.mm
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs PWM.hpp and its part of Pins.hpp on the Mac, against models of the controller and of the pins that it drives.
//

#import <XCTest/XCTest.h>
#include <random>
#include <vector>
#include "../../RP1Header/Pins.hpp"
#include "PinsModel.hpp"
#include "PWMModel.hpp"

namespace {

using Pins::Claimer;
using Pins::Result;
using Channels = PWM::Channels<PWMModel::Registers>;

struct Host {
    template <class Function> void whole(Function function) const { function(); }
};
using Table = Pins::Table<PinsModel::Registers, Host>;

/// The pins' table wants one kind of registers for all: this one is a block of either model.
struct Block {
    PinsModel *pins;
    PWMModel *pwm;
    uint32_t base;
    uint32_t read(uint32_t at) const { return pwm != nullptr ? pwm->read(at) : pins->read(base + at); }
    void write(uint32_t at, uint32_t value) const { pwm != nullptr ? pwm->write(at, value) : pins->write(base + at, value); }
};
using Board = Pins::Table<Block, Host>;

/// A wire's level from a moment on.
struct Edge { uint64_t at; bool driven, level; };

struct Chip {
    PinsModel pins;
    PWMModel pwm;
    std::vector<Edge> seen[28];
    bool dead = false;                              ///< A pin had a channel that did not run

    Chip()
    {
        pins.before = [this] { pwm.pass(50); };
        pwm.changed = [this] { look(); };
        pins.watch = nullptr;
    }
    static int channel(uint32_t pin, uint32_t function)
    {
        return pin >= 12 && pin < 16 && function == 0 ? static_cast<int>(pin) - 12 : (pin == 18 || pin == 19) && function == 3 ? static_cast<int>(pin) - 16 : -1;
    }
    void look()
    {
        for (uint32_t pin = 0; pin < 28; pin++) {
            const int one = channel(pin, pins.control[pin] & 31);
            pins.peripheralDrives[pin] = one >= 0;
            dead = dead || (one >= 0 && !pwm.channels[one].on);
            pins.peripheralLevel[pin] = one >= 0 && pwm.level(static_cast<uint32_t>(one));
        }
        pins.settle();
        for (uint32_t pin = 0; pin < 28; pin++) {
            const Edge now = { pwm.now, pins.drivesWire(pin), pins.levelOf(pin) };
            if (seen[pin].empty() || seen[pin].back().driven != now.driven || seen[pin].back().level != now.level) {
                seen[pin].push_back(now);
            }
        }
    }
    void pass(uint64_t ticks)
    {
        look();
        pwm.pass(ticks);
        look();
    }
    void forget()
    {
        look();
        for (auto &one : seen) {
            one.erase(one.begin(), one.end() - 1);
        }
    }
    Board table() { return { { &pins, nullptr, PinsModel::kIO }, { &pins, nullptr, PinsModel::kRIO }, { &pins, nullptr, PinsModel::kPads }, Host() }; }
    PWM::Channels<Block> channels() { return PWM::Channels<Block>({ nullptr, &pwm, 0 }); }
    std::vector<uint32_t> state() const
    {
        std::vector<uint32_t> all(pins.control, pins.control + 28);
        all.insert(all.end(), pins.pad, pins.pad + 28);
        all.push_back(pins.out);
        all.push_back(pins.enable);
        return all;
    }
    bool isRight() const { return pins.complaints.empty() && pwm.wrong.empty() && !dead; }
};

/// The whole cycles that a wire has shown: from one rise to the next.
struct Cycle { uint64_t length, high; bool operator==(const Cycle &) const = default; };
std::vector<Cycle> cycles(const std::vector<Edge> &edges)
{
    std::vector<Cycle> all;
    for (size_t i = 0; i + 2 < edges.size(); i++) {
        if (edges[i].level && !edges[i + 1].level && edges[i + 2].level && edges[i].driven && edges[i + 1].driven && edges[i + 2].driven) {
            all.push_back({ edges[i + 2].at - edges[i].at, edges[i + 1].at - edges[i].at });
        }
    }
    return all;
}

Claimer claimer(int32_t process)
{
    Claimer one;
    one.process = process;
    strlcpy(one.name, "app", sizeof(one.name));
    return one;
}

PWMSignal wish(uint32_t pin, uint64_t cycle, uint64_t pulse, bool inverted = false)
{
    PWMSignal one = {};
    one.cycle = cycle;
    one.pulse = pulse;
    one.pin = static_cast<uint8_t>(pin);
    one.inverted = inverted;
    return one;
}

Result set(Board &table, int32_t process, std::vector<PWMSignal> wishes)
{
    uint32_t pins;
    PWM::Signal signals[PWM::kChannels];
    return PWM::parse(wishes.data(), wishes.size(), pins, signals) ? table.signal(process, pins, signals) : Result::badArgument;
}

void letGo(Board &table, Claimer &one, uint32_t pins) { table.end(table.release(one, pins)); }

constexpr uint32_t bit(uint32_t pin) { return 1u << pin; }

} // namespace

@interface PWMTests : XCTestCase
@end

@implementation PWMTests

/// The document leaves two things open: all four chips that it allows.
static void onEachChip(void (^test)(Chip &chip))
{
    for (int kind = 0; kind < 4; kind++) {
        Chip chip;
        chip.pwm.takesWhenSwitchedOn = (kind & 1) != 0;
        chip.pwm.flagsWhenSwitchedOn = (kind & 2) != 0;
        test(chip);
        XCTAssertTrue(chip.isRight(), @"%s", chip.pwm.wrong.empty() ? "the pins" : chip.pwm.wrong[0].c_str());
    }
}

// MARK: - The numbers

- (void)testTicks
{
    PWM::Signal one;
    XCTAssertTrue(one.set(wish(12, 20'000'000, 1'500'000)));
    XCTAssertEqual(one.cycle, 1'000'000u);
    XCTAssertEqual(one.duty, 75'000u);
    XCTAssertTrue(one.set(wish(12, 1000, 0)));
    XCTAssertEqual(one.cycle, 50u);
    XCTAssertEqual(one.duty, 0u);
    XCTAssertTrue(one.set(wish(12, 1000, 1)));
    XCTAssertEqual(one.duty, 1u, @"only 0 is no pulse");
    XCTAssertTrue(one.set(wish(12, 1000, 999)));
    XCTAssertEqual(one.duty, 49u, @"only the whole cycle is a steady level");
    XCTAssertTrue(one.set(wish(12, 1000, 1000)));
    XCTAssertEqual(one.duty, PWM::kAlways);
    XCTAssertTrue(one.set(wish(12, 1009, 510)));
    XCTAssertEqual(one.cycle, 50u);
    XCTAssertEqual(one.duty, 26u);
    XCTAssertTrue(one.set(wish(12, 1010, 509)));
    XCTAssertEqual(one.cycle, 51u);
    XCTAssertEqual(one.duty, 25u);
    XCTAssertTrue(one.set(wish(12, 80'000'000'000, 79'999'999'999, true)));
    XCTAssertEqual(one.cycle, 4'000'000'000u);
    XCTAssertEqual(one.duty, 3'999'999'999u);
    XCTAssertTrue(one.inverted);
}

- (void)testWhatCanNeverBe
{
    uint32_t pins;
    PWM::Signal signals[PWM::kChannels];
    const auto can = [&](std::vector<PWMSignal> all) { return PWM::parse(all.data(), all.size(), pins, signals); };
    XCTAssertFalse(can({}));
    XCTAssertFalse(can({ wish(12, 999, 0) }));
    XCTAssertFalse(can({ wish(12, 80'000'000'001, 0) }));
    XCTAssertFalse(can({ wish(12, 1000, 1001) }));
    for (uint32_t pin = 0; pin < 256; pin++) {
        const bool has = (pin >= 12 && pin <= 15) || pin == 18 || pin == 19;
        XCTAssertEqual(can({ wish(pin, 1000, 500) }), has, @"%u", pin);
    }
    PWMSignal odd = wish(12, 1000, 500);
    odd.inverted = 2;
    XCTAssertFalse(can({ odd }));
    odd = wish(12, 1000, 500);
    odd.reserved[5] = 1;
    XCTAssertFalse(can({ odd }));
    XCTAssertFalse(can({ wish(14, 1000, 500), wish(18, 1000, 500) }));
    XCTAssertFalse(can({ wish(19, 1000, 500), wish(15, 1000, 500) }));
    XCTAssertFalse(can({ wish(12, 1000, 500), wish(12, 1000, 500) }));
    XCTAssertFalse(can({ wish(12, 1000, 500), wish(13, 1000, 500), wish(14, 1000, 500), wish(15, 1000, 500), wish(12, 1000, 500) }));
    XCTAssertTrue(can({ wish(19, 2000, 500), wish(12, 1000, 500), wish(18, 3000, 500), wish(13, 4000, 500) }));
    XCTAssertEqual(pins, bit(12) | bit(13) | bit(18) | bit(19));
    XCTAssertEqual(signals[3].cycle, 100u);
    XCTAssertEqual(signals[2].cycle, 150u);
}

// MARK: - The controller

- (void)testBeginning
{
    onEachChip(^(Chip &chip) {
        for (uint32_t i = 0; i < 4; i++) {                                  // as somebody has left it: a cycle of 80 seconds, just begun
            chip.pwm.write(PWM::range(i), 4'000'000'000);
            chip.pwm.write(PWM::duty(i), 3'000'000'000);
            chip.pwm.write(PWM::control(i), 0x101);
        }
        chip.pwm.takesWhenSwitchedOn = !chip.pwm.takesWhenSwitchedOn;
        chip.pwm.write(0, 1u << 31 | 0xf);
        chip.pwm.pass(100);
        chip.pwm.takesWhenSwitchedOn = !chip.pwm.takesWhenSwitchedOn;
        auto channels = chip.channels();
        const uint64_t before = chip.pwm.now;
        XCTAssertTrue(channels.begin());
        XCTAssertLessThan(chip.pwm.now - before, 10'000u);                  // 200 us
        for (uint32_t i = 0; i < 4; i++) {
            XCTAssertFalse(chip.pwm.channels[i].on);
            XCTAssertEqual(chip.pwm.channels[i].setRange, 49u, @"no long cycle is left in it");
            XCTAssertEqual(chip.pwm.channels[i].phase, 0u);
        }
    });
    Chip dead;
    dead.pwm.hasClock = false;
    auto channels = dead.channels();
    XCTAssertFalse(channels.begin());
}

/// The first cycle too, also after one of 80 seconds.
- (void)testTheSignalIsWhatWasAskedFor
{
    onEachChip(^(Chip &chip) {
        auto channels = chip.channels();
        auto table = chip.table();
        XCTAssertTrue(channels.begin());
        table.setChannels(&channels);
        auto app = claimer(1);
        table.add(app);
        for (uint32_t pin : { 12, 13, 14, 15, 18, 19 }) {
            XCTAssertTrue(table.claim(app, bit(pin)) == Result::ok);
            XCTAssertTrue(set(table, 1, { wish(pin, 80'000'000'000, 40'000'000'000) }) == Result::ok);
            chip.pass(1000);
            XCTAssertTrue(chip.pins.levelOf(pin));
            XCTAssertTrue(table.stopSignals(1, bit(pin)) == Result::ok);
            chip.forget();
            XCTAssertTrue(set(table, 1, { wish(pin, 100'000, 30'000) }) == Result::ok);
            chip.pass(100'000);
            const auto all = cycles(chip.seen[pin]);
            XCTAssertGreaterThan(all.size(), 17u);
            for (size_t i = 0; i < all.size(); i++) {
                XCTAssertTrue(all[i] == (Cycle { 5000, 1500 }) || (i == 0 && all[i].high < 1500 && all[i].high > 1280), @"pin %u, cycle %zu: %llu of %llu", pin, i, all[i].high, all[i].length);
            }
            letGo(table, app, bit(pin));
            XCTAssertEqual(chip.pwm.global, 0u, @"nothing runs for nobody");
        }
    });
}

- (void)testAllStartTogether
{
    onEachChip(^(Chip &chip) {
        auto channels = chip.channels();
        auto table = chip.table();
        channels.begin();
        table.setChannels(&channels);
        auto app = claimer(1);
        table.add(app);
        const uint32_t four = bit(12) | bit(13) | bit(18) | bit(19);
        table.claim(app, four);
        XCTAssertTrue(set(table, 1, { wish(12, 20'000, 5000), wish(13, 20'000, 10'000), wish(18, 20'000, 15'000), wish(19, 20'000, 5000, true) }) == Result::ok);
        chip.pass(2000);
        for (uint32_t i = 1; i < 4; i++) {
            XCTAssertEqual(chip.pwm.channels[i].began, chip.pwm.channels[0].began);
        }
        chip.forget();
        chip.pass(1000);
        XCTAssertEqual(chip.seen[12][1].at % 1000, (chip.seen[12][1].level ? chip.pwm.channels[0].began : chip.pwm.channels[0].began + 250) % 1000);
        const auto low = cycles(chip.seen[19]);
        XCTAssertTrue(low.empty() || low[0] == (Cycle { 1000, 750 }), @"an inverted signal is low for its pulse");
    });
}

/// Whenever a change comes: a cycle is an old one, a new one, or for once a mixed one, and then with the shorter pulse.
- (void)testChanges
{
    std::mt19937 random(7);
    for (int round = 0; round < 400; round++) {
        Chip chip;
        auto channels = chip.channels();
        auto table = chip.table();
        channels.begin();
        table.setChannels(&channels);
        auto app = claimer(1);
        table.add(app);
        table.claim(app, bit(13));
        const uint32_t range1 = 100 + random() % 900, range2 = round % 3 == 0 ? range1 : 100 + random() % 900;
        const uint32_t duty1 = 1 + random() % (range1 - 1), duty2 = 1 + random() % (range2 - 1);
        set(table, 1, { wish(13, range1 * 20, duty1 * 20) });
        chip.pass(3 * range1 + random() % range1);
        chip.forget();
        chip.pwm.readCost = 1 + random() % 60;
        chip.pwm.writeCost = 1 + random() % (round % 2 == 0 ? 10 : 90);
        XCTAssertTrue(set(table, 1, { wish(13, range2 * 20, duty2 * 20) }) == Result::ok);
        chip.pass(6 * (range1 + range2));
        const auto all = cycles(chip.seen[13]);
        const Cycle old = { range1, duty1 }, fresh = { range2, duty2 };
        int mixed = 0;
        bool isNew = false;
        for (const Cycle &one : all) {
            if (one == fresh) {
                isNew = true;
            } else if (!(one == old && !isNew)) {
                mixed++;
                XCTAssertEqual(one.high, std::min(duty1, duty2), @"%u of %u to %u of %u: %llu of %llu", duty1, range1, duty2, range2, one.high, one.length);
                XCTAssertTrue(one.length == range1 || one.length == range2);
                XCTAssertFalse(isNew);
            }
        }
        XCTAssertTrue(isNew);
        XCTAssertLessThanOrEqual(mixed, range1 == range2 ? 0 : 1);
        const uint32_t updates = chip.pwm.updates;
        set(table, 1, { wish(13, range2 * 20, duty2 * 20) });
        XCTAssertEqual(chip.pwm.updates, updates, @"the same values again change nothing");
        XCTAssertTrue(chip.isRight());
    }
}

- (void)testNothingAndAllAreSteady
{
    onEachChip(^(Chip &chip) {
        auto channels = chip.channels();
        auto table = chip.table();
        channels.begin();
        table.setChannels(&channels);
        auto app = claimer(1);
        table.add(app);
        table.claim(app, bit(12) | bit(13));
        for (bool inverted : { false, true }) {
            set(table, 1, { wish(12, 1000, 1000, inverted), wish(13, 1000, 0, inverted) });
            chip.pass(200);
            chip.forget();
            chip.pass(10'000);
            XCTAssertEqual(chip.seen[12].size(), 1u);
            XCTAssertEqual(chip.seen[13].size(), 1u);
            XCTAssertEqual(chip.seen[12][0].level, !inverted);
            XCTAssertEqual(chip.seen[13][0].level, inverted);
        }
        // From there to a pulse and back
        set(table, 1, { wish(12, 1000, 400, true) });
        chip.pass(200);
        chip.forget();
        chip.pass(1000);
        XCTAssertGreaterThan(cycles(chip.seen[12]).size(), 17u);
        XCTAssertTrue(cycles(chip.seen[12])[0] == (Cycle { 50, 30 }));
    });
}

// MARK: - The pins

- (void)testASignalNeedsTheClaim
{
    Chip chip;
    auto channels = chip.channels();
    auto table = chip.table();
    channels.begin();
    auto app = claimer(1), more = claimer(1), other = claimer(2);
    table.add(app);
    table.add(more);
    table.add(other);
    table.claim(app, bit(12) | bit(14));
    table.claim(other, bit(18) | bit(13));
    XCTAssertTrue(set(table, 1, { wish(12, 1000, 500) }) == Result::closed, @"no controller yet");
    XCTAssertTrue(table.stopSignals(1, bit(12)) == Result::ok);
    table.setChannels(&channels);
    chip.pins.writes.clear();
    const uint32_t updates = chip.pwm.updates;
    XCTAssertTrue(set(table, 1, { wish(13, 1000, 500) }) == Result::notOpen);
    XCTAssertTrue(set(table, 1, { wish(12, 1000, 500), wish(13, 1000, 500) }) == Result::notOpen);
    XCTAssertTrue(set(table, 3, { wish(12, 1000, 500) }) == Result::notOpen);
    XCTAssertTrue(table.stopSignals(1, bit(13)) == Result::notOpen);
    XCTAssertTrue(table.stopSignals(1, 0) == Result::badArgument);
    XCTAssertTrue(table.stopSignals(1, 1u << 28) == Result::badArgument);
    XCTAssertEqual(chip.pins.writes.size(), 0u);
    XCTAssertEqual(chip.pwm.updates, updates);
    XCTAssertTrue(set(table, 1, { wish(14, 1000, 500) }) == Result::ok);
    XCTAssertTrue(set(table, 2, { wish(18, 1000, 500) }) == Result::taken, @"14 has the same channel");
    XCTAssertTrue(set(table, 2, { wish(13, 1000, 500), wish(18, 1000, 500) }) == Result::taken);
    XCTAssertEqual(chip.pwm.global, 4u, @"all or none");
    XCTAssertTrue(table.stopSignals(1, bit(14) | bit(12)) == Result::ok);
    XCTAssertTrue(set(table, 2, { wish(13, 1000, 500), wish(18, 1000, 500) }) == Result::ok);
    // It belongs to the process, whichever of its connections has the claim
    XCTAssertTrue(set(table, 1, { wish(12, 1000, 500) }) == Result::ok);
    table.claim(more, bit(12));
    letGo(table, app, bit(12));
    XCTAssertEqual(chip.pwm.global, 7u);
    letGo(table, more, bit(12));
    XCTAssertEqual(chip.pwm.global, 6u);
    XCTAssertTrue(chip.isRight());
}

- (void)testSettingUpEndsIt
{
    Chip chip;
    auto channels = chip.channels();
    auto table = chip.table();
    channels.begin();
    table.setChannels(&channels);
    auto app = claimer(1);
    table.add(app);
    table.claim(app, bit(12));
    for (uint64_t direction : { kGPIOInput, kGPIOOutput }) {
        set(table, 1, { wish(12, 1000, 500) });
        XCTAssertTrue(table.setUp(app, bit(12), kGPIOAsIs, kGPIOPullUp, 0) == Result::ok);
        XCTAssertEqual(chip.pwm.global, 1u, @"only the pull changes");
        XCTAssertEqual(chip.pins.control[12] & 31, 0u);
        XCTAssertTrue(table.setUp(app, bit(12), direction, kGPIOPullAsIs, direction == kGPIOOutput ? bit(12) : 0) == Result::ok);
        XCTAssertEqual(chip.pwm.global, 0u);
        XCTAssertEqual(chip.pins.control[12] & 31, 5u);
        XCTAssertEqual(chip.pins.drivesWire(12), direction == kGPIOOutput);
        XCTAssertTrue(table.stopSignals(1, bit(12)) == Result::ok);
        XCTAssertEqual(chip.pins.drivesWire(12), direction == kGPIOOutput, @"there is none to stop");
    }
    // The end of the wire's signal is one step to the new level
    set(table, 1, { wish(12, 100'000, 50'000) });
    chip.pass(20'000);
    chip.pass(5000 - (chip.pwm.now - chip.pwm.channels[0].began) % 5000 + 100);
    chip.forget();
    XCTAssertTrue(chip.pins.levelOf(12));
    table.setUp(app, bit(12), kGPIOOutput, kGPIOPullNone, 0);
    chip.pass(100);
    XCTAssertEqual(chip.seen[12].size(), 2u);
    XCTAssertTrue(chip.isRight());
}

- (void)testStoppingGoesBackToWhatItWas
{
    Chip chip;
    auto channels = chip.channels();
    auto table = chip.table();
    channels.begin();
    table.setChannels(&channels);
    auto app = claimer(1);
    table.add(app);
    const auto before = chip.state();
    table.claim(app, bit(12) | bit(18));
    set(table, 1, { wish(12, 1000, 500), wish(18, 1000, 500) });
    XCTAssertEqual(chip.pins.control[12] & 31, 0u);
    XCTAssertEqual(chip.pins.control[18] & 31, 3u);
    XCTAssertTrue(chip.pins.drivesWire(12) && chip.pins.drivesWire(18));
    XCTAssertEqual(chip.pins.pad[12] & 0xc0, 0x40u);
    chip.forget();
    table.stopSignals(1, bit(12) | bit(18));
    XCTAssertFalse(chip.pins.drivesWire(12) || chip.pins.drivesWire(18));
    XCTAssertEqual(chip.pins.control[12], 0x9fu);
    XCTAssertEqual(chip.pins.pad[12], 0xd6u, @"as before, but its level can be read from now on");
    // As an output: what was written meanwhile, and the pull that was set meanwhile
    table.setUp(app, bit(12), kGPIOOutput, kGPIOPullNone, 0);
    set(table, 1, { wish(12, 1000, 500) });
    XCTAssertTrue(table.write(app, bit(12), bit(12)) == Result::ok);
    XCTAssertEqual(chip.pins.control[12] & 31, 0u);
    table.setUp(app, bit(12), kGPIOAsIs, kGPIOPullUp, 0);
    table.stopSignals(1, bit(12));
    XCTAssertTrue(chip.pins.drivesWire(12) && chip.pins.levelOf(12));
    XCTAssertEqual(chip.pins.pad[12] & 0xc, 8u);
    set(table, 1, { wish(12, 1000, 500), wish(18, 1000, 500) });
    table.putBack(bit(12));
    XCTAssertEqual(chip.pwm.global, 4u);
    letGo(table, app, bit(12) | bit(18));
    XCTAssertEqual(chip.pwm.global, 0u);
    XCTAssertTrue(chip.state() == before);
    XCTAssertTrue(chip.isRight());
}

/// A pin that stays keeps its signal, the next one finds it, and it comes back after them.
- (void)testASignalThatStays
{
    onEachChip(^(Chip &chip) {
        auto channels = chip.channels();
        auto table = chip.table();
        channels.begin();
        table.setChannels(&channels);
        auto first = claimer(1), next = claimer(2);
        table.add(first);
        table.add(next);
        const auto before = chip.state();
        table.claim(first, bit(14));
        set(table, 1, { wish(14, 100'000, 30'000) });
        table.keep(first, bit(14), 1);
        letGo(table, first, bit(14));
        const auto runs = [&](uint64_t range, uint64_t high) {
            chip.pass(6000);
            chip.forget();
            chip.pass(30'000);
            const auto all = cycles(chip.seen[14]);
            return !all.empty() && all[0] == (Cycle { range, high }) && all.back() == all[0];
        };
        XCTAssertTrue(runs(5000, 1500));
        XCTAssertTrue(table.claim(next, bit(14) | bit(18)) == Result::ok);
        XCTAssertTrue(runs(5000, 1500));
        XCTAssertTrue(set(table, 2, { wish(18, 1000, 500) }) == Result::taken);
        set(table, 2, { wish(14, 20'000, 10'000) });
        XCTAssertTrue(runs(1000, 500));
        letGo(table, next, bit(14));
        XCTAssertTrue(runs(5000, 1500));
        // Stopped, and the channel used elsewhere: it comes back when that is over, and not before
        table.claim(next, bit(14));
        table.stopSignals(2, bit(14));
        XCTAssertFalse(chip.pins.drivesWire(14));
        XCTAssertTrue(set(table, 2, { wish(18, 1000, 500) }) == Result::ok);
        letGo(table, next, bit(14) | bit(18));
        XCTAssertTrue(runs(5000, 1500));
        XCTAssertFalse(chip.pins.drivesWire(18));
        table.claim(first, bit(18));
        table.claim(next, bit(14));
        table.setUp(next, bit(14), kGPIOInput, kGPIOPullNone, 0);
        set(table, 1, { wish(18, 1000, 500) });
        letGo(table, next, bit(14));
        XCTAssertFalse(chip.pins.drivesWire(14), @"somebody else has the channel: then it is what it was without a signal");
        XCTAssertEqual(chip.pwm.global, 4u);
        letGo(table, first, bit(18));
        table.claim(next, bit(14));
        table.putBack(bit(14));
        letGo(table, next, bit(14));
        XCTAssertTrue(chip.state() == before);
        XCTAssertEqual(chip.pwm.global, 0u);
    });
}

- (void)testABusTakesAPinThatWasLeftWithASignal
{
    Chip chip;
    auto channels = chip.channels();
    auto table = chip.table();
    channels.begin();
    table.setChannels(&channels);
    auto app = claimer(1);
    table.add(app);
    table.claim(app, bit(18) | bit(19));
    set(table, 1, { wish(18, 1000, 500), wish(19, 1000, 500) });
    table.keep(app, bit(18) | bit(19), 1);
    letGo(table, app, bit(18) | bit(19));
    table.takeOutput(bit(18), true, Pins::kSPISelectPad, "SPI1");
    XCTAssertTrue(table.take(bit(19), 0, Pins::kSPIInPad, "SPI1"));
    XCTAssertEqual(chip.pwm.global, 0u);
    table.giveBack(bit(18) | bit(19));
    XCTAssertEqual(chip.pwm.global, 0xcu);
    XCTAssertEqual(chip.pins.control[18] & 31, 3u);
    chip.pass(1000);
    chip.forget();
    chip.pass(1000);
    XCTAssertTrue(cycles(chip.seen[19])[0] == (Cycle { 50, 25 }));
    XCTAssertTrue(chip.isRight());
}

- (void)testInvertedFromTheStart
{
    onEachChip(^(Chip &chip) {
        auto channels = chip.channels();
        auto table = chip.table();
        channels.begin();
        table.setChannels(&channels);
        auto app = claimer(1);
        table.add(app);
        table.claim(app, bit(13));
        XCTAssertTrue(set(table, 1, { wish(13, 100'000, 30'000, true) }) == Result::ok);
        chip.pass(6000);
        chip.forget();
        chip.pass(30'000);
        const auto all = cycles(chip.seen[13]);
        XCTAssertTrue(!all.empty() && all[0] == (Cycle { 5000, 3500 }));
        letGo(table, app, bit(13));
    });
}

/// What is under a signal that was left: it has to outlast somebody else who had the pin for a while.
- (void)testWhatIsUnderASignalThatStays
{
    onEachChip(^(Chip &chip) {
        chip.pins.pad[14] |= Pins::kPadOff;
        auto channels = chip.channels();
        auto table = chip.table();
        channels.begin();
        table.setChannels(&channels);
        auto first = claimer(1), next = claimer(2);
        table.add(first);
        table.add(next);
        const uint32_t control = chip.pins.control[14];
        const auto isPlain = [&] { return chip.pins.control[14] == control && (chip.pins.pad[14] & Pins::kPadOff) != 0 && !chip.pins.drivesWire(14); };
        table.claim(first, bit(14));
        set(table, 1, { wish(14, 100'000, 30'000) });
        table.keep(first, bit(14), 1);
        letGo(table, first, bit(14));
        table.claim(next, bit(14));
        table.setUp(next, bit(14), kGPIOOutput, kGPIOPullNone, bit(14));
        set(table, 2, { wish(14, 1000, 500) });
        letGo(table, next, bit(14));
        XCTAssertEqual(chip.pwm.global, 4u);
        table.claim(next, bit(14));
        XCTAssertTrue(table.stopSignals(2, bit(14)) == Result::ok);
        XCTAssertTrue(isPlain(), @"not the output that the second one had made of it");
        // The channel is with another pin when it goes back
        table.claim(first, bit(18));
        set(table, 1, { wish(18, 1000, 500) });
        table.setUp(next, bit(14), kGPIOOutput, kGPIOPullNone, 0);
        letGo(table, next, bit(14));
        XCTAssertTrue(isPlain());
        letGo(table, first, bit(18));
    });
}

/// 14 was left with a signal, and somebody uses its channel for 18: whether it comes back depends on who is let go first, and later nothing begins by itself.
- (void)testTheOrderInWhichTheyAreLetGo
{
    for (int order = 0; order < 3; order++) {
        Chip chip;
        auto channels = chip.channels();
        auto table = chip.table();
        channels.begin();
        table.setChannels(&channels);
        auto first = claimer(1), next = claimer(2);
        table.add(first);
        table.add(next);
        table.claim(first, bit(14));
        set(table, 1, { wish(14, 1000, 500) });
        table.keep(first, bit(14), 1);
        letGo(table, first, bit(14));
        table.claim(next, bit(14) | bit(18));
        table.stopSignals(2, bit(14));
        XCTAssertTrue(set(table, 2, { wish(18, 2000, 500) }) == Result::ok);
        if (order == 0) {
            letGo(table, next, bit(14));
            letGo(table, next, bit(18));
        } else if (order == 1) {
            letGo(table, next, bit(18));
            letGo(table, next, bit(14));
        } else {
            letGo(table, next, bit(14) | bit(18));
        }
        XCTAssertEqual(chip.pins.drivesWire(14), order != 0);
        XCTAssertEqual(chip.pwm.global, order != 0 ? 4u : 0u);
        XCTAssertFalse(chip.pins.drivesWire(18));
        XCTAssertTrue(chip.isRight());
    }
}

/// The driver of the controller ends, and the pins' does not.
- (void)testTheEndOfTheController
{
    Chip chip;
    auto channels = chip.channels();
    auto table = chip.table();
    channels.begin();
    table.setChannels(&channels);
    auto app = claimer(1), next = claimer(2);
    table.add(app);
    table.add(next);
    const auto before = chip.state();
    table.claim(app, bit(12) | bit(14));
    table.setUp(app, bit(12), kGPIOOutput, kGPIOPullNone, bit(12));
    set(table, 1, { wish(12, 1000, 500), wish(14, 1000, 500) });
    table.keep(app, bit(14), 1);
    letGo(table, app, bit(14));
    table.claim(next, bit(14));
    table.setChannels(nullptr);
    XCTAssertEqual(chip.pwm.global, 0u);
    XCTAssertTrue(chip.pins.drivesWire(12) && chip.pins.levelOf(12), @"as with kPWMStop");
    XCTAssertFalse(chip.pins.drivesWire(14));
    XCTAssertTrue(set(table, 1, { wish(12, 1000, 500) }) == Result::closed);
    const uint32_t updates = chip.pwm.updates;
    letGo(table, next, bit(14));
    XCTAssertFalse(chip.pins.drivesWire(14), @"the signal that was left cannot come back");
    letGo(table, app, bit(12));
    XCTAssertEqual(chip.pwm.updates, updates);
    table.claim(next, bit(14));
    table.putBack(bit(14));
    letGo(table, next, bit(14));
    XCTAssertTrue(chip.state() == before);
    table.setChannels(&channels);
    XCTAssertTrue(table.claim(app, bit(12)) == Result::ok && set(table, 1, { wish(12, 1000, 500) }) == Result::ok, @"and it can come back");
    XCTAssertEqual(chip.pwm.global, 1u);
}

/// Everything in any order: a channel runs exactly for the pin that has its signal, and nobody else's wire moves.
- (void)testAnyOrder
{
    std::mt19937 random(11);
    static constexpr uint32_t some[] = { 12, 13, 14, 15, 18, 19, 20 };
    for (int round = 0; round < 60; round++) {
        Chip chip;
        chip.pwm.takesWhenSwitchedOn = (round & 1) != 0;
        chip.pwm.flagsWhenSwitchedOn = (round & 2) != 0;
        auto channels = chip.channels();
        auto table = chip.table();
        channels.begin();
        table.setChannels(&channels);
        Claimer apps[3] = { claimer(1), claimer(2), claimer(2) };
        for (Claimer &app : apps) {
            table.add(app);
        }
        const auto before = chip.state();
        for (int step = 0; step < 300; step++) {
            Claimer &app = apps[random() % 3];
            const uint32_t one = some[random() % 7], two = some[random() % 7], mask = bit(one) | bit(two);
            chip.forget();
            uint32_t touched = mask;
            switch (random() % 8) {
            case 0: table.claim(app, mask); break;
            case 1: letGo(table, app, mask); break;
            case 2: case 3: case 4: {
                const uint64_t cycle = 1000 + random() % 50'000;
                set(table, app.process, { wish(one, cycle, random() % (cycle + 1), random() % 2), wish(two, cycle, random() % (cycle + 1)) });
                set(table, app.process, { wish(one, cycle, random() % (cycle + 1), random() % 2) });
                break;
            }
            case 5: table.stopSignals(app.process, mask); break;
            case 6: table.setUp(app, mask, random() % 3, random() % 4, 0); break;
            case 7: table.keep(app, mask, random() % 2); break;
            }
            chip.look();
            uint32_t runs = 0;
            for (uint32_t pin : some) {
                const int channel = Chip::channel(pin, chip.pins.control[pin] & 31);
                if (channel >= 0) {
                    XCTAssertEqual(runs & 1u << channel, 0u, @"two pins have one channel");
                    runs |= 1u << channel;
                }
                if ((touched & bit(pin)) == 0 && channel < 0) {
                    XCTAssertEqual(chip.seen[pin].size(), 1u, @"pin %u moved, and nobody meant it", pin);
                }
            }
            XCTAssertEqual(chip.pwm.global, runs, @"round %d, step %d", round, step);
        }
        for (Claimer &app : apps) {
            letGo(table, app, Pins::kAll);
        }
        table.claim(apps[0], Pins::kAll & ~(0xf00u | bit(2) | bit(3)));
        table.putBack(Pins::kAll & ~(0xf00u | bit(2) | bit(3)));
        letGo(table, apps[0], Pins::kAll);
        XCTAssertTrue(chip.state() == before, @"round %d", round);
        XCTAssertEqual(chip.pwm.global, 0u);
        XCTAssertTrue(chip.isRight());
    }
}

@end
