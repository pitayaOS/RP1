//
//  SerialTests.mm
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs Serial.hpp on the Mac against a model of the controller and of the other end of the wires.
//

#import <XCTest/XCTest.h>
#include <memory>
#include <random>
#include "../../RP1Header/Serial.hpp"
#include "SerialModel.hpp"

namespace {

struct Registers {
    SerialModel *model;
    uint32_t read(uint32_t at) const { return model->read(at); }
    void write(uint32_t at, uint32_t value) const { model->write(at, value); }
};

struct Time {
    SerialModel *model;
    uint64_t nanoseconds() const { return model->now; }
};

using Port = Serial::Port<Registers>;
using Serial::Parity;

/// What the kext does around it: the interrupt and the timer.
struct Test {
    SerialModel model;
    std::unique_ptr<Port> port = std::make_unique<Port>(Registers { &model });
    uint64_t lookAt = 0, latency = 3000;
    uint32_t events = 0, services = 0, looks = 0;
    bool timer = true, silenced = false;

    void open(uint32_t baud = 9600, Serial::Flow flow = {}, Serial::Format format = {})
    {
        port->setClock(model.clock);
        port->open();
        format.rate = 2 * baud;
        port->setFormat(format);
        port->setFlow(flow, model.now);
        port->setLines(true, true);
        port->enableReceive(true);
        port->enableSend(true, model.now);
        model.peerBaud = baud;
        model.peerFrame = format.frame();
    }
    void note()
    {
        const uint32_t some = port->takeEvents();
        events |= some;
        if (some & Port::kLook) { lookAt = model.now + 1; }
    }
    void run(uint64_t nanoseconds)
    {
        const uint64_t end = model.now + nanoseconds;
        note();
        while (model.now < end) {
            if (model.interrupt() && !silenced) {
                model.run(latency);
                services++;
                silenced = !port->service(model.now);
                note();
            } else if (timer && lookAt != 0 && model.now >= lookAt) {
                looks++;
                const uint64_t next = port->look(model.now);
                lookAt = next ? model.now + next : 0;
                note();
            } else {
                model.run(1000);
            }
        }
    }
    bool send(const std::string &text)
    {
        const bool all = port->send(reinterpret_cast<const uint8_t *>(text.data()), static_cast<uint32_t>(text.size()), model.now) == text.size();
        note();
        return all;
    }
    std::string receive(uint32_t most = 100000)
    {
        std::string text(most, 0);
        text.resize(port->receive(reinterpret_cast<uint8_t *>(text.data()), most, model.now));
        note();
        return text;
    }
    void give(const std::string &text) { for (char c : text) { model.toUs.push_back(static_cast<uint8_t>(c)); } }
    std::string sent() const { return { model.fromUs.begin(), model.fromUs.end() }; }
};

std::string some(size_t count, unsigned seed = 1)
{
    std::mt19937 random(seed);
    std::string text(count, 0);
    for (char &c : text) { c = static_cast<char>(random()); }
    return text;
}

constexpr uint64_t ms = 1'000'000;

} // namespace

@interface SerialTests : XCTestCase
@end

@implementation SerialTests

#define CLEAN(t) XCTAssertTrue((t).model.wrong.empty(), "%s", (t).model.wrong.empty() ? "" : (t).model.wrong[0].c_str())

- (void)testDivisor
{
    // ARM's example: 230400 baud from 4 MHz is 1 and 5/64
    XCTAssertEqual(Serial::divisor(4'000'000, 2 * 230400), 64u + 5);
    XCTAssertEqual(Serial::divisor(48'000'000, 2 * 115200), 26u * 64 + 3);
    XCTAssertEqual(Serial::divisor(48'000'000, 2 * 3'000'000), 64u);
    XCTAssertEqual(Serial::divisor(48'000'000, 2 * 3'100'000), 0u);
    XCTAssertEqual(Serial::divisor(48'000'000, 0), 0u);
    XCTAssertEqual(Serial::divisor(48'000'000, 2 * 45), 0u);        // beyond 16 bits
    XCTAssertNotEqual(Serial::divisor(48'000'000, 2 * 50), 0u);
    XCTAssertEqual(Serial::divisor(48'000'000, 1), 0u);
    XCTAssertEqual(Serial::divisor(48'000'000, 2 * 2'950'000), 65u);
}

- (void)testExamine
{
    for (uint32_t clock : { 48'000'000u, 50'000'000u, 24'000'000u, 100'000'000u }) {
        Test t;
        t.model.clock = clock;
        t.model.leaveBehind();
        t.give("noise from outside");
        const auto seen = t.port->examine(Time { &t.model });
        XCTAssertTrue(seen.there);
        XCTAssertTrue(seen.lines);
        XCTAssertEqual(seen.clock, clock);
        XCTAssertLessThanOrEqual(t.model.fromUs.size(), 1u, "more went to the wire than the byte that was leaving");
        XCTAssertFalse(t.model.isOn());
        XCTAssertEqual(t.model.masks(), 0u);
        CLEAN(t);
    }
}

- (void)testExamineOddClock
{
    Test t;
    t.model.clock = 48'400'000;
    const auto seen = t.port->examine(Time { &t.model });
    XCTAssertEqualWithAccuracy(double(seen.clock), 48'400'000, 48'400'000 * 0.005);
}

- (void)testExamineDisturbed
{
    // The processor is called away, during most of the turns
    for (unsigned seed = 0; seed < 20; seed++) {
        std::mt19937 random(seed);
        Test t;
        t.model.onRead = [&] { if (random() % 300 == 0) { t.model.run(random() % 60'000); } };
        const auto seen = t.port->examine(Time { &t.model });
        XCTAssertTrue(seen.there);
        XCTAssertEqual(seen.clock, 48'000'000u, "seed %u", seed);
    }
}

- (void)testExamineNothing
{
    Test absent, gone, noLines;
    absent.model.there = false;
    gone.model.gone = true;
    noLines.model.linesLoop = false;
    XCTAssertFalse(absent.port->examine(Time { &absent.model }).there);
    XCTAssertFalse(gone.port->examine(Time { &gone.model }).there);
    const auto seen = noLines.port->examine(Time { &noLines.model });
    XCTAssertTrue(seen.there);
    XCTAssertFalse(seen.lines);
    XCTAssertEqual(seen.clock, 48'000'000u);
}

- (void)testSends
{
    Test t;
    t.open(115200);
    const std::string text = some(4000);
    XCTAssertTrue(t.send(text));
    XCTAssertTrue(t.port->isSending());
    t.run(360 * ms);
    XCTAssertTrue(t.sent() == text);
    XCTAssertFalse(t.port->isSending());
    XCTAssertEqual(t.port->counters().sent, 4000u);
    XCTAssertEqual(t.model.garbled, 0u);
    XCTAssertTrue(t.events & Port::kMoved);
    XCTAssertGreaterThan(t.lookAt, t.model.now + 500 * ms, "the timer goes on for nothing");
    // Without a gap: 4000 bytes in little more than their time
    XCTAssertLessThan(t.model.times.back() - t.model.times.front(), 3999ull * 86'806 * 101 / 100);
    XCTAssertLessThan(t.services, 200u);
    CLEAN(t);
}

- (void)testEndOfSending
{
    // It is busy until the last bit has left
    Test t;
    t.open(9600);
    t.run(10 * ms);                             // the look after the opening is over
    t.send("x");
    t.run(1 * ms);
    XCTAssertTrue(t.port->isSending());
    XCTAssertEqual(t.port->waiting(), 0u);
    t.run(3 * ms);
    XCTAssertFalse(t.port->isSending());
    XCTAssertEqual(t.sent(), "x");
}

- (void)testSendRoom
{
    Test t;
    t.open(9600);
    const std::string text = some(5000);
    const uint32_t taken = t.port->send(reinterpret_cast<const uint8_t *>(text.data()), 5000, t.model.now);
    XCTAssertEqual(taken, Port::kSendSize);
    XCTAssertEqual(t.port->room(), Serial::kDepth + 1);         // one is on the wire
}

- (void)testBreaksFindRoom
{
    // As macOS sends: it asks for the room, takes 384 bytes at most, and does not look how many of them were taken
    Test t;
    t.open(9600);
    t.port->sendBreak(true, t.model.now);
    t.run(ms);
    t.port->enableSend(false, t.model.now);
    for (uint32_t told; (told = std::min(t.port->roomForBytes(), 384u)) != 0;) { XCTAssertTrue(t.send(some(told))); }
    XCTAssertTrue(t.port->sendBreak(false, t.model.now));
    XCTAssertTrue(t.port->sendBreak(true, t.model.now));
    XCTAssertTrue(t.port->sendPause(250, t.model.now));
    // And between the question and the bytes
    t.port->flushSend(t.model.now);
    t.send(some(Port::kSendSize - 300));
    const uint32_t told = t.port->roomForBytes();
    XCTAssertGreaterThan(told, 256u);
    XCTAssertTrue(t.port->sendBreak(true, t.model.now));
    XCTAssertTrue(t.port->sendPause(250, t.model.now));
    XCTAssertTrue(t.send(some(told)));
}

- (void)testEvents
{
    // Only what somebody may sleep for
    Test t;
    t.open(115200);
    t.send(some(3000));
    t.events = 0;
    while (t.port->waiting() > Port::kSendLow) { XCTAssertFalse(t.events & Port::kMoved); t.run(100'000); }
    XCTAssertTrue(t.events & Port::kMoved);
    t.events = 0;
    while (t.port->waiting() > 0) { XCTAssertFalse(t.events & Port::kMoved); t.run(100'000); }
    XCTAssertTrue(t.events & Port::kMoved);
    t.events = 0;
    while (t.port->isSending()) { XCTAssertFalse(t.events & Port::kMoved); t.run(100'000); }
    XCTAssertTrue(t.events & Port::kMoved);
    t.events = 0;
    t.give(some(50));
    while (t.port->received() == 0) { XCTAssertFalse(t.events & Port::kArrived); t.run(100'000); }
    XCTAssertTrue(t.events & Port::kArrived);
    t.events = 0;
    t.run(10 * ms);
    XCTAssertEqual(t.port->received(), 50u);
    XCTAssertFalse(t.events & Port::kArrived);
}

- (void)testLostSendInterrupt
{
    Test t;
    t.open(115200);
    t.model.loseSent = 3;
    const std::string text = some(1000);
    t.send(text);
    t.run(200 * ms);
    XCTAssertTrue(t.sent() == text);
}

- (void)testMeasuresTheClockOnASlowProcessor
{
    // As in QEMU: some bytes are back before the last one is written, and each look takes a while
    for (uint64_t cost : { 1000, 5000, 12'000 }) {
        Test t;
        t.model.writeCost = t.model.readCost = cost;
        const auto seen = t.port->examine(Time { &t.model });
        XCTAssertTrue(seen.there);
        XCTAssertEqualWithAccuracy(double(seen.clock), 48e6, 48e4, "%llu ns", cost);
    }
}

- (void)testClosesInTheMiddleOfAByte
{
    for (uint32_t baud : { 50, 9600, 921600 }) {
        Test t;
        t.open(baud);
        t.send(some(100));
        t.run(Serial::Format { 2 * baud }.nanoseconds() * 5 / 2);
        const size_t before = t.sent().size();
        const uint64_t leaves = t.port->stop();
        XCTAssertGreaterThan(leaves, 0u);
        t.model.run(leaves);
        XCTAssertEqual(t.sent().size(), before + 1);        // that one, whole, and no other
        t.port->close();
        t.model.run(10 * leaves);
        XCTAssertEqual(t.sent().size(), before + 1);
        XCTAssertTrue(t.model.wrong.empty(), "%s", t.model.wrong.empty() ? "" : t.model.wrong[0].c_str());
        t.open(baud);
        XCTAssertTrue(t.model.wrong.empty());
        XCTAssertEqual(t.port->stop(), 0u);                 // nothing on its way
    }
}

- (void)testCalledAwayAtTheWrongMoment
{
    // Between the filling and the reset of the interrupt for more: the next one must not be lost. Without look(), which would make it good
    Test t;
    t.open(115200);
    t.timer = false;
    t.model.onWrite = [&](uint32_t at) { if (at == 0x44) { t.model.run(3 * ms); } };
    const std::string text = some(1000);
    t.send(text);
    t.run(300 * ms);
    XCTAssertTrue(t.sent() == text, "%zu", t.sent().size());
}

- (void)testReceives
{
    for (uint32_t baud : { 9600u, 115200u, 921600u, 3'000'000u }) {
        Test t;
        t.open(baud);
        const std::string text = some(10000, baud);
        t.give(text);
        std::string got;
        while (!t.model.toUs.empty()) { t.run(ms); got += t.receive(); }
        t.run(10 * ms);
        got += t.receive();
        XCTAssertTrue(got == text, "%u", baud);
        XCTAssertEqual(t.model.lost, 0u);
        XCTAssertEqual(t.port->counters().received, 10000u);
        CLEAN(t);
    }
}

- (void)testFewBytesComeSoon
{
    Test t;
    t.open(9600);
    t.give("abc");
    t.run(3 * 1'041'667 + 32 * 104'167 + 100'000);
    XCTAssertEqual(t.receive(), "abc");
    XCTAssertTrue(t.events & Port::kArrived);
    XCTAssertEqual(t.services, 1u);
}

- (void)testBothWays
{
    Test t;
    t.open(921600);
    const std::string out = some(4000, 1), in = some(4000, 2);
    t.give(in);
    t.send(out);
    t.run(60 * ms);
    XCTAssertTrue(t.receive() == in);
    XCTAssertTrue(t.sent() == out);
    CLEAN(t);
}

- (void)testMarks
{
    Test t;
    t.open(9600);
    t.give("ab");
    t.model.toUs.push_back(SerialModel::kBreak);
    t.give("c");
    t.model.toUs.push_back('d' | SerialModel::kBadStop);
    t.model.toUs.push_back('e' | SerialModel::kBadParity);
    t.give("f");
    t.run(20 * ms);
    XCTAssertEqual(t.receive(), "ab");
    XCTAssertTrue(t.port->next() == Port::Next::mark);
    XCTAssertEqual(t.receive(), "");
    XCTAssertEqual(t.port->takeMark(t.model.now), Serial::kBreakMark);
    XCTAssertEqual(t.port->takeMark(t.model.now), 0u);
    XCTAssertEqual(t.receive(), "c");
    XCTAssertEqual(t.port->takeMark(t.model.now), Serial::kFramingMark | 'd');
    XCTAssertEqual(t.port->takeMark(t.model.now), Serial::kParityMark | 'e');
    XCTAssertEqual(t.receive(), "f");
    XCTAssertTrue(t.port->next() == Port::Next::nothing);
    const auto &counters = t.port->counters();
    XCTAssertEqual(counters.breaks, 1u);
    XCTAssertEqual(counters.framing, 1u);
    XCTAssertEqual(counters.parity, 1u);
}

- (void)testOverrun
{
    Test t;
    t.open(115200);
    t.give(std::string(50, 'x'));
    t.model.run(10 * ms);                       // nobody comes
    t.give("yz");
    t.run(10 * ms);
    XCTAssertEqual(t.receive(), std::string(32, 'x') + "yz");
    XCTAssertEqual(t.port->counters().overruns, 1u);
}

- (void)testFullQueueDrops
{
    Test t;
    t.open(3'000'000);
    const std::string text = some(20000);
    t.give(text);
    t.run(80 * ms);
    XCTAssertEqual(t.port->received(), Port::kReceiveSize);
    XCTAssertEqual(t.port->counters().dropped, 20000u - Port::kReceiveSize);
    XCTAssertTrue(t.receive() == text.substr(0, Port::kReceiveSize));
    t.give("on");
    t.run(ms);
    XCTAssertEqual(t.receive(), "on");
}

- (void)testRTSHoldsTheOtherSide
{
    for (uint32_t lag : { 0u, 2u, 14u }) {
        Test t;
        t.open(3'000'000, { .rts = true, .cts = true });
        t.model.peerHeedsRTS = true;
        t.model.peerLag = lag;
        const std::string text = some(40000);
        t.give(text);
        t.run(200 * ms);
        XCTAssertEqual(t.port->received(), Port::kReceiveSize);
        XCTAssertFalse(t.model.rts());
        XCTAssertFalse(t.model.interrupt());
        std::string got;
        for (int i = 0; i < 400; i++) { got += t.receive(1000); t.run(ms); }
        XCTAssertTrue(got == text, "lag %u, %zu", lag, got.size());
        XCTAssertEqual(t.model.lost, 0u);
        XCTAssertEqual(t.port->counters().dropped, 0u);
        CLEAN(t);
    }
}

- (void)testCTS
{
    Test t;
    t.open(115200, { .cts = true });
    t.model.peerReady = false;
    t.send("wait");
    t.run(300 * ms);
    XCTAssertEqual(t.sent(), "");
    XCTAssertFalse(t.port->clearToSend());
    XCTAssertTrue(t.port->isSending());
    XCTAssertEqual(t.port->counters().freed, 0u);
    XCTAssertLessThan(t.looks, 20u);
    t.model.peerReady = true;
    t.run(100 * ms);
    XCTAssertEqual(t.sent(), "wait");
    XCTAssertFalse(t.port->isSending());
    XCTAssertEqual(t.port->counters().freed, 0u);
}

- (void)testCTSLock
{
    Test t;
    t.open(115200, { .cts = true });
    t.model.ctsLocks = true;
    t.model.peerReady = false;
    const std::string text = some(500);
    t.send(text);
    t.run(100 * ms);
    t.model.peerReady = true;
    t.run(300 * ms);
    XCTAssertTrue(t.sent() == text);
    XCTAssertEqual(t.port->counters().freed, 1u);
}

- (void)testStopsUs
{
    Test t;
    t.open(115200, { .stopsUs = true });
    t.model.toUs.push_back(0x13);
    t.run(5 * ms);
    t.send("held");
    t.run(50 * ms);
    XCTAssertEqual(t.sent(), "");
    t.give("a");
    t.run(10 * ms);
    XCTAssertEqual(t.sent(), "");
    t.model.toUs.push_back(0x11);
    t.run(60 * ms);
    XCTAssertEqual(t.sent(), "held");
    XCTAssertEqual(t.receive(), "a");           // neither of the two is told
}

- (void)testAnyByteGoesOn
{
    Test t;
    t.open(115200, { .stopsUs = true, .anyByte = true });
    t.model.toUs.push_back(0x13);
    t.run(5 * ms);
    t.send("held");
    t.give("a");
    t.run(60 * ms);
    XCTAssertEqual(t.sent(), "held");
    XCTAssertEqual(t.receive(), "a");
}

- (void)testWithoutItTheyAreBytes
{
    Test t;
    t.open(115200);
    t.give("\x13\x11");
    t.run(5 * ms);
    t.send("x");
    t.run(5 * ms);
    XCTAssertEqual(t.sent(), "x");
    XCTAssertEqual(t.receive(), "\x13\x11");
}

- (void)testStopsThem
{
    Test t;
    t.open(921600, { .stopsThem = true });
    bool stopped = false;
    size_t next = 0;
    const std::string text = some(40000);
    std::string got;
    t.model.heard = [&](uint8_t byte) { stopped = byte == 0x13 ? true : byte == 0x11 ? false : stopped; };
    for (int i = 0; i < 1500; i++) {
        for (int n = 0; n < 80 && !stopped && next < text.size() && t.model.toUs.size() < 80; n++) { t.model.toUs.push_back(static_cast<uint8_t>(text[next++])); }
        t.run(ms);
        if (i > 300) { got += t.receive(100); }
    }
    got += t.receive();
    XCTAssertTrue(got == text, "%zu", got.size());
    XCTAssertEqual(t.port->counters().dropped, 0u);
    XCTAssertGreaterThanOrEqual(t.sent().size(), 2u);
    XCTAssertEqual(t.sent()[0], 0x13);
    XCTAssertEqual(t.sent().back(), 0x11);
}

- (void)testStopsThemEnds
{
    // Who switches it off while the other side is stopped lets it go on
    Test t;
    t.open(3'000'000, { .stopsThem = true });
    t.give(some(13000));
    t.run(60 * ms);
    XCTAssertEqual(t.sent(), "\x13");
    t.port->setFlow({}, t.model.now);
    t.run(5 * ms);
    XCTAssertEqual(t.sent(), "\x13\x11");
}

- (void)testBreakInOrder
{
    Test t;
    t.open(9600);
    t.send("before");
    XCTAssertTrue(t.port->sendBreak(true, t.model.now));
    XCTAssertTrue(t.port->sendPause(250, t.model.now));
    XCTAssertTrue(t.port->sendBreak(false, t.model.now));
    t.send("after");
    XCTAssertTrue(t.port->hasBreak());
    t.run(100 * ms);
    XCTAssertEqual(t.sent(), "before");
    XCTAssertTrue(t.model.breaking());
    t.run(300 * ms);
    XCTAssertEqual(t.sent(), "beforeafter");
    XCTAssertFalse(t.port->hasBreak());
    XCTAssertEqual(t.model.breaks.size(), 1u);
    if (t.model.breaks.size() == 1) {
        const auto one = t.model.breaks[0];
        XCTAssertEqual(one.after, 6u);
        XCTAssertGreaterThanOrEqual(one.to - one.from, 250 * ms);
        XCTAssertLessThan(one.to - one.from, 256 * ms);
    }
    CLEAN(t);
}

- (void)testFlushEndsABreak
{
    Test t;
    t.open(9600);
    t.port->sendBreak(true, t.model.now);
    t.port->sendPause(20000, t.model.now);
    t.send("never");
    t.run(10 * ms);
    XCTAssertTrue(t.model.breaking());
    t.port->flushSend(t.model.now);
    XCTAssertFalse(t.model.breaking());
    XCTAssertFalse(t.port->hasBreak());
    t.run(60 * ms);
    XCTAssertFalse(t.port->isSending());
    t.send("on");
    t.run(10 * ms);
    XCTAssertEqual(t.sent(), "on");
    CLEAN(t);
}

- (void)testBytesDuringABreakAreDropped
{
    Test t;
    t.open(9600);
    t.port->sendBreak(true, t.model.now);
    t.send("lost");
    t.port->sendBreak(false, t.model.now);
    t.send("kept");
    t.run(50 * ms);
    XCTAssertEqual(t.sent(), "kept");
    CLEAN(t);
}

- (void)testStoppedSending
{
    Test t;
    t.open(9600);
    t.port->enableSend(false, t.model.now);
    t.send("later");
    t.run(200 * ms);
    XCTAssertEqual(t.sent(), "");
    XCTAssertLessThan(t.looks, 10u);
    t.port->enableSend(true, t.model.now);
    t.run(60 * ms);
    XCTAssertEqual(t.sent(), "later");
}

- (void)testReceiveOff
{
    Test t;
    t.open(9600);
    t.port->enableReceive(false);
    t.give("nobody");
    t.run(20 * ms);
    XCTAssertEqual(t.port->received(), 0u);
    XCTAssertFalse(t.model.interrupt());
    t.port->enableReceive(true);
    t.give("me");
    t.run(20 * ms);
    XCTAssertEqual(t.receive(), "me");
}

- (void)testFormatChange
{
    Test t;
    t.open(9600);
    t.give("old");
    t.send(std::string(100, 'a'));
    t.run(5 * ms);
    t.port->pause(true, t.model.now);
    int waited = 0;
    while (!t.port->isIdle() && waited++ < 100) { t.run(ms); }
    XCTAssertLessThan(waited, 40);
    const size_t before = t.model.fromUs.size();
    XCTAssertLessThanOrEqual(before, 40u);
    const Serial::Format format { 2 * 115200, 7, Parity::even, 2 };
    t.port->setFormat(format);
    XCTAssertTrue(t.port->format() == format);
    XCTAssertEqual(t.model.lineControl(), 0x10u | 2 << 5 | 8 | 4 | 2);
    t.model.peerBaud = 115200;
    t.model.peerFrame = 11;
    t.port->pause(false, t.model.now);
    t.run(20 * ms);
    XCTAssertEqual(t.sent(), std::string(100, 'a'));
    XCTAssertEqual(t.model.garbled, 0u);
    XCTAssertEqual(t.receive(), "old");
    CLEAN(t);
}

- (void)testFormats
{
    XCTAssertTrue(Port::isPossible(48'000'000, { 2 * 9600, 5, Parity::odd, 2 }));
    XCTAssertEqual((Serial::Format { 2 * 9600, 8, Parity::none, 1 }.frame()), 10u);
    XCTAssertEqual((Serial::Format { 2 * 9600, 7, Parity::even, 1 }.frame()), 10u);
    XCTAssertEqual((Serial::Format { 2 * 9600, 8, Parity::odd, 2 }.frame()), 12u);
    XCTAssertEqual((Serial::Format { 2 * 9600, 5, Parity::none, 1 }.frame()), 7u);
    XCTAssertEqual((Serial::Format { 2 * 9600, 8, Parity::none, 1 }.nanoseconds()), 1'041'666u);
    XCTAssertFalse(Port::isPossible(48'000'000, { 2 * 9600, 9, Parity::none, 1 }));
    XCTAssertFalse(Port::isPossible(48'000'000, { 2 * 9600, 4, Parity::none, 1 }));
    XCTAssertFalse(Port::isPossible(48'000'000, { 2 * 9600, 8, Parity::none, 3 }));
    XCTAssertFalse(Port::isPossible(48'000'000, { 2 * 9600, 8, Parity::none, 0 }));
    XCTAssertFalse(Port::isPossible(48'000'000, { 2 * 4'000'000, 8, Parity::none, 1 }));
    Test t;
    t.open(9600, {}, { 0, 5, Parity::odd, 1 });
    XCTAssertEqual(t.model.lineControl(), 0x10u | 2);
}

- (void)testLines
{
    Test t;
    t.open(9600);
    XCTAssertTrue(t.model.rts() && t.model.dtr());
    t.port->setLines(false, true);
    XCTAssertTrue(!t.model.rts() && t.model.dtr());
    t.port->setLines(true, false);
    XCTAssertTrue(t.model.rts() && !t.model.dtr());
    // Off by hand stays off with flow control too
    t.port->setFlow({ .rts = true }, t.model.now);
    t.port->setLines(false, false);
    XCTAssertFalse(t.model.rts());
}

- (void)testFlushReceived
{
    Test t;
    t.open(115200);
    t.give("old bytes");
    t.model.run(2 * ms);                        // still in the controller
    t.port->flushReceived(t.model.now);
    t.run(5 * ms);
    XCTAssertEqual(t.receive(), "");
    t.give("new");
    t.run(5 * ms);
    XCTAssertEqual(t.receive(), "new");
}

- (void)testStuckInterrupt
{
    Test t;
    t.open(115200);
    t.model.stuck = true;                       // with no cause to be seen
    t.run(20 * ms);
    XCTAssertTrue(t.port->failed());
    XCTAssertTrue(t.silenced);
    XCTAssertEqual(t.model.masks(), 0u);
    XCTAssertTrue(t.events & Port::kFailed);
    XCTAssertFalse(t.send("x"));
    // It works again when it is opened anew
    t.port->close();
    t.model.stuck = t.silenced = false;
    t.open(115200);
    t.give("again");
    t.run(5 * ms);
    XCTAssertEqual(t.receive(), "again");
}

- (void)testDeadLink
{
    Test t;
    t.open(115200);
    t.send("x");
    t.model.gone = true;
    XCTAssertFalse(t.port->service(t.model.now));
    XCTAssertTrue(t.port->failed());
    XCTAssertEqual(t.port->look(t.model.now), 0u);
}

- (void)testDeadLinkWithoutAnInterrupt
{
    // While it sends, and while it only waits for what comes
    for (uint32_t count : { 600u, 0u }) {
        Test t;
        t.open(115200);
        t.send(some(count));
        t.run(5 * ms);
        t.model.gone = true;
        const uint64_t sent = t.port->counters().sent;
        XCTAssertLessThanOrEqual(sent, count);
        t.run(1600 * ms);
        XCTAssertTrue(t.port->failed(), "%u", count);
        XCTAssertTrue(t.events & Port::kFailed);
        XCTAssertEqual(t.port->counters().sent, sent, "bytes for nobody");
        XCTAssertEqual(t.lookAt, 0u);
        XCTAssertLessThan(t.looks, 200u);
    }
    // A moment without an answer, while nothing is sent, is not the end
    {
        Test t;
        t.open(115200);
        t.run(900 * ms);
        t.model.gone = true;
        t.run(400 * ms);
        t.model.gone = false;
        t.run(3000 * ms);
        XCTAssertFalse(t.port->failed());
        t.give("still here");
        t.run(5 * ms);
        XCTAssertEqual(t.port->received(), 10u);
    }
    // Who writes only then
    Test t;
    t.open(115200);
    t.model.gone = true;
    t.send("x");
    XCTAssertTrue(t.port->failed());
    XCTAssertEqual(t.port->counters().sent, 0u);
}

- (void)testClose
{
    Test t;
    t.open(115200, { .rts = true, .cts = true });
    t.give("rest");
    t.port->sendBreak(true, t.model.now);
    t.run(5 * ms);
    t.port->close();
    XCTAssertFalse(t.port->isOpen());
    XCTAssertFalse(t.model.isOn());
    XCTAssertFalse(t.model.breaking());
    XCTAssertFalse(t.model.interrupt());
    XCTAssertFalse(t.model.rts());
    t.open(9600);
    XCTAssertEqual(t.port->received(), 0u);
    XCTAssertEqual(t.port->counters().received, 0u);
    XCTAssertFalse(t.port->hasBreak());
    CLEAN(t);
}

- (void)testRandom
{
    for (unsigned seed = 0; seed < 30; seed++) {
        std::mt19937 random(seed);
        Test t;
        const uint32_t baud = (const uint32_t[]) { 57600, 115200, 460800, 921600, 1'500'000, 3'000'000 }[random() % 6];
        const bool flow = random() % 2;
        t.open(baud, { .rts = flow, .cts = flow });
        t.model.peerHeedsRTS = flow;
        t.model.peerLag = random() % 10;
        t.model.loseSent = random() % 3;
        t.model.ctsLocks = flow && random() % 2;
        const std::string in = some(20000, seed), out = some(20000, seed + 100);
        t.give(in);
        std::string got;
        size_t gone = 0;
        for (int i = 0; i < 200000 && (got.size() < in.size() || t.model.fromUs.size() < out.size()); i++) {
            t.latency = 500 + random() % (flow ? 200'000 : 20'000);
            if (random() % 3 == 0 && gone < out.size()) {
                const uint32_t want = static_cast<uint32_t>(std::min<size_t>(1 + random() % 700, out.size() - gone));
                gone += t.port->send(reinterpret_cast<const uint8_t *>(out.data()) + gone, want, t.model.now);
                t.note();
            }
            if (flow && random() % 400 == 0) { t.model.peerReady = !t.model.peerReady; }
            if (random() % 2 == 0) { got += t.receive(1 + random() % 2000); }
            t.run(random() % 500'000);
        }
        XCTAssertTrue(got == in, "seed %u, %u baud, %d: %zu", seed, baud, flow, got.size());
        XCTAssertTrue(t.sent() == out, "seed %u, %u baud, %d: %zu", seed, baud, flow, t.model.fromUs.size());
        XCTAssertEqual(t.model.lost, 0u);
        CLEAN(t);
    }
}

@end
