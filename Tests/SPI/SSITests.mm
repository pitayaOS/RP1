//
//  SSITests.mm
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs SSI.hpp on the Mac against SSIModel.hpp.
//

#import <XCTest/XCTest.h>
#include <string.h>
#include <utility>
#include <vector>
#include "../../RP1SPI/SSI.hpp"
#include "SSIModel.hpp"

namespace {

using Bytes = std::vector<uint8_t>;
using SPI::Status;

struct Clock {
    Model::Board *board;
    uint32_t *looks = nullptr, sleepsAt = 0;    ///< The thread is put to sleep for 5 ms after every so many looks at the clock
    uint64_t microseconds() const
    {
        const uint64_t now = board->now;
        if (sleepsAt != 0 && ++*looks % sleepsAt == 0) {
            board->sleep(5000);
        }
        return now;
    }
    void delay(uint32_t microseconds) const { board->now += microseconds; }
};

/// Plain memory, as the kext's. `send` and `receive` may be one buffer.
struct Memory {
    const uint8_t *from;
    uint8_t *to;
    bool sendFails = false, receiveFails = false;
    bool send(uint64_t at, uint8_t *bytes, uint32_t count) const { memcpy(bytes, from + at, count); return !sendFails; }
    bool receive(uint64_t at, const uint8_t *bytes, uint32_t count) const { memcpy(to + at, bytes, count); return !receiveFails; }
};

using Controller = SPI::Controller<Model::Registers, Model::Pin, Clock>;

constexpr SPI::Config kFlashConfig { .period = 100, .mostSignificantFirst = 1, .wordBits = 8 };

struct Bench {
    Bytes memory = Bytes(0x20000);
    Model::Board board;
    Controller controller;
    Controller::Allowed allowed;

    Bench()
    {
        for (size_t i = 0; i < memory.size(); i++) {
            memory[i] = uint8_t(i * 7 + (i >> 8) * 13);
        }
        board.flash.memory = memory.data();
        board.flash.size = uint32_t(memory.size());
    }
    Status start()
    {
        const Status status = controller.start(Model::Registers { &board }, Model::Pin { &board }, Clock { &board });
        return status == Status::ok ? controller.configure(kFlashConfig) : status;
    }
    /// One buffer for both directions, as Apple's flash driver does it.
    Status run(Bytes &bytes, size_t send, size_t receive, bool keep = false)
    {
        return controller.execute(send, receive, keep, allowed, Memory { bytes.data(), bytes.data() });
    }
    Status send(Bytes bytes, bool keep = false) { return run(bytes, bytes.size(), 0, keep); }
    Status read(uint32_t at, uint32_t count, Bytes &out)
    {
        Bytes buffer(count + 4);
        buffer[0] = 3;
        buffer[1] = uint8_t(at >> 16);
        buffer[2] = uint8_t(at >> 8);
        buffer[3] = uint8_t(at);
        const Status status = run(buffer, 4, buffer.size());
        out.assign(buffer.begin() + 4, buffer.end());
        return status;
    }
    Bytes expected(uint32_t at, uint32_t count) const { return Bytes(memory.begin() + at, memory.begin() + at + count); }
};

} // namespace

@interface SSITests : XCTestCase
@end

@implementation SSITests

#define XCTAssertClean(bench) XCTAssert((bench).board.violation == nullptr, @"%s", (bench).board.violation)

- (void)testStartsAndCountsTheFIFO
{
    for (const uint32_t depth : { 2u, 16u, 64u, 256u }) {
        Bench b;
        b.board.depth = depth;
        XCTAssert(b.start() == Status::ok);
        XCTAssertEqual(b.controller.fifo(), depth);
        XCTAssertEqual(b.board.passed, 0);              // counting sent nothing to the chip
        XCTAssertEqual(b.board.selections, 0);
        XCTAssertEqual(b.board.pin, 0xf09f);
        XCTAssertEqual(b.board.divider, 20);
        XCTAssertEqual(b.board.control, 7 << 16);
        XCTAssertClean(b);
    }
}

- (void)testFindsNothing
{
    Bench down;
    down.board.linkDown = true;
    XCTAssert(down.start() == Status::notThere);

    // Plain memory takes every write, and is no controller.
    struct Plain {
        uint32_t *words;
        uint32_t read(uint32_t offset) const { return words[offset / 4]; }
        void write(uint32_t offset, uint32_t value) const { words[offset / 4] = value; }
    };
    for (const uint32_t content : { 0u, 6u, ~0u }) {
        uint32_t words[64], pin[2] = {};
        std::fill(std::begin(words), std::end(words), content);
        Model::Board time;
        SPI::Controller<Plain, Plain, Clock> controller;
        XCTAssert(controller.start(Plain { words }, Plain { pin }, Clock { &time }) == Status::notThere);
    }
}

- (void)testReadsTheID
{
    Bench b;
    XCTAssert(b.start() == Status::ok);
    Bytes bytes { 0x9f, 0, 0, 0 };
    XCTAssert(b.run(bytes, 4, 4) == Status::ok);
    XCTAssert((bytes == Bytes { 0xff, 0xef, 0x40, 0x18 }));
    XCTAssertFalse(b.board.selected());
    XCTAssertClean(b);
}

- (void)testReadsOfEveryLength
{
    // Around the FIFO, around our chunks, and what Apple's flash driver asks for.
    for (const uint32_t depth : { 2u, 64u, 256u }) {
        for (const uint32_t speed : { 1u, 7u, 300u }) {
            Bench b;
            b.board.depth = depth;
            b.board.speed = speed;
            XCTAssert(b.start() == Status::ok);
            for (const uint32_t count : { 1u, 2u, 59u, 60u, 61u, 63u, 64u, 65u, 251u, 252u, 253u, 256u, 508u, 4096u, 16384u }) {
                Bytes out;
                XCTAssert(b.read(0x10003, count, out) == Status::ok);
                XCTAssert(out == b.expected(0x10003, count), @"%u bytes, a FIFO of %u", count, depth);
            }
            XCTAssertEqual(b.board.selections, 15);     // one per command, however long
            XCTAssertClean(b);
        }
    }
}

- (void)testBothDirectionsAtOnce
{
    Bench b;
    XCTAssert(b.start() == Status::ok);
    // Two buffers; only the bytes asked for are stored, and what is missing is sent as ones.
    Bytes out { 0x9f }, in(6, 0x55);
    XCTAssert(b.controller.execute(1, 4, false, {}, Memory { out.data(), in.data() }) == Status::ok);
    XCTAssert((in == Bytes { 0xff, 0xef, 0x40, 0x18, 0x55, 0x55 }));
    XCTAssert(memcmp(b.board.wire, "\x9f\xff\xff\xff", 4) == 0 && b.board.wireCount == 4);
    // More to send than to receive.
    Bytes more { 0x9f, 1, 2, 3, 4, 5 };
    in.assign(6, 0x55);
    XCTAssert(b.controller.execute(6, 2, false, {}, Memory { more.data(), in.data() }) == Status::ok);
    XCTAssert((in == Bytes { 0xff, 0xef, 0x55, 0x55, 0x55, 0x55 }));
    XCTAssertEqual(b.board.wireCount, 6);
    XCTAssertClean(b);
}

- (void)testHoldsTheChipSelectAcrossTransfers
{
    Bench b;
    XCTAssert(b.start() == Status::ok);
    XCTAssert(b.send({ 3, 1, 2, 0 }, true) == Status::ok);
    XCTAssertTrue(b.board.selected());
    Bytes first(300), second(300);
    XCTAssert(b.run(first, 0, 300, true) == Status::ok);
    XCTAssert(b.run(second, 0, 300) == Status::ok);
    XCTAssert(first == b.expected(0x10200, 300) && second == b.expected(0x10200 + 300, 300));
    XCTAssertFalse(b.board.selected());
    XCTAssertEqual(b.board.selections, 1);
    // An empty transfer only moves the chip select.
    Bytes none;
    XCTAssert(b.run(none, 0, 0, true) == Status::ok);
    XCTAssertTrue(b.board.selected());
    XCTAssert(b.run(none, 0, 0) == Status::ok);
    XCTAssertFalse(b.board.selected());
    XCTAssertClean(b);
}

- (void)testErasesAndPrograms
{
    Bench b;
    XCTAssert(b.start() == Status::ok);
    const auto ready = [&] {
        for (int i = 0; i < 10; i++) {
            Bytes status { 5, 0xff };
            XCTAssert(b.run(status, 2, 2) == Status::ok);
            if (!(status[1] & 1)) {
                return true;
            }
        }
        return false;
    };
    XCTAssert(b.send({ 6 }) == Status::ok && b.send({ 0x20, 0, 0x40, 0 }) == Status::ok && ready());
    XCTAssert(b.expected(0x4000, 0x1000) == Bytes(0x1000, 0xff));
    Bytes page { 2, 0, 0x41, 0 };
    for (int i = 0; i < 256; i++) {
        page.push_back(uint8_t(i ^ 0x5a));
    }
    XCTAssert(b.send({ 6 }) == Status::ok && b.send(page) == Status::ok && ready());
    Bytes out;
    XCTAssert(b.read(0x4100, 256, out) == Status::ok);
    XCTAssert(out == Bytes(page.begin() + 4, page.end()));
    XCTAssertEqual(b.board.flash.first, 0x4000);
    XCTAssertEqual(b.board.flash.last, 0x4fff);
    XCTAssertClean(b);
}

- (void)testAllowedCommands
{
    Bench b;
    XCTAssert(b.start() == Status::ok);
    const uint8_t list[] = { 0x9f, 0x05, 0x03 };
    b.allowed = { list, 3 };
    const Bytes before = b.memory;
    Bytes out;
    XCTAssert(b.read(0, 16384, out) == Status::ok && out == b.expected(0, 16384));
    const uint32_t passed = b.board.passed, selections = b.board.selections;
    for (int command = 0; command < 256; command++) {
        if (memchr(list, command, 3) == nullptr) {
            XCTAssert(b.send({ uint8_t(command), 0, 0, 0 }) == Status::refused);
        }
    }
    Bytes nothingToSend(4);
    XCTAssert(b.run(nothingToSend, 0, 4) == Status::refused);       // it would send ones
    XCTAssertEqual(b.board.passed, passed);                         // the chip saw nothing of it
    XCTAssertEqual(b.board.selections, selections);

    // Later bytes of a command are not commands; the first byte after an empty transfer is one.
    XCTAssert(b.send({ 3, 0, 0, 0 }, true) == Status::ok && b.send({ 6 }) == Status::ok);
    Bytes none;
    XCTAssert(b.run(none, 0, 0, true) == Status::ok);
    XCTAssert(b.send({ 6 }) == Status::refused);
    XCTAssertFalse(b.board.selected());

    b.allowed = { list, 0 };                                        // an empty list allows nothing
    XCTAssert(b.send({ 0x9f }) == Status::refused);
    XCTAssertEqual(b.board.flash.status, 0);
    XCTAssert(b.memory == before);
    XCTAssertClean(b);
}

- (void)testLimitedCommands
{
    Bench b;
    XCTAssert(b.start() == Status::ok);
    const uint8_t list[] = { 0x9f, 0x05, 0x03, 0x04, 0x06, 0x02, 0x20 };
    const Controller::Allowed::Limit limits[] = { { 0x02, 0, 0x8000 }, { 0x20, 0, 0x8000 }, { 0x20, 0x12000, 0x13000 } };
    b.allowed = { list, 7, limits, 3 };
    const Bytes before = b.memory;
    const auto erase = [&](uint32_t at, bool arrives) {
        XCTAssert(b.send({ 6 }) == Status::ok);
        XCTAssert(b.send({ 0x20, uint8_t(at >> 16), uint8_t(at >> 8), uint8_t(at) }) == (arrives ? Status::ok : Status::refused), @"%x", at);
        XCTAssertEqual(b.board.flash.erases, arrives ? 1 : 0, @"%x", at);
        b.memory = before;
        b.board.flash.memory = b.memory.data();
        b.board.flash.erases = 0;
        b.board.flash.status = 0;
    };
    for (const uint32_t at : { 0x0u, 0x7000u, 0x7fffu, 0x12000u, 0x12fffu }) {
        erase(at, true);
    }
    for (const uint32_t at : { 0x8000u, 0x10000u, 0x11fffu, 0x13000u, 0x800000u, 0xffffffu }) {
        erase(at, false);
    }
    XCTAssert(b.send({ 6 }) == Status::ok && b.send({ 0x02, 0, 0x7f, 0, 1, 2, 3 }) == Status::ok);
    b.board.flash.status = 0;
    XCTAssert(b.send({ 0x02, 1, 0, 0, 1, 2, 3 }) == Status::refused);
    // Without its whole address the command does not go, also when the rest is to follow with the chip selected.
    XCTAssert(b.send({ 0x20 }, true) == Status::refused && b.send({ 0x02, 0, 0 }, true) == Status::refused && b.send({ 0x02 }) == Status::refused);
    XCTAssertFalse(b.board.selected());
    // The address alone and the data afterwards is fine. Commands without a limit go anywhere; those not allowed go nowhere.
    XCTAssert(b.send({ 0x02, 0, 0x40, 0 }, true) == Status::ok && b.send({ 1, 2, 3 }) == Status::ok);
    Bytes out;
    XCTAssert(b.read(0x10000, 100, out) == Status::ok && out == b.expected(0x10000, 100));
    for (const uint8_t command : { 0x01, 0xd8, 0x52, 0xc7, 0x60 }) {
        XCTAssert(b.send({ command, 0, 0, 0 }) == Status::refused);
    }
    // Limits without a list of commands.
    b.allowed = { nullptr, 0, limits, 3 };
    XCTAssert(b.send({ 0x9f }) == Status::ok && b.send({ 0x20, 1, 0, 0 }) == Status::refused);
    XCTAssertClean(b);
}

- (void)testAControllerThatStops
{
    for (const uint32_t after : { 0u, 1u, 63u, 64u, 300u, 4099u }) {
        Bench b;
        XCTAssert(b.start() == Status::ok);
        b.board.stuck = after == 0;
        b.board.stopsAfter = after == 0 ? ~0u : after;
        const uint64_t start = b.board.now;
        Bytes out;
        XCTAssert(b.read(0, 4096, out) == Status::timedOut);
        XCTAssertLessThan(b.board.now - start, 30000);
        XCTAssertFalse(b.board.selected());
        // It works again, and nothing is left of the broken transfer.
        b.board.stuck = false;
        b.board.stopsAfter = ~0u;
        XCTAssert(b.read(0x100, 4096, out) == Status::ok && out == b.expected(0x100, 4096));
        XCTAssertClean(b);
    }
}

- (void)testAThreadThatSleeps
{
    // Not a controller that stopped: it went on meanwhile, but only with what it had been given before.
    for (uint32_t every = 1; every < 12; every++) {
        for (const uint32_t speed : { 0u, 1u, 100u }) {
            Bench b;
            uint32_t looks = 0;
            b.board.speed = 2;
            XCTAssert(b.controller.start(Model::Registers { &b.board }, Model::Pin { &b.board }, Clock { &b.board, &looks, every }) == Status::ok);
            XCTAssert(b.controller.configure(kFlashConfig) == Status::ok);
            b.board.speed = speed;
            b.board.looksPerByte = speed == 0 ? 3 : 1;
            Bytes out;
            XCTAssert(b.read(0x345, 1000, out) == Status::ok && out == b.expected(0x345, 1000), @"every %u, speed %u", every, speed);
            XCTAssertClean(b);
        }
    }
}

- (void)testALinkThatGoesDown
{
    Bench b;
    XCTAssert(b.start() == Status::ok);
    b.board.linkDown = true;
    const uint64_t start = b.board.now;
    Bytes out;
    XCTAssert(b.read(0, 4096, out) == Status::notThere);
    XCTAssertLessThan(b.board.now - start, 1000);
}

- (void)testALinkThatGoesDownAtAnyAccess
{
    bool whole = false;
    for (uint32_t at = 1; !whole; at++) {
        Bench b;
        XCTAssert(b.start() == Status::ok);
        b.board.accesses = 0;
        b.board.diesAt = at;
        const uint64_t start = b.board.now;
        Bytes out;
        const Status status = b.read(0, 256, out);
        XCTAssertLessThan(b.board.now - start, 5000);
        whole = !b.board.linkDown;
        XCTAssertEqual(status == Status::ok, whole, @"at access %u", at);
        b.board.linkDown = false;                                               // it works again, and nothing is left of the broken transfer
        b.board.diesAt = ~0u;
        XCTAssert(b.read(0x100, 300, out) == Status::ok && out == b.expected(0x100, 300), @"after access %u", at);
        XCTAssertClean(b);
    }
}

- (void)testLostBytes
{
    Bench b;
    XCTAssert(b.start() == Status::ok);
    b.board.losesBytes = true;
    Bytes out;
    XCTAssert(b.read(0, 64, out) == Status::overrun);
    b.board.losesBytes = false;
    XCTAssert(b.read(0, 64, out) == Status::ok && out == b.expected(0, 64));    // the mark is gone
    XCTAssertClean(b);
}

- (void)testMemoryOutOfReach
{
    Bench b;
    XCTAssert(b.start() == Status::ok);
    Bytes bytes { 0x9f, 0, 0, 0 };
    XCTAssert(b.controller.execute(4, 4, false, {}, Memory { bytes.data(), bytes.data(), true, false }) == Status::noMemory);
    XCTAssertEqual(b.board.selections, 0);
    XCTAssert(b.controller.execute(4, 4, true, {}, Memory { bytes.data(), bytes.data(), false, true }) == Status::noMemory);
    XCTAssertFalse(b.board.selected());
    XCTAssert(b.controller.execute(1ull << 32, 0, false, {}, Memory { bytes.data(), bytes.data() }) == Status::badCommand);
    XCTAssertEqual(b.board.selections, 1);
    XCTAssertClean(b);
}

- (void)testSettings
{
    const struct { uint32_t period; uint64_t divider; } speeds[] = {
        { 1, 2 }, { 10, 2 }, { 11, 4 }, { 25, 6 }, { 100, 20 }, { 101, 22 }, { 1000, 200 }, { 327670, 0xfffe }, { 327671, 0x10000 },
        { ~0u, 858993460 },
    };
    for (const auto &s : speeds) {
        XCTAssertEqual(Controller::divider(s.period), s.divider, @"%u ns", s.period);
    }
    const auto with = [](auto change) { SPI::Config c = kFlashConfig; change(c); return Controller::check(c) == Status::ok; };
    XCTAssertTrue(with([](SPI::Config &) {}));
    XCTAssertTrue(with([](SPI::Config &c) { c.period = 327670; c.polarity = c.phase = 1; c.delay = 5120; }));
    XCTAssertFalse(with([](SPI::Config &c) { c.period = 327671; }));
    XCTAssertFalse(with([](SPI::Config &c) { c.period = 0; }));
    XCTAssertFalse(with([](SPI::Config &c) { c.chipSelect = 1; }));
    XCTAssertFalse(with([](SPI::Config &c) { c.mostSignificantFirst = 0; }));
    XCTAssertFalse(with([](SPI::Config &c) { c.wordBits = 16; }));
    XCTAssertFalse(with([](SPI::Config &c) { c.wordBits = 0; }));
    XCTAssertFalse(with([](SPI::Config &c) { c.phase = 2; }));
    XCTAssertFalse(with([](SPI::Config &c) { c.wordPause = 1; }));

    // The flash's `reg` in the device tree.
    const uint32_t reg[8] = { 0x0, 0x64, 0x08010000 };
    SPI::Config c;
    memcpy(&c, reg, sizeof(c));
    XCTAssertEqual(memcmp(&c, &kFlashConfig, sizeof(c)), 0);

    Bench b;
    XCTAssert(b.start() == Status::ok);
    c.period = 1000;
    c.polarity = c.phase = 1;
    XCTAssert(b.controller.configure(c) == Status::ok);
    XCTAssertEqual(b.board.control, 7 << 16 | 3 << 6);
    XCTAssertEqual(b.board.divider, 200);
    c.wordBits = 32;
    XCTAssert(b.controller.configure(c) == Status::badSettings);
    XCTAssertEqual(b.board.divider, 200);               // refused settings change nothing
    XCTAssertClean(b);
}

@end
