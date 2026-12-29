//
//  RP1Tests.mm
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs RP1Chip.hpp on the Mac, against a model of the registers.
//

#import <XCTest/XCTest.h>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include "../../RP1/RP1Chip.hpp"

using RP1Chip::Status;

namespace {

using Words = std::vector<uint32_t>;

struct Model {
    std::map<uint32_t, uint32_t> values;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    std::vector<uint32_t> reads;

    struct Registers {
        Model *model;
        uint32_t read(uint32_t offset) const
        {
            model->reads.push_back(offset);
            return model->values[offset];
        }
        void write(uint32_t offset, uint32_t value) const
        {
            model->writes.push_back({ offset, value });
            model->values[offset] = value;
        }
    };
    Registers registers() { return { this }; }
};

Status parse(RP1Chip::Device &device, const Words &reg, const Words &clocks = {}, const Words &pins = {})
{
    return device.parse(reg.data(), reg.size(), clocks.data(), clocks.size(), pins.data(), pins.size());
}

Status check(const Words &reg, const Words &clocks = {}, const Words &pins = {})
{
    RP1Chip::Device device;
    return parse(device, reg, clocks, pins);
}

// Nodes as in DeviceTree/
const Words kSPI = { 0x50000, 0x4000, 0xd0040, 8 }, kSPIPins = { 8, 0xf09f, 0x73, 9, 0x80, 0xca, 10, 0x80, 0x73, 11, 0x80, 0x73 };
const Words kFan = { 0x9c000, 0x4000, 0xd8058, 8, 0xf8030, 4 }, kFanClocks = { 0x88, 1, 0x8c, 0, 0x84, 0x840 };
const Words kEthernet = { 0x100000, 0x4000, 0x104000, 0x30, 0xd4020, 8 }, kEthernetClocks = { 0x68, 1 }, kEthernetPins = { 32, 0xf09f, 0x56 };

} // namespace

@interface RP1Tests : XCTestCase
@end

@implementation RP1Tests

- (void)testPinsAreWhereTheDocumentHasThem
{
    XCTAssertEqual(RP1Chip::Pin{ 8 }.control(), 0xd0044u);              // the flash chip's select
    XCTAssertEqual(RP1Chip::Pin{ 8 }.pad().offset, 0xf0024u);
    XCTAssertEqual(RP1Chip::Pin{ 11 }.control(), 0xd005cu);
    XCTAssertEqual(RP1Chip::Pin{ 11 }.pad().offset, 0xf0030u);
    XCTAssertEqual(RP1Chip::Pin{ 32 }.control(), 0xd4024u);             // the PHY's reset
    XCTAssertEqual(RP1Chip::Pin{ 32 }.pad().offset, 0xf4014u);
    XCTAssertEqual(RP1Chip::Pin{ 45 }.control(), 0xd805cu);             // the fan's PWM
    XCTAssertEqual(RP1Chip::Pin{ 45 }.pad().offset, 0xf8030u);
    XCTAssertTrue(RP1Chip::Pin{ 53 }.exists());
    XCTAssertFalse(RP1Chip::Pin{ 54 }.exists());
}

- (void)testTheDesignsNodesAreAcceptedTogether
{
    RP1Chip::Claims claims;
    RP1Chip::Device spi, fan, ethernet, usb0, usb1, test;
    XCTAssertEqual(parse(spi, kSPI, {}, kSPIPins), Status::ok);
    XCTAssertEqual(parse(fan, kFan, kFanClocks), Status::ok);
    XCTAssertEqual(parse(ethernet, kEthernet, kEthernetClocks, kEthernetPins), Status::ok);
    XCTAssertEqual(parse(usb0, { 0x200000, 0x100000 }), Status::ok);
    XCTAssertEqual(parse(usb1, { 0x300000, 0x100000 }), Status::ok);
    XCTAssertEqual(parse(test, { 0, 0x4000, 0x98000, 0x4000 }), Status::ok);
    for (const RP1Chip::Device *device : { &spi, &fan, &ethernet, &usb0, &usb1, &test }) {
        XCTAssertEqual(claims.add(*device), Status::ok);
    }
}

- (void)testTheConsoleIsOffLimits
{
    XCTAssertEqual(check({ 0x30000, 0x1000 }), Status::notADevice);                 // UART0
    XCTAssertEqual(check({ 0x33ffc, 4 }), Status::notADevice);
    XCTAssertEqual(check({ 0x33ffc, 8 }), Status::notADevice);                      // its end and UART1's start
    XCTAssertEqual(check({ 0x34000, 0x4000 }), Status::ok);                         // UART1
    for (uint32_t number : { 14u, 15u }) {
        const RP1Chip::Pin pin = { number };
        XCTAssertEqual(check({ pin.registers().offset, 8 }), Status::notADevice);
        XCTAssertEqual(check({ pin.pad().offset, 4 }), Status::notADevice);
        XCTAssertEqual(check({ 0x34000, 0x4000 }, {}, { number, 0x80, 0x56 }), Status::consolePin);
    }
    XCTAssertEqual(check({ 0x34000, 0x4000 }, { 0x54, 1 }), Status::notAClock);     // clk_uart is not on the list
}

- (void)testUART0MayBeFree
{
    const auto check = [](const Words &reg, const Words &pins = {}, const Words &lines = {}) {
        RP1Chip::Device device;
        device.uart0Free = true;
        const Status status = parse(device, reg, {}, pins);
        return status == Status::ok ? device.parseLines(lines.data(), lines.size()) : status;
    };
    XCTAssertEqual(check({ 0x30000, 0x4000 }, { 14, 0x84, 0x56, 15, 0x84, 0x5a }, { 25, 1 }), Status::ok);
    XCTAssertEqual(check({ RP1Chip::Pin { 14 }.registers().offset, 8, RP1Chip::Pin { 15 }.pad().offset, 4 }), Status::ok);
    XCTAssertEqual(check({ 0x33ffc, 8 }), Status::notADevice);                      // its end and UART1's start
    XCTAssertEqual(check({ 0x2c000, 0x4000 }), Status::notADevice);
    XCTAssertEqual(check({ 0x18000, 0x4000 }), Status::notADevice);                 // nothing else is freed by it
    XCTAssertEqual(check({ 0x30000, 0x4000 }, {}, { 61, 1 }), Status::notALine);
}

- (void)testSharedBlocksAreOffLimits
{
    const uint32_t blocks[] = { 0x08000, 0x0c000, 0x10000, 0x14000, 0x18000, 0x1c000, 0x20000, 0x24000, 0x28000, 0xc0000, 0xc4000,
        0xd0000, 0xd4000, 0xd8000, 0xe0000, 0xe4000, 0xe8000, 0xf0000, 0xf4000, 0xf8000, 0xfc000, 0x108000, 0x150000, 0x154000, 0x168000, 0x174000 };
    for (uint32_t block : blocks) {
        XCTAssertEqual(check({ block, 0x4000 }), Status::notADevice, @"%x", block);
    }
    XCTAssertEqual(check({ 0x18084, 0x10 }), Status::notADevice);                   // clk_pwm1
    XCTAssertEqual(check({ 0xd0040, 0x10 }), Status::notADevice);                   // two pins
    XCTAssertEqual(check({ 0xd0044, 4 }), Status::notADevice);                      // half of one
    XCTAssertEqual(check({ 0xd00e0, 8 }), Status::notADevice);                      // behind GPIO27
    XCTAssertEqual(check({ 0xf0000, 4 }), Status::notADevice);                      // the bank's voltage
    XCTAssertEqual(check({ 0x104000, 0x8000 }), Status::notADevice);                // eth_cfg and the PCIe endpoint
    XCTAssertEqual(check({ 0x400000, 0x4000 }), Status::notADevice);
    XCTAssertEqual(check({ 0x300000, 0x100004 }), Status::notADevice);
    XCTAssertEqual(check({ 0xfffffffc, 8 }), Status::notADevice);
    XCTAssertEqual(check({ 0x300000, 0xffffffff }), Status::notADevice);
}

- (void)testMalformedNodes
{
    XCTAssertEqual(check({}), Status::noRegisters);
    XCTAssertEqual(check({ 0x50000 }), Status::malformed);
    XCTAssertEqual(check({ 0x50000, 0 }), Status::notADevice);
    XCTAssertEqual(check({ 0x50002, 4 }), Status::notADevice);
    XCTAssertEqual(check({ 0x50000, 6 }), Status::notADevice);
    XCTAssertEqual(check(kSPI, { 0x84 }), Status::malformed);
    XCTAssertEqual(check(kSPI, {}, { 8, 0x80 }), Status::malformed);
    XCTAssertEqual(check(Words(2 * RP1Chip::Device::kMaxRanges + 2, 0x50000)), Status::malformed);
    XCTAssertEqual(check(kSPI, Words(2 * RP1Chip::Device::kMaxClocks + 2, 0x84)), Status::malformed);
    XCTAssertEqual(check(kSPI, {}, Words(3 * RP1Chip::Device::kMaxPins + 3, 8)), Status::malformed);
    XCTAssertEqual(check(kSPI, {}, { 54, 0x80, 0x56 }), Status::notAPin);
    XCTAssertEqual(check(kSPI, {}, { 8, 1u << 20, 0x56 }), Status::badPinValue);    // an interrupt of the pin
    XCTAssertEqual(check(kSPI, {}, { 8, 0x80, 0x100 }), Status::badPinValue);
}

- (void)testNoRegisterGoesToTwoDevices
{
    RP1Chip::Claims claims;
    RP1Chip::Device spi, other;
    XCTAssertEqual(parse(spi, kSPI, {}, kSPIPins), Status::ok);
    XCTAssertEqual(claims.add(spi), Status::ok);                                    // GPIO8 is in `reg` and in `pins`
    XCTAssertEqual(parse(other, { 0x53ffc, 4 }), Status::ok);
    XCTAssertEqual(claims.add(other), Status::taken);
    XCTAssertEqual(parse(other, { 0x54000, 0x4000 }, {}, { 11, 0x80, 0x73 }), Status::ok);
    XCTAssertEqual(claims.add(other), Status::taken);
    XCTAssertEqual(parse(other, { 0x54000, 0x4000, RP1Chip::Pin{ 9 }.pad().offset, 4 }), Status::ok);
    XCTAssertEqual(claims.add(other), Status::taken);
    XCTAssertEqual(parse(other, { 0x54000, 0x4000 }, {}, { 12, 0x80, 0x73 }), Status::ok);
    XCTAssertEqual(claims.add(other), Status::ok);                                  // the refusals took nothing
    RP1Chip::Device fan, clock;
    XCTAssertEqual(parse(fan, kFan, kFanClocks), Status::ok);
    XCTAssertEqual(claims.add(fan), Status::ok);
    XCTAssertEqual(parse(clock, { 0x98000, 0x4000 }, { 0x84, 0 }), Status::ok);
    XCTAssertEqual(claims.add(clock), Status::taken);
}

/// The header with all its controllers, PWM's among them, on a Pi without a flash and without a console.
- (void)testTheWholeHeader
{
    RP1Chip::Device header, fan;
    RP1Chip::Claims claims;
    header.header = header.uart0Free = true;
    const Words all = { 0xd0000, 0x4000, 0xe0000, 0x4000, 0xf0000, 0x4000, 0x74000, 0x4000, 0x40000, 0x4000, 0x54000, 0x4000, 0x98000, 0x4000, 0x30000, 0x4000, 0x50000, 0x4000 };
    XCTAssertEqual(parse(header, all, { 0x78, 1, 0x7c, 0, 0x74, 0x840 }), Status::ok);
    const Words lines = { 8, 1, 45, 1, 20, 1, 5, 1, 25, 1, 19, 1, 0, 1 };
    XCTAssertEqual(header.parseLines(lines.data(), lines.size()), Status::ok);
    XCTAssertEqual(claims.add(header), Status::ok);
    XCTAssertEqual(parse(fan, kFan, kFanClocks), Status::ok);
    XCTAssertEqual(claims.add(fan), Status::ok, @"each PWM controller has a clock of its own");
    XCTAssertEqual(check(kSPI, { 0x80, 1 }), Status::notAClock);
    XCTAssertEqual(check(kSPI, { 0x70, 1 }), Status::notAClock);
    Model model;
    header.setUp(model.registers());
    using Writes = std::vector<std::pair<uint32_t, uint32_t>>;
    XCTAssertTrue((model.writes == Writes{ { 0x18078, 1 }, { 0x1807c, 0 }, { 0x18074, 0x840 } }));
}

- (void)testLines
{
    RP1Chip::Device usb0, usb1, other;
    const Words first = { 31, 0, 32, 0, 33, 0 }, second = { 36, 0, 37, 0, 38, 0 }, third = { 33, 1 };
    XCTAssertEqual(parse(usb0, { 0x200000, 0x100000 }), Status::ok);
    XCTAssertEqual(parse(usb1, { 0x300000, 0x100000 }), Status::ok);
    XCTAssertEqual(parse(other, { 0x98000, 0x4000 }), Status::ok);
    XCTAssertEqual(usb0.parseLines(first.data(), 6), Status::ok);
    XCTAssertEqual(usb1.parseLines(second.data(), 6), Status::ok);
    XCTAssertEqual(other.parseLines(third.data(), 2), Status::ok);
    RP1Chip::Claims claims;
    XCTAssertEqual(claims.add(usb0), Status::ok);
    XCTAssertEqual(claims.add(usb1), Status::ok);
    XCTAssertEqual(claims.add(other), Status::taken);
    const Words twice = { 5, 1, 5, 1 }, console = { 25, 1 }, none = { 61, 1 }, type = { 5, 2 };
    XCTAssertEqual(other.parseLines(twice.data(), 4), Status::ok);
    XCTAssertEqual(claims.add(other), Status::taken);
    XCTAssertEqual(other.parseLines(twice.data(), 2), Status::ok);
    XCTAssertEqual(claims.add(other), Status::ok);                                  // the refusals took nothing
    XCTAssertEqual(other.parseLines(console.data(), 2), Status::notALine);
    XCTAssertEqual(other.parseLines(none.data(), 2), Status::notALine);
    XCTAssertEqual(other.parseLines(type.data(), 2), Status::notALine);
    XCTAssertEqual(other.parseLines(twice.data(), 3), Status::malformed);
    XCTAssertTrue(usb0.has(0x200000));
    XCTAssertFalse(usb0.has(0x300000));
}

- (void)testTheHeaderGetsThePinsThatAreLeft
{
    const Words reg = { 0xd0000, 0x4000, 0xe0000, 0x4000, 0xf0000, 0x4000, 0x74000, 0x4000 };
    XCTAssertEqual(check(reg), Status::notADevice);                                 // without `header-pins`
    RP1Chip::Claims claims;
    RP1Chip::Device spi, fan, ethernet, header, late, second, i2c;
    XCTAssertEqual(parse(spi, kSPI, {}, kSPIPins), Status::ok);
    XCTAssertEqual(parse(fan, kFan, kFanClocks), Status::ok);
    XCTAssertEqual(parse(ethernet, kEthernet, kEthernetClocks, kEthernetPins), Status::ok);
    XCTAssertEqual(spi.headerPins(), 0xf00u);
    XCTAssertEqual(fan.headerPins(), 0u);                                           // GPIO 45 and 32 are the board's
    XCTAssertEqual(ethernet.headerPins(), 0u);
    for (const RP1Chip::Device *device : { &spi, &fan, &ethernet }) {
        XCTAssertEqual(claims.add(*device), Status::ok);
    }
    header.header = second.header = true;
    XCTAssertEqual(parse(header, reg), Status::ok);
    XCTAssertEqual(header.headerPins(), 0u);
    XCTAssertEqual(claims.add(header), Status::ok);
    XCTAssertEqual(parse(second, { 0xd0000, 0x4000 }), Status::ok);
    XCTAssertEqual(claims.add(second), Status::taken);                              // one of its kind
    XCTAssertEqual(parse(late, { 0x54000, 0x4000 }, {}, { 7, 0x80, 0x73 }), Status::ok);
    XCTAssertEqual(claims.add(late), Status::taken);                                // no pin any more
    XCTAssertEqual(parse(i2c, { 0x74000, 0x4000 }), Status::ok);
    XCTAssertEqual(claims.add(i2c), Status::taken);
}

- (void)testTheHeaderGetsNothingElse
{
    const auto header = [](const Words &reg) { RP1Chip::Device device; device.header = true; return parse(device, reg); };
    XCTAssertEqual(header({ 0xd4000, 0x4000 }), Status::notADevice);                // the board's own pins
    XCTAssertEqual(header({ 0xd8000, 0x4000 }), Status::notADevice);
    XCTAssertEqual(header({ 0xe4000, 0x4000 }), Status::notADevice);
    XCTAssertEqual(header({ 0xf4000, 0x4000 }), Status::notADevice);
    XCTAssertEqual(header({ 0xd0000, 0x8000 }), Status::notADevice);
    XCTAssertEqual(header({ 0xd0000, 0x10 }), Status::notADevice);
    XCTAssertEqual(header({ 0x30000, 0x4000 }), Status::notADevice);                // UART0
    XCTAssertEqual(header({ 0x18000, 0x4000 }), Status::notADevice);                // the clocks
    RP1Chip::Claims claims;
    RP1Chip::Device i2c, both;
    XCTAssertEqual(parse(i2c, { 0x74000, 0x4000 }), Status::ok);
    XCTAssertEqual(claims.add(i2c), Status::ok);
    both.header = true;
    XCTAssertEqual(parse(both, { 0xd0000, 0x4000, 0x74000, 0x4000 }), Status::ok);
    XCTAssertEqual(claims.add(both), Status::taken);                                // only pins may be somebody's already
}

- (void)testClaimsFillUpWithoutOverflow
{
    RP1Chip::Claims claims;
    unsigned accepted = 0;
    for (uint32_t i = 0; i < 200; i++) {
        RP1Chip::Device device;
        XCTAssertEqual(parse(device, { 0x200000 + 4 * i, 4 }), Status::ok);
        accepted += claims.add(device) == Status::ok;
    }
    XCTAssertEqual(accepted, 128u);
}

- (void)testSetUpWritesInOrder
{
    Model model;
    RP1Chip::Device spi, fan, ethernet;
    XCTAssertEqual(parse(spi, kSPI, {}, kSPIPins), Status::ok);
    XCTAssertEqual(parse(fan, kFan, kFanClocks), Status::ok);
    XCTAssertEqual(parse(ethernet, kEthernet, kEthernetClocks, kEthernetPins), Status::ok);
    spi.setUp(model.registers());
    using Writes = std::vector<std::pair<uint32_t, uint32_t>>;
    XCTAssertTrue((model.writes == Writes{ { 0xd0044, 0xf09f }, { 0xf0024, 0x73 }, { 0xd004c, 0x80 }, { 0xf0028, 0xca }, { 0xd0054, 0x80 },
                                           { 0xf002c, 0x73 }, { 0xd005c, 0x80 }, { 0xf0030, 0x73 } }));
    XCTAssertEqual(model.reads.back(), 0xf0030u);
    model = {};
    fan.setUp(model.registers());                                                   // the fan's pin is left to its driver
    XCTAssertTrue((model.writes == Writes{ { 0x18088, 1 }, { 0x1808c, 0 }, { 0x18084, 0x840 } }));
    XCTAssertEqual(model.reads.back(), 0x18084u);
    model = {};
    ethernet.setUp(model.registers());
    XCTAssertTrue((model.writes == Writes{ { 0x18068, 1 }, { 0xd4024, 0xf09f }, { 0xf4014, 0x56 } }));
}

- (void)testUSBPower
{
    Model model;                                                                    // as in DeviceTree/usb-rp1.dtsi: GPIO 42 and 43 are in the third bank
    model.values = { { 0xd8044, 0x85 }, { 0xf8024, 0x56 }, { 0xd804c, 0x2 }, { 0xf8028, 0x5a } };
    RP1Chip::Device usb, thief;
    RP1Chip::Device::PinSetting before[RP1Chip::Device::kMaxPins];
    XCTAssertEqual(parse(usb, { 0x200000, 0x100000 }, {}, { 42, 0x2, 0x56, 43, 0x2, 0x5a }), Status::ok);
    usb.readPins(model.registers(), before);
    XCTAssertTrue(model.writes.empty());
    XCTAssertTrue(before[0].pin.number == 42 && before[0].control == 0x85 && before[0].pad == 0x56);
    XCTAssertTrue(before[1].pin.number == 43 && before[1].control == 0x2 && before[1].pad == 0x5a);
    usb.setUp(model.registers());
    using Writes = std::vector<std::pair<uint32_t, uint32_t>>;
    XCTAssertTrue((model.writes == Writes{ { 0xd8044, 0x2 }, { 0xf8024, 0x56 }, { 0xd804c, 0x2 }, { 0xf8028, 0x5a } }));
    XCTAssertEqual(parse(thief, { 0x300000, 0x100000 }, {}, { 43, 0x80, 0x56 }), Status::ok);
    RP1Chip::Claims claims;
    XCTAssertEqual(claims.add(usb), Status::ok);
    XCTAssertEqual(claims.add(thief), Status::taken);
}

- (void)testFalseOverCurrent
{
    Model model;
    const auto registers = model.registers();
    using Test = RP1Chip::FalseOverCurrent<Model::Registers>;
    using Writes = std::vector<std::pair<uint32_t, uint32_t>>;
    for (uint32_t control : { 0x85u, 0x83u, 0x20002u, 0x10002u, 0x30002u, 0x1fu }) {  // no function, another one, an input that somebody changed
        model.values[0xd804c] = control;
        XCTAssertFalse(Test(registers).begin());
    }
    XCTAssertTrue(model.writes.empty());
    model.values = { { 0xd804c, 0x82 }, { 0xd8048, 0x088e0000 } };                   // the status as read on a Pi 5
    Test test(registers);
    XCTAssertTrue(test.begin());
    XCTAssertFalse(test.isSeen());
    model.values[0xd8048] = 0x08860000;
    XCTAssertTrue(test.isSeen());
    test.end();
    XCTAssertTrue((model.writes == Writes{ { 0xd804c, 0x20082 }, { 0xd804c, 0x82 } }));
}

- (void)testPortPower
{
    Model model;
    const auto registers = model.registers();
    using Power = RP1Chip::PortPower<Model::Registers>;
    using Writes = std::vector<std::pair<uint32_t, uint32_t>>;
    const uint32_t control = 0xd8044;
    for (uint32_t value : { 0x5u, 0x85u, 0x1fu, 0xe002u, 0xf002u, 0x1002u }) {       // the firmware's, no function, somebody has set a level
        model.values[control] = value;
        XCTAssertFalse(Power(registers).isTheControllers());
    }
    for (uint32_t value : { 0x2u, 0x82u, 0x5u }) {                                  // the function and the filter stay
        model.values[control] = value;
        model.writes.clear();
        Power power(registers);
        power.on();                                                                 // nobody has switched it off: nothing happens
        XCTAssertTrue(model.writes.empty() && !power.isOff());
        power.off();
        XCTAssertTrue(power.isOff() && !power.isTheControllers());
        power.on();
        XCTAssertTrue((model.writes == Writes{ { control, value | 0xe000 }, { control, value } }));
    }
    Power power(registers);
    power.off();
    model.values[control] = 0x2;                                                    // a node's pins were set up meanwhile: they stay
    model.writes.clear();
    power.on();
    XCTAssertTrue(model.writes.empty() && power.isTheControllers());
}

- (void)testCutSeen
{
    using RP1Chip::CutSeen, RP1Chip::PortStates;
    Model model;
    model.values = { { 0x300000, 0x01100020 }, { 0x300004, 0x03000840 }, { 0x300420, 0x0e0006e1 }, { 0x300430, 0x0e0002a0 }, { 0x300440, 0x0e001203 } };
    const auto before = PortStates::read(model.registers(), 0x300000);
    XCTAssertTrue(before.answers && before.connected == 0xa && before.awake == 0xe);
    XCTAssertTrue(before.status[0] == 0x0e0006e1 && before.status[2] == 0x0e001203 && before.status[3] == 0);
    XCTAssertEqual(CutSeen::judge(before, before).verdict, CutSeen::stillThere);
    model.values[0x300420] = 0x0e0202a0;
    auto end = PortStates::read(model.registers(), 0x300000);
    auto seen = CutSeen::judge(before, end);
    XCTAssertTrue(seen.verdict == CutSeen::stillThere && seen.before == 0xa && seen.still == 0x8);
    model.values[0x300440] = 0x0e0202a0;
    end = PortStates::read(model.registers(), 0x300000);
    XCTAssertEqual(CutSeen::judge(before, end).verdict, CutSeen::allGone);
    XCTAssertEqual(CutSeen::judge(end, end).verdict, CutSeen::nothingThere);
    XCTAssertEqual(CutSeen::judge(end, before).verdict, CutSeen::nothingThere);         // plugged in meanwhile
    for (uint32_t asleep : { 0x0e0000a0u, 0x0e0002a8u, 0x0e0000a8u }) {                 // the controller has put the port's power off, or sees an over-current: no proof
        model.values[0x300440] = asleep;
        XCTAssertEqual(CutSeen::judge(before, PortStates::read(model.registers(), 0x300000)).verdict, CutSeen::unknown);
        model.values[0x300440] = asleep | 1;
        XCTAssertEqual(CutSeen::judge(PortStates::read(model.registers(), 0x300000), end).verdict, CutSeen::unknown);
    }
    XCTAssertEqual(CutSeen::judge({ }, end).verdict, CutSeen::unknown);
    XCTAssertEqual(CutSeen::judge(before, { }).verdict, CutSeen::unknown);
    XCTAssertTrue(model.writes.empty());
}

- (void)testPowerCuts
{
    RP1Chip::PowerCuts cuts = { };
    XCTAssertTrue(cuts.mayBegin(0) && cuts.mayBegin(20));
    cuts.ended(20);
    XCTAssertFalse(cuts.mayBegin(20) || cuts.mayBegin(619) || cuts.mayBegin(19));   // a clock that goes back allows nothing
    XCTAssertTrue(cuts.mayBegin(620));
    cuts.ended(700);
    XCTAssertFalse(cuts.mayBegin(1299));
    unsigned times = 0;                                                             // a device that hangs every second, for a day
    cuts = { };
    for (uint64_t now = 0; now < 86400; now++) {
        if (cuts.mayBegin(now)) {
            times++;
            cuts.ended(now + 1);
        }
    }
    XCTAssertEqual(times, 144u);
}

- (void)testConnectedPorts
{
    Model model;
    model.values = { { 0x300000, 0x01100020 }, { 0x300004, 0x03000840 }, { 0x300420, 0x0e0006e1 }, { 0x300430, 0x0e0002a0 }, { 0x300440, 0x0e001203 }, { 0x300450, 1 } };
    XCTAssertEqual(RP1Chip::connectedPorts(model.registers(), 0x300000), 0xau);     // 1 and 3. There is no port 4
    XCTAssertTrue(model.writes.empty());
    model.values[0x300430] = ~0u;
    XCTAssertEqual(RP1Chip::connectedPorts(model.registers(), 0x300000), ~0u);
    for (uint32_t first : { ~0u, 0u, 0x01100021u, 0x0110001cu, 0x02000020u }) {
        model.values[0x300430] = 0;
        model.values[0x300000] = first;
        XCTAssertEqual(RP1Chip::connectedPorts(model.registers(), 0x300000), ~0u);
    }
    model.values[0x300000] = 0x01100020;
    model.values[0x300004] = 0x00000840;
    XCTAssertEqual(RP1Chip::connectedPorts(model.registers(), 0x300000), ~0u);
}

- (void)testLeftoversAreOnlyRead
{
    Model model;
    model.values = { { 0x200000, 0x01100020 }, { 0x200020, 0 }, { 0x200024, 1 }, { 0x300000, 0x01100020 }, { 0x300020, 1 }, { 0x300024, 0 },
                     { 0x100000, 1 << 4 }, { 0x100008, 6 } };
    auto state = RP1Chip::Leftover::read(model.registers(), 0x200000, RP1Chip::Leftover::xHCI);
    XCTAssertTrue(state.answers && !state.runs);
    state = RP1Chip::Leftover::read(model.registers(), 0x300000, RP1Chip::Leftover::xHCI);
    XCTAssertTrue(state.answers && state.runs);
    XCTAssertEqual(state.control, 1u);
    model.values[0x300020] = 0;                                                     // told to stop, not halted yet
    XCTAssertTrue(RP1Chip::Leftover::read(model.registers(), 0x300000, RP1Chip::Leftover::xHCI).runs);
    model.values[0x300000] = ~0u;
    state = RP1Chip::Leftover::read(model.registers(), 0x300000, RP1Chip::Leftover::xHCI);
    XCTAssertTrue(!state.answers && !state.runs);
    state = RP1Chip::Leftover::read(model.registers(), 0x100000, RP1Chip::Leftover::GEM);
    XCTAssertTrue(state.answers && !state.runs);
    model.values[0x100000] = 1 << 2;
    XCTAssertTrue(RP1Chip::Leftover::read(model.registers(), 0x100000, RP1Chip::Leftover::GEM).runs);
    XCTAssertFalse(RP1Chip::Leftover::read(model.registers(), 0x100000, 7).answers);
    XCTAssertTrue(model.writes.empty());
}

- (void)testTheConsolesInputIsPulledUp
{
    using RP1Chip::ConsoleInput;
    const uint32_t pad = 0xf0040, control = 0xd007c;
    Model model;
    model.values = { { pad, 0x56 }, { control, 0x84 } };                            // UART0, pull-down, input on
    auto input = ConsoleInput::pullUp(model.registers());
    XCTAssertEqual(input.before, 0x56u);
    XCTAssertEqual(input.now, 0x5au);
    XCTAssert((model.writes == decltype(model.writes) { { pad, 0x5a } }), @"one write, and only the pull changes");
    model.writes.clear();
    input = ConsoleInput::pullUp(model.registers());
    XCTAssertEqual(input.before, input.now);
    XCTAssertTrue(model.writes.empty(), @"nothing to do");
    for (uint32_t function : { 0x80u, 0x85u, 0x9fu }) {                             // something else is wired there
        model.values = { { pad, 0x56 }, { control, function } };
        input = ConsoleInput::pullUp(model.registers());
        XCTAssertTrue(input.before == input.now && model.writes.empty());
    }
    model.values = { { pad, ~0u }, { control, ~0u } };                              // no answer
    ConsoleInput::pullUp(model.registers());
    XCTAssertTrue(model.writes.empty());
}

- (void)testTheHoldersNameIsForPeople
{
    const auto name = [](const char *text, size_t length) { return std::string(RP1Chip::holderName(text, length, "spi0")); };
    XCTAssert(name("NVRAM flash", 12) == "NVRAM flash");
    XCTAssert(name(nullptr, 0) == "spi0");
    XCTAssert(name("", 1) == "spi0");
    XCTAssert(name("NVRAM flash", 11) == "spi0", @"without its zero");
    XCTAssert(name("NVRAM\0flash", 12) == "spi0", @"two names");
    XCTAssert(name("NVRAM\nflash", 12) == "spi0");
    XCTAssert(name("console", 8) == "spi0", @"nobody else's");
    XCTAssert(name("consoles", 9) == "consoles");
}

- (void)testReadsTheNamesOfOldNodes
{
    const auto all = [](const char *text, size_t length) {
        std::vector<std::string> found;
        const RP1Chip::Names names(text, length);
        for (const char *name = names.valid() ? names.next() : nullptr; name != nullptr; name = names.next(name)) {
            found.push_back(name);
        }
        return found;
    };
    XCTAssert((all("usb0", 5) == std::vector<std::string> { "usb0" }));
    XCTAssert((all("nvram-flash\0spi0", 17) == std::vector<std::string> { "nvram-flash", "spi0" }));
    XCTAssert((all("a\0b\0c", 6) == std::vector<std::string> { "a", "b", "c" }));
    // What cannot be checked is not taken for "nothing there"
    XCTAssertFalse(RP1Chip::Names(nullptr, 0).valid());
    XCTAssertFalse(RP1Chip::Names("", 1).valid());
    XCTAssertFalse(RP1Chip::Names("usb0", 4).valid(), @"without its zero");
    XCTAssertFalse(RP1Chip::Names("usb0\0", 6).valid(), @"an empty one at the end");
    XCTAssertFalse(RP1Chip::Names("usb0\0\0usb1", 11).valid(), @"an empty one between");
    XCTAssertFalse(RP1Chip::Names("\0usb0", 6).valid(), @"an empty one first");
}

- (void)testTheBridgeIsOnlyRead
{
    Model model;
    model.values = { { 0x8004, 0x00100146 }, { 0x402c, 0x15 }, { 0x4030, 0x10 }, { 0x40ac, 1 }, { 0x40b0, 0 }, { 0x403c, 0xfffff01c },
                     { 0x4040, 0xff }, { 0x40bc, 0x130001 }, { 0x40c0, 0x10 } };
    auto state = RP1Chip::BridgeState::read(model.registers());
    XCTAssertEqual(state.command, 0x00100146u);
    XCTAssertEqual(state.windows[0][0], 0x15u);
    XCTAssertEqual(state.windows[0][1], 0x10u);
    XCTAssertEqual(state.windows[0][2], 1u);
    XCTAssertEqual(state.windows[2][0], 0xfffff01cu);
    XCTAssertEqual(state.windows[2][2], 0x130001u);
    XCTAssertEqual(state.windows[2][3], 0x10u);
    // Each value names its own place
    for (uint32_t at : { 0x400c, 0x4010, 0x4014, 0x4018, 0x401c, 0x4020, 0x4024, 0x4028, 0x4070, 0x4074, 0x4078, 0x407c, 0x4080,
                         0x4084, 0x4088, 0x408c, 0x4090, 0x4094, 0x4098, 0x409c, 0x20, 0x24, 0x28, 0x2c, 0x8010, 0x8014, 0x8018 }) {
        model.values[at] = 0xa0000 | at;
    }
    state = RP1Chip::BridgeState::read(model.registers());
    const uint32_t outbound[4][5] = { { 0x400c, 0x4010, 0x4070, 0x4080, 0x4084 }, { 0x4014, 0x4018, 0x4074, 0x4088, 0x408c },
                                      { 0x401c, 0x4020, 0x4078, 0x4090, 0x4094 }, { 0x4024, 0x4028, 0x407c, 0x4098, 0x409c } };
    for (unsigned i = 0; i < 4; i++) {
        for (unsigned k = 0; k < 5; k++) { XCTAssertEqual(state.outbound[i][k], 0xa0000 | outbound[i][k]); }
    }
    for (uint32_t i = 0; i < 4; i++) { XCTAssertEqual(state.port[i], 0xa0020 + 4 * i); }
    for (uint32_t i = 0; i < 3; i++) { XCTAssertEqual(state.bars[i], 0xa8010 + 4 * i); }
    model.values[0x9000] = 0x100000;                                                // another device's configuration space
    XCTAssertEqual(RP1Chip::BridgeState::read(model.registers()).command, ~0u);
    XCTAssertEqual(RP1Chip::BridgeState::read(model.registers()).bars[1], ~0u);
    XCTAssertTrue(model.writes.empty());
}

@end
