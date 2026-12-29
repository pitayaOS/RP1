//
//  PinsTests.mm
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs Pins.hpp on the Mac against a model of the pins.
//

#import <XCTest/XCTest.h>
#include <cstring>
#include <random>
#include <string>
#include "../../RP1Header/Pins.hpp"
#include "PinsModel.hpp"

namespace {

using Pins::Claimer;
using Pins::Result;

/// Whoever writes RIO's output register has to be alone with it: its value is remembered beside it.
int inside;
struct Host {
    template <class Function> void whole(Function function) const
    {
        inside++;
        function();
        inside--;
    }
};
using Table = Pins::Table<PinsModel::Registers, Host>;

struct Bank : PinsModel {
    Bank()
    {
        watch = [this](uint32_t at) {
            if ((at & ~0x3000u) == kRIO && inside != 1) {
                complaints.push_back("the output register is written without the lock");
            }
        };
    }
    Table table() { return { io(), rio(), pads(), Host() }; }
    /// What of it a pin has to have again afterwards.
    std::vector<uint32_t> state() const
    {
        std::vector<uint32_t> all(control, control + kPins);
        all.insert(all.end(), pad, pad + kPins);
        all.push_back(out);
        all.push_back(enable);
        return all;
    }
    void forget()
    {
        writes.clear();
        for (auto &one : history) {
            one.erase(one.begin(), one.end() - 1);
        }
    }
};

Claimer claimer(int32_t process, const char *name = "app")
{
    Claimer one;
    one.process = process;
    strlcpy(one.name, name, sizeof(one.name));
    return one;
}

void letGo(Table &table, Claimer &one, uint32_t pins) { table.end(table.release(one, pins)); }

HeaderPin look(const Table &table, uint32_t pin)
{
    HeaderPin pins[kHeaderPins];
    table.look(pins);
    return pins[pin];
}

constexpr uint32_t kI2C1 = 1 << 2 | 1 << 3;
constexpr uint32_t bit(uint32_t pin) { return 1u << pin; }

} // namespace

@interface PinsTests : XCTestCase
@end

@implementation PinsTests

// MARK: - Buses, and pins of others

- (void)testABusTakesItsPinsAndGivesThemBack
{
    Bank bank;
    bank.control[3] = 0x05 | 4 << 5 | 1 << 21;                              // somebody's GPIO, with a mask for its interrupts
    bank.settle();
    const auto before = bank.state();
    auto table = bank.table();
    XCTAssertTrue(table.take(kI2C1, 3, Pins::kI2CPad, "I2C1"));
    XCTAssertEqual(bank.control[2], 0x83u);
    XCTAssertEqual(bank.control[3], 0x83u | 1 << 21, @"the interrupts' bits are not this table's");
    XCTAssertEqual(bank.pad[2], 0x7au);
    XCTAssertEqual(bank.pad[3], 0x7au);
    XCTAssertEqual(bank.writes.size(), 4u);
    XCTAssertEqual(bank.writes[0].at, PinsModel::kIO + 0x1000 + 8 * 2 + 4);  // the function before the pad
    XCTAssertEqual(bank.writes[1].at, PinsModel::kPads + 4 + 4 * 2);
    XCTAssertEqual(look(table, 2).holder, kPinBus);
    XCTAssertEqual(std::string(look(table, 3).name), "I2C1");
    XCTAssertEqual(look(table, 2).function, 3);
    XCTAssertEqual(look(table, 4).holder, kPinFree);
    XCTAssertFalse(table.take(1 << 3, 5, 0, "other"));
    bank.writes.clear();
    table.giveBack(kI2C1);
    XCTAssertEqual(bank.writes[0].at, PinsModel::kPads + 4 + 4 * 2);         // the pad before the function, as it is off then
    XCTAssertTrue(bank.state() == before);
    XCTAssertTrue(table.areFree(kI2C1));
    bank.writes.clear();
    table.giveBack(kI2C1);                                                  // twice does nothing
    XCTAssertEqual(bank.writes.size(), 0u);
}

- (void)testPinsOfOthersAreNeverWritten
{
    Bank bank;
    auto table = bank.table();
    table.reserve(0xf00, false, "a-device-with-a-long-name");
    table.reserve(1 << 14 | 1 << 15, true, "console");
    XCTAssertFalse(table.take(1 << 7 | 1 << 8, 0, 0, "SPI0"));
    XCTAssertFalse(table.take(1 << 14, 4, 0, "x"));
    XCTAssertFalse(table.take(1 << 28, 4, 0, "x"));
    XCTAssertFalse(table.take(1u << 31 | 1 << 2, 4, 0, "x"));
    table.giveBack(Pins::kAll);
    auto app = claimer(100);
    table.add(app);
    for (uint32_t pins : { bit(8), bit(14), bit(7) | bit(11), Pins::kAll }) {
        XCTAssertTrue(table.claim(app, pins) == Result::taken);
        XCTAssertTrue(table.setUp(app, pins, kGPIOOutput, kGPIOPullNone, 0) == Result::notOpen);
        XCTAssertTrue(table.write(app, pins, 0) == Result::notOpen);
        XCTAssertTrue(table.keep(app, pins, 1) == Result::notOpen);
        XCTAssertTrue(table.check(app, pins) == Result::notOpen);
        XCTAssertEqual(table.release(app, pins), 0u);
    }
    XCTAssertEqual(bank.writes.size(), 0u);
    XCTAssertEqual(look(table, 8).holder, kPinDriver);
    XCTAssertEqual(std::string(look(table, 8).name), "a-device-with-a");
    XCTAssertEqual(look(table, 15).holder, kPinConsole);
    XCTAssertEqual(std::string(look(table, 15).name), "console");
    XCTAssertEqual(look(table, 7).holder, kPinFree);
    XCTAssertTrue(table.take(1 << 7, 0, 0, "SPI0"));                        // the refusals took nothing
}

- (void)testABusAndAnAppDoNotTakeFromEachOther
{
    Bank bank;
    auto table = bank.table();
    auto app = claimer(100);
    table.add(app);
    XCTAssertTrue(table.claim(app, bit(2)) == Result::ok);
    XCTAssertFalse(table.take(kI2C1, 3, Pins::kI2CPad, "I2C1"));
    letGo(table, app, bit(2));
    XCTAssertTrue(table.take(kI2C1, 3, Pins::kI2CPad, "I2C1"));
    XCTAssertTrue(table.claim(app, bit(3) | bit(4)) == Result::taken);
    XCTAssertEqual(look(table, 4).holder, kPinFree);
}

// MARK: - Looking

- (void)testLooking
{
    Bank bank;
    bank.outside[5] = bank.outside[6] = bank.outside[8] = PinsModel::high;
    bank.out = 1 << 6;
    bank.pad[5] = 0x40 | 8;
    bank.pad[6] = 0x40 | 4;
    bank.pad[7] = 0x40;
    bank.control[7] = 5 | 3 << 14;
    bank.settle();
    auto table = bank.table();
    XCTAssertEqual(look(table, 5).level, 1);
    XCTAssertEqual(look(table, 5).pull, kGPIOPullUp);
    XCTAssertEqual(look(table, 6).pull, kGPIOPullDown);
    XCTAssertEqual(look(table, 6).latch, 1);
    XCTAssertEqual(look(table, 5).latch, 0);
    XCTAssertEqual(look(table, 7).pull, kGPIOPullNone);
    XCTAssertEqual(look(table, 7).output, 1);
    XCTAssertEqual(look(table, 7).function, 5);
    XCTAssertEqual(look(table, 8).blind, 1);                                // high outside, but nobody can read it
    XCTAssertEqual(look(table, 8).level, 0);
    XCTAssertEqual(table.levels(), 1u << 5 | 1u << 6);
    XCTAssertEqual(bank.writes.size(), 0u);
}

// MARK: - Claims

- (void)testClaimsAreAllOrNoneAndWriteNothing
{
    Bank bank;
    auto table = bank.table();
    auto one = claimer(100, "one"), two = claimer(200, "two");
    table.add(one);
    table.add(two);
    XCTAssertTrue(table.claim(one, bit(4) | bit(5)) == Result::ok);
    XCTAssertTrue(table.claim(one, bit(4) | bit(6)) == Result::ok, @"what it has already is no obstacle");
    XCTAssertTrue(table.claim(two, bit(7) | bit(6)) == Result::taken);
    XCTAssertEqual(look(table, 7).holder, kPinFree);
    XCTAssertEqual(look(table, 6).holder, kPinApp);
    XCTAssertEqual(look(table, 6).process, 100);
    XCTAssertEqual(std::string(look(table, 6).name), "one");
    for (uint32_t bad : { 0u, bit(28), bit(31) | bit(4) }) {
        XCTAssertTrue(table.claim(one, bad) == Result::badArgument);
        XCTAssertTrue(table.setUp(one, bad, kGPIOInput, 0, 0) == Result::badArgument);
        XCTAssertTrue(table.write(one, bad, 0) == Result::badArgument);
        XCTAssertTrue(table.keep(one, bad, 0) == Result::badArgument);
    }
    XCTAssertEqual(bank.writes.size(), 0u);
    one.closed = true;
    XCTAssertTrue(table.claim(one, bit(9)) == Result::closed);
    letGo(table, one, Pins::kAll);
    XCTAssertTrue(table.claim(two, bit(4) | bit(5) | bit(6)) == Result::ok);
}

- (void)testAPinBelongsToTheProcess
{
    Bank bank;
    auto table = bank.table();
    const auto before = bank.state();
    auto first = claimer(100), second = claimer(100), other = claimer(200);
    table.add(first);
    XCTAssertTrue(table.claim(first, bit(4) | bit(5)) == Result::ok);
    table.add(second);                                                      // it opens later, and may use them as well
    table.add(other);
    XCTAssertTrue(table.setUp(first, bit(4), kGPIOOutput, kGPIOPullNone, 0) == Result::ok);
    XCTAssertTrue(table.write(second, bit(4), bit(4)) == Result::ok);
    XCTAssertTrue(table.write(other, bit(4), 0) == Result::notOpen);
    XCTAssertTrue(bank.levelOf(4));
    XCTAssertEqual(table.release(second, bit(4)), 0u, @"it has not claimed it: nothing happens");
    XCTAssertTrue(table.claim(second, bit(4)) == Result::ok);
    XCTAssertEqual(table.release(first, bit(4) | bit(5)), bit(5), @"the other connection still has 4");
    table.end(bit(5));
    XCTAssertTrue(table.write(first, bit(4), 0) == Result::ok);
    XCTAssertTrue(table.write(first, bit(5), 0) == Result::notOpen);
    letGo(table, second, Pins::kAll);
    XCTAssertTrue(table.write(first, bit(4), bit(4)) == Result::notOpen);
    XCTAssertTrue(bank.state() == before);
    table.remove(second);
    table.remove(first);
    XCTAssertTrue(table.claim(other, bit(4) | bit(5)) == Result::ok);
}

- (void)testKeptPins
{
    Bank bank;
    auto table = bank.table();
    const auto before = bank.state();
    auto one = claimer(100, "lamp"), two = claimer(200, "two"), three = claimer(300, "three");
    table.add(one);
    table.add(two);
    table.add(three);
    XCTAssertTrue(table.claim(one, bit(4) | bit(5)) == Result::ok);
    XCTAssertTrue(table.setUp(one, bit(4) | bit(5), kGPIOOutput, kGPIOPullNone, bit(4)) == Result::ok);
    XCTAssertTrue(table.keep(one, bit(4), 1) == Result::ok);
    XCTAssertTrue(table.keep(one, bit(4), 2) == Result::badArgument);
    XCTAssertEqual(look(table, 4).keep, 1);
    letGo(table, one, Pins::kAll);
    const auto left = bank.state();
    XCTAssertTrue(bank.drivesWire(4) && bank.levelOf(4));
    XCTAssertFalse(bank.drivesWire(5));
    XCTAssertEqual(look(table, 4).holder, kPinLeft);
    XCTAssertEqual(look(table, 4).process, 100);
    XCTAssertEqual(look(table, 4).keep, 0);
    XCTAssertEqual(std::string(look(table, 4).name), "lamp");
    XCTAssertEqual(look(table, 5).holder, kPinFree);
    XCTAssertEqual(look(table, 5).process, 0);

    // The next one gets it as it is, and it goes back to that
    XCTAssertTrue(table.claim(two, bit(4)) == Result::ok);
    XCTAssertTrue(bank.state() == left);
    XCTAssertTrue(table.setUp(two, bit(4), kGPIOInput, kGPIOPullUp, 0) == Result::ok);
    letGo(table, two, bit(4));
    XCTAssertTrue(bank.state() == left);
    XCTAssertEqual(look(table, 4).holder, kPinLeft);
    XCTAssertEqual(look(table, 4).process, 100);
    XCTAssertEqual(std::string(look(table, 4).name), "lamp");

    // A bus too
    XCTAssertTrue(table.take(bit(4), 3, Pins::kI2CPad, "bus"));
    table.giveBack(bit(4));
    XCTAssertTrue(bank.state() == left);
    XCTAssertEqual(look(table, 4).holder, kPinLeft);

    // Put back, it stays claimed, and nobody has left it any more
    XCTAssertTrue(table.claim(three, bit(4)) == Result::ok);
    table.putBack(bit(4));
    XCTAssertTrue(bank.state() == before);
    XCTAssertEqual(look(table, 4).process, 300);
    letGo(table, three, bit(4));
    XCTAssertEqual(look(table, 4).holder, kPinFree);
    XCTAssertTrue(bank.state() == before);

    // A wish that is taken back
    XCTAssertTrue(table.claim(one, bit(4)) == Result::ok);
    XCTAssertTrue(table.setUp(one, bit(4), kGPIOOutput, kGPIOPullNone, 0) == Result::ok);
    XCTAssertTrue(table.keep(one, bit(4), 1) == Result::ok);
    XCTAssertTrue(table.keep(one, bit(4), 0) == Result::ok);
    letGo(table, one, bit(4));
    XCTAssertTrue(bank.state() == before);
    XCTAssertTrue(bank.complaints.empty());
}

// MARK: - Setting up and writing

- (void)testSettingUp
{
    Bank bank;
    auto table = bank.table();
    auto app = claimer(100);
    table.add(app);
    XCTAssertTrue(table.setUp(app, bit(4), kGPIOInput, 0, 0) == Result::notOpen);
    XCTAssertTrue(table.claim(app, bit(4) | bit(17)) == Result::ok);
    XCTAssertTrue(table.setUp(app, bit(4), 3, 0, 0) == Result::badArgument);
    XCTAssertTrue(table.setUp(app, bit(4), 0, 4, 0) == Result::badArgument);
    XCTAssertTrue(table.setUp(app, bit(4), 0, 0, bit(17)) == Result::badArgument);
    XCTAssertTrue(table.setUp(app, bit(4), 0, 0, 1ull << 36) == Result::badArgument);
    XCTAssertTrue(table.setUp(app, bit(4), kGPIOAsIs, 0, bit(4)) == Result::badArgument);
    XCTAssertTrue(table.setUp(app, bit(4), 1ull << 32, 0, 0) == Result::badArgument);
    XCTAssertEqual(bank.writes.size(), 0u);

    // Only the pull: a blind pin stays blind, and its control is not written
    XCTAssertTrue(table.setUp(app, bit(4), kGPIOAsIs, kGPIOPullDown, 0) == Result::ok);
    XCTAssertEqual(bank.pad[4], 0x96u);
    XCTAssertEqual(bank.writes.size(), 1u);
    XCTAssertTrue(table.setUp(app, bit(4), kGPIOAsIs, kGPIOPullNone, 0) == Result::ok);
    XCTAssertEqual(bank.pad[4], 0x92u);
    XCTAssertTrue(table.setUp(app, bit(4), kGPIOAsIs, kGPIOPullAsIs, 0) == Result::ok);
    XCTAssertEqual(bank.writes.size(), 2u);

    XCTAssertTrue(table.setUp(app, bit(4), kGPIOInput, kGPIOPullUp, bit(4)) == Result::ok);
    XCTAssertEqual(bank.control[4], 0x85u);
    XCTAssertEqual(bank.pad[4], 0x5au);
    XCTAssertEqual(look(table, 4).latch, 1);
    XCTAssertEqual(look(table, 4).output, 0);
    XCTAssertEqual(table.levels(), bit(4));

    XCTAssertTrue(table.setUp(app, bit(4) | bit(17), kGPIOOutput, kGPIOPullAsIs, bit(17)) == Result::ok);
    XCTAssertEqual(bank.pad[4], 0x5au);
    XCTAssertEqual(bank.pad[17], 0x56u);
    XCTAssertEqual(table.levels(), bit(17));
    XCTAssertEqual(bank.enable, bit(4) | bit(17));
    XCTAssertEqual(bank.writes.back().at, PinsModel::kRIO + 4 + 0x2000);
    XCTAssertEqual(bank.writes.back().value, bit(4) | bit(17), @"they begin to drive in one moment");

    bank.writes.clear();
    XCTAssertTrue(table.write(app, bit(4) | bit(17), bit(4)) == Result::ok);
    XCTAssertEqual(bank.writes.size(), 1u, @"all in one access");
    XCTAssertEqual(table.levels(), bit(4));
    XCTAssertTrue(table.write(app, bit(4), bit(4)) == Result::ok);
    XCTAssertEqual(bank.writes.size(), 1u, @"nothing to change");
    XCTAssertTrue(table.write(app, bit(4), bit(17)) == Result::badArgument);
    XCTAssertTrue(table.write(app, bit(4), 1ull << 40) == Result::badArgument);
    XCTAssertTrue(bank.complaints.empty());
}

/// Every state that a pin can be found in, to every other: the wire has the old level, then the new one, and nothing else on the way.
- (void)testNoWrongLevelOnTheWay
{
    struct Start { uint32_t control, pad; bool out, enable, peripheralDrives, peripheralLevel; };
    std::vector<Start> starts;
    for (uint32_t control : { 0x9fu, 0x85u, 0x83u, 0xf085u, 0xe085u, 0xf09fu }) {   // none, GPIO, a device's, overrides that drive high and low, the flash's select
        for (uint32_t pad : { 0x9au, 0x96u, 0x5au, 0x56u, 0x73u }) {
            for (unsigned rest = 0; rest < 16; rest++) {
                starts.push_back({ control, pad, (rest & 1) != 0, (rest & 2) != 0, (rest & 4) != 0, (rest & 8) != 0 });
            }
        }
    }
    for (const Start &start : starts) {
        for (uint32_t direction : { kGPIOInput, kGPIOOutput }) {
            for (uint32_t choice = 0; choice < 8; choice++) {
                const uint32_t level = choice & 1, pull = choice >> 1;
                for (bool bus : { false, true }) {
                    Bank bank;
                    bank.control[4] = start.control;
                    bank.pad[4] = start.pad;
                    bank.out = start.out ? bit(4) : 0;
                    bank.enable = start.enable ? bit(4) : 0;
                    bank.peripheralDrives[4] = start.peripheralDrives;
                    bank.peripheralLevel[4] = start.peripheralLevel;
                    bank.settle();
                    const auto before = bank.state();
                    auto table = bank.table();
                    auto app = claimer(100);
                    table.add(app);
                    const auto only = [&](const char *what) {
                        // No level but the first and the last one, driven or not, and at most one change between them
                        const auto &seen = bank.history[4];
                        const PinsModel::Seen from = seen.front(), to = seen.back();
                        unsigned changes = 0;
                        for (size_t i = 1; i < seen.size(); i++) {
                            changes += seen[i].level != seen[i - 1].level;
                            const bool fine = !seen[i].driven || seen[i] == from || seen[i] == to;
                            XCTAssertTrue(fine, @"%s: control %x pad %x out %d enable %d device %d %d to %u %u pull %u", what, start.control, start.pad, start.out, start.enable,
                                          start.peripheralDrives, start.peripheralLevel, direction, level, pull);
                        }
                        XCTAssertEqual(changes, from.level != to.level ? 1u : 0u, @"%s: control %x pad %x out %d enable %d device %d %d to %u %u pull %u", what, start.control, start.pad,
                                       start.out, start.enable, start.peripheralDrives, start.peripheralLevel, direction, level, pull);
                    };
                    if (bus) {
                        if (start.peripheralDrives) {
                            continue;                                       // the bus's controller is quiet
                        }
                        bank.forget();
                        XCTAssertTrue(table.take(bit(4), 3, Pins::kI2CPad, "I2C1"));
                        only("a bus takes");
                        bank.forget();
                        table.giveBack(bit(4));
                        only("a bus gives back");
                    } else {
                        XCTAssertTrue(table.claim(app, bit(4)) == Result::ok);
                        bank.forget();
                        XCTAssertTrue(table.setUp(app, bit(4), direction, pull, level << 4) == Result::ok);
                        only("set up");
                        XCTAssertEqual(bank.drivesWire(4), direction == kGPIOOutput);
                        XCTAssertTrue(direction != kGPIOOutput || bank.levelOf(4) == (level != 0));
                        bank.forget();
                        letGo(table, app, bit(4));
                        only("released");
                    }
                    XCTAssertTrue(bank.state() == before);
                    XCTAssertTrue(bank.complaints.empty());
                }
            }
        }
    }
}

/// Two pins change at once while somebody looks at all of them: it sees both before or both after.
- (void)testLookingSeesOneMoment
{
    for (unsigned moment = 0; moment < 100; moment++) {
        Bank bank;
        bank.pad[5] = bank.pad[26] = 0x52;
        bank.outside[5] = PinsModel::high;
        bank.outside[26] = PinsModel::low;
        bank.settle();
        auto table = bank.table();
        unsigned accesses = 0;
        bank.before = [&] {
            if (accesses++ == moment) {
                bank.outside[5] = PinsModel::low;
                bank.outside[26] = PinsModel::high;
                bank.settle();
            }
        };
        HeaderPin pins[kHeaderPins];
        table.look(pins);
        bank.before = nullptr;
        XCTAssertNotEqual(pins[5].level, pins[26].level, @"moment %u", moment);
    }
}

- (void)testAWriteThatMeetsTheClose
{
    Bank bank;
    auto table = bank.table();
    auto app = claimer(100), other = claimer(100);
    table.add(app);
    table.add(other);
    uint32_t all = 0, own = 0;
    table.count(100, all, own);
    XCTAssertTrue(all == 2 && own == 2);
    table.count(200, all, own);
    XCTAssertTrue(all == 2 && own == 0);
    XCTAssertTrue(table.claim(app, bit(4)) == Result::ok);
    app.closed = true;
    letGo(table, app, Pins::kAll);
    XCTAssertTrue(table.write(app, bit(4), 0) == Result::closed);
    XCTAssertTrue(table.write(other, bit(4), 0) == Result::notOpen);
}

- (void)testTheInterruptsBitsAreNotTouched
{
    Bank bank;
    auto table = bank.table();
    auto app = claimer(100);
    table.add(app);
    XCTAssertTrue(table.claim(app, bit(4)) == Result::ok);
    bank.before = [&] { bank.control[4] ^= 3u << 20; };                     // the interrupt may come at any moment, and changes them
    unsigned accesses = 0;
    const auto count = bank.before;
    bank.before = [&] { count(); accesses++; };
    table.setUp(app, bit(4), kGPIOOutput, kGPIOPullUp, bit(4));
    table.setUp(app, bit(4), kGPIOInput, kGPIOPullUp, bit(4));
    table.putBack(bit(4));
    letGo(table, app, bit(4));
    bank.before = nullptr;
    XCTAssertEqual(bank.control[4], 0x9fu | (accesses % 2 != 0 ? 3u << 20 : 0));
}

- (void)testAnythingInAnyOrder
{
    std::mt19937 random(1);
    for (int round = 0; round < 200; round++) {
        Bank bank;
        auto table = bank.table();
        table.reserve(0xf00, false, "flash");
        const auto before = bank.state();
        std::vector<Claimer> apps = { claimer(100), claimer(100), claimer(200), claimer(300) };
        for (auto &app : apps) {
            table.add(app);
        }
        for (int step = 0; step < 100; step++) {
            auto &app = apps[random() % apps.size()];
            const uint32_t pins = bit(random() % 6) | bit(random() % 12);
            switch (random() % 7) {
            case 0: case 1: table.claim(app, pins); break;
            case 2: letGo(table, app, pins); break;
            case 3: case 4: table.setUp(app, pins, random() % 3, random() % 4, 0); break;
            case 5: table.write(app, pins, random() & pins); break;
            case 6: if (table.check(app, pins) == Result::ok) { table.putBack(pins); } break;
            }
            for (uint32_t pin = 8; pin < 12; pin++) {
                XCTAssertEqual(bank.history[pin].size(), 1u);
            }
            for (const auto &one : apps) {
                for (const auto &two : apps) {
                    XCTAssertTrue(one.process == two.process ? one.owned == two.owned : (one.owned & two.owned) == 0);
                }
                XCTAssertEqual(one.claims & ~one.owned, 0u);
            }
        }
        for (auto &app : apps) {
            letGo(table, app, Pins::kAll);
            table.remove(app);
        }
        XCTAssertTrue(bank.state() == before);
        XCTAssertTrue(table.areFree(Pins::kAll & ~0xf00u));
        XCTAssertTrue(bank.complaints.empty());
    }
}

// MARK: - A bus's lines

- (void)testLinesByHand
{
    Bank bank;
    bank.outside[2] = bank.outside[3] = PinsModel::nothing;                 // pull-ups hold them
    auto table = bank.table();
    XCTAssertTrue(table.take(kI2C1, 3, Pins::kI2CPad, "I2C1"));
    Pins::Lines<PinsModel::Registers> lines(bank.io(), 2, 3);
    XCTAssertTrue(lines.data() && lines.clock());
    lines.hold(true, false);
    XCTAssertTrue(!lines.data() && lines.clock());
    lines.hold(false, true);
    XCTAssertTrue(lines.data() && !lines.clock());
    for (uint32_t pin : { 2, 3 }) {
        for (const auto &seen : bank.history[pin]) {
            XCTAssertFalse(seen.driven && seen.level, "a line is driven high");
        }
    }
    lines.release();
    XCTAssertEqual(bank.control[2], 0x83u);
    XCTAssertEqual(bank.control[3], 0x83u);
}

@end
