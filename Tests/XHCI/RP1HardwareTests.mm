//
//  RP1HardwareTests.mm
//  RP1XHCI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs RP1Hardware.hpp on the Mac. The way out of the firmware's hands has tests of its own, in USBController.
//

#import <XCTest/XCTest.h>
#include <map>
#include <utility>
#include <vector>
#include "../../RP1XHCI/RP1Hardware.hpp"

namespace {

/// Registers that say what they were given.
struct Registers {
    std::map<uint32_t, uint32_t> values;
    mutable std::vector<uint32_t> unknown;

    uint32_t read(uint32_t offset) const
    {
        const auto found = values.find(offset);
        if (found == values.end()) {
            unknown.push_back(offset);
            return 0;
        }
        return found->second;
    }
};

} // namespace

@interface RP1HardwareTests : XCTestCase
@end

@implementation RP1HardwareTests

- (void)testAddressesStayInTheWindow
{
    const RP1Chip::Window window = { 0x10'0000'0000, 64ull << 30 };     // the one that the base driver opens
    uint64_t bus = 0;
    XCTAssert(window.toBus(0x43000000, 0x4000, bus));
    XCTAssertEqual(bus, 0x1043000000);
    XCTAssert(window.toBus(window.size - 1, 1, bus));
    XCTAssertEqual(bus, 0x1fffffffff);
    const std::pair<uint64_t, uint64_t> outside[] = { { window.size - 1, 2 }, { window.size, 1 }, { UINT64_MAX, 2 }, { 0x1000, 0 } };
    for (const auto &[physical, length] : outside) {
        XCTAssertFalse(window.toBus(physical, length, bus));
    }
    XCTAssertEqual(window.toPhysical(0x1043000000), 0x43000000);
    XCTAssertEqual(window.toPhysical(0xfffffffff), 0);
    XCTAssertEqual(window.toPhysical(0x2000000000), 0);
    const RP1Chip::Window flat = { 0, 1ull << 40 };         // QEMU's memory needs no window
    XCTAssert(flat.toBus(0x43000000, 64, bus));
    XCTAssertEqual(bus, 0x43000000);
}

- (void)testReadsAPortsLink
{
    Registers registers;
    const std::pair<uint32_t, const char *> ports[] = { { 0x1203, "U0" }, { 0x1223, "U1" }, { 0x1243, "U2" }, { 0x1263, "U3" }, { 0x2a0, "RxDetect" }, { 0x2e1, "Polling" },
                                                        { 0x2c1, "Inactive" }, { 0x3e1, "Resume" }, { 0x80, "no power" }, { ~0u, "no answer" } };
    for (uint32_t n = 1; n <= 3; n++) {
        for (const auto &[status, link] : ports) {
            registers.values[0x420] = registers.values[0x430] = registers.values[0x440] = 0x02a0;
            registers.values[0x410 + 0x10 * n] = status;
            registers.values[0x414 + 0x10 * n] = 0x7f0a;
            const auto port = RP1Chip::Port::read(0x20, registers, n);
            XCTAssertEqual(strcmp(port.link(), link), 0, "%s, not %s", port.link(), link);
            XCTAssertEqual(port.power, 0x7f0a);
            XCTAssertEqual(port.isConnected(), status != ~0u && (status & 1) != 0);
        }
    }
    XCTAssert(registers.unknown.empty());
}

- (void)testSaysWhetherAnEventWaits
{
    const struct { uint32_t management, dequeue; const char *words; } kinds[] = { { 2, 0x1000, "no event waits" }, { 3, 0x1008, "an event waits that nobody has taken" },
        { 3, 0x1000, "an event waits that nobody has taken" }, { 2, 0x1008, "events are being taken" }, { ~0u, ~0u, "no answer" } };
    for (const auto &kind : kinds) {
        Registers registers;
        registers.values[0x18] = 0x440 | 5;                        // the low five bits are reserved
        registers.values[0x460] = kind.management;
        registers.values[0x478] = kind.dequeue;
        const auto waiting = RP1Chip::Waiting::read(registers, 0x100000);
        XCTAssertEqual(strcmp(waiting.describe(), kind.words), 0, "%s, not %s", waiting.describe(), kind.words);
        XCTAssertEqual(waiting.management, kind.management);
        XCTAssert(registers.unknown.empty());
    }
    // An offset outside of the registers, or none at all, is not followed
    for (const uint32_t offset : { ~0u, 0x100000u, 0xfffe0u, 0xffffffe0u }) {
        Registers registers;
        registers.values[0x18] = offset;
        XCTAssertEqual(strcmp(RP1Chip::Waiting::read(registers, 0x100000).describe(), "no answer"), 0);
        XCTAssert(registers.unknown.empty());
    }
}

- (void)testCountsEnumerationsAtEachPlace
{
    RP1Chip::Enumerations<3> counted = { };
    for (const uint32_t location : { 0x01200000u, 0u, 0x01200000u, 0x00100000u, 0u, 0x01200000u, 0x00300000u, 0x00300000u }) {    // 0 is a place like any other; the last has no room
        counted.count(location);
    }
    XCTAssert(counted.places[0].location == 0x01200000 && counted.places[0].times == 3);
    XCTAssert(counted.places[1].location == 0 && counted.places[1].times == 2);
    XCTAssert(counted.places[2].location == 0x00100000 && counted.places[2].times == 1);
}

- (void)testManyFailuresInARow
{
    RP1Chip::Failures<2> failures = { };
    const uint32_t a = 0x01100000, b = 0x00200000, c = 0x00300000;
    XCTAssertFalse(failures.record(a, true));                       // nothing to end
    XCTAssertFalse(failures.record(a, false));
    XCTAssertFalse(failures.record(b, false));
    XCTAssertFalse(failures.record(a, false));
    XCTAssertFalse(failures.record(c, false));                      // no room
    XCTAssertTrue(failures.record(a, false));
    XCTAssertFalse(failures.record(a, false));                      // once in a row
    XCTAssertFalse(failures.record(b, true));                       // frees its place
    XCTAssertFalse(failures.record(c, false));
    XCTAssertFalse(failures.record(c, false));
    XCTAssertTrue(failures.record(c, false));
    XCTAssertFalse(failures.record(a, true));                       // the next row counts from the beginning
    XCTAssertFalse(failures.record(a, false));
    XCTAssertFalse(failures.record(a, false));
    XCTAssertTrue(failures.record(a, false));
}

- (void)testRootPorts
{
    XCTAssertEqual(RP1Chip::rootPort(0x01100000), 1u);
    XCTAssertEqual(RP1Chip::rootPort(0x00300000), 3u);
    XCTAssertEqual(RP1Chip::rootPort(0x01120000), 0u);              // behind a hub
    XCTAssertEqual(RP1Chip::rootPort(0x00100001), 0u);
    XCTAssertEqual(RP1Chip::rootPort(0x01000000), 0u);
}

@end
