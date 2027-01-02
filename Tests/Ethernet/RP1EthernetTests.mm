//
//  RP1EthernetTests.mm
//  RP1Ethernet
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs RP1Chip.hpp, PHY.hpp and GEM.hpp on the Mac against a model of the hardware, strict where the hardware is: what would go wrong on
//  the Pi is a violation, and each test ends with a look at those.
//

#import <XCTest/XCTest.h>
#include <algorithm>
#include <deque>
#include <random>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include "../../RP1Ethernet/Checksum.hpp"
#include "../../RP1Ethernet/GEM.hpp"
#include "../../RP1Ethernet/MagicPacket.hpp"
#include "../../RP1Ethernet/PHYExtra.hpp"
#include "../../RP1Ethernet/RP1Chip.hpp"
#include "GEMMap.hpp"

namespace {

using Packet = std::vector<uint8_t>;

constexpr uint64_t kRings = 0x10'4000'0000, kReceiveBuffers = 0x10'fff0'0000, kTransmitBuffers = 0x11'8000'0000;
constexpr uint32_t kEntries = 512, kBufferSize = 2048;

Packet packet(uint32_t number, size_t length = 60)
{
    Packet p(length);
    for (size_t i = 0; i < length; i++) {
        p[i] = uint8_t(number * 31 + i * 7 + (number >> 8));
    }
    return p;
}

/// The Internet checksum of `length` bytes, with `sum` from before.
uint16_t internetChecksum(const uint8_t *data, size_t length, uint64_t sum = 0)
{
    for (size_t i = 0; i < length; i++) {
        sum += i % 2 ? data[i] : data[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return uint16_t(~sum);
}

/// What RP1's GEM does to a packet on its way out: the checksums of plain TCP and UDP, adding what is in the field if UDP has less than
/// three bytes of data, like the one in the Zynq.
void makeChecksums(Packet &p)
{
    const bool four = p[12] == 0x08;
    const size_t header = four ? 20 : 40, at = 14 + header;
    const uint8_t protocol = p[four ? 23 : 20];
    const size_t field = at + (protocol == 6 ? 16 : 6), size = p.size() - at;
    if (four) {
        p[24] = p[25] = 0;
        const uint16_t sum = internetChecksum(&p[14], 20);
        p[24] = uint8_t(sum >> 8);
        p[25] = uint8_t(sum);
    }
    const uint32_t old = p[field] << 8 | p[field + 1];
    p[field] = p[field + 1] = 0;
    uint64_t pseudo = protocol + size + (protocol == 17 && size < 11 ? old : 0);
    for (size_t i = four ? 26 : 22; i < at; i += 2) {
        pseudo += p[i] << 8 | p[i + 1];
    }
    uint16_t sum = internetChecksum(&p[at], size, pseudo);
    sum = sum == 0 && protocol == 17 ? 0xffff : sum;
    p[field] = uint8_t(sum >> 8);
    p[field + 1] = uint8_t(sum);
}

/// A packet with `data` bytes behind its TCP or UDP header, and rubbish where the checksums go.
Packet internetPacket(int version, uint8_t protocol, size_t data)
{
    const size_t header = version == 4 ? 20 : 40, transport = protocol == 6 ? 20 : 8, length = header + transport + data;
    Packet p = packet(uint32_t(data), 14 + length);
    p[12] = version == 4 ? 0x08 : 0x86;
    p[13] = version == 4 ? 0x00 : 0xdd;
    if (version == 4) {
        const uint8_t ip[] = { 0x45, 0, uint8_t(length >> 8), uint8_t(length), 0x12, 0x34, 0x40, 0, 64, protocol, 0xab, 0xcd };
        std::copy(std::begin(ip), std::end(ip), &p[14]);
    } else {
        const uint8_t ip[] = { 0x60, 0, 0, 0, uint8_t((length - 40) >> 8), uint8_t(length - 40), protocol, 64 };
        std::copy(std::begin(ip), std::end(ip), &p[14]);
    }
    return p;
}

/// Whether a receiver finds the checksums of such a packet right.
bool checksumsAreRight(const Packet &p)
{
    const bool four = p[12] == 0x08;
    const size_t at = 14 + (four ? 20 : 40);
    uint64_t pseudo = p[four ? 23 : 20] + p.size() - at;
    for (size_t i = four ? 26 : 22; i < at; i += 2) {
        pseudo += p[i] << 8 | p[i + 1];
    }
    return (!four || internetChecksum(&p[14], 20) == 0) && internetChecksum(&p[at], p.size() - at, pseudo) == 0;
}

/// The GEM and its PHY. It keeps its own place in the rings and reads them as the hardware does: from the addresses in the registers.
/// Writes are posted: they arrive at the next read, as over PCIe.
struct Hardware {
    std::map<uint32_t, uint32_t> registers { { Chip::kModule, 0x00070109 } };
    std::map<uint32_t, uint16_t> phy { { 1, 0x7949 }, { 2, 0x600d }, { 3, 0x84a2 } };
    std::map<uint32_t, uint16_t> shadow18 { { 7, 0x7067 } }, shadow1c { { 3, 0x0040 } };
    std::vector<uint8_t> rings = std::vector<uint8_t>(20'000), in = std::vector<uint8_t>(kEntries * kBufferSize),
                         out = std::vector<uint8_t>(kEntries * kBufferSize);
    std::vector<uint8_t> cache = std::vector<uint8_t>(kEntries * kBufferSize, 0xee);    ///< what the CPU sees of `in`, if that is cached
    bool dirty = false;                         ///< the caches hold what the CPU wrote there once, to be written back at any time
    std::deque<std::pair<uint32_t, uint32_t>> posted;
    std::vector<std::string> violations;
    std::vector<Packet> wire;                   ///< what went out
    uint32_t status = 0, mask = 0, control = 0;
    uint32_t receiveAt = 0, transmitAt = 0;
    bool line = false;                          ///< the interrupt, a level
    bool transmitterHangs = false;              ///< it takes nothing from the ring for now
    bool phyAnswers = true, dead = false;
    uint32_t transmitError = 0;                 ///< for the next packet: bits of its entry
    uint32_t delayed = 0;
    bool sending = false;                       ///< between a start and the end of the ring
    std::function<void()> afterIdle;            ///< once, right after the transmitter found the ring empty

    void violation(std::string what) { violations.push_back(std::move(what)); }

    Chip::Descriptor &entry(uint64_t ring, uint32_t i)
    {
        if (ring < kRings || ring + 16 * i + 16 > kRings + rings.size()) {
            violation("a ring outside of its memory");
            return *reinterpret_cast<Chip::Descriptor *>(rings.data());
        }
        return *reinterpret_cast<Chip::Descriptor *>(rings.data() + (ring - kRings) + 16 * i);
    }
    uint8_t *buffer(std::vector<uint8_t> &memory, uint64_t base, uint64_t address, size_t length)
    {
        if (address < base || address + length > base + memory.size()) {
            violation("a buffer outside of its memory");
            return memory.data();
        }
        return memory.data() + (address - base);
    }
    uint64_t ring(uint32_t lowRegister, uint32_t highRegister)
    {
        return uint64_t(registers[highRegister]) << 32 | registers[lowRegister];
    }

    void updateLine()
    {
        line = (status & mask) != 0;
    }
    void raise(uint32_t causes)
    {
        status |= causes;
        updateLine();
    }

    void arrive()
    {
        while (!posted.empty()) {
            const auto [offset, value] = posted.front();
            posted.pop_front();
            apply(offset, value);
        }
    }

    uint32_t reads = 0;                         ///< over PCIe
    bool ordered = true;                        ///< a barrier came after the last read: without one the processor may look at the rings before it
    uint32_t read(uint32_t offset)
    {
        reads++;
        ordered = false;
        arrive();
        if (dead) {
            return ~0u;
        }
        switch (offset) {
        case Chip::kInterruptStatus: return status;
        case Chip::kStatus: return phyAnswers ? 4 : 0;
        case Chip::kControl: return control;
        case Chip::kTransmitStatus: return sending ? 1 << 3 : 0;
        case Chip::kReceiveStatus: return 0;
        case 0x1a0: case 0x1a4: case Chip::kChecksumErrors: case Chip::kChecksumErrors + 4: case Chip::kChecksumErrors + 8: return std::exchange(registers[offset], 0);
        default: return registers[offset];
        }
    }

    void write(uint32_t offset, uint32_t value) { posted.emplace_back(offset, value); }

    void apply(uint32_t offset, uint32_t value)
    {
        const bool running = control & (Chip::kReceiverOn | Chip::kTransmitterOn);
        switch (offset) {
        case Chip::kInterruptStatus:
            status &= ~value;
            updateLine();
            return;
        case Chip::kInterruptEnable:
            mask |= value;
            updateLine();
            return;
        case Chip::kInterruptDisable:
            mask &= ~value;
            updateLine();
            return;
        case Chip::kReceiveRing: case Chip::kTransmitRing: case Chip::kReceiveRingHigh: case Chip::kTransmitRingHigh: case Chip::kDMA:
            if (running) {
                violation("rings or DMA changed while it runs");
            }
            break;
        case Chip::kTransmitStatus: case Chip::kReceiveStatus:                                  // ones clear
            return;
        case Chip::kManagement:
            manage(value);
            return;
        case Chip::kControl:
            if (value & 1 << 10) {                                                              // the transmitter stops after the packet on the wire
                sending = false;
            }
            if (!(value & Chip::kTransmitterOn)) {
                sending = false;
            }
            if ((value & Chip::kReceiverOn) && !(control & Chip::kReceiverOn)) {
                receiveAt = 0;
            }
            if ((value & Chip::kTransmitterOn) && !(control & Chip::kTransmitterOn)) {
                transmitAt = 0;
            }
            control = value & ~(Chip::kStartTransmitter | Chip::kClearCounters | 1u << 10);
            if (value & Chip::kStartTransmitter) {
                transmit();
            }
            return;
        default:
            break;
        }
        registers[offset] = value;
    }

    /// A packet comes from the cable. False: it was lost.
    bool receive(const Packet &packet, uint32_t controlBits = Chip::kReceiveWhole)
    {
        arrive();
        if (!(control & Chip::kReceiverOn)) {
            return false;
        }
        if (dirty) {
            violation("the CPU's old data lands on a packet");
        }
        Chip::Descriptor &e = entry(ring(Chip::kReceiveRing, Chip::kReceiveRingHigh), receiveAt);
        if (e.address & Chip::kReceiveFull) {
            raise(Chip::kNoReceiveBuffer);
            registers[0x1a0]++;
            return false;
        }
        const uint64_t address = uint64_t(e.high) << 32 | (e.address & ~3u);
        memcpy(buffer(in, kReceiveBuffers, address, packet.size()), packet.data(), packet.size());
        e.control = uint32_t(packet.size()) | controlBits;
        receiveAt = e.address & Chip::kReceiveWrap ? 0 : receiveAt + 1;
        e.address = e.address | Chip::kReceiveFull;
        raise(Chip::kReceived);
        return true;
    }

    /// With readsAhead the transmitter takes time: so many packets are inside it, and it has looked at the entry after them. If that was empty it stops when they
    /// are on the wire, and a start until then does nothing. Each call of step() is one packet's time. Whether RP1 tells of the empty entry when it reads it or when
    /// it stops, and whether it still says for a moment that it sends, is not known: so all of it can be chosen.
    uint32_t readsAhead = 0;
    bool tellsWhenItStops = false, lingers = false, foundEnd = false;
    std::deque<uint32_t> inside;
    void readAhead()
    {
        while (inside.size() < readsAhead && !foundEnd) {
            if (entry(ring(Chip::kTransmitRing, Chip::kTransmitRingHigh), transmitAt).control & Chip::kTransmitDone) {
                foundEnd = true;
                if (!tellsWhenItStops) {
                    raise(Chip::kTransmitterIdle);
                }
            } else {
                inside.push_back(transmitAt);
                transmitAt = entry(ring(Chip::kTransmitRing, Chip::kTransmitRingHigh), transmitAt).control & Chip::kTransmitWrap ? 0 : transmitAt + 1;
            }
        }
    }
    void step()
    {
        arrive();
        if (!sending || readsAhead == 0) {
            return;
        }
        const bool last = inside.empty();
        if (!last) {
            Chip::Descriptor &e = entry(ring(Chip::kTransmitRing, Chip::kTransmitRingHigh), inside.front());
            const uint8_t *data = buffer(out, kTransmitBuffers, uint64_t(e.high) << 32 | e.address, e.control & 0x3fff);
            wire.emplace_back(data, data + (e.control & 0x3fff));
            e.control |= Chip::kTransmitDone;
            inside.pop_front();
            readAhead();
            raise(Chip::kTransmitted);
        }
        if (inside.empty() && foundEnd && (last || !lingers)) {
            sending = false;
            if (tellsWhenItStops) {
                raise(Chip::kTransmitterIdle);
            }
        }
    }

    void transmit()
    {
        arrive();
        if (!(control & Chip::kTransmitterOn)) {
            violation("the transmitter is started but not on");
            return;
        }
        if (readsAhead != 0) {
            if (!sending) {
                sending = true;
                foundEnd = false;
                readAhead();
            }
            return;
        }
        sending = true;
        while (!transmitterHangs) {
            Chip::Descriptor &e = entry(ring(Chip::kTransmitRing, Chip::kTransmitRingHigh), transmitAt);
            const uint32_t c = e.control;
            if (c & Chip::kTransmitDone) {
                raise(Chip::kTransmitterIdle);
                sending = false;
                if (auto then = std::exchange(afterIdle, nullptr)) {
                    then();
                }
                return;
            }
            if (!(c & Chip::kTransmitLast)) {
                violation("a packet in pieces");
            }
            const uint32_t length = c & 0x3fff;
            const uint8_t *data = buffer(out, kTransmitBuffers, uint64_t(e.high) << 32 | e.address, length);
            if (transmitError == 0) {
                wire.emplace_back(data, data + length);
                if ((registers[Chip::kDMA] & Chip::kMakeChecksums) && Checksum::find(wire.back().data(), length).found()) {
                    makeChecksums(wire.back());
                }
            }
            e.control = c | Chip::kTransmitDone | std::exchange(transmitError, 0);
            transmitAt = c & Chip::kTransmitWrap ? 0 : transmitAt + 1;
            raise(Chip::kTransmitted);
        }
    }

    void manage(uint32_t value)
    {
        if (!(control & Chip::kManagementOn)) {
            violation("the PHY is asked while the way to it is closed");
        }
        if (value >> 30 != 1 || (value >> 23 & 31) != 1 || (value >> 16 & 3) != 2) {
            violation("a malformed frame to the PHY");
        }
        const uint32_t which = value >> 18 & 31, operation = value >> 28 & 3;
        const uint16_t data = uint16_t(value);
        const uint32_t since = delayed - resetAt;
        if (!held && (silentFor || busyFor) && since < silentFor + busyFor && (operation == 1 || which != 0)) {
            violation("the PHY is used before its reset is over");
        }
        if (!held && since >= silentFor && since < silentFor + busyFor && which == 0 && operation == 2) {
            registers[Chip::kManagement] = (value & 0xffff0000) | 0x9140;
            return;
        }
        if (held || since < silentFor) {                        // nobody drives the line: it reads as ones
            registers[Chip::kManagement] = operation == 1 ? value : value | 0xffff;
            return;
        }
        if (operation == 1) {
            if (which == 0x18) {
                phy[0x18] = data;
                if (data & 0x8000) {
                    shadow18[data & 7] = data & 0x7ff8;
                }
            } else if (which == 0x1c) {
                phy[0x1c] = data;
                if (data & 0x8000) {
                    shadow1c[data >> 10 & 31] = data & 0x3ff;
                }
            } else if (which == 0x0e) {
                extendedData() = data;
            } else {
                if (which == 0 && (data & 1 << 15)) {
                    if (resetBitWorks) {
                        resetPHY();
                    } else {
                        phy[0] = data;
                    }
                    registers[Chip::kManagement] = value;
                    return;
                }
                if (which == 0 && (data & 1 << 9)) {
                    offered = extended[7 << 16 | 60];
                }
                phy[which] = data;
            }
            registers[Chip::kManagement] = value;
            return;
        }
        uint16_t answer = phy.count(which) ? phy[which] : 0;
        if (which == 0x18) {
            answer = shadow18[phy[0x18] >> 12 & 7] | 7;
        } else if (which == 0x1c) {
            answer = uint16_t((phy[0x1c] & 0x7c00) | shadow1c[phy[0x1c] >> 10 & 31]);
        } else if (which == 0x0e) {
            answer = extendedData();
        } else if (which == 1) {
            phy[1] = linkNow ? phy[1] | 4 : phy[1] & ~4;        // a loss stays until it is read
        }
        registers[Chip::kManagement] = (value & 0xffff0000) | answer;
    }
    std::map<uint32_t, uint16_t> extended { { 7 << 16 | 60, 6 }, { 7 << 16 | 61, 6 } };     ///< clause 45, by device and register
    uint16_t extendedAt[32] = { };
    bool held = false, pinWorks = true, resetBitWorks = true;   ///< the PHY's reset
    uint32_t silentFor = 0, busyFor = 0, resetAt = 0;           ///< after a reset, in microseconds: it does not answer at all; then its reset bit stays set
    uint32_t heldFor = 0;
    void resetPHY()
    {
        resetAt = delayed;
        phy = { { 1, 0x7949 }, { 2, 0x600d }, { 3, 0x84a2 }, { 4, 0x01e1 }, { 0, 0x1140 } };
        shadow18 = { { 7, 0x7067 } };
        shadow1c = { { 3, 0x0040 } };
    }
    /// GPIO 32's own two registers
    void writePin(uint32_t offset, uint32_t value)
    {
        if (offset != 4) {
            violation("another pin's register");
        }
        const bool drives = value >> 14 == 3, low = (value >> 12 & 3) == 2;
        if (!drives) {
            violation("the pin does not drive");
        }
        if (pinWorks && drives) {
            if (low && !held) {
                heldFor = 0;
            } else if (!low && held) {
                resetPHY();
            }
            held = low;
        }
    }
    uint16_t offered = 0;                       ///< of EEE, when it last began to negotiate
    uint16_t &extendedData()
    {
        const uint16_t c = phy[0x0d];
        return c >> 14 ? extended[uint32_t(c & 31) << 16 | extendedAt[c & 31]] : extendedAt[c & 31];
    }
    bool linkNow = false;
    void setLink(bool up, uint16_t auxiliary)
    {
        linkNow = up;
        phy[0x19] = up ? auxiliary | 4 : auxiliary & ~4;
        if (!up) {
            phy[1] &= ~4;
        }
    }
};

struct Registers {
    Hardware *hardware = nullptr;
    uint32_t read(uint32_t offset) const { return hardware->read(offset); }
    void write(uint32_t offset, uint32_t value) const { hardware->write(offset, value); }
};

struct Platform {
    Hardware *hardware = nullptr;
    void barrier() const { __asm__ volatile ("" ::: "memory"); hardware->ordered = true; }
    void delay(uint32_t microseconds) const
    {
        hardware->arrive();
        hardware->delayed += microseconds;
        hardware->heldFor += hardware->held ? microseconds : 0;
    }
    void refresh(const uint8_t *bytes, size_t size) const
    {
        const size_t at = size_t(bytes - hardware->cache.data());
        if (at + size > hardware->cache.size()) {
            hardware->violation("a refresh outside of the cached buffers");
            return;
        }
        if (size == hardware->cache.size() && (hardware->control & Chip::kReceiverOn)) {
            hardware->violation("the CPU's old data may land on packets");
        }
        std::copy_n(&hardware->in[at], size, &hardware->cache[at]);
        hardware->dirty = hardware->dirty && size != hardware->cache.size();
    }
};

/// The PHY's reset pin.
struct PinBlock {
    Hardware *hardware;
    void write(uint32_t offset, uint32_t value) const { hardware->writePin(offset, value); }
};

/// A started driver on its hardware.
struct Machine {
    Hardware hardware;
    GEM::Device<Registers, Platform> gem { Registers { &hardware }, Platform { &hardware } };
    std::vector<Packet> received;
    std::vector<GEM::Checked> checked;
    bool memory = true;
    std::function<void()> whileDelivering;      ///< once

    explicit Machine(bool start = true)
    {
        static_assert(decltype(gem)::kRingsSize <= 20'000 && decltype(gem)::kBuffersSize == kEntries * kBufferSize && decltype(gem)::kMost == kEntries - 1);
        gem.setMemory({ hardware.rings.data(), kRings }, { hardware.in.data(), kReceiveBuffers }, { hardware.out.data(), kTransmitBuffers });
        gem.setAddress({ 0x2c, 0xcf, 0x67, 0x01, 0x02, 0x03 });
        if (gem.takeOver() && start) {
            gem.start();
            hardware.arrive();
        }
    }
    Machine(const Machine &) = delete;

    /// The interrupt: it comes again as long as the line is up.
    GEM::Report service()
    {
        GEM::Report all = once();
        hardware.arrive();                      // what was written last gets there without a read, too
        for (int i = 0; hardware.line && !hardware.dead; i++) {
            if (i == 32) {
                hardware.violation("the interrupt never ends");
                break;
            }
            const GEM::Report next = once();
            hardware.arrive();
            all.received += next.received; all.receivedBytes += next.receivedBytes; all.receiveErrors += next.receiveErrors;
            all.noMemory += next.noMemory; all.noBuffer += next.noBuffer; all.overruns += next.overruns; all.sent += next.sent; all.sendErrors += next.sendErrors;
            all.fatal |= next.fatal; all.gone |= next.gone;
        }
        return all;
    }
    GEM::Report once()
    {
        return gem.service([this](const uint8_t *data, uint32_t length, GEM::Checked checked) {
            if (!hardware.posted.empty()) {
                hardware.violation("the rings are read before the interrupt's acknowledge has arrived");
            }
            if (auto now = std::exchange(whileDelivering, nullptr)) {
                now();
            }
            if (memory) {
                received.emplace_back(data, data + length);
                this->checked.push_back(checked);
            }
            return memory;
        });
    }
    bool send(const Packet &p)
    {
        const bool sent = gem.send(uint32_t(p.size()), [&](uint8_t *buffer) { return memcpy(buffer, p.data(), p.size()) != nullptr; });
        hardware.arrive();
        return sent;
    }
    /// What went wrong, as one text; empty: nothing.
    NSString *violations() const
    {
        std::string all;
        for (const std::string &v : hardware.violations) {
            all += v + "; ";
        }
        return @(all.c_str());
    }
};

} // namespace

@interface RP1EthernetTests : XCTestCase
@end

@implementation RP1EthernetTests

// MARK: - Start

- (void)testStopsWhatTheFirmwareLeftRunning
{
    Machine m(false);
    m.hardware.control = Chip::kReceiverOn | Chip::kTransmitterOn;
    m.hardware.mask = ~0u;
    m.hardware.status = Chip::kReceived;
    XCTAssert(m.gem.takeOver());
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.control, Chip::kManagementOn);
    XCTAssertEqual(m.hardware.mask, 0);
    XCTAssertEqual(m.hardware.status, 0);
    XCTAssertGreaterThanOrEqual(m.hardware.delayed, 100);       // for what is on its way to memory
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testTakesOnlyAStationsAddress
{
    const uint8_t board[6] = { 0xd8, 0x3a, 0xdd, 0xa0, 0x66, 0xe7 }, local[6] = { 0x02, 0, 0, 0, 0, 1 }, last[6] = { 0, 0, 0, 0, 0, 1 };
    const uint8_t unfilled[6] = { }, broadcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }, group[6] = { 0x01, 0x00, 0x5e, 0, 0, 1 };
    XCTAssert(GEM::isStationAddress(board));
    XCTAssert(GEM::isStationAddress(local));
    XCTAssert(GEM::isStationAddress(last));
    XCTAssertFalse(GEM::isStationAddress(unfilled));
    XCTAssertFalse(GEM::isStationAddress(broadcast));
    XCTAssertFalse(GEM::isStationAddress(group));
}

- (void)testLeavesAloneWhatIsNoGEM
{
    for (uint32_t module : { 0u, ~0u, 0x00020118u }) {
        Machine m(false);
        m.hardware.arrive();
        m.hardware.registers[Chip::kModule] = module;
        m.hardware.registers[Chip::kConfiguration] = 0x1234;
        XCTAssertFalse(m.gem.takeOver());
        XCTAssert(m.hardware.posted.empty());
    }
}

- (void)testSetsWhatTheBoardWants
{
    Machine m;
    XCTAssertEqual(m.hardware.registers[Chip::kPipeline], 0x10808, @"the Pi's device tree: 8, 8, use-aw2b-fill");
    XCTAssertEqual(m.hardware.registers[Chip::kAddressLow], 0x0167cf2c);
    XCTAssertEqual(m.hardware.registers[Chip::kAddressHigh], 0x0302);
    XCTAssertEqual(m.hardware.registers[Chip::kModeration] & 0xff, 62, @"50 us in units of 800 ns");
    XCTAssertEqual(m.hardware.registers[Chip::kReceiveRingHigh], 0x10);
    XCTAssertEqual(m.hardware.registers[Chip::kTransmitRingHigh], 0x10);
    XCTAssertEqual(m.hardware.registers[Chip::kConfiguration] >> 21 & 3, 2, @"128 bits, as RP1's bus");
    XCTAssertLessThanOrEqual(m.hardware.registers[Chip::kDMA] & 31, 16, @"RP1 takes 16 beats at most");
    XCTAssert(m.hardware.registers[Chip::kDMA] & Chip::k64BitAddresses);
    XCTAssertEqual(m.hardware.control, Chip::kManagementOn | Chip::kReceiverOn | Chip::kTransmitterOn);
    const uint32_t needed = Chip::kReceived | Chip::kTransmitted | Chip::kOverrun | Chip::kUnderrun | Chip::kTransmitBusError | Chip::kBusError;
    XCTAssertEqual(m.hardware.mask & needed, needed);
    XCTAssertEqualObjects(m.violations(), @"");
}

// MARK: - Receiving

- (void)testReceivesAroundTheRing
{
    Machine m;
    uint32_t number = 0, bytes = 0;
    std::vector<Packet> sent;
    while (number < 3 * kEntries + 7) {
        for (int burst = 0; burst < 100; burst++, number++) {
            sent.push_back(packet(number, 60 + number % 1455));
            XCTAssert(m.hardware.receive(sent.back()));
        }
        const GEM::Report report = m.service();
        XCTAssertEqual(report.received, 100);
        bytes += report.receivedBytes;
    }
    XCTAssert(m.received == sent);
    size_t total = 0;
    for (const Packet &p : sent) {
        total += p.size();
    }
    XCTAssertEqual(bytes, total);
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testAFullRingLosesPacketsAndGoesOn
{
    Machine m;
    for (uint32_t i = 0; i < kEntries - 1; i++) {        // one entry stays the driver's, as an end for what the GEM reads ahead
        XCTAssert(m.hardware.receive(packet(i)));
    }
    XCTAssertFalse(m.hardware.receive(packet(999)));
    const GEM::Report report = m.service();
    XCTAssertEqual(report.received, kEntries - 1);
    XCTAssertEqual(report.noBuffer, 1);
    XCTAssertEqual(report.overruns, 0);
    XCTAssert(m.hardware.receive(packet(1000)));
    XCTAssertEqual(m.service().received, 1);
    XCTAssert(m.received.back() == packet(1000));
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testCachedBuffersShowThePacketAndNotThePast
{
    Machine m;
    m.gem.stop();
    m.hardware.arrive();
    m.gem.setMemory({ m.hardware.rings.data(), kRings }, { m.hardware.cache.data(), kReceiveBuffers }, { m.hardware.out.data(), kTransmitBuffers });
    m.gem.setOptions({ .cachedBuffers = true });
    m.hardware.dirty = true;                            // the driver made them zero
    m.gem.start();
    std::vector<Packet> sent;
    for (uint32_t i = 0; i < 2 * kEntries + 3; i++) {
        sent.push_back(packet(i, 14 + i % 1501));
        XCTAssert(m.hardware.receive(sent.back()));
        if (i % 40 == 0) {
            m.service();
        }
    }
    m.service();
    XCTAssert(m.received == sent);
    m.hardware.raise(Chip::kBusError);                   // a restart refreshes them all while nothing comes in
    m.service();
    XCTAssert(m.hardware.receive(packet(5000)));
    m.service();
    XCTAssert(m.received.back() == packet(5000));
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testDropsWhatIsNoWholePacket
{
    Machine m;
    m.hardware.receive(packet(1), 1 << 14);             // only the first part
    m.hardware.receive(packet(2), 1 << 15);             // only the last
    m.hardware.receive(packet(3, 0));                   // nothing
    m.hardware.receive(packet(4));
    const GEM::Report report = m.service();
    XCTAssertEqual(report.receiveErrors, 3);
    XCTAssertEqual(report.received, 1);
    XCTAssert(m.received == std::vector<Packet> { packet(4) });
}

- (void)testGivesTheBufferBackWithoutMemoryForThePacket
{
    Machine m;
    m.memory = false;
    for (uint32_t i = 0; i < kEntries - 1; i++) {
        m.hardware.receive(packet(i));
    }
    XCTAssertEqual(m.service().noMemory, kEntries - 1);
    m.memory = true;
    XCTAssert(m.hardware.receive(packet(7)));
    XCTAssertEqual(m.service().received, 1);
}

- (void)testCountsAnOverrun
{
    Machine m;
    m.hardware.raise(Chip::kOverrun);
    const GEM::Report report = m.service();
    XCTAssertEqual(report.overruns, 1);
    XCTAssertEqual(report.fatal, 0);
}

// MARK: - Sending

- (void)testSendsAroundTheRing
{
    Machine m;
    std::vector<Packet> sent;
    uint32_t out = 0;
    for (uint32_t i = 0; i < 3 * kEntries + 7; i++) {
        sent.push_back(packet(i, 14 + i % 1501));
        XCTAssert(m.send(sent.back()));
        if (i % 50 == 0) {
            out += m.service().sent;
        }
    }
    out += m.service().sent;
    XCTAssert(m.hardware.wire == sent);
    XCTAssertEqual(out, sent.size());
    XCTAssert(m.gem.halfEmpty() && !m.gem.full());
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testAFullRingTakesNoMoreUntilPacketsAreOut
{
    Machine m;
    m.gem.setMost(~0u);
    m.hardware.transmitterHangs = true;
    uint32_t taken = 0;
    while (!m.gem.full()) {
        XCTAssert(m.send(packet(taken++)));
    }
    XCTAssertEqual(taken, kEntries - 1);
    XCTAssertFalse(m.send(packet(1000)));
    GEM::Report report;
    m.gem.reap(report);
    XCTAssertEqual(report.sent, 0);
    XCTAssert(m.gem.full());

    m.hardware.transmitterHangs = false;
    m.hardware.transmit();
    XCTAssertEqual(m.service().sent, taken);
    XCTAssert(m.gem.halfEmpty() && !m.gem.full());
    XCTAssert(m.send(packet(1001)));
    XCTAssertEqual(m.hardware.wire.size(), taken + 1);
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testAShorterQueueTakesNoMoreThanAsked
{
    Machine m;
    XCTAssertEqual(m.gem.most(), 64);                       // as long as nobody asks
    m.hardware.transmitterHangs = true;
    m.gem.setMost(20);
    uint32_t taken = 0;
    while (!m.gem.full()) {
        XCTAssert(m.send(packet(taken++)));
    }
    XCTAssertEqual(taken, 20);
    XCTAssertFalse(m.send(packet(1000)));
    XCTAssertFalse(m.gem.halfEmpty());
    m.gem.setMost(40);                                      // longer again: at once
    XCTAssertFalse(m.gem.full());
    XCTAssert(m.gem.halfEmpty());                           // 20 of 40
    m.gem.setMost(8);                                       // shorter than what waits: nothing is lost, nothing more goes in
    XCTAssert(m.gem.full());
    m.hardware.transmitterHangs = false;
    m.hardware.transmit();
    XCTAssertEqual(m.service().sent, taken);
    XCTAssert(m.gem.halfEmpty());
    m.gem.setMost(0);
    XCTAssertEqual(m.gem.most(), 8);
    m.gem.setMost(100000);
    XCTAssertEqual(m.gem.most(), kEntries - 1);
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testRefusesPacketsThatDoNotFit
{
    Machine m;
    XCTAssert(m.send(packet(1, 1518)));
    XCTAssertFalse(m.send(packet(2, 1519)));
    XCTAssertFalse(m.send(Packet()));
    XCTAssertFalse(m.gem.send(60, [](uint8_t *) { return false; }));
    XCTAssert(m.send(packet(3)));
    XCTAssert((m.hardware.wire == std::vector<Packet> { packet(1, 1518), packet(3) }));
}

- (void)testCountsPacketsThatDidNotGetOut
{
    Machine m;
    for (uint32_t error : { 1u << 26, 1u << 27, 1u << 29 }) {
        m.hardware.transmitError = error;
        m.send(packet(1));
    }
    m.send(packet(2));
    const GEM::Report report = m.service();
    XCTAssertEqual(report.sendErrors, 3);
    XCTAssertEqual(report.sent, 1);
}

- (void)testStartsTheTransmitterAgainThatLookedTooEarly
{
    Machine m;
    // The second packet's entry is filled after the transmitter looked at it, and its start comes while the transmitter still runs.
    m.hardware.afterIdle = [&] {
        m.gem.send(60, [](uint8_t *buffer) { return memcpy(buffer, packet(2).data(), 60) != nullptr; });
        m.hardware.posted.clear();
    };
    m.send(packet(1));
    XCTAssertEqual(m.hardware.wire.size(), 1);
    m.service();
    XCTAssert((m.hardware.wire == std::vector<Packet> { packet(1), packet(2) }));
    XCTAssert(m.gem.halfEmpty() && !m.gem.full());
}

/// The end of a burst. With nobody to look after them its last packets can stay in the ring until the next one is sent: on a Pi 5 they do 3 to 10 of 100 times.
/// `net`: service() is also called each 80 packets' time as long as something waits, as the driver's timer does. Returns how many of the bursts were not whole
static uint32_t burstsLeftBehind(bool lingers, bool net, uint32_t &violations, bool busy = false)
{
    uint32_t behind = 0;
    for (uint32_t seed = 1; seed <= 120; seed++) {
        Machine m;
        std::mt19937 random(seed);
        m.hardware.readsAhead = 1 + seed % 4;
        m.hardware.tellsWhenItStops = seed & 4;
        m.hardware.lingers = lingers;
        m.gem.setBusy(busy);
        const uint32_t count = 1 + random() % 40;
        uint32_t given = 0;
        while (given < count) {
            switch (random() % 3) {
            case 0: m.send(packet(given++)); break;
            case 1: m.hardware.step(); break;
            default: m.hardware.arrive(); if (m.hardware.line) { m.once(); }
            }
        }
        for (int quiet = 1; quiet <= 400; quiet++) {            // nothing more is sent: only time passes, and interrupts come if there is a reason
            m.hardware.step();
            if (m.hardware.line || (net && quiet % 80 == 0 && !m.gem.empty())) {
                m.once();
            }
        }
        behind += m.hardware.wire.size() != count;
        violations += !m.hardware.violations.empty();
    }
    return behind;
}

- (void)testNothingStaysBehindAtTheEndOfABurst
{
    uint32_t violations = 0;
    XCTAssertEqual(burstsLeftBehind(false, false, violations), 0, @"a transmitter that stops with its last packet");
    XCTAssertEqual(burstsLeftBehind(false, true, violations), 0);
    XCTAssertGreaterThan(burstsLeftBehind(true, false, violations), 0, @"one that stops a little later: else this says nothing of the net");
    XCTAssertEqual(burstsLeftBehind(true, true, violations), 0, @"one that stops a little later, with the net");
    XCTAssertEqual(violations, 0);
}

/// A busy GEM tells nobody of its packets, so all of this is up to the look at each millisecond.
- (void)testNothingStaysBehindWhileItIsBusy
{
    uint32_t violations = 0;
    XCTAssertEqual(burstsLeftBehind(false, true, violations, true), 0);
    XCTAssertEqual(burstsLeftBehind(true, true, violations, true), 0);
    XCTAssertEqual(violations, 0);
}

- (void)testABusyGEMTellsOfReceivedPacketsOnly
{
    Machine m;
    m.gem.setBusy(true);
    XCTAssert(m.gem.busy());
    for (int i = 0; i < 5; i++) {
        XCTAssert(m.send(packet(i)));
        XCTAssertFalse(m.hardware.line);
    }
    m.hardware.receive(packet(9));
    XCTAssert(m.hardware.line);
    const uint32_t before = m.hardware.reads;
    const GEM::Report report = m.once();
    m.hardware.arrive();
    XCTAssertEqual(report.received, 1);
    XCTAssertEqual(report.sent, 5);                         // taken back with it
    XCTAssertLessThanOrEqual(m.hardware.reads - before, 2); // the second for the event that the ring for sending is empty, which holds no line
    XCTAssertFalse(m.hardware.line);
    m.gem.setBusy(false);
    XCTAssert(m.send(packet(6)));
    XCTAssert(m.hardware.line);
    XCTAssertEqual(m.service().sent, 1);
    XCTAssertEqualObjects(m.violations(), @"");
}

/// Whoever waits for room gets an interrupt, wherever the packets were when the ring got full: `out` have left by then. With `lost` the transmitter has
/// missed the starts after its first packet and stands still, and nobody was told.
- (void)testWhoeverWaitsForRoomIsWoken
{
    for (bool lost : { false, true }) {
        for (uint32_t out = 0; out <= (lost ? 1 : 20); out++) {
            Machine m;
            m.gem.setMost(20);
            m.gem.setBusy(true);
            m.hardware.readsAhead = 30;
            m.hardware.transmitterHangs = !lost;
            uint32_t taken = 0;
            while (!m.gem.full()) {
                XCTAssert(m.send(packet(taken++)));
                if (!lost) {                                // it sees each one in time
                    m.hardware.foundEnd = false;
                    m.hardware.readAhead();
                }
            }
            for (uint32_t i = 0; i < out; i++) {
                m.hardware.step();
            }
            XCTAssertFalse(m.hardware.line);
            GEM::Report report;
            const bool room = m.gem.roomAfterAll(report);
            m.hardware.arrive();
            XCTAssertEqual(room, out > 0);
            XCTAssertEqual(report.sent, out);
            uint32_t sent = report.sent;
            for (int i = 0; i < 40 && !m.gem.halfEmpty(); i++) {
                m.hardware.step();
                if (m.hardware.line) {                      // and never without it
                    sent += m.once().sent;
                }
            }
            XCTAssert(m.gem.halfEmpty() || (lost && room), @"%u", out);     // with room the driver goes on, and its next packet starts the transmitter
            if (m.gem.halfEmpty() && !room) {
                m.hardware.arrive();
                XCTAssertEqual(m.hardware.mask & Chip::kTransmitted, 0, @"quiet again as soon as there is room");
            }
            for (int i = 0; i < 80; i++) {
                m.hardware.step();
                if (i % 40 == 0) {
                    sent += m.once().sent;
                }
            }
            sent += m.once().sent;
            XCTAssertEqual(sent, 20);
            XCTAssertEqual(m.hardware.wire.size(), 20);
            XCTAssertEqualObjects(m.violations(), @"");
        }
    }
}

- (void)testBusyEndsWithAStart
{
    Machine m;
    m.gem.setBusy(true);
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.registers[Chip::kModeration] >> 16, 125);
    XCTAssertEqual(m.hardware.registers[Chip::kModeration] & 0xff, 62);
    m.gem.stop();
    m.gem.setBusy(true);                                    // it stands still: nothing to be busy with
    m.gem.start();
    m.hardware.arrive();
    XCTAssertFalse(m.gem.busy());
    XCTAssertNotEqual(m.hardware.mask & Chip::kTransmitted, 0);
    XCTAssertEqual(m.hardware.registers[Chip::kModeration] >> 16, 50);
    XCTAssert(m.send(packet(1)));
    XCTAssert(m.hardware.line);
    XCTAssertEqual(m.service().sent, 1);
    XCTAssertEqualObjects(m.violations(), @"");
}

/// Of the three areas none crosses 4 GiB, and one read for an interrupt is enough: each costs about a microsecond of the processor's time.
- (void)testWhatAnInterruptCosts
{
    Machine m;
    uint32_t reads = 0;
    for (int i = 0; i < 100; i++) {
        for (int n = 0; n < 4; n++) {
            m.hardware.receive(packet(i * 4 + n));
        }
        const uint32_t before = m.hardware.reads;
        XCTAssertEqual(m.once().received, 4);
        reads += m.hardware.reads - before;
    }
    XCTAssertLessThanOrEqual(reads, 100);
}

// MARK: - Checksums

- (void)testFindsTheChecksumsThatTheGEMMayMake
{
    const struct { int version; uint8_t protocol; uint32_t ip, transport; } plain[] = { { 4, 6, 24, 50 }, { 4, 17, 24, 40 }, { 6, 6, 0, 70 }, { 6, 17, 0, 60 } };
    for (const auto &kind : plain) {
        const Packet p = internetPacket(kind.version, kind.protocol, 0);
        const Checksum::Fields fields = Checksum::find(p.data(), uint32_t(p.size()));
        XCTAssertEqual(fields.ip, kind.ip);
        XCTAssertEqual(fields.transport, kind.transport);
        for (uint32_t length = 0; length < p.size(); length++) {
            const Packet part(p.begin(), p.begin() + length);       // the sanitizer sees a look behind its end
            XCTAssertFalse(Checksum::find(part.data(), length).found(), @"%u", length);
        }
        XCTAssertLessThanOrEqual(kind.transport + 2, Checksum::kHeaders);
    }
    const struct { const char *what; int version; size_t at; uint8_t value; } others[] = {
        { "options", 4, 14, 0x46 }, { "more fragments", 4, 20, 0x20 }, { "a later fragment", 4, 21, 0x10 }, { "ICMP", 4, 23, 1 },
        { "an extension header", 6, 20, 0 }, { "a fragment header", 6, 20, 44 }, { "a VLAN tag", 4, 12, 0x81 }, { "ARP", 4, 13, 0x06 },
    };
    for (const auto &other : others) {
        Packet p = internetPacket(other.version, 6, 100);
        p[other.at] = other.value;
        XCTAssertFalse(Checksum::find(p.data(), uint32_t(p.size())).found(), @"%s", other.what);
    }
}

- (void)testTheGEMMakesRightChecksums
{
    Machine m;
    m.gem.setOptions({ .makeChecksums = true });
    m.gem.start();
    for (int version : { 4, 6 }) {
        for (uint8_t protocol : { 6, 17 }) {
            for (size_t data : { 0, 1, 2, 3, 100, 1001, 1440 }) {
                const Packet p = internetPacket(version, protocol, data);
                const Checksum::Fields fields = Checksum::find(p.data(), uint32_t(p.size()));
                XCTAssert(m.gem.send(uint32_t(p.size()), [&](uint8_t *buffer) {
                    memcpy(buffer, p.data(), p.size());
                    Checksum::clear(buffer, fields);
                    return true;
                }));
                m.hardware.arrive();
                XCTAssert(checksumsAreRight(m.hardware.wire.back()), @"IPv%d, protocol %d, %zu bytes", version, protocol, data);
            }
        }
    }
}

- (void)testSwitchesOptionsBetweenStopAndStart
{
    // As the driver does when the sysctl has changed them and the interface comes up again: stop, other buffers, other options, start
    Machine m;
    const GEM::Options sequence[] = { { .checkReceived = true }, { .makeChecksums = true }, { .cachedBuffers = true },
                                      { .checkReceived = true, .makeChecksums = true, .cachedBuffers = true }, { } };
    uint32_t number = 0;
    for (const GEM::Options &options : sequence) {
        m.gem.stop();
        m.hardware.arrive();
        auto &buffers = options.cachedBuffers ? m.hardware.cache : m.hardware.in;
        m.gem.setMemory({ m.hardware.rings.data(), kRings }, { buffers.data(), kReceiveBuffers }, { m.hardware.out.data(), kTransmitBuffers });
        m.gem.setOptions(options);
        m.hardware.dirty = options.cachedBuffers;
        m.gem.start();
        m.hardware.arrive();
        XCTAssertEqual(m.hardware.registers[Chip::kConfiguration] >> 24 & 1, options.checkReceived);
        XCTAssertEqual((m.hardware.registers[Chip::kDMA] & Chip::kMakeChecksums) != 0, options.makeChecksums);
        for (uint32_t i = 0; i < 3; i++, number++) {
            XCTAssert(m.hardware.receive(packet(number, 100 + number)));
        }
        XCTAssertEqual(m.service().received, 3);
        XCTAssert(m.received.back() == packet(number - 1, 100 + number - 1));
        XCTAssert(m.gem.send(60, [&](uint8_t *buffer) { memcpy(buffer, packet(number).data(), 60); return true; }));
        m.hardware.arrive();
        XCTAssert(m.hardware.wire.back() == packet(number));
    }
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testPassesOnWhatWasChecked
{
    Machine m;
    for (bool on : { false, true }) {
        m.gem.setOptions({ .checkReceived = on });
        m.gem.start();
        m.checked.clear();
        for (uint32_t i = 0; i < 4; i++) {
            m.hardware.receive(packet(i), Chip::kReceiveWhole | i << 22);
        }
        m.service();
        XCTAssertEqual((m.hardware.registers[Chip::kConfiguration] >> 24 & 1), on);
        XCTAssertEqual((m.hardware.registers[Chip::kDMA] & Chip::kMakeChecksums), 0);
        using enum GEM::Checked;
        XCTAssert((m.checked == (on ? std::vector { nothing, ip, tcp, udp } : std::vector { nothing, nothing, nothing, nothing })));
    }
    m.hardware.registers[0x1a8] = 1;
    m.hardware.registers[0x1ac] = 20;
    m.hardware.registers[0x1b0] = 300;
    XCTAssertEqual(m.gem.checksumErrors(), 321);
    XCTAssertEqual(m.gem.checksumErrors(), 0);
}

// MARK: - Interrupts

- (void)testTheLineFallsWhenTheWorkIsDone
{
    Machine m;
    for (int i = 1; i <= 5; i++) {
        m.hardware.receive(packet(i));
        XCTAssert(m.hardware.line);
        m.once();
        XCTAssertFalse(m.hardware.line);
    }
    XCTAssertEqual(m.received.size(), 5);
}

- (void)testAPacketDuringTheWorkIsNotForgotten
{
    Machine m;
    // It comes between the acknowledge and the end: whether this call takes it or the next one does, it must arrive.
    m.whileDelivering = [&] { m.hardware.receive(packet(2)); m.hardware.raise(Chip::kTransmitted); };
    m.hardware.receive(packet(1));
    m.service();
    XCTAssert((m.received == std::vector<Packet> { packet(1), packet(2) }));
    XCTAssertFalse(m.hardware.line);
    XCTAssertEqualObjects(m.violations(), @"");
}

/// On ARM a read from a device does not hold back a later look at normal memory. A pass that finds nothing has no other barrier, and that is the one that would leave a packet behind.
- (void)testLooksAtTheRingsOnlyAfterTheEvents
{
    Machine m;
    m.hardware.raise(Chip::kTransmitted);
    XCTAssertEqual(m.once().received, 0);
    XCTAssert(m.hardware.ordered);
    m.gem.setMost(8);
    m.gem.setBusy(true);
    m.hardware.transmitterHangs = true;
    for (uint32_t i = 0; !m.gem.full(); i++) {
        XCTAssert(m.send(packet(i)));
    }
    GEM::Report report;
    XCTAssertFalse(m.gem.roomAfterAll(report));
    XCTAssert(m.hardware.ordered);
}

/// The driver looks each millisecond and finds that many packets go out, while somebody waits for a ring that was full and is not half empty yet.
- (void)testWhoeverWaitsIsWokenAlsoWhenItGetsBusyMeanwhile
{
    for (uint32_t out = 0; out < 10; out++) {
        Machine m;
        m.gem.setMost(20);
        m.hardware.readsAhead = 30;
        m.hardware.transmitterHangs = true;
        for (uint32_t i = 0; !m.gem.full(); i++) {
            XCTAssert(m.send(packet(i)));
            m.hardware.foundEnd = false;
            m.hardware.readAhead();
        }
        for (uint32_t i = 0; i < out; i++) {
            m.hardware.step();
        }
        XCTAssertEqual(m.once().sent, out);
        XCTAssertFalse(m.gem.halfEmpty());
        m.gem.setBusy(true);
        m.hardware.arrive();
        uint32_t steps = 0;
        for (; !m.gem.halfEmpty() && steps < 40; steps++) {
            m.hardware.step();
            if (m.hardware.line) {
                m.once();
            }
        }
        XCTAssertEqual(steps, 10 - out, @"as soon as half of it is empty");
        m.hardware.arrive();
        XCTAssertEqual(m.hardware.mask & Chip::kTransmitted, 0);
        XCTAssertEqualObjects(m.violations(), @"");
    }
}

- (void)testMoreWorkKeepsTheLineUp
{
    Machine m;
    m.whileDelivering = [&] { m.hardware.raise(Chip::kTransmitted); };
    m.hardware.receive(packet(1));
    m.once();
    XCTAssert(m.hardware.line);                         // so the interrupt comes again
    m.once();
    XCTAssertFalse(m.hardware.line);
    XCTAssertEqual(m.received.size(), 1);
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testADeadLinkDoesNotHang
{
    Machine m;
    m.hardware.dead = true;
    const GEM::Report report = m.service();
    XCTAssert(report.gone);
    XCTAssertEqual(report.received, 0);
}

- (void)testWhatNeverLeftIsNotCountedAsSent
{
    for (bool noticed : { false, true }) {
        Machine m;
        m.hardware.transmitterHangs = true;
        for (uint32_t i = 0; i < 48; i++) {
            XCTAssert(m.send(packet(i)));
        }
        m.hardware.dead = true;
        if (noticed) {
            const GEM::Report report = m.once();
            XCTAssert(report.gone);
            XCTAssertEqual(report.sendErrors, 48);
        }
        m.gem.stop();                                   // the interface down and up meanwhile
        XCTAssertFalse(m.gem.start());
        XCTAssertFalse(m.gem.running());
        XCTAssertFalse(m.send(packet(100)));
        GEM::Report report;
        m.gem.reap(report);
        XCTAssertEqual(report.sent, 0);
        XCTAssert(m.gem.empty());

        m.hardware.dead = m.hardware.transmitterHangs = false;
        XCTAssertFalse(m.gem.stillRuns());
        XCTAssert(m.gem.start());
        XCTAssert(m.gem.stillRuns());
        m.hardware.wire.clear();
        XCTAssert(m.send(packet(200)));
        XCTAssert(m.hardware.receive(packet(201)));
        XCTAssertEqual(m.service().sent, 1);
        XCTAssert(m.hardware.wire == std::vector<Packet> { packet(200) });
        XCTAssert(m.received == std::vector<Packet> { packet(201) });
    }
}

- (void)testAnErrorThatStaysDoesNotStartItForEver
{
    Machine m;
    using Gem = decltype(m.gem);
    for (int second = 0; second < 3; second++) {
        uint32_t starts = 0;
        for (int i = 0; i < 100 && m.gem.running(); i++) {
            m.hardware.raise(Chip::kBusError);          // as soon as it runs
            starts += m.once().fatal != 0;
            m.hardware.arrive();
        }
        XCTAssertEqual(starts, Gem::kMostRestarts + 1);
        XCTAssertFalse(m.gem.running());
        XCTAssertFalse(m.hardware.line);
        XCTAssertEqual(m.hardware.mask, 0);
        XCTAssertFalse(m.gem.stillRuns());              // the driver's timer
        XCTAssert(m.gem.start());
    }
    XCTAssert(m.hardware.receive(packet(1)));
    XCTAssertEqual(m.service().received, 1);
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testStartsAgainAfterAFatalError
{
    for (uint32_t cause : { Chip::kUnderrun, Chip::kTransmitBusError, Chip::kBusError }) {
        Machine m;
        m.gem.setLink({ 1000, true, true });
        for (uint32_t i = 0; i < 10; i++) {             // both sides away from the start of their rings
            m.send(packet(i));
            m.hardware.receive(packet(i));
        }
        m.service();
        m.hardware.transmitterHangs = true;
        m.send(packet(10));
        m.send(packet(11));
        m.hardware.raise(cause);
        const GEM::Report report = m.service();
        m.hardware.arrive();
        XCTAssertEqual(report.fatal, cause);
        XCTAssertEqual(report.sendErrors, 2);
        XCTAssertEqual(m.hardware.control, 0x1c);
        XCTAssertEqual(m.hardware.registers[Chip::kConfiguration] & 0x2402, 0x2402, @"the link's settings stay");

        m.hardware.transmitterHangs = false;
        m.hardware.wire.clear();
        m.received.clear();
        for (uint32_t i = 0; i < kEntries + 5; i++) {
            XCTAssert(m.send(packet(i)));
            XCTAssert(m.hardware.receive(packet(i)));
            m.service();
        }
        XCTAssertEqual(m.hardware.wire.size(), kEntries + 5);
        XCTAssert(m.hardware.wire == m.received);
        XCTAssertEqualObjects(m.violations(), @"");
    }
}

- (void)testStopsAndStartsWithoutOldPackets
{
    Machine m;
    m.hardware.receive(packet(1));
    m.hardware.transmitterHangs = true;
    m.send(packet(2));
    m.gem.stop();
    m.hardware.arrive();
    XCTAssertFalse(m.hardware.line);
    XCTAssertEqual(m.hardware.mask, 0);
    XCTAssertFalse(m.hardware.receive(packet(3)));

    m.hardware.transmitterHangs = false;
    m.gem.start();
    m.hardware.arrive();
    XCTAssert(m.gem.halfEmpty() && !m.gem.full());
    XCTAssert(m.hardware.receive(packet(4)));
    XCTAssert(m.send(packet(5)));
    m.service();
    XCTAssert(m.received == std::vector<Packet> { packet(4) });
    XCTAssert(m.hardware.wire == std::vector<Packet> { packet(5) });
    XCTAssertEqualObjects(m.violations(), @"");
}

// MARK: - The filter

- (void)testTheMulticastHashIsTheOneOfTheManual
{
    // As OpenBSD's if_cad.c computes it: the address as a number, six bits at a time.
    const uint8_t addresses[][6] = { { 0x01, 0x00, 0x5e, 0x00, 0x00, 0x01 }, { 0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb },
        { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 }, { 0x33, 0x33, 0xff, 0x01, 0x02, 0x03 }, { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff } };
    uint32_t low = 0, high = 0;
    for (const auto &a : addresses) {
        uint64_t number = 0;
        for (int i = 5; i >= 0; i--) {
            number = number << 8 | a[i];
        }
        uint32_t expected = 0;
        for (int i = 0; i < 8; i++, number >>= 6) {
            expected ^= number & 63;
        }
        XCTAssertEqual(Chip::hash(a), expected);
        (expected < 32 ? low : high) |= 1u << expected % 32;
    }
    Machine m;
    m.gem.setMulticast(addresses[0], 5);
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.registers[Chip::kHashLow], low);
    XCTAssertEqual(m.hardware.registers[Chip::kHashHigh], high);
    XCTAssert(m.hardware.registers[Chip::kConfiguration] & Chip::kMulticastHash);
    m.gem.setMulticast(nullptr, 0);
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.registers[Chip::kHashLow] | m.hardware.registers[Chip::kHashHigh], 0);
}

- (void)testAllMulticastComesAndGoesWithoutTheGroups
{
    Machine m;
    const uint8_t group[6] = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb };
    m.gem.setMulticast(group, 1);
    m.hardware.arrive();
    const uint32_t low = m.hardware.registers[Chip::kHashLow], high = m.hardware.registers[Chip::kHashHigh];
    XCTAssertNotEqual(low | high, 0);
    m.gem.setAllMulticast(true);
    m.gem.setMulticast(group, 1);                       // a change of the groups meanwhile
    m.gem.start();
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.registers[Chip::kHashLow], ~0u);
    XCTAssertEqual(m.hardware.registers[Chip::kHashHigh], ~0u);
    m.gem.setAllMulticast(false);
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.registers[Chip::kHashLow], low);
    XCTAssertEqual(m.hardware.registers[Chip::kHashHigh], high);
}

- (void)testPromiscuousModeKeepsTheRest
{
    Machine m;
    m.gem.setLink({ 1000, true, false });
    m.hardware.arrive();
    const uint32_t before = m.hardware.registers[Chip::kConfiguration];
    m.gem.setPromiscuous(true);
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.registers[Chip::kConfiguration], before | 1 << 4);
    m.gem.setPromiscuous(false);
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.registers[Chip::kConfiguration], before);
}

// MARK: - Sleep

static Packet magicPacket(const uint8_t (&address)[6], size_t before, size_t after, const uint8_t (&to)[6])
{
    Packet p(to, to + 6);
    p.insert(p.end(), { 0x2c, 0xcf, 0x67, 9, 9, 9, 0x08, 0x42 });
    for (size_t i = 0; i < before; i++) {
        p.push_back(uint8_t(i * 5 + 1));
    }
    p.insert(p.end(), 6, 0xff);
    for (int i = 0; i < 16; i++) {
        p.insert(p.end(), address, address + 6);
    }
    p.insert(p.end(), after, 0);
    return p;
}

- (void)testKnowsAMagicPacket
{
    const uint8_t own[6] = { 0x2c, 0xcf, 0x67, 0x01, 0x02, 0x03 }, other[6] = { 0x2c, 0xcf, 0x67, 0x01, 0x02, 0x04 }, all[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    const uint8_t full[6] = { 0xfe, 0xff, 0xff, 0xff, 0xff, 0xff };             // an address with many ff
    for (size_t before : { 0, 1, 28, 29, 100, 1300 }) {
        for (size_t after : { 0, 1, 6, 40 }) {
            XCTAssert(({ const Packet p = magicPacket(own, before, after, all); MagicPacket::isIn(p.data(), p.size(), own); }));
            XCTAssert(({ const Packet p = magicPacket(own, before, after, own); MagicPacket::isIn(p.data(), p.size(), own); }));
            XCTAssert(({ const Packet p = magicPacket(full, before, after, all); MagicPacket::isIn(p.data(), p.size(), full); }));
            XCTAssertFalse(({ const Packet p = magicPacket(other, before, after, all); MagicPacket::isIn(p.data(), p.size(), own); }));
        }
    }
    Packet p = magicPacket(own, 28, 0, all);
    for (size_t cut = 1; cut < 110; cut++) {                                    // never reads behind the end: the test's memory ends there, too
        const Packet shorter(p.begin(), p.end() - cut);
        XCTAssertFalse(MagicPacket::isIn(shorter.data(), shorter.size(), own));
    }
    for (size_t at = p.size() - MagicPacket::kLength; at < p.size(); at++) {    // one wrong byte anywhere in it
        Packet damaged = p;
        damaged[at] ^= 0x10;
        XCTAssertFalse(MagicPacket::isIn(damaged.data(), damaged.size(), own));
    }
    p.insert(p.begin() + 14 + 28, 11, 0xff);                                    // more than six ff ahead
    XCTAssert(MagicPacket::isIn(p.data(), p.size(), own));
    XCTAssertFalse(MagicPacket::isIn(p.data(), 0, own));
    XCTAssertFalse(({ const Packet ff(1500, 0xff); MagicPacket::isIn(ff.data(), ff.size(), own); }));
}

- (void)testListensWhileTheMachineSleeps
{
    Machine m;
    const uint8_t group[6] = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb };
    m.gem.setMulticast(group, 1);
    m.gem.setPromiscuous(true);
    m.hardware.arrive();
    const uint32_t before = m.hardware.registers[Chip::kConfiguration];
    XCTAssert(m.send(packet(1)));
    XCTAssert(m.gem.listen());
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.mask, 0, @"no interrupt comes");
    XCTAssertEqual(m.hardware.control, Chip::kManagementOn | Chip::kReceiverOn);
    XCTAssertEqual(m.hardware.registers[Chip::kConfiguration], before & ~(1u << 4 | Chip::kMulticastHash));
    XCTAssertEqual(m.hardware.registers[Chip::kHashLow] | m.hardware.registers[Chip::kHashHigh], 0);

    std::vector<Packet> seen;
    const auto look = [&] {
        m.gem.look([&](const uint8_t *data, uint32_t length, GEM::Checked) { seen.emplace_back(data, data + length); return true; });
        m.hardware.arrive();
    };
    const uint32_t delayed = m.hardware.delayed;
    look();
    XCTAssert(seen.empty());
    std::vector<Packet> sent;
    for (uint32_t i = 0; i < 3 * kEntries; i++) {                               // a whole night of broadcasts
        sent.push_back(packet(i));
        XCTAssert(m.hardware.receive(sent.back()));
        if (i % 100 == 99) {
            look();
        }
    }
    look();
    XCTAssert(seen == sent);
    XCTAssertFalse(m.hardware.line);
    XCTAssertEqual(m.hardware.delayed, delayed, @"nobody may wait with interrupts off");

    for (uint32_t i = 0; i < kEntries - 1; i++) {                               // more than the ring holds between two looks
        m.hardware.receive(packet(i));
    }
    XCTAssertFalse(m.hardware.receive(packet(5000)));
    look();
    XCTAssert(m.hardware.receive(packet(5001)));
    look();
    XCTAssert(seen.back() == packet(5001));

    m.gem.start();                                                              // awake again
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.registers[Chip::kConfiguration], before);
    XCTAssertNotEqual(m.hardware.registers[Chip::kHashLow] | m.hardware.registers[Chip::kHashHigh], 0);
    XCTAssert(m.hardware.receive(packet(7)));
    XCTAssertEqual(m.service().received, 1);
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testListeningToADeadLinkDoesNotHang
{
    Machine m;
    XCTAssert(m.gem.listen());
    m.hardware.arrive();
    m.hardware.dead = true;
    m.gem.look([](const uint8_t *, uint32_t, GEM::Checked) { return true; });
    m.hardware.dead = false;
    m.gem.stop();
    m.hardware.arrive();
    XCTAssertFalse(m.gem.listen());
}

// MARK: - The PHY and the link

- (void)testSetsThePHYUp
{
    Machine m(false);
    uint32_t identifier = 0;
    XCTAssert(PHY::setUp(m.gem, identifier, PHY::Offer::everything()));
    m.hardware.arrive();
    XCTAssertEqual(identifier, 0x600d84a2);
    XCTAssertEqual(m.hardware.shadow18[7] & 0x0ff8, 0x0160, @"the receive delay, and what was there");
    XCTAssertEqual(m.hardware.shadow1c[3], 0x0240);
    XCTAssertEqual(m.hardware.phy[4], 0x05e1);
    XCTAssertEqual(m.hardware.phy[9], 0x0200);
    XCTAssertEqual(m.hardware.phy[0], 0x1200);
    XCTAssertEqualObjects(m.violations(), @"");
}

- (void)testOffersOneSpeedOrAll
{
    using PHY::Offer;
    const struct { uint32_t megabits; bool full; uint16_t base, gigabit; } kinds[] = {     // IEEE 802.3, 28.2.1.2 and 40.5.1.1
        { 10, false, 0x0021, 0 }, { 10, true, 0x0441, 0 }, { 100, false, 0x0081, 0 }, { 100, true, 0x0501, 0 }, { 1000, true, 0x0401, 0x0200 },
        { 0, false, 0x05e1, 0x0200 }, { 1000, false, 0x05e1, 0x0200 }, { 2500, true, 0x05e1, 0x0200 },
    };
    for (const auto &kind : kinds) {
        Machine m(false);
        uint32_t identifier = 0;
        XCTAssert(PHY::setUp(m.gem, identifier, Offer::only(kind.megabits, kind.full)));
        m.hardware.arrive();
        XCTAssertEqual(m.hardware.phy[4], kind.base);
        XCTAssertEqual(m.hardware.phy[9], kind.gigabit);
        XCTAssertEqual(m.hardware.phy[0], 0x1200);
        XCTAssert(PHY::negotiate(m.gem, Offer::everything()));                      // and back
        m.hardware.arrive();
        XCTAssertEqual(m.hardware.phy[4], 0x05e1);
        XCTAssertEqual(m.hardware.phy[9], 0x0200);
        XCTAssertEqualObjects(m.violations(), @"");
    }
    XCTAssert(Offer::everything() == Offer::only(0, true));
    XCTAssertFalse(Offer::everything() == Offer::only(1000, true));                 // the same gigabit, but no other speed
    XCTAssertFalse(Offer::only(100, true) == Offer::only(100, false));
    Machine silent(false);
    silent.hardware.phyAnswers = false;
    XCTAssertFalse(PHY::negotiate(silent.gem, Offer::only(100, true)));
}

- (void)testKnowsWhatTheOtherEndOffers
{
    using PHY::Partner;
    const struct { uint16_t base, gigabit; bool offers[6]; } ends[] = {                     // 10 half, 10 full, 100 half, 100 full, 1000 half, 1000 full
        { 0xcde1, 0x7c00, { true, true, true, true, true, true } }, { 0x0d01, 0x0800, { false, false, false, true, false, true } },     // a 10-gigabit port
        { 0x0021, 0, { true, false, false, false, false, false } }, { 0x0041, 0, { false, true, false, false, false, false } },
        { 0x0081, 0, { false, false, true, false, false, false } }, { 0x0c01, 0x0400, { false, false, false, false, true, false } },
    };
    for (const auto &end : ends) {
        Machine m(false);
        m.hardware.phy[5] = end.base;
        m.hardware.phy[6] = 0x000f;
        m.hardware.phy[10] = end.gigabit;
        Partner partner;
        XCTAssertFalse(partner.known());
        XCTAssert(PHY::readPartner(m.gem, partner));
        XCTAssert(partner.known());
        for (int i = 0; i < 6; i++) {
            XCTAssertEqual(partner.offers(i < 2 ? 10 : i < 4 ? 100 : 1000, i % 2 != 0), end.offers[i], @"%x, %d", end.base, i);
        }
        XCTAssertFalse(partner.offers(0, true));
        XCTAssertFalse(partner.offers(2500, true));
        const Partner before = partner;
        m.hardware.phy[6] = 0x000e;                                                         // one that does not negotiate says nothing about itself
        m.hardware.phy[5] = 0x0081;
        XCTAssertFalse(PHY::readPartner(m.gem, partner));
        m.hardware.phy[6] = 0x000f;
        m.hardware.phy[5] = 0;
        XCTAssertFalse(PHY::readPartner(m.gem, partner));
        m.hardware.phy[5] = 0x0081;
        m.hardware.phyAnswers = false;
        XCTAssertFalse(PHY::readPartner(m.gem, partner));
        XCTAssert(partner == before);
    }
}

- (void)testOffersEnergySavingOrNot
{
    for (bool none : { false, true }) {
        Machine m(false);
        uint32_t identifier;
        if (none) {
            XCTAssert(PHY::offerEnergy(m.gem, 0));
        }
        XCTAssert(PHY::setUp(m.gem, identifier, PHY::Offer::everything()));
        m.hardware.arrive();
        XCTAssertEqual(m.hardware.offered, none ? 0 : 6, @"before it negotiates, not after");
        XCTAssertEqual(m.hardware.phy[4], 0x05e1);
        PHY::Energy energy;
        XCTAssert(PHY::readEnergy(m.gem, energy));
        XCTAssertEqual(energy.advertised, none ? 0 : 6);
        XCTAssertEqual(energy.partner, 6);
        XCTAssertEqual(energy.agreed({ 1000, true, false }), !none);
        XCTAssertEqual(energy.agreed({ 100, true, false }), !none);
        XCTAssertFalse(energy.agreed({ 10, true, false }));
        XCTAssertFalse(energy.agreed({ 100, false, false }));
    }
    XCTAssertFalse((PHY::Energy { 6, 2 }).agreed({ 1000, true, false }));
}

- (void)testOffersEnergySavingAgainAfterItWasOff
{
    // As the driver does when the sysctl switches option 8 off and on: what the PHY offered after its reset, back again
    Machine m(false);
    uint32_t identifier;
    PHY::Energy energy;
    XCTAssert(PHY::readEnergy(m.gem, energy));
    const int32_t asReset = energy.advertised;
    XCTAssertEqual(asReset, 6);
    for (int32_t offer : { 0, asReset, 0, asReset }) {
        XCTAssert(PHY::offerEnergy(m.gem, uint16_t(offer)));
        XCTAssert(PHY::setUp(m.gem, identifier, PHY::Offer::everything()));
        m.hardware.arrive();
        XCTAssertEqual(m.hardware.offered, offer);
        XCTAssert(PHY::readEnergy(m.gem, energy));
        XCTAssertEqual(energy.advertised, offer);
    }
    XCTAssertEqualObjects(m.violations(), @"");
}

/// The way to the PHY, on which one access fails.
struct Interrupted {
    decltype(Machine::gem) &gem;
    int left;
    bool phyRead(uint32_t which, uint16_t &value) { return left-- != 0 && gem.phyRead(which, value); }
    bool phyWrite(uint32_t which, uint16_t value) { return left-- != 0 && gem.phyWrite(which, value); }
};

- (void)testWritesAnOfferAgainThatWasHalfWritten
{
    const PHY::Offer before = PHY::Offer::everything(), wanted = PHY::Offer::only(100, true);
    uint32_t halves = 0;
    for (int fails = 0; ; fails++) {
        Machine m(false);
        XCTAssert(PHY::offerAll(m.gem, 6, before));
        Interrupted bus { m.gem, fails };
        if (PHY::offerAll(bus, 0, wanted)) {
            XCTAssertGreaterThan(fails, 10);
            break;
        }
        m.hardware.arrive();
        halves += m.hardware.phy[4] != before.base || m.hardware.offered != 6 || m.hardware.extended[7 << 16 | 60] != 6;
        XCTAssert(PHY::offerAll(m.gem, 6, before));     // back to what macOS still shows
        m.hardware.arrive();
        XCTAssertEqual(m.hardware.phy[4], before.base);
        XCTAssertEqual(m.hardware.phy[9], before.gigabit);
        XCTAssertEqual(m.hardware.phy[0], 0x1200, @"and it negotiates");
        XCTAssertEqual(m.hardware.offered, 6);
        XCTAssertEqualObjects(m.violations(), @"");
    }
    XCTAssertGreaterThan(halves, 2, @"else this says nothing");
    Machine m(false);
    XCTAssert(PHY::offerAll(m.gem, -1, wanted));        // what it offers of energy saving is not known: left alone
    m.hardware.arrive();
    XCTAssertEqual(m.hardware.offered, 6);
    XCTAssertEqual(m.hardware.phy[4], wanted.base);
}

- (void)testRefusesAMissingPHY
{
    for (uint16_t value : { 0, 0xffff }) {
        Machine m(false);
        m.hardware.phy[2] = m.hardware.phy[3] = value;
        uint32_t identifier;
        XCTAssertFalse(PHY::setUp(m.gem, identifier, PHY::Offer::everything()));
    }
    Machine silent(false);
    silent.hardware.phyAnswers = false;
    silent.hardware.delayed = 0;
    uint32_t identifier;
    XCTAssertFalse(PHY::setUp(silent.gem, identifier, PHY::Offer::everything()));
    XCTAssertLessThan(silent.hardware.delayed, 10'000);
    PHY::Link link = { 1000, true, true };
    XCTAssertFalse(PHY::readLink(silent.gem, link));
    XCTAssertEqual(link.megabits, 1000, @"no answer is no news");
}

/// What comes in for so many milliseconds, in passes `gap` microseconds apart. Returns for how many of the windows a stream was seen
static uint32_t windowsWithAStream(GEM::Stream &stream, uint64_t &now, uint32_t milliseconds, double packetsPerSecond, uint32_t bytes, uint32_t gap = 50)
{
    uint32_t seen = 0;
    double owed = 0;
    for (const uint64_t end = now + milliseconds * 1000; now < end; now += gap) {
        owed += packetsPerSecond * gap / 1e6;
        const uint32_t packets = uint32_t(owed);
        owed -= packets;
        seen += stream.look(now, packets, packets * bytes) != 0 && stream.runs();
    }
    return seen;
}

- (void)testKnowsAStreamFromManyQuestions
{
    const struct { const char *what; double packets; uint32_t bytes; bool stream; } kinds[] = {
        { "a stream at 1000 Mbit/s", 81'000, 1514, true }, { "a stream of half that", 40'000, 1514, false }, { "one that reads blocks of 32 KB", 41'000, 1514, false }, { "blocks of 64 KB, quick answers", 66'000, 1514, false }, { "acknowledgements of a stream out", 2'400, 66, false },
        { "eight that ask", 31'000, 130, false }, { "one that asks", 3'900, 130, false }, { "a stream at 100 Mbit/s", 8'100, 1514, false }, { "a film", 1'600, 1514, false },
        { "the smallest packets at full speed", 1'488'000, 60, false }, { "short ones at full speed", 800'000, 130, false }, { "nothing", 0, 0, false },
    };
    for (const auto &kind : kinds) {
        for (uint32_t gap : { 50, 200 }) {
            GEM::Stream stream;
            uint64_t now = 123'456'789;
            stream.look(now, 0, 0);
            const uint32_t seen = windowsWithAStream(stream, now, 1000, kind.packets, kind.bytes, gap);
            XCTAssert(kind.stream ? seen >= 98 : seen == 0, @"%s: %u", kind.what, seen);
        }
    }
    // It begins and ends within two windows, does not come and go at a rate in between, and a long silence ends it with the first packet after it
    GEM::Stream stream;
    uint64_t now = 5;
    windowsWithAStream(stream, now, 21, 81'000, 1514);
    XCTAssert(stream.runs());
    XCTAssertGreaterThanOrEqual(windowsWithAStream(stream, now, 200, 66'000, 1514), 19);
    windowsWithAStream(stream, now, 21, 2'000, 1514);
    XCTAssertFalse(stream.runs());
    XCTAssertEqual(windowsWithAStream(stream, now, 200, 66'000, 1514), 0);
    windowsWithAStream(stream, now, 21, 81'000, 1514);
    XCTAssert(stream.runs());
    now += 3'600'000'000;
    XCTAssertEqual(stream.look(now, 1, 1514), 1'000'000, @"no more than a second is counted");
    XCTAssertFalse(stream.runs());
    // Between two windows it says nothing new
    XCTAssertEqual(stream.look(now + 9'999, 800, 1'211'200), 0);
    XCTAssertFalse(stream.runs());
    XCTAssertEqual(stream.look(now + 10'000, 0, 0), 10'000);
    XCTAssert(stream.runs());
    // The ring was full: over at once, and for a second, though as much comes in as before
    XCTAssertEqual(stream.look(now + 10'200, 16, 24'224, 3), 200);
    XCTAssertFalse(stream.runs());
    now += 10'200;
    XCTAssertEqual(windowsWithAStream(stream, now, 990, 81'000, 1514), 0);
    XCTAssertGreaterThan(windowsWithAStream(stream, now, 100, 81'000, 1514), 5);
    XCTAssertEqual(stream.look(now, 0, 0, 1) != 0, true);
    XCTAssertEqual(stream.look(now + 100, 0, 0, 1), 0, @"it had ended already");
}

- (void)testSpacesTheInterrupts
{
    Machine m;
    const struct { uint32_t microseconds, units, gap; } kinds[] = { { 0, 0, 0 }, { 20, 25, 20 }, { 50, 62, 50 }, { 100, 125, 100 }, { 200, 250, 200 }, { 201, 250, 200 }, { ~0u, 250, 200 } };
    for (const auto &kind : kinds) {
        m.gem.setGap(kind.microseconds);
        m.hardware.arrive();                                    // a write is under way until the next read, as on PCIe
        XCTAssertEqual(m.hardware.registers[Chip::kModeration] & 0xff, kind.units, @"at once");
        XCTAssertEqual(m.gem.gap(), kind.gap);
        m.hardware.registers[Chip::kModeration] = 0xff;
        m.gem.stop();
        m.gem.start();
        m.hardware.arrive();
        XCTAssertEqual(m.hardware.registers[Chip::kModeration] & 0xff, kind.units, @"and after each start");
    }
}

- (void)testResetsThePHYAndKnowsIt
{
    uint32_t waited = 0;
    const auto reset = [&waited](Machine &m) {
        return PHY::reset(m.gem, PHY::OwnPin<PinBlock> { { &m.hardware } }, Platform { &m.hardware }, waited);
    };
    Machine works(false);
    XCTAssert(reset(works) == PHY::Reset::done);
    XCTAssertEqual(works.hardware.phy[4], 0x01e1);
    XCTAssertGreaterThanOrEqual(works.hardware.heldFor, 5'000);
    XCTAssertLessThanOrEqual(waited, 1'000, @"no wait that nobody needs");
    XCTAssertEqualObjects(works.violations(), @"");

    // It takes its time: first no answer, then the reset bit. Nothing else is asked of it meanwhile
    for (uint32_t silent : { 0, 30'000 }) {
        for (uint32_t busy : { 0, 100, 400'000 }) {
            Machine slow(false);
            slow.hardware.silentFor = silent;
            slow.hardware.busyFor = busy;
            slow.hardware.resetAt = uint32_t(0) - 1'000'000;            // the last reset is long ago
            XCTAssert(reset(slow) == PHY::Reset::done);
            XCTAssertGreaterThanOrEqual(waited, (silent + busy) / 10 * 9);  // without the time that its own looks take
            XCTAssertLessThanOrEqual(waited, silent + busy + 11'000);
            XCTAssertEqualObjects(slow.violations(), @"");
        }
    }
    Machine never(false);
    never.hardware.silentFor = 2'000'000;
    never.hardware.resetAt = uint32_t(0) - 3'000'000;
    XCTAssert(reset(never) == PHY::Reset::failed);
    XCTAssertGreaterThanOrEqual(waited, 500'000, @"clause 22's half a second");
    XCTAssertLessThan(never.hardware.delayed, 520'000);

    Machine deaf(false);
    deaf.hardware.pinWorks = false;
    XCTAssert(reset(deaf) == PHY::Reset::bySoftware);
    XCTAssertEqual(deaf.hardware.phy[4], 0x01e1);

    Machine stuck(false);
    stuck.hardware.pinWorks = stuck.hardware.resetBitWorks = false;
    XCTAssert(reset(stuck) == PHY::Reset::failed);
    XCTAssertLessThan(stuck.hardware.delayed, 1'000'000);

    Machine held(false);                                // the firmware left it in reset
    held.hardware.held = true;
    XCTAssert(reset(held) == PHY::Reset::unknown);
    uint32_t identifier;
    XCTAssert(PHY::setUp(held.gem, identifier, PHY::Offer::everything()));
    XCTAssertEqual(identifier, 0x600d84a2);
}

- (void)testFollowsTheLink
{
    Machine m;
    const struct { uint16_t auxiliary; PHY::Link link; uint32_t bits; } kinds[] = {
        { 0x8703, { 1000, true, true }, 1 << 13 | 1 << 10 | 2 }, { 0x8700, { 1000, true, false }, 1 << 10 | 2 },
        { 0x8503, { 100, true, true }, 1 << 13 | 3 }, { 0x8300, { 100, false, false }, 1 }, { 0x8201, { 10, true, false }, 2 },
        { 0x8100, { 10, false, false }, 0 },
    };
    for (const auto &kind : kinds) {
        m.hardware.setLink(true, kind.auxiliary);
        PHY::Link link;
        XCTAssert(PHY::readLink(m.gem, link));
        XCTAssert(link == kind.link, @"%04x", kind.auxiliary);
        m.gem.setLink(link);
        m.hardware.arrive();
        XCTAssertEqual(m.hardware.registers[Chip::kConfiguration] & (kind.link.megabits == 1000 ? 0x2402 : 0x2403), kind.bits, @"%04x", kind.auxiliary);
    }
    for (uint16_t nothing : { 0x8000 }) {
        m.hardware.setLink(true, nothing);
        PHY::Link link;
        XCTAssert(PHY::readLink(m.gem, link));
        XCTAssertEqual(link.megabits, 0);
    }
}

- (void)testCableOutAndIn
{
    Machine m;
    PHY::Link link;
    m.hardware.setLink(true, 0x8703);
    XCTAssert(PHY::readLink(m.gem, link));
    XCTAssertEqual(link.megabits, 1000);
    m.hardware.setLink(false, 0x8703);                  // the other register still has the old speed
    XCTAssert(PHY::readLink(m.gem, link));
    XCTAssertEqual(link.megabits, 0);
    m.hardware.setLink(true, 0x8503);
    XCTAssert(PHY::readLink(m.gem, link));              // the first read of the status has the loss, the second the link
    XCTAssertEqual(link.megabits, 100);
    XCTAssertEqualObjects(m.violations(), @"");
}

// MARK: - Memory

- (void)testAddressesStayInTheWindow
{
    const RP1Chip::Window window = { 0x10'0000'0000, 64ull << 30 };     // the one that the base driver opens
    XCTAssertEqual(window.toBus(0x43000000, 0x4000), 0x1043000000);
    XCTAssertEqual(window.toBus(window.size - 1, 1), 0x1fffffffff);
    XCTAssertEqual(window.toBus(window.size - 1, 2), 0);
    XCTAssertEqual(window.toBus(window.size, 1), 0);
    XCTAssertEqual(window.toBus(UINT64_MAX, 2), 0);
    XCTAssertEqual(window.toBus(0x1000, 0), 0);
}

@end
