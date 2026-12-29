//
//  I2CTests.mm
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs I2C.hpp on the Mac against a model of the controller and of devices on the bus.
//

#import <XCTest/XCTest.h>
#include <random>
#include "../../RP1Header/I2C.hpp"
#include "I2CModel.hpp"

namespace {

struct Registers {
    Bus *bus;
    uint32_t read(uint32_t at) const { return bus->read(at); }
    void write(uint32_t at, uint32_t value) const { bus->write(at, value); }
};

struct Lines {
    Bus *bus;
    unsigned holds = 0;
    bool released = true;
    bool data() const { return bus->data(); }
    bool clock() const { return bus->clock(); }
    void hold(bool data, bool clock) { holds++; released = false; bus->hold(data, clock); }
    void release() { released = true; bus->hold(false, false); }
};

struct Host {
    Bus *bus;
    uint64_t nanoseconds() const { return bus->now; }
    void pause(uint64_t nanoseconds) const { bus->pass(nanoseconds); }
    void sleep(uint64_t until) const { bus->sleep(until); }
    bool ending() const { return bus->end; }
    template <class Function> void whole(Function function) const { function(); }
};

struct Answer {
    I2C::Result result;
    std::vector<uint8_t> bytes;
    uint64_t took;
};

struct Test {
    Bus bus;
    Lines lines { &bus };
    Host host { &bus };
    I2C::Controller<Registers, Lines, Host> controller { Registers { &bus }, lines, host };

    explicit Test(std::function<void(Bus &)> set = nullptr)
    {
        if (set) { set(bus); }
        XCTAssertTrue(controller.begin());
    }

    Answer run(uint32_t address, std::vector<I2CMessage> messages, std::vector<uint8_t> in = {}, uint32_t speed = 100'000, uint32_t limit = 25)
    {
        I2C::List list;
        size_t reads = 0;
        for (const I2CMessage &message : messages) { reads += message.flags & kI2CRead ? message.length : 0; }
        XCTAssertTrue(list.check(messages.data(), messages.size(), in.size(), reads));
        std::vector<uint8_t> out(reads + 1);
        out[reads] = 0xa5;
        bus.wire.clear();
        const uint64_t before = bus.now;
        const I2C::Result result = controller.transfer(address, list, in.data(), out.data(), I2C::Timing::of(speed), limit);
        XCTAssertEqual(out[reads], 0xa5);
        XCTAssertTrue(lines.released);
        XCTAssertEqual(bus.sendOver, 0u);
        XCTAssertEqual(bus.receiveOver, 0u);
        XCTAssertEqual(bus.wrongWrites, 0u);
        XCTAssertTrue(bus.isMasked());
        XCTAssertTrue(bus.isOff() || result.outcome == kTransferTimeout || result.outcome == kTransferBusStuck);
        out.pop_back();
        return { result, out, bus.now - before };
    }
};

void expect(const Answer &answer, uint32_t outcome, uint32_t message, uint32_t bytes)
{
    XCTAssertEqual(answer.result.outcome, outcome);
    XCTAssertEqual(answer.result.message, message);
    XCTAssertEqual(answer.result.bytes, bytes);
    XCTAssertFalse(answer.result.aborted);
}

void sensor(Bus &bus)
{
    Device device;
    for (unsigned i = 0; i < 256; i++) { device.memory[i] = static_cast<uint8_t>(i * 7 + 3); }
    device.memory[0xd0] = 0x61;
    bus.devices[0x77] = device;
}

} // namespace

@interface I2CTests : XCTestCase
@end

@implementation I2CTests

- (void)testTimingKeepsTheSpecification
{
    for (uint32_t speed = I2C::kSlowest; speed <= I2C::kFastest; speed += speed < 100'000 ? 10 : 97) {
        const I2C::Timing t = I2C::Timing::of(speed);
        const uint32_t high = (t.high + t.spike + 7) * 5, low = (t.low + 1) * 5;
        XCTAssertLessThanOrEqual(t.speed(), speed);
        XCTAssertGreaterThan(t.speed(), speed * 99ull / 100 - 1);
        XCTAssertGreaterThanOrEqual(high, speed <= 100'000 ? 4000 : speed <= 400'000 ? 600 : 260);
        XCTAssertGreaterThanOrEqual(t.high * 5, speed <= 100'000 ? 4700 : speed <= 400'000 ? 600 : 260);     // before a repeated start
        XCTAssertGreaterThanOrEqual(low, speed <= 100'000 ? 4700 : speed <= 400'000 ? 1300 : 500);
        XCTAssertGreaterThan(t.high, t.spike + 5);
        XCTAssertGreaterThan(t.low, t.spike + 7);
        XCTAssertLessThan(t.high, 65536);
        XCTAssertLessThan(t.low, 65536);
        XCTAssertLessThan(t.hold + t.setup, t.low);
    }
    XCTAssertEqual(I2C::Timing::of(100'000).speed(), 100'000);
    XCTAssertEqual(I2C::Timing::of(400'000).speed(), 400'000);
    XCTAssertEqual(I2C::Timing::of(1'000'000).speed(), 1'000'000);
    XCTAssertFalse(I2C::Timing::possible(9'999));
    XCTAssertFalse(I2C::Timing::possible(1'000'001));
    XCTAssertFalse(I2C::Timing::possible(0x1'0000'0000ull + 100'000));
}

- (void)testListsThatAreRefused
{
    I2C::List list;
    const auto check = [&](std::vector<I2CMessage> m, size_t in, size_t out) { return list.check(m.data(), m.size(), in, out); };
    XCTAssertTrue(check({ { 1, 0 }, { 23, kI2CRead } }, 1, 23));
    XCTAssertTrue(check({ { 0, 0 } }, 0, 0));
    XCTAssertTrue(check({ { 33, kI2CRead | kI2CLengthFromDevice } }, 0, 33));
    XCTAssertTrue(check(std::vector<I2CMessage>(42, { 1, 0 }), 42, 0));
    XCTAssertTrue(check({ { 8192, 0 } }, 8192, 0));
    XCTAssertFalse(check({}, 0, 0));
    XCTAssertFalse(check(std::vector<I2CMessage>(43, { 1, 0 }), 43, 0));
    XCTAssertFalse(list.check(nullptr, 1, 0, 0));
    const I2CMessage one = { 1, 0 };
    XCTAssertFalse(list.check(&one, 0x1'0000'0001ull, 1, 0));
    XCTAssertFalse(check({ { 8192, 0 }, { 1, 0 } }, 8193, 0));
    XCTAssertFalse(check({ { 0, kI2CRead } }, 0, 0));
    XCTAssertFalse(check({ { 1, 0 }, { 0, 0 } }, 1, 0));
    XCTAssertFalse(check({ { 1, 4 } }, 1, 0));
    XCTAssertFalse(check({ { 1, kI2CLengthFromDevice } }, 1, 0));
    XCTAssertFalse(check({ { 5, kI2CRead | kI2CLengthFromDevice }, { 1, 0 } }, 1, 5));
    XCTAssertFalse(check({ { 2, 0 } }, 1, 0));
    XCTAssertFalse(check({ { 2, 0 } }, 3, 0));
    XCTAssertFalse(check({ { 2, kI2CRead } }, 0, 1));
    XCTAssertFalse(check(std::vector<I2CMessage>(42, { 65535, 0 }), 42 * 65535, 0));
}

- (void)testARegisterOfASensor
{
    Test test(sensor);
    const Answer id = test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 });
    expect(id, kTransferDone, 1, 1);
    XCTAssertEqual(id.bytes, std::vector<uint8_t>({ 0x61 }));
    XCTAssertEqual(test.bus.wire, "S77w d0 S77r 61P ");
    XCTAssertLessThan(id.took, 700'000u);
    expect(test.run(0x77, { { 2, 0 } }, { 0x74, 0x25 }), kTransferDone, 0, 2);
    XCTAssertEqual(test.bus.wire, "S77w 74 25P ");
    XCTAssertEqual(test.bus.devices[0x77].memory[0x74], 0x25);
    expect(test.run(0x77, { { 1, 0 }, { 1, 0 }, { 2, kI2CRead }, { 2, kI2CRead } }, { 1, 2 }), kTransferDone, 3, 2);
    XCTAssertEqual(test.bus.wire, "S77w 01 S77w 02 S77r 11 18 S77r 1f 26P ");
}

- (void)testEveryLengthAndSpeed
{
    for (uint32_t speed : { 10'000u, 100'000u, 400'000u, 1'000'000u }) {
        Test test(sensor);
        for (uint16_t length = 1; length <= (speed == 10'000 ? 70 : 300); length++) {
            const Answer answer = test.run(0x77, { { 1, 0 }, { length, kI2CRead } }, { 9 }, speed);
            expect(answer, kTransferDone, 1, length);
            for (unsigned i = 0; i < length; i++) {
                XCTAssertEqual(answer.bytes[i], test.bus.devices[0x77].memory[(9 + i) & 0xff]);
            }
        }
        Test writer(sensor);
        for (uint16_t length = 1; length <= (speed == 10'000 ? 70 : 250); length++) {
            std::vector<uint8_t> in(length);
            for (unsigned i = 0; i < length; i++) { in[i] = static_cast<uint8_t>(length + i * 3); }
            expect(writer.run(0x77, { { length, 0 } }, in, speed), kTransferDone, 0, length);
            for (unsigned i = 1; i < length; i++) {
                XCTAssertEqual(writer.bus.devices[0x77].memory[(in[0] + i - 1) & 0xff], in[i]);
            }
        }
    }
}

- (void)testTheLongestOnes
{
    Test test(sensor);
    std::vector<I2CMessage> messages;
    std::vector<uint8_t> in;
    for (unsigned i = 0; i < 21; i++) {
        messages.push_back({ 1, 0 });
        messages.push_back({ static_cast<uint16_t>(i == 20 ? 8192 - 21 - 20 * 390 : 390), kI2CRead });
        in.push_back(static_cast<uint8_t>(i * 11));
    }
    const Answer answer = test.run(0x77, messages, in, 1'000'000);
    expect(answer, kTransferDone, 41, 8192 - 21 - 20 * 390);
    size_t at = 0;
    for (unsigned i = 0; i < 21; i++) {
        for (unsigned k = 0; k < messages[2 * i + 1].length; k++) {
            XCTAssertEqual(answer.bytes[at++], test.bus.devices[0x77].memory[(i * 11 + k) & 0xff]);
        }
    }
    // It sleeps while the wire is busy: no more than a few accesses for each byte
    XCTAssertLessThan(test.bus.registerReads, 2 * 8192u);
}

- (void)testNobodyAnswers
{
    for (bool counts : { true, false }) {
        Test test([&](Bus &bus) { sensor(bus); bus.flushCounts = counts; });
        for (uint32_t speed : { 100'000u, 1'000'000u }) {
            for (uint16_t length : { 1, 5, 31, 32, 33, 200 }) {
                expect(test.run(0x76, { { length, 0 } }, std::vector<uint8_t>(length), speed), kTransferNoDevice, 0, 0);
                expect(test.run(0x76, { { length, kI2CRead } }, {}, speed), kTransferNoDevice, 0, 0);
                XCTAssertEqual(test.bus.wire, "S76r!P ");
            }
            const Answer after = test.run(0x77, { { 1, 0 }, { 2, kI2CRead } }, { 0xd0 }, speed);
            expect(after, kTransferDone, 1, 2);
            XCTAssertEqual(after.bytes[0], 0x61);
        }
    }
}

/// The device goes away between two messages: what was read before is whole, and the message is the right one.
- (void)testNobodyAnswersLater
{
    for (uint16_t before : { 1, 3, 32, 40 }) {
        Test test(sensor);
        unsigned given = 0;
        test.bus.devices[0x77].give = [&](unsigned n) {
            given++;
            return static_cast<uint8_t>(n + 1);
        };
        test.bus.onSleep = [&] { if (given == before) { test.bus.devices.erase(0x77); } };
        const Answer answer = test.run(0x77, { { before, kI2CRead }, { 4, kI2CRead } });
        expect(answer, kTransferNoDevice, 1, 0);
        for (unsigned i = 0; i < before; i++) { XCTAssertEqual(answer.bytes[i], i + 1); }
    }
}

- (void)testAByteIsRefused
{
    for (bool counts : { true, false }) {
        for (uint32_t speed : { 100'000u, 400'000u, 1'000'000u }) {
            for (int at : { 0, 1, 2, 22, 30, 31, 32, 33, 64, 99 }) {
                for (uint16_t length : { 100, 1, 2 }) {
                    if (at >= length) { continue; }
                    Test test([&](Bus &bus) { sensor(bus); bus.devices[0x77].refuseAt = at; bus.flushCounts = counts; });
                    const Answer answer = test.run(0x77, { { length, 0 } }, std::vector<uint8_t>(length, 1), speed);
                    XCTAssertEqual(answer.result.outcome, kTransferNoAnswer);
                    if (counts) {
                        XCTAssertEqual(answer.result.bytes, at, "%u of %u at %u", at, length, speed);
                    }
                }
                Test test([&](Bus &bus) { sensor(bus); bus.devices[0x77].refuseAt = at; });
                const Answer answer = test.run(0x77, { { 1, 0 }, { 3, kI2CRead }, { 100, 0 }, { 1, kI2CRead } }, std::vector<uint8_t>(101, 1), speed);
                expect(answer, kTransferNoAnswer, at == 0 ? 0 : 2, at);
            }
        }
    }
}

/// The abort comes while the queue is being filled again.
- (void)testAByteIsRefusedWhileMoreIsWritten
{
    unsigned inTheMiddle = 0;
    for (unsigned access = 1; access < 60; access++) {
        for (int at : { 23, 24, 25, 26, 40, 47, 48, 49, 50 }) {
            Test test(sensor);
            Bus &bus = test.bus;
            bus.devices[0x77].refuseAt = at;
            unsigned sent = 0;
            bus.onSend = [&] { if (++sent == 32 + access) { bus.pass(5'500); } };       // slow there, but the whole of it takes less than a byte
            const Answer answer = test.run(0x77, { { 200, 0 } }, std::vector<uint8_t>(200, 1), 1'000'000);
            expect(answer, kTransferNoAnswer, 0, at);
            inTheMiddle += bus.lostWrites != 0;
        }
    }
    XCTAssertGreaterThan(inTheMiddle, 10u);
}

/// At a slow speed each wake has a reason: half a queue has come, or there is room for more. An interrupt for room that cannot be used would keep a processor busy.
- (void)testItSleepsWhileTheWireIsBusy
{
    for (uint16_t size : { 20, 32, 200, 1000 }) {
        Test test(sensor);
        expect(test.run(0x77, { { 1, 0 }, { size, kI2CRead } }, { 0 }, 10'000), kTransferDone, 1, size);
        NSLog(@"%u bytes: %u sleeps", size, test.bus.sleeps);
        XCTAssertLessThan(test.bus.sleeps, 6u + size / 4);
    }
}

/// The abort comes after the events were read and before the queue is looked at.
- (void)testAByteIsRefusedBetweenTwoLooks
{
    unsigned between = 0;
    for (int at = 0; at < 60; at++) {
        Test test(sensor);
        Bus &bus = test.bus;
        bus.devices[0x77].refuseAt = at;
        bus.onRead = [&](uint32_t which) {
            if (which == 0x74 && !bus.isIdle() && !bus.isRefusing()) {              // this thread is held up here until it has happened
                for (unsigned i = 0; i < 20 && !bus.isRefusing(); i++) { bus.pass(9'000); }
                between += bus.isRefusing();
            }
        };
        expect(test.run(0x77, { { 200, 0 } }, std::vector<uint8_t>(200, 1), 1'000'000), kTransferNoAnswer, 0, at);
    }
    XCTAssertGreaterThan(between, 10u);
}

- (void)testADeviceInTheMiddleOfAByteIsFreed
{
    for (int byte = 0; byte < 256; byte++) {
        for (int bit = 0; bit < 8; bit++) {
            if ((byte >> (7 - bit) & 1) != 0) { continue; }                         // the line is high: nobody can see it
            Test test(sensor);
            test.bus.shifting = byte;
            test.bus.shiftBit = bit;
            const Answer answer = test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 });
            expect(answer, kTransferDone, 1, 1);
            XCTAssertEqual(answer.bytes[0], 0x61);
            XCTAssertEqual(test.bus.manualStops, 1u);
        }
    }
}

- (void)testTheDeviceTellsTheLength
{
    for (uint16_t most : { 1, 2, 5, 33, 100, 256 }) {
        for (unsigned length : { 0, 1, 2, 4, 5, 32, 33, 99, 255 }) {
            Test test(sensor);
            test.bus.devices[0x77].give = [&](unsigned n) { return static_cast<uint8_t>(n == 0 ? length : n ^ 0x55); };
            const Answer answer = test.run(0x77, { { 1, 0 }, { most, kI2CRead | kI2CLengthFromDevice } }, { 5 }, 400'000);
            const unsigned got = std::min<unsigned>(most, length + 1);
            expect(answer, kTransferDone, 1, got);
            XCTAssertEqual(answer.bytes[0], length);
            // After a length of 0 one byte more is on the wire, and never any more than that; no more than one stop
            const auto spaces = std::count(test.bus.wire.begin() + static_cast<long>(test.bus.wire.find('r')), test.bus.wire.end(), ' ') - 1;
            XCTAssertEqual(spaces, most == 1 ? 1 : std::max(got, 2u), "%u of %u: %s", length, most, test.bus.wire.c_str());
            XCTAssertEqual(std::count(test.bus.wire.begin(), test.bus.wire.end(), 'P'), 1);
            XCTAssertLessThan(answer.took, 9'000'000u);
            for (unsigned i = 1; i < most; i++) { XCTAssertEqual(answer.bytes[i], i < got ? i ^ 0x55 : 0); }
        }
    }
}

- (void)testAnAddressAlone
{
    Test test(sensor);
    XCTAssertTrue(test.controller.knowsAddressOnly());
    expect(test.run(0x77, { { 0, 0 } }), kTransferDone, 0, 0);
    XCTAssertEqual(test.bus.wire, "S77wP ");
    expect(test.run(0x20, { { 0, 0 } }), kTransferNoDevice, 0, 0);
    expect(test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 }), kTransferDone, 1, 1);
    Test old([](Bus &bus) { sensor(bus); bus.quick = false; });
    XCTAssertFalse(old.controller.knowsAddressOnly());
    expect(old.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 }), kTransferDone, 1, 1);
}

- (void)testASlowDevice
{
    Test test([](Bus &bus) { sensor(bus); bus.devices[0x77].stretch = 2'000'000; });
    expect(test.run(0x77, { { 1, 0 }, { 5, kI2CRead } }, { 0xd0 }), kTransferDone, 1, 5);
    const Answer late = test.run(0x77, { { 1, 0 }, { 60, kI2CRead } }, { 0xd0 });
    XCTAssertEqual(late.result.outcome, kTransferTimeout);
    XCTAssertEqual(late.result.message, 1u);
    XCTAssertGreaterThan(late.result.bytes, 5u);
    XCTAssertLessThan(late.result.bytes, 25u);
    XCTAssertEqual(late.bytes[0], 0x61);
    XCTAssertGreaterThan(late.took, 25'000'000u);
    XCTAssertLessThan(late.took, 45'000'000u);
    expect(test.run(0x77, { { 1, 0 }, { 60, kI2CRead } }, { 0xd0 }, 100'000, 1000), kTransferDone, 1, 60);
}

/// A device that pulls the clock line down and does not let go.
- (void)testTheClockIsHeld
{
    Test test([](Bus &bus) { sensor(bus); bus.devices[0x77].stretch = 300'000'000; bus.devices[0x77].stretchAt = 2; });
    const Answer answer = test.run(0x77, { { 1, 0 }, { 5, kI2CRead } }, { 0xd0 });
    expect(answer, kTransferTimeout, 1, 2);
    XCTAssertLessThan(answer.took, 45'000'000u);
    const Answer next = test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 });
    XCTAssertEqual(next.result.outcome, kTransferBusStuck);
    XCTAssertLessThan(next.took, 5'000'000u);
    test.bus.pass(300'000'000);
    expect(test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 }), kTransferDone, 1, 1);
}

- (void)testTheDataLineIsHeld
{
    for (int clocks = 0; clocks <= 12; clocks++) {
        Test test(sensor);
        test.bus.stuckClocks = clocks;
        const Answer answer = test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 });
        XCTAssertEqual(answer.result.outcome, clocks <= 9 ? kTransferDone : kTransferBusStuck, "%d", clocks);
        XCTAssertEqual(test.bus.manualStops, clocks > 0 && clocks <= 9 ? 1u : 0u);
        XCTAssertLessThan(answer.took, 2'000'000u);
    }
}

- (void)testSomebodyElseDrives
{
    for (int at : { 0, 1, 2, 5, 30 }) {
        Test test([&](Bus &bus) { sensor(bus); bus.loseAt = at; });
        const Answer answer = test.run(0x77, { { 1, 0 }, { 40, kI2CRead } }, { 0xd0 });
        XCTAssertEqual(answer.result.outcome, kTransferDisturbed);
        XCTAssertEqual(answer.result.message, at < 2 ? 0u : 1u);
        expect(test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 }), kTransferDone, 1, 1);
    }
}

/// The caller closes, or the driver ends, at every moment.
- (void)testTheCallerGoesAway
{
    for (unsigned sleep = 0; sleep < 14; sleep++) {
        Test test(sensor);
        unsigned count = 0;
        test.bus.onSleep = [&] { test.bus.end = test.bus.end || count++ == sleep; };
        const Answer answer = test.run(0x77, { { 1, 0 }, { 300, kI2CRead } }, { 0xd0 });
        XCTAssertTrue(answer.result.aborted);
        XCTAssertLessThan(answer.took, 40'000'000u);
        test.bus.end = false;
        test.bus.onSleep = nullptr;
        expect(test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 }), kTransferDone, 1, 1);
    }
    Test test(sensor);
    test.bus.end = true;
    XCTAssertTrue(test.run(0x77, { { 1, 0 } }, { 1 }).result.aborted);
    XCTAssertEqual(test.bus.wire, "");
}

/// The Mac's own work holds up the thread for a while, now and then.
- (void)testAShorterQueue
{
    for (uint32_t depth : { 8u, 16u, 64u }) {
        Test test([&](Bus &bus) { sensor(bus); bus.depth = depth; bus.parameters = (depth - 1) << 16 | (depth - 1) << 8 | 0xee; });
        XCTAssertEqual(test.controller.depth(), depth);
        expect(test.run(0x77, { { 1, 0 }, { 200, kI2CRead } }, { 0xd0 }), kTransferDone, 1, 200);
        expect(test.run(0x77, { { 200, 0 } }, std::vector<uint8_t>(200, 1)), kTransferDone, 0, 200);
    }
}

/// A stop that somebody else made before is not taken for ours.
- (void)testAnOldStop
{
    Test test(sensor);
    test.bus.leave(true);
    const Answer answer = test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 });
    expect(answer, kTransferDone, 1, 1);
    XCTAssertEqual(test.bus.wire, "S77w d0 S77r 61P ");
}

- (void)testAThreadThatComesLate
{
    std::mt19937 random(5);
    for (unsigned round = 0; round < 300; round++) {
        Test test(sensor);
        test.bus.onSleep = [&] { test.bus.pass(random() % 5 == 0 ? random() % 3'000'000 : 0); };
        const uint16_t length = static_cast<uint16_t>(1 + random() % 200);
        const Answer answer = test.run(0x77, { { 1, 0 }, { length, kI2CRead }, { 3, 0 }, { 5, kI2CRead } }, { 7, 0x40, 1, 2 }, 400'000, 1000);
        expect(answer, kTransferDone, 3, 5);
        for (unsigned i = 0; i < length; i++) { XCTAssertEqual(answer.bytes[i], static_cast<uint8_t>(((7 + i) & 0xff) * 7 + 3 - (((7 + i) & 0xff) == 0xd0 ? 0xd0 * 7 + 3 - 0x61 : 0))); }
    }
    // So late that the time is over, but all is done
    Test test(sensor);
    test.bus.onSleep = [&] { test.bus.pass(100'000'000); };
    expect(test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 }), kTransferDone, 1, 1);
}

/// The driver does not wait for ever for a device that holds the clock: it says so soon, the controller ends when it can, and the next transfer finds it off.
- (void)testAnEndWhileADeviceHoldsTheClock
{
    for (uint64_t moment = 1; moment < 5; moment++) {
        Test test([](Bus &bus) { sensor(bus); bus.devices[0x77].stretch = 300'000'000; });
        unsigned sleeps = 0;
        test.bus.onSleep = [&] { test.bus.end = ++sleeps == moment; };
        const Answer answer = test.run(0x77, { { 8, kI2CRead } }, {}, 100'000, 1000);
        XCTAssertTrue(answer.result.aborted || moment > 1);
        if (!answer.result.aborted) { continue; }
        XCTAssertFalse(test.bus.isOff());
        XCTAssertFalse(test.bus.clock());
        XCTAssertTrue(test.bus.cannotEnd());
        XCTAssertLessThan(answer.took, 10'000'000u);
        test.bus.end = false;
        test.bus.onSleep = nullptr;
        test.bus.pass(301'000'000);
        XCTAssertTrue(test.bus.isOff());
        XCTAssertFalse(test.bus.cannotEnd());
        test.bus.devices[0x77].stretch = 0;
        XCTAssertEqual(test.run(0x77, { { 1, 0 }, { 1, kI2CRead } }, { 0xd0 }).result.outcome, uint32_t(kTransferDone));
    }
}

- (void)testAnotherChip
{
    Bus bus;
    struct Nothing { uint32_t read(uint32_t) const { return 0xffffffff; } void write(uint32_t, uint32_t) const { XCTFail(@"written"); } };
    Lines lines { &bus };
    Host host { &bus };
    I2C::Controller<Nothing, Lines, Host> controller(Nothing(), lines, host);
    XCTAssertFalse(controller.begin());
}

@end
