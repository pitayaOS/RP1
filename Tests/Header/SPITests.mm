// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  SPITests.mm: SPI.hpp against a model of the controller
//
#import <XCTest/XCTest.h>
#include <memory>
#include <random>
#include "../../RP1Header/SPI.hpp"
#include "PinsModel.hpp"
#include "SPIModel.hpp"

namespace {

struct Registers {
    SPIModel *model;
    uint32_t read(uint32_t at) const { return model->read(at); }
    void write(uint32_t at, uint32_t value) const { model->write(at, value); }
};

struct Host {
    SPIModel *model;
    std::function<void()> service, onTime;                                  // onTime: the thread is away, just before it reads the clock and just after
    uint64_t latency = 3000, endsAt = UINT64_MAX;
    bool woken = false;
    unsigned services = 0, sleeps = 0;
    uint64_t nanoseconds()
    {
        if (onTime) { onTime(); }
        model->run(20);
        const uint64_t time = model->now;
        if (onTime) { onTime(); }
        return time;
    }
    void pause(uint64_t ns) { model->run(ns); }
    void wake() { woken = true; }
    bool ending() const { return model->now >= endsAt; }
    void select(bool on) { model->select(on); }
    template <class Function> void whole(Function function) { function(); }
    void sleep(uint64_t until)
    {
        sleeps++;
        while (!woken && model->now < until && !ending()) {
            if (model->interrupt()) {
                model->run(latency);
                services++;
                XCTAssertLessThan(services, 100000u);
                service();
            } else {
                model->run(model->there && model->busy() ? 500 : std::min(until, endsAt) - model->now);       // else nothing happens until then
            }
        }
        woken = false;
    }
};

using Controller = SPIBus::Controller<Registers, Host>;

struct Test {
    SPIModel model;
    Host host { &model, {}, {} };
    Controller controller { Registers { &model }, host };
    SPIBus::Settings settings;
    std::vector<uint8_t> in, out;
    SPIBus::Result result;

    Test() { host.service = [this] { controller.service(); }; }

    bool go(std::vector<SPIPart> parts, uint32_t speed = 1'000'000, uint32_t mode = 0, uint32_t flags = 0)
    {
        if (!settings.set(mode, speed, flags)) { return false; }
        size_t writes = 0, reads = 0;
        for (const SPIPart &part : parts) {
            writes += part.flags & kSPIWrite ? part.length : 0;
            reads += part.flags & kSPIRead ? part.length : 0;
        }
        std::mt19937 random(uint32_t(writes + 1));
        in.resize(writes);
        for (uint8_t &byte : in) { byte = uint8_t(random()); }
        out.assign(reads, 0xee);
        SPIBus::List list;
        if (!list.check(parts.data(), parts.size(), writes, reads, settings)) { return false; }
        model.wire.clear();
        model.selects.clear();
        result = controller.transfer(list, in.data(), out.data(), settings);
        return true;
    }
    std::vector<uint8_t> sent() const { std::vector<uint8_t> all; for (const auto &byte : model.wire) { all.push_back(byte.out); } return all; }
    std::string wrong() const { return model.wrong.empty() ? "" : model.wrong[0]; }
};

std::vector<uint8_t> inverted(std::vector<uint8_t> bytes) { for (uint8_t &byte : bytes) { byte = uint8_t(~byte); } return bytes; }
constexpr uint32_t kBoth = kSPIRead | kSPIWrite;

constexpr SPIBus::Wiring kSPI1 = { 0x54000, "SPI1", 0, 21, 20, 19, { 18, 17, 16 }, 3 };
struct Alone { template <class Function> void whole(Function function) const { function(); } };

/// The bus and its pins; the devices are at GPIO 18, 17 and 16.
struct Board {
    using Table = Pins::Table<PinsModel::Registers, Alone>;
    using Wires = SPIBus::Wires<Table>;
    PinsModel pins;
    Table table { pins.io(), pins.rio(), pins.pads(), Alone() };
    Wires wires { kSPI1 };

    Board()
    {
        for (uint32_t pin : { 20, 21 }) { pins.peripheralDrives[pin] = true; }
        pins.peripheralDrives[19] = true;                                   // the controller can drive this one too: only its pad keeps it off
        pins.settle();
        // While the clock's pin is the controller's, no chip select may be where it selects, but for the transfer's
        pins.watch = [this](uint32_t) { check(); };
    }
    std::vector<std::pair<uint32_t, bool>> idle;                            // pin and level: never otherwise while the clock's pin is the controller's
    std::string wrong;
    void check()
    {
        for (const auto &[pin, level] : idle) {
            if (pins.drivesWire(21) && (!pins.drivesWire(pin) || pins.levelOf(pin) != level)) { wrong = "pin " + std::to_string(pin); }
        }
    }
    bool setUp(Wires::User &user, uint32_t select, uint32_t flags = 0)
    {
        SPIBus::Settings settings;
        return settings.set(0, 1'000'000, flags) && wires.setUp(table, user, select, settings);
    }
    /// The bus's pins, as everybody sees them.
    uint32_t held() const
    {
        HeaderPin all[kHeaderPins];
        table.look(all);
        uint32_t mask = 0;
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) { mask |= all[pin].holder == kPinBus && std::string(all[pin].name) == "SPI1" ? 1u << pin : 0; }
        return mask;
    }
    std::vector<uint32_t> state() const
    {
        std::vector<uint32_t> all(pins.control, pins.control + 28);
        all.insert(all.end(), pins.pad, pins.pad + 28);
        all.push_back(pins.out);
        all.push_back(pins.enable);
        return all;
    }
};
constexpr uint32_t at(std::initializer_list<uint32_t> pins) { uint32_t mask = 0; for (uint32_t pin : pins) { mask |= 1u << pin; } return mask; }

} // namespace

@interface SPITests : XCTestCase
@end

@implementation SPITests

- (void)testBegin
{
    for (uint32_t places : { 8, 16, 64, 256 }) {
        Test t;
        t.model.places = places;
        XCTAssertTrue(t.controller.begin());
        XCTAssertEqual(t.controller.places(), places);
        XCTAssertTrue(t.controller.hasWords());
        XCTAssertTrue(t.model.wire.empty());                // nothing has reached a pin
        XCTAssertEqual(t.model.enable, 0u);
        XCTAssertEqual(t.wrong(), "");
    }
    Test bytes;
    bytes.model.words = false;
    XCTAssertTrue(bytes.controller.begin());
    XCTAssertFalse(bytes.controller.hasWords());
    Test gone;
    gone.model.there = false;
    XCTAssertFalse(gone.controller.begin());
    Test stuck;
    stuck.model.stuck = true;
    XCTAssertFalse(stuck.controller.begin());
}

- (void)testSpeeds
{
    using SPIBus::Settings;
    XCTAssertEqual(Settings::dividerOf(50'000'000), 4u);
    XCTAssertEqual(Settings::dividerOf(4'000'000'000), 4u);     // rounded down to the fastest
    XCTAssertEqual(Settings::dividerOf(49'999'999), 6u);
    XCTAssertEqual(Settings::dividerOf(33'333'333), 6u);
    XCTAssertEqual(Settings::dividerOf(33'333'332), 8u);
    XCTAssertEqual(Settings::dividerOf(8'333'333), 24u);
    for (uint32_t by = 4; by <= 65532; by += 2) {               // what the driver tells is what one gets for it
        XCTAssertEqual(Settings::speedOf(Settings::dividerOf(Settings::speedOf(by))), Settings::speedOf(by));
    }
    XCTAssertEqual(Settings::dividerOf(1'000'000), 200u);
    XCTAssertEqual(Settings::dividerOf(SPIBus::kSlowest), 65532u);          // 3051 Hz; one less would need more than the divider's 16 bits
    XCTAssertEqual(Settings::dividerOf(SPIBus::kSlowest - 1), 0u);
    XCTAssertEqual(Settings::dividerOf(0), 0u);
    std::mt19937 random(1);
    for (int i = 0; i < 100000; i++) {
        const uint32_t speed = SPIBus::kSlowest + random() % 50'000'000, by = Settings::dividerOf(speed);
        XCTAssertTrue(by >= 4 && by <= 65534 && by % 2 == 0 && 200'000'000 / by <= speed);
        XCTAssertTrue(by == 4 || 200'000'000 / (by - 2) > speed, "%u", speed);
    }
    Settings settings;
    XCTAssertFalse(settings.set(4, 1'000'000, 0));
    XCTAssertFalse(settings.set(1ull << 32, 1'000'000, 0));
    XCTAssertFalse(settings.set(0, 1'000'000, 8));
    XCTAssertFalse(settings.set(0, 0, 0));
}

- (void)testTransfers
{
    for (bool words : { true, false }) {
        for (uint32_t speed : { 100'000, 1'000'000, 2'400'000, 8'000'000, 20'000'000, 50'000'000 }) {
            for (uint32_t length : { 1, 2, 3, 4, 5, 63, 64, 65, 67, 128, 255, 1000, 4099 }) {
                for (uint32_t flags : { kBoth, uint32_t(kSPIWrite), uint32_t(kSPIRead), 0u }) {
                    Test t;
                    t.model.words = words;
                    XCTAssertTrue(t.controller.begin());
                    XCTAssertTrue(t.go({ { length, 0, 0, flags } }, speed));
                    XCTAssertEqual(t.result.outcome, uint32_t(kTransferDone));
                    XCTAssertEqual(t.result.bytes, length);
                    const std::vector<uint8_t> sent = flags & kSPIWrite ? t.in : std::vector<uint8_t>(length, 0);
                    XCTAssertTrue(t.sent() == sent, "%u bytes at %u, flags %u", length, speed, flags);
                    XCTAssertTrue(!(flags & kSPIRead) || t.out == inverted(sent), "%u bytes at %u, flags %u", length, speed, flags);
                    XCTAssertEqual(t.model.selects.size(), 2u);
                    XCTAssertFalse(t.model.selected);
                    XCTAssertEqual(t.model.enable, 0u);
                    XCTAssertEqual(t.model.mask, 0u);
                    XCTAssertEqual(t.wrong(), "");
                }
            }
        }
    }
}

- (void)testModesAndSpeedsOfParts
{
    Test t;
    XCTAssertTrue(t.controller.begin());
    for (uint32_t mode = 0; mode < 4; mode++) {
        XCTAssertTrue(t.go({ { 3, 0, 0, kSPIWrite }, { 200, 8'000'000, 50, kSPIRead }, { 2, 0, 0, kSPIDeselectAfter | kSPIWrite }, { 0, 0, 700, 0 }, { 5, 0, 0, kBoth } }, 500'000, mode));
        XCTAssertEqual(t.result.bytes, 210u);
        XCTAssertEqual(t.model.wire.size(), 210u);
        for (size_t i = 0; i < t.model.wire.size(); i++) {
            XCTAssertEqual(t.model.wire[i].mode, (mode & 1) | (mode & 2));
            XCTAssertEqual(t.model.wire[i].divider, i >= 3 && i < 203 ? 26u : 400u);
        }
        XCTAssertEqual(t.model.wire[2].out, t.in[2]);
        XCTAssertEqual(t.model.wire[203].out, t.in[3]);
        XCTAssertEqual(t.model.wire[205].out, t.in[5]);
        XCTAssertEqual(t.out[200], uint8_t(~t.in[5]));
        XCTAssertEqual(t.model.selects.size(), 4u);                         // up once in between
        XCTAssertGreaterThanOrEqual(t.model.wire[203].end - t.model.wire[202].end, 50'000u + 16'000u);
        XCTAssertGreaterThanOrEqual(t.model.wire[205].end - t.model.wire[204].end, 700'000u);
        XCTAssertLessThan(t.model.wire[205].end - t.model.wire[204].end, 900'000u);
        XCTAssertEqual(t.wrong(), "");
    }
}

- (void)testNoGapsAtTheSpeedOfLEDs
{
    Test t;
    t.host.latency = 300'000;                                               // of the 427 us that half a queue lasts
    XCTAssertTrue(t.controller.begin());
    XCTAssertTrue(t.go({ { 60000, 0, 0, kSPIWrite } }, 2'400'000));
    XCTAssertEqual(t.result.gaps, 0u);
    XCTAssertGreaterThan(t.host.services, 100u);
    const uint64_t took = t.model.wire.back().end - t.model.wire.front().end;
    XCTAssertLessThan(took, 60000ull * 8 * 420 * 1001 / 1000 + 10'000);
    t.host.latency = 900'000;
    XCTAssertTrue(t.go({ { 60000, 0, 0, kSPIWrite } }, 2'400'000));
    XCTAssertGreaterThan(t.result.gaps, 100u);                              // and it says so
    XCTAssertTrue(t.sent() == t.in);
}

/// An interrupt that finds the queue empty while the last frame is still leaving is in time.
- (void)testGapsAreThoseOnTheWire
{
    unsigned without = 0, with = 0;
    for (uint64_t latency = 380'000; latency < 480'000; latency += 2000) {
        Test t;
        t.host.latency = latency;
        XCTAssertTrue(t.controller.begin());
        XCTAssertTrue(t.go({ { 6000, 0, 0, kSPIWrite } }, 2'400'000));
        const uint64_t frame = SPIBus::Settings::nanoseconds(t.settings.divider, 32);
        uint32_t real = 0;
        for (size_t i = 4; i < t.model.wire.size(); i += 4) {
            real += t.model.wire[i].end - t.model.wire[i - 4].end > frame;
        }
        XCTAssertLessThanOrEqual(t.result.gaps, real, "%llu ns", latency);
        XCTAssertTrue(real == 0 || t.result.gaps != 0 || latency < 445'000, "%llu ns: %u", latency, real);
        (real == 0 ? without : with)++;
    }
    XCTAssertTrue(without > 5 && with > 5, "%u without, %u with", without, with);
}

- (void)testReturnsWhenTheLastByteHasLeft
{
    for (uint32_t flags : { kBoth, uint32_t(kSPIWrite) }) {
        Test t;
        XCTAssertTrue(t.controller.begin());
        XCTAssertTrue(t.go({ { 5000, 0, 0, flags } }, 1'000'000));
        XCTAssertGreaterThan(t.host.services, 10u);
        XCTAssertLessThan(t.model.now - t.model.wire.back().end, 200'000u);
    }
}

- (void)testFastOnesTakeNoInterrupt
{
    Test t;
    XCTAssertTrue(t.controller.begin());
    XCTAssertTrue(t.go({ { 65536, 0, 0, kBoth } }, 50'000'000));
    XCTAssertEqual(t.host.services, 0u);
    XCTAssertTrue(t.out == inverted(t.in));
    XCTAssertTrue(t.go({ { 65536, 0, 0, kBoth } }, 1'000'000));
    XCTAssertGreaterThan(t.host.services, 100u);
    XCTAssertTrue(t.out == inverted(t.in));
}

- (void)testCalledAway
{
    for (unsigned seed = 0; seed < 30; seed++) {
        std::mt19937 random(seed);
        Test t;
        XCTAssertTrue(t.controller.begin());
        t.model.onRead = [&] { if (random() % 50 == 0) { t.model.run(random() % 3'000'000); } };
        XCTAssertTrue(t.go({ { 2000, 0, 0, kBoth }, { 3001, 20'000'000, 0, kBoth } }, 700'000));
        XCTAssertEqual(t.result.outcome, uint32_t(kTransferDone));
        XCTAssertTrue(t.out == inverted(t.in));
        XCTAssertEqual(t.wrong(), "");
    }
}

/// For longer than the driver has patience: a time that is over says nothing until it has looked once more.
- (void)testCalledAwayForLong
{
    for (unsigned seed = 0; seed < 400; seed++) {
        std::mt19937 random(seed);
        Test t;
        // Before or after an access, or between two looks at the clock
        unsigned until = random() % (seed % 2 ? 60 : 400);
        const auto away = [&] { if (until != 0 && --until == 0) { t.model.run(300'000'000); } };
        t.model.onRead = away;
        t.host.onTime = away;
        if (seed % 4 == 0) {
            XCTAssertTrue(t.controller.begin(), "seed %u", seed);
            continue;
        }
        t.model.onRead = nullptr; t.host.onTime = nullptr;
        XCTAssertTrue(t.controller.begin());
        t.model.onRead = away; t.host.onTime = away;
        XCTAssertTrue(t.go({ { 300, 0, 0, seed % 8 < 4 ? kBoth : uint32_t(kSPIWrite) } }, seed % 3 ? 700'000 : seed % 2 ? 9'000'000 : 20'000'000));      // the second: slower than a look, and still the thread's
        XCTAssertEqual(t.result.outcome, uint32_t(kTransferDone), "seed %u", seed);
        XCTAssertEqual(t.result.bytes, 300u);
        XCTAssertEqual(t.wrong(), "");
    }
}

- (void)testAControllerThatStops
{
    for (uint32_t speed : { 100'000, 30'000'000 }) {
        Test t;
        XCTAssertTrue(t.controller.begin());
        t.model.device = [&](uint8_t, size_t count) { t.model.stuck = count >= 500; return uint8_t(0); };
        const uint64_t start = t.model.now;
        XCTAssertTrue(t.go({ { 2000, 0, 0, kBoth }, { 10, 0, 0, kSPIWrite } }, speed));
        XCTAssertEqual(t.result.outcome, uint32_t(kTransferTimeout));
        XCTAssertTrue(t.result.bytes <= 504 && t.result.bytes >= 300, "%u", t.result.bytes);
        XCTAssertLessThan(t.model.now - start, 500'000'000u);
        XCTAssertFalse(t.model.selected);
        XCTAssertEqual(t.model.enable, 0u);
        XCTAssertEqual(t.wrong(), "");
    }
}

/// It works again after it was off: what follows in the list must not be sent all the same.
/// Everything reads as ones. For good, after so many bytes, or only once.
- (void)testAnRP1ThatDoesNotAnswer
{
    for (uint32_t speed : { 100'000, 1'000'000, 50'000'000 }) {
        for (uint32_t flags : { kBoth, uint32_t(kSPIWrite) }) {
            for (size_t after : { 0, 3, 90 }) {
                Test t;
                XCTAssertTrue(t.controller.begin());
                t.model.there = after != 0;
                t.model.device = [&](uint8_t, size_t count) { t.model.there = count < after; return uint8_t(0); };
                const uint64_t start = t.model.now;
                XCTAssertTrue(t.go({ { after == 3 ? 4u : 100u, 0, 0, flags } }, speed));
                XCTAssertEqual(t.result.outcome, uint32_t(kTransferTimeout));
                XCTAssertLessThan(t.model.now - start, 500'000'000u, "%u Hz, after %zu", speed, after);
            }
        }
    }
    for (uint32_t speed : { 1'000'000, 10'000'000 }) {
        for (unsigned one = 1; one < 400; one++) {
            Test t;
            XCTAssertTrue(t.controller.begin());
            t.model.blind = one;
            const uint64_t start = t.model.now;
            XCTAssertTrue(t.go({ { 401, 0, 0, kSPIWrite } }, speed));
            XCTAssertEqual(t.wrong(), "", "%u Hz, read %u", speed, one);
            XCTAssertLessThan(t.model.now - start, 500'000'000u, "%u Hz, read %u", speed, one);
        }
    }
}

- (void)testNothingFollowsAStop
{
    for (uint32_t speed : { 100'000, 30'000'000 }) {
        Test t;
        XCTAssertTrue(t.controller.begin());
        t.model.device = [&](uint8_t, size_t count) { t.model.stuck = t.model.stuck || count == 500; return uint8_t(0); };
        t.model.onRead = [&] { t.model.stuck = t.model.stuck && (t.model.enable & 1) != 0; };
        XCTAssertTrue(t.go({ { 2000, 0, 0, kBoth }, { 200, 0, 0, kSPIWrite } }, speed));
        XCTAssertEqual(t.result.outcome, uint32_t(kTransferTimeout));
        XCTAssertLessThanOrEqual(t.model.wire.size(), 504u);
        XCTAssertEqual(t.wrong(), "");
    }
}

- (void)testEndsEarly
{
    for (uint32_t speed : { 50'000, 5'000'000, 50'000'000 }) {
        Test t;
        XCTAssertTrue(t.controller.begin());
        t.host.endsAt = t.model.now + 2'000'000;
        XCTAssertTrue(t.go({ { 60000, 0, 0, kSPIWrite } }, speed));
        XCTAssertTrue(t.result.aborted);
        XCTAssertLessThan(t.model.now, t.host.endsAt + 1'000'000);
        XCTAssertFalse(t.model.selected);
        XCTAssertEqual(t.model.enable, 0u);
        XCTAssertEqual(t.wrong(), "");
    }
    Test t;
    XCTAssertTrue(t.controller.begin());
    t.host.endsAt = t.model.now + 2'000'000;
    XCTAssertTrue(t.go({ { 1, 0, 5'000'000, kSPIWrite } }));                // in a pause of 5 s
    XCTAssertTrue(t.result.aborted);
    XCTAssertLessThan(t.model.now, t.host.endsAt + 1'000'000);
}

// MARK: - The pins

- (void)testOnlyThePinsThatAreNeeded
{
    struct { uint32_t select, flags, pins; } const cases[] = {
        { 0, 0, at({ 18, 19, 20, 21 }) }, { 1, 0, at({ 17, 19, 20, 21 }) }, { 2, kSPISelectHigh, at({ 16, 19, 20, 21 }) }, { 0, kSPIOnlyWrites, at({ 18, 20, 21 }) },
        { kSPINoChipSelect, 0, at({ 19, 20, 21 }) }, { kSPINoChipSelect, kSPIOnlyWrites | kSPINoClock, at({ 20 }) },
    };
    for (const auto &one : cases) {
        Board b;
        const auto before = b.state();
        Board::Wires::User user;
        b.wires.add(user);
        XCTAssertEqual(b.held(), 0u);                                       // an open takes nothing
        if (one.select < 3) { b.idle = { { 18 - one.select, !(one.flags & kSPISelectHigh) } }; }
        XCTAssertTrue(b.setUp(user, one.select, one.flags));
        XCTAssertEqual(b.held(), one.pins);
        XCTAssertEqual(b.wires.hasClock(), (one.pins & at({ 21 })) != 0);
        XCTAssertFalse(b.pins.drivesWire(19));                              // the device's
        XCTAssertTrue(!(one.pins & at({ 19 })) || (b.pins.pad[19] & 0xcc) == 0xc8);
        XCTAssertTrue(b.pins.drivesWire(20));
        if (one.select < 3) {
            const uint32_t pin = 18 - one.select;
            const bool idle = !(one.flags & kSPISelectHigh);
            b.idle.clear();
            XCTAssertTrue(b.pins.drivesWire(pin) && b.pins.levelOf(pin) == idle);
            b.wires.begin(user);
            b.wires.select(b.table, true);
            XCTAssertEqual(b.pins.levelOf(pin), !idle);
            b.wires.select(b.table, false);
            XCTAssertEqual(b.pins.levelOf(pin), idle);
            b.wires.end(b.table);
            for (const auto &seen : b.pins.history[pin]) { XCTAssertTrue(seen.driven || !seen.level); }
            b.idle = { { pin, idle } };
        }
        b.wires.remove(b.table, user);
        XCTAssertEqual(b.wrong, "");
        XCTAssertTrue(b.state() == before);
        XCTAssertEqual(b.held(), 0u);
        XCTAssertTrue(b.pins.complaints.empty());
    }
}

/// From every state that a pin can be in: no level on the wire but the old one and the idle one.
- (void)testTheChipSelectHasItsLevelFromTheFirstMoment
{
    for (uint32_t old = 0; old < 32; old++) {
        for (bool high : { false, true }) {
            Board b;
            const uint32_t pin = 18;
            b.pins.control[pin] = 0x80 | (old & 1 ? 5 : 31);
            b.pins.pad[pin] = (old & 2 ? 0x80 : 0) | (old & 4 ? 0x48 : 0x44);
            b.pins.out = old & 8 ? 1u << pin : 0;
            b.pins.enable = old & 16 ? 1u << pin : 0;
            b.pins.settle();
            Board fresh;
            fresh.pins = b.pins;
            fresh.pins.history[pin].clear();
            fresh.pins.settle();
            const auto before = fresh.state();
            const bool level = fresh.pins.levelOf(pin);
            Board::Table table(fresh.pins.io(), fresh.pins.rio(), fresh.pins.pads(), Alone());
            table.takeOutput(1u << pin, high, Pins::kSPISelectPad, "SPI1");
            XCTAssertTrue(fresh.pins.drivesWire(pin) && fresh.pins.levelOf(pin) == high);
            XCTAssertLessThanOrEqual(fresh.pins.history[pin].size(), 3u);
            unsigned changes = 0;
            for (size_t i = 1; i < fresh.pins.history[pin].size(); i++) { changes += fresh.pins.history[pin][i].level != fresh.pins.history[pin][i - 1].level; }
            XCTAssertEqual(changes, level != high ? 1u : 0u, "state %u, to %d", old, high);
            table.giveBack(1u << pin);
            XCTAssertTrue(fresh.state() == before);
        }
    }
}

- (void)testSeveralDevices
{
    Board b;
    const auto before = b.state();
    Board::Wires::User display, sensor, strip, again;
    for (auto *user : { &display, &sensor, &strip, &again }) { b.wires.add(*user); }
    XCTAssertTrue(b.wires.isAlone(display) && b.wires.isAlone(strip));      // open is not set up
    XCTAssertTrue(b.setUp(strip, kSPINoChipSelect, kSPIOnlyWrites | kSPINoClock));
    XCTAssertTrue(b.wires.isAlone(strip) && !b.wires.isAlone(display));
    XCTAssertEqual(b.held(), at({ 20 }));
    XCTAssertTrue(b.setUp(display, 0, kSPIOnlyWrites));
    XCTAssertFalse(b.wires.isAlone(strip) || b.wires.isAlone(display) || b.wires.isAlone(sensor));
    XCTAssertEqual(b.held(), at({ 18, 20, 21 }));
    XCTAssertTrue(b.setUp(sensor, 1));
    XCTAssertEqual(b.held(), at({ 17, 18, 19, 20, 21 }));
    // One connection is one device
    const auto now = b.state();
    XCTAssertFalse(b.setUp(again, 1));
    XCTAssertFalse(b.setUp(sensor, 0));
    XCTAssertTrue(b.state() == now);
    XCTAssertTrue(b.setUp(sensor, 1, kSPISelectHigh));                      // its own again, turned round
    XCTAssertFalse(b.pins.levelOf(17));
    b.wires.remove(b.table, display);
    XCTAssertEqual(b.held(), at({ 17, 19, 20, 21 }));
    XCTAssertTrue(b.setUp(sensor, kSPINoChipSelect, kSPIOnlyWrites));
    XCTAssertEqual(b.held(), at({ 20, 21 }));
    XCTAssertTrue(b.setUp(again, 1));
    b.wires.remove(b.table, sensor);
    b.wires.remove(b.table, again);
    XCTAssertEqual(b.held(), at({ 20 }));
    XCTAssertTrue(b.wires.isAlone(strip));
    b.wires.remove(b.table, strip);
    XCTAssertTrue(b.state() == before);
}

- (void)testAPinOfSomebodyElse
{
    for (uint32_t pin : { 18, 19, 20, 21 }) {
        Board b;
        Pins::Claimer app;
        app.process = 7;
        b.table.add(app);
        XCTAssertEqual(b.table.claim(app, 1u << pin), Pins::Result::ok);
        const auto before = b.state();
        Board::Wires::User user, only;
        b.wires.add(user);
        b.wires.add(only);
        XCTAssertFalse(b.setUp(user, 0));
        XCTAssertTrue(b.state() == before);
        XCTAssertEqual(b.held(), 0u);
        XCTAssertEqual(b.setUp(only, kSPINoChipSelect, kSPIOnlyWrites | kSPINoClock), pin != 20);
        // What is refused leaves the settings from before, the pins too
        const uint32_t held = b.held();
        XCTAssertFalse(b.setUp(only, 0));
        XCTAssertEqual(b.held(), held);
    }
}

- (void)testAClosedConnectionWhoseTransferStillRuns
{
    Board b;
    const auto before = b.state();
    auto user = std::make_unique<Board::Wires::User>();
    Board::Wires::User other, next;
    b.wires.add(*user);
    b.wires.add(other);
    XCTAssertTrue(b.setUp(*user, 0));
    b.wires.begin(*user);
    b.wires.select(b.table, true);
    b.wires.remove(b.table, *user);
    user.reset();
    XCTAssertEqual(b.held(), at({ 18, 19, 20, 21 }));
    XCTAssertFalse(b.pins.levelOf(18));
    XCTAssertTrue(b.setUp(other, 1));                                       // nobody waits for it
    XCTAssertTrue(b.pins.levelOf(17));
    XCTAssertFalse(b.pins.levelOf(18));
    // Who comes next for the same device leaves it selected, and cannot turn it round
    b.wires.add(next);
    XCTAssertFalse(b.setUp(next, 0, kSPISelectHigh));
    XCTAssertTrue(b.setUp(next, 0));
    XCTAssertFalse(b.pins.levelOf(18));
    b.wires.remove(b.table, next);
    b.wires.select(b.table, false);
    XCTAssertTrue(b.pins.levelOf(18));
    b.wires.end(b.table);
    XCTAssertEqual(b.held(), at({ 17, 19, 20, 21 }));
    b.wires.remove(b.table, other);
    XCTAssertTrue(b.state() == before);
}

- (void)testListsThatAreRefused
{
    SPIBus::Settings settings, onlyWrites;
    XCTAssertTrue(settings.set(0, 1'000'000, 0) && onlyWrites.set(0, 1'000'000, kSPIOnlyWrites));
    const auto check = [&](std::vector<SPIPart> parts, size_t writes, size_t reads, const SPIBus::Settings &with) {
        SPIBus::List list;
        return list.check(parts.data(), parts.size(), writes, reads, with);
    };
    XCTAssertTrue(check({ { 65536, 0, 0, kBoth } }, 65536, 65536, settings));
    XCTAssertFalse(check({ { 65536, 0, 0, kBoth }, { 1, 0, 0, 0 } }, 65536, 65536, settings));
    XCTAssertFalse(check({ { 0xffffffff, 0, 0, 0 }, { 2, 0, 0, 0 } }, 0, 0, settings));
    XCTAssertFalse(check({ { 4, 0, 0, kSPIWrite } }, 3, 0, settings));
    XCTAssertFalse(check({ { 4, 0, 0, kSPIWrite } }, 5, 0, settings));
    XCTAssertFalse(check({ { 4, 0, 0, kSPIRead } }, 0, 3, settings));
    XCTAssertFalse(check({ { 4, 0, 0, 8 } }, 0, 0, settings));
    XCTAssertFalse(check({ { 4, 100, 0, 0 } }, 0, 0, settings));            // too slow for the clock
    XCTAssertFalse(check({ { 4, 0, 0, kSPIRead } }, 0, 4, onlyWrites));
    XCTAssertTrue(check({ { 4, 0, 0, kSPIWrite } }, 4, 0, onlyWrites));
    XCTAssertTrue(check({ { 0, 0, 10'000'000, 0 } }, 0, 0, settings));
    XCTAssertFalse(check({ { 0, 0, 10'000'001, 0 } }, 0, 0, settings));
    XCTAssertFalse(check({ { 65536, 4000, 0, 0 } }, 0, 0, settings));       // 131 s
    XCTAssertFalse(check({}, 0, 0, settings));
    XCTAssertTrue(check(std::vector<SPIPart>(128, { 1, 0, 0, 0 }), 0, 0, settings));
    XCTAssertFalse(check(std::vector<SPIPart>(129, { 1, 0, 0, 0 }), 0, 0, settings));
    XCTAssertFalse(check({ { 1, 0, 0, 0 } }, 0, 0, SPIBus::Settings()));    // not set up
}

@end
