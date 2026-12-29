//
//  RP1LinkTests.mm
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs RP1Link.hpp on the Mac against a model of RP1's interrupts, its DMA devices, the bridge and the MIP. The model does what the
//  RP1 document says in 6.2: a line sends when it rises; with IACK_EN it is held back after that until IACK is written, and sends again
//  then if it is still up.
//

#import <XCTest/XCTest.h>
#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include "../../RP1/LineState.hpp"
#include "../../RP1/RP1Link.hpp"

using RP1Chip::LinkStatus;

namespace {

constexpr uint64_t kMIP = 0x10'0013'0000;

struct Board {
    enum Block { rp1, table, bridge, mip };

    std::map<uint32_t, uint32_t> values[4];
    std::vector<std::pair<Block, uint32_t>> writes;
    std::vector<std::string> events;
    uint64_t now = 0;
    bool halts = true;                              // the USB controllers obey
    bool keepsWindow = true;
    uint32_t index = 0;

    struct Line { bool enabled, test, iackEnabled, held, up, before; } lines[RP1Chip::kLines] = {};
    unsigned messages[RP1Chip::kLines] = {}, lost = 0;

    /// The state as it was read on a Pi, but for bus mastering, which was on there, and the devices, which ran.
    Board()
    {
        auto &b = values[bridge];                   // RP1's configuration space, from 0x8000
        b[0x8000] = 0x00011de4;
        b[0x8004] = 0x00100002;                     // memory, but no bus master; a capabilities list
        b[0x8010] = 0x80410000;
        b[0x8014] = 0x80000000;
        b[0x8018] = 0x80400000;
        b[0x8034] = 0x40;
        b[0x8040] = 0xdbc37001;                     // power management, then PCI Express, then MSI-X
        b[0x8070] = 0x0002b010;
        b[0x80b0] = 0x003c0011;
        b[0x80b4] = 0;                              // the table: BAR 0, offset 0
        b[0x40ac] = 1;                              // window 1: no size, but the remap on
        b[0x4034] = 0x15;                           // window 2: 64 GiB from bus address 0
        b[0x40b4] = 1;
        for (uint32_t at : { 0x200000u, 0x300000u }) {
            values[rp1][at] = 0x01100020;
            values[rp1][at + 0x24] = 1;             // halted
        }
    }

    bool windowOpen() const { return get(bridge, 0x402c) == 0x15 && get(bridge, 0x4030) == 0x10 && get(bridge, 0x40ac) == 1; }
    bool master() const { return (get(bridge, 0x8004) & 4) != 0; }
    uint32_t get(Block block, uint32_t offset) const
    {
        auto found = values[block].find(offset);
        return found == values[block].end() ? 0 : found->second;
    }

    /// A line's message, if the whole way is right.
    void send(uint32_t n)
    {
        const bool arrives = master() && (get(bridge, 0x80b0) >> 30) == 2 && get(table, 16 * n + 12) == 0 && get(table, 16 * n) == 0xfffff000 &&
            get(table, 16 * n + 4) == 0xff && get(table, 16 * n + 8) == n && get(bridge, 0x403c) == 0xfffff01c && get(bridge, 0x4040) == 0xff &&
            get(bridge, 0x40bc) == 0x130001 && get(bridge, 0x40c0) == 0x10 && get(mip, 0x20) == ~0u && get(mip, 0x30) == ~0u &&
            get(mip, 0x40) == 0 && get(mip, 0x50) == 0 && get(mip, 0x60) == ~0u && get(mip, 0x70) == ~0u;
        arrives ? messages[n]++ : lost++;
    }
    void update(uint32_t n)
    {
        Line &l = lines[n];
        const bool high = l.enabled && (l.up || l.test) && !l.held;
        if (high && !l.before) {
            send(n);
            l.held = l.iackEnabled;
        }
        l.before = high && !l.held;
    }
    void setUp(uint32_t n, bool up) { lines[n].up = up; update(n); }

    bool uart0Free = false;
    void write(Block block, uint32_t offset, uint32_t value)
    {
        writes.push_back({ block, offset });
        if (block == rp1 && offset >= 0x108000 && offset < 0x10c000) {
            const uint32_t alias = offset & 0xc00, n = ((offset & 0x3ff) - 8) / 4;
            XCTAssertTrue(alias != 0x400 && n < RP1Chip::kLines && (uart0Free || n != RP1Chip::kConsoleLine), @"%x", offset);
            Line &l = lines[n];
            if (alias == 0) {                       // the register itself
                l.enabled = (value & 1) != 0;
                l.test = (value & 2) != 0;
                l.iackEnabled = (value & 8) != 0;
                l.held = l.held && l.iackEnabled && !(value & 4);
                update(n);
                return;
            }
            const bool to = alias == 0x800;
            if (value & 1) { l.enabled = to; }
            if (value & 2) { l.test = to; }
            if (value & 8) { l.iackEnabled = to; l.held = l.held && to; }
            if ((value & 4) && to) { l.held = false; }
            update(n);
            return;
        }
        if (block == bridge) {
            if (offset == 0x9000) {
                index = value;
                events.push_back("index");
                return;
            }
            if (offset >= 0x8000 && index != 0) {
                XCTFail(@"another device's configuration space");
                return;
            }
            if (!keepsWindow && offset == 0x402c) {
                return;
            }
            if (offset == 0x402c) { events.push_back("window"); }
            if (offset == 0x8004 && (value & 4)) { events.push_back("master"); }
            if (offset == 0x8004) {                 // the upper half is status: a one clears, a zero does nothing
                value = (value & 0xffff) | (get(bridge, 0x8004) & ~value & 0xffff0000);
            }
        }
        if (block == rp1 && (offset == 0x200020 || offset == 0x300020) && !(value & 1) && halts) {
            values[rp1][offset + 4] |= 1;
            events.push_back(offset == 0x200020 ? "halt0" : "halt1");
        }
        if (block == rp1 && offset == 0x100000 && !(value & 0xc)) {
            events.push_back("haltGEM");
        }
        values[block][offset] = value;
    }
    uint32_t read(Block block, uint32_t offset)
    {
        if (block == bridge && offset == 0x9000) {
            return index;
        }
        if (block == bridge && offset >= 0x8000 && offset < 0x9000 && index != 0) {
            return ~0u;
        }
        if (block == rp1 && offset >= 0x108008 && offset < 0x108008 + 4 * RP1Chip::kLines) {
            const Line &l = lines[(offset - 0x108008) / 4];
            return (l.enabled ? 1 : 0) | (l.test ? 2 : 0) | (l.iackEnabled ? 8 : 0);
        }
        return get(block, offset);
    }
    void run(uint32_t at)
    {
        values[rp1][at + 0x20] = 1;
        values[rp1][at + 0x24] = 0;
    }
    void openWindow()
    {
        values[bridge][0x402c] = 0x15; values[bridge][0x4030] = 0x10; values[bridge][0x40b0] = 0; values[bridge][0x40ac] = 1;
    }
};

struct Registers {
    Board *board;
    Board::Block block;
    uint32_t read(uint32_t offset) const { return board->read(block, offset); }
    void write(uint32_t offset, uint32_t value) const { board->write(block, offset, value); }
};

struct Clock {
    Board *board;
    uint64_t microseconds() const { return board->now; }
    void delay(uint32_t microseconds) const { board->now += microseconds; }
};

using Link = RP1Chip::Link<Registers, Clock>;
using Events = std::vector<std::string>;

Link linkTo(Board &board)
{
    return Link({ &board, Board::rp1 }, { &board, Board::table }, { &board, Board::bridge }, { &board, Board::mip }, kMIP, { &board });
}

const RP1Chip::Master kOld[] = { { 0x200000, 1, false }, { 0x300000, 1, false }, { 0x100000, 2, false } };
const RP1Chip::Master kOurs[] = { { 0x200000, 1, true }, { 0x300000, 1, true }, { 0x100000, 2, true } };

/// The GIC, our controller and a driver, as IOKit plays them: a source with a pending bit, and a handler of one of three kinds.
struct Driver {
    enum Kind { eventSource, filterSaysNo, direct };

    Board &board;
    Link link;
    uint32_t line;
    Kind kind;
    RP1Chip::LineState state;
    unsigned seen = 0, calls = 0;
    bool masked = true, queued = false;

    Driver(Board &b, uint32_t n, Kind k) : board(b), link(linkTo(b)), line(n), kind(k) { state.level = true; link.openLine(n, true); }

    bool pending() const { return board.messages[line] != seen; }
    void enable()
    {
        const bool acknowledge = state.enable();
        masked = false;
        if (acknowledge) {
            link.acknowledge(line);
        }
    }
    void disable() { state.disable(); masked = true; }
    /// The GIC delivers, if it can. Edges that come together are one.
    bool interrupt()
    {
        if (masked || !pending()) {
            return false;
        }
        seen = board.messages[line];
        calls++;
        state.taken();
        if (kind == eventSource) {                  // IOInterruptEventSource::disableInterruptOccurred
            disable();
            queued = true;
        }
        if (state.finished()) {
            link.acknowledge(line);
        }
        return true;
    }
    /// The work loop: the driver's action, then the enable.
    void work(bool clears)
    {
        if (queued) {
            queued = false;
            if (clears) {
                board.setUp(line, false);
            }
            enable();
        }
    }
};

} // namespace

@interface RP1LinkTests : XCTestCase
@end

@implementation RP1LinkTests

- (void)testTheWindowOpensAfterEverythingIsHalted
{
    Board board;
    board.run(0x200000);
    board.run(0x300000);
    board.values[Board::rp1][0x100000] = 0x1c;
    XCTAssertEqual(linkTo(board).openMemory(kOld, 3), LinkStatus::ok);              // behind a closed window nobody uses them
    XCTAssertTrue((board.events == Events{ "halt0", "halt1", "haltGEM", "window", "master" }));
    XCTAssertTrue(board.windowOpen() && board.master());
    XCTAssertEqual(board.get(Board::rp1, 0x100000), 0x10u);
    XCTAssertEqual(board.get(Board::bridge, 0x8004), 0x00100006u);                     // no status bit is cleared by accident
}

- (void)testTheFirmwaresState
{
    Board board;
    board.values[Board::bridge][0x8004] = 0x00100146;
    for (uint32_t at : { 0x200000u, 0x300000u }) {
        board.values[Board::rp1][at + 0x20] = 0xd;
        board.values[Board::rp1][at + 0x24] = at == 0x200000 ? 0x18 : 0;
    }
    XCTAssertEqual(linkTo(board).openMemory(kOurs, 3), LinkStatus::ok);
    XCTAssertTrue((board.events == Events{ "halt0", "halt1", "window" }));
    XCTAssertEqual(board.get(Board::rp1, 0x200020), 0u);                            // and it asks for no interrupts any more
    XCTAssertEqual(board.get(Board::bridge, 0x4034), 0x15u);                        // the firmware's window stays
    bool agrees = false;
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);
    XCTAssertTrue(agrees);
}

/// The loader may have taken RP1's right to write away. The firmware's own window is open all the time, so giving it back lets everything write that still runs, with or without our window
- (void)testNothingRunsWhenRP1MayWriteAgain
{
    Board board;
    board.values[Board::bridge][0x8004] = 0x00100142;
    board.run(0x300000);
    board.values[Board::rp1][0x100000] = 0x1c;
    bool agrees = false;
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);     // an interrupt before anybody needed memory
    XCTAssertTrue(board.master() && !board.windowOpen());
    XCTAssertEqual(board.events.back(), "master");
    XCTAssertEqual(std::count(board.events.begin(), board.events.end(), "halt1"), 1);
    XCTAssertEqual(std::count(board.events.begin(), board.events.end(), "haltGEM"), 1);

    Board stuck;
    stuck.values[Board::bridge][0x8004] = 0x00100142;
    stuck.halts = false;
    stuck.run(0x300000);
    XCTAssertEqual(linkTo(stuck).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::doesNotHalt);
    XCTAssertFalse(stuck.master());
}

- (void)testARunningDeviceThatDoesNotHaltKeepsTheWindowShut
{
    Board board;
    board.halts = false;
    board.run(0x300000);
    XCTAssertEqual(linkTo(board).openMemory(kOurs, 3), LinkStatus::doesNotHalt);
    XCTAssertFalse(board.windowOpen());
    XCTAssertFalse(board.master());
    XCTAssertTrue(board.now >= 16'000 && board.now < 1'500'000);                    // what the specification allows, and an end
}

- (void)testAnOldDriversDeviceIsLeftAlone
{
    Board board;
    board.openWindow();
    board.values[Board::bridge][0x8004] = 0x00100006;                               // it could do nothing if RP1 were no master
    board.run(0x200000);
    board.run(0x300000);
    const RP1Chip::Master mixed[] = { { 0x200000, 1, false }, { 0x300000, 1, true } };
    XCTAssertEqual(linkTo(board).openMemory(mixed, 2), LinkStatus::ok);
    XCTAssertTrue((board.events == Events{ "halt1" }));
}

- (void)testAWindowThatIsRightIsNotWrittenAgain
{
    Board board;
    const Link link = linkTo(board);
    XCTAssertEqual(link.openMemory(kOurs, 3), LinkStatus::ok);
    bool agrees;
    XCTAssertEqual(link.openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);
    const size_t writes = board.writes.size();
    XCTAssertEqual(link.openMemory(kOurs, 3), LinkStatus::ok);
    XCTAssertEqual(link.openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);
    XCTAssertEqual(board.writes.size(), writes);
}

- (void)testTheBridgeRefuses
{
    Board board;
    board.keepsWindow = false;
    XCTAssertEqual(linkTo(board).openMemory(kOurs, 3), LinkStatus::windowRefused);
    XCTAssertFalse(board.master());
    Board dead;
    for (uint32_t offset = 0x8000; offset < 0x8100; offset += 4) {
        dead.values[Board::bridge][offset] = ~0u;
    }
    bool agrees;
    XCTAssertEqual(linkTo(dead).openMemory(kOurs, 3), LinkStatus::noRP1);
    XCTAssertEqual(linkTo(dead).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::noRP1);
}

- (void)testTheIndexIsPutBackAsItWas
{
    Board board;
    board.index = 0x100000;                         // as if another driver had left it there
    bool agrees;
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);
    XCTAssertEqual(board.index, 0x100000u);
    XCTAssertTrue(agrees);
    Board usual;                                    // as the firmware leaves it: then nobody else's look is disturbed
    XCTAssertEqual(linkTo(usual).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);
    XCTAssertEqual(std::count(usual.events.begin(), usual.events.end(), "index"), 0);
}

- (void)testTheTablesPlaceIsCompared
{
    Board board;
    bool agrees = true;
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x420000, agrees), LinkStatus::ok);     // a warning only
    XCTAssertFalse(agrees);
    board.values[Board::bridge][0x8010] = 0x00500000;
    board.values[Board::bridge][0x8014] = 0x00100000;
    board.values[Board::bridge][0x80b4] = 0x00010000;
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);
    XCTAssertTrue(agrees);
}

- (void)testNoMessagesCapability
{
    Board board;
    board.values[Board::bridge][0x8070] = 0x00020010;                                           // the list ends early
    bool agrees;
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::noMessages);
    board.values[Board::bridge][0x8070] = 0x00024010;                                           // or goes round
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::noMessages);
    XCTAssertFalse(board.master());
}

- (void)testMasteringForMessagesChecksAnOpenWindow
{
    Board board;
    board.openWindow();
    board.run(0x300000);
    bool agrees;
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);
    XCTAssertTrue((board.events == Events{ "halt1", "master" }));
    Board stubborn;
    stubborn.halts = false;
    stubborn.openWindow();
    stubborn.run(0x300000);
    XCTAssertEqual(linkTo(stubborn).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::doesNotHalt);
    XCTAssertFalse(stubborn.master());
}

- (void)testAnEdgeIsOneMessageForEachRise
{
    Board board;
    const Link link = linkTo(board);
    bool agrees;
    link.openMessages(kOurs, 3, 0x410000, agrees);
    XCTAssertEqual(link.openLine(31, false), LinkStatus::ok);
    for (unsigned i = 1; i <= 3; i++) {
        board.setUp(31, true);
        XCTAssertEqual(board.messages[31], i);
        board.setUp(31, false);
    }
    link.cause(31);
    XCTAssertEqual(board.messages[31], 4u);
    link.closeLine(31);
    board.setUp(31, true);
    XCTAssertEqual(board.messages[31], 4u);
    XCTAssertEqual(board.lost, 0u);
}

- (void)testTheConsolesLineIsNeverOpened
{
    Board board;
    XCTAssertEqual(linkTo(board).openLine(25, true), LinkStatus::badLine);
    XCTAssertEqual(linkTo(board).openLine(61, true), LinkStatus::badLine);
    linkTo(board).closeLine(25);
    XCTAssertTrue(board.writes.empty());
}

- (void)testTheConsolesLineIsOpenedWhenUART0IsFree
{
    Board board;
    const Link link = linkTo(board);
    bool agrees;
    link.openMessages(kOurs, 3, 0x410000, agrees);
    board.uart0Free = true;
    XCTAssertEqual(link.openLine(61, true, true), LinkStatus::badLine);
    const size_t before = board.writes.size();
    XCTAssertEqual(link.openLine(25, true, true), LinkStatus::ok);
    XCTAssertGreaterThan(board.writes.size(), before);
}

/// What was in the table and the lines before the way was open is nobody's, but for the console's line.
- (void)testNothingOldSendsWhenTheWayOpens
{
    Board board;
    board.lines[6] = { true, false, false, false, true, true };
    board.lines[25] = { true, false, false, false, false, false };
    board.lines[31] = { true, true, true, false, false, true };
    bool agrees;
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);
    XCTAssertTrue(!board.lines[6].enabled && !board.lines[31].enabled && !board.lines[31].test && board.lines[25].enabled);
    XCTAssertEqual(board.get(Board::table, 16 * 6 + 12), 1u);
    // Once it is open, others' lines are left alone
    linkTo(board).openLine(6, true);
    XCTAssertEqual(linkTo(board).openMessages(kOurs, 3, 0x410000, agrees), LinkStatus::ok);
    XCTAssertTrue(board.lines[6].enabled);
}

/// Somebody else's window is not overwritten.
- (void)testAWindowWithOtherValuesIsRefused
{
    Board board;
    board.values[Board::bridge][0x402c] = 0x8000'0014;
    XCTAssertEqual(linkTo(board).openMemory(kOurs, 3), LinkStatus::windowRefused);
    XCTAssertEqual(board.get(Board::bridge, 0x402c), 0x8000'0014u);
    XCTAssertFalse(board.master());
}

- (void)testALevelThatWasLeftUnacknowledgedIsFreed
{
    Board board;
    const Link link = linkTo(board);
    bool agrees;
    link.openMessages(kOurs, 3, 0x410000, agrees);
    board.lines[6] = { true, false, true, true, true, false };                                  // held, and still up
    XCTAssertEqual(link.openLine(6, true), LinkStatus::ok);
    XCTAssertEqual(board.messages[6], 1u);
}

- (void)testNoLevelIsLostWhateverTheDriver
{
    for (auto kind : { Driver::eventSource, Driver::filterSaysNo, Driver::direct }) {
        Board board;
        bool agrees;
        linkTo(board).openMessages(kOurs, 3, 0x410000, agrees);
        Driver driver(board, 6, kind);
        driver.enable();
        for (unsigned round = 1; round <= 5; round++) {
            board.setUp(6, true);
            XCTAssertTrue(driver.interrupt(), @"kind %d, round %u", kind, round);
            if (kind == Driver::eventSource) {
                XCTAssertFalse(driver.interrupt());                                             // held back meanwhile
                driver.work(false);                                                             // the action left it up
                XCTAssertTrue(driver.interrupt());
                driver.work(true);
            } else {
                XCTAssertTrue(driver.interrupt());                                              // still up, so it comes again
                board.setUp(6, false);
            }
            while (driver.interrupt()) {                                                        // one that was on its way
                driver.work(true);
            }
        }
        XCTAssertEqual(board.lost, 0u);
    }
}

- (void)testAMessageTakenWhileBeingDisabledIsMadeUpFor
{
    Board board;
    bool agrees;
    linkTo(board).openMessages(kOurs, 3, 0x410000, agrees);
    Driver driver(board, 6, Driver::direct);
    driver.enable();
    board.setUp(6, true);
    driver.seen = board.messages[6];                // the GIC took it, found the source disabled and dropped it: no handler ran
    driver.disable();
    XCTAssertFalse(driver.interrupt());
    driver.enable();
    XCTAssertTrue(driver.interrupt());
}

- (void)testOneAcknowledgeForEachMessage
{
    RP1Chip::LineState level = { true }, edge;
    level.enable();
    level.taken();
    XCTAssertTrue(level.finished());                // the handler did not disable
    XCTAssertFalse(level.finished());
    level.taken();
    level.disable();
    XCTAssertFalse(level.finished());
    XCTAssertTrue(level.enable());
    XCTAssertFalse(level.finished());
    edge.enable();
    edge.taken();
    XCTAssertFalse(edge.finished());
    edge.disable();
    XCTAssertFalse(edge.enable());
}

@end
