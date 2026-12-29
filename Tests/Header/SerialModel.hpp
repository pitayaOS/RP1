//
//  SerialModel.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  An ARM PL011 r1p5 with 32 places each way and what is at the other end of its wires, for the unit tests. Written from ARM's Technical Reference Manual, and
//  not from the driver. Time passes with each access to a register and while the test waits. What a real one would lose is lost here too.
//
//  `wrong` counts what a driver must not do: write into a full queue, read an empty one, change the line or the divisors while it is on or sends.
//

#ifndef SerialModel_hpp
#define SerialModel_hpp

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

struct SerialModel {
    static constexpr uint32_t kDepth = 32;
    static constexpr int kBreak = 0x100, kBadStop = 0x200, kBadParity = 0x400;

    // What this one is
    uint32_t clock = 48'000'000;
    bool there = true, gone = false;            // gone: the link is dead, everything reads as ones
    bool linesLoop = true;                      // RTS reaches CTS in loopback
    bool stuck = false;                         // an interrupt that does not end
    bool ctsLocks = false;                      // after CTS was off it does not go on by itself until CTSEN is switched
    int loseSent = 0;                           // so many interrupts for more to send do not come
    uint64_t readCost = 900, writeCost = 100;
    std::function<void()> onRead;
    std::function<void()> heardBreak;           // at its end
    std::function<void(uint32_t)> onWrite;      // before it

    // The other end
    uint32_t peerBaud = 9600, peerFrame = 10;
    uint32_t peerLag = 2;                       // bytes that it still sends when RTS has gone off
    bool peerHeedsRTS = false, peerReady = true;
    std::deque<int> toUs;
    std::vector<uint8_t> fromUs;
    std::vector<uint64_t> times;                // when each of them had come whole
    struct Break { uint64_t from, to; size_t after; };
    std::vector<Break> breaks;
    uint32_t garbled = 0;                       // came in another format than the other end has
    std::function<void(uint8_t)> heard;

    std::vector<std::string> wrong;
    uint64_t now = 0;
    uint32_t lost = 0, registerReads = 0;

    uint32_t read(uint32_t at)
    {
        if (onRead) { onRead(); }
        run(readCost);
        registerReads++;
        if (gone) { return ~0u; }
        if (!there) { return 0; }
        switch (at) {
        case 0x00: {
            if (received.empty()) { complain("a read of an empty queue"); return 0; }
            const uint32_t one = received.front();
            received.pop_front();
            if (received.empty()) { timeoutNoted = false; }
            return one;
        }
        case 0x04: return errors;
        case 0x18:
            return (cts() ? 1u : 0) | (shifting || !sending.empty() ? 1u << 3 : 0) | (received.empty() ? 1u << 4 : 0) | (sending.size() >= places() ? 1u << 5 : 0)
                | (received.size() >= places() ? 1u << 6 : 0) | (sending.empty() ? 1u << 7 : 0);
        case 0x24: return whole;
        case 0x28: return part;
        case 0x2c: return line;
        case 0x30: return control;
        case 0x34: return levels;
        case 0x38: return mask;
        case 0x3c: return raw();
        case 0x40: return raw() & mask;
        case 0x48: return dma;
        default: complain("a read of a register that cannot be read"); return 0;
        }
    }

    void write(uint32_t at, uint32_t value)
    {
        if (onWrite) { onWrite(at); }
        store(at, value);
    }

    void store(uint32_t at, uint32_t value)
    {
        run(writeCost);
        if (gone || !there) { return; }
        switch (at) {
        case 0x00:
            if (sending.size() >= places()) { complain("a write into a full queue"); return; }
            if (!(control & 1) || !(control & 1 << 8)) { complain("a write while it is off"); }
            sending.push_back(static_cast<uint8_t>(value));
            if (sending.size() > sendLevel()) { sentNoted = false; }
            begin();
            break;
        case 0x04: errors = 0; break;
        case 0x24: isOff("the divisor"); whole = value & 0xffff; break;
        case 0x28: isOff("the fraction"); part = value & 63; break;
        case 0x2c:
            if ((value ^ line) & ~1u) { isOff("the line"); }
            if ((value ^ line) & 1) { setBreak(value & 1); }
            if (!(value & 1 << 4)) { sending.clear(); received.clear(); timeoutNoted = false; }
            line = value & 0xff;
            divisor = whole * 64 + part;
            break;
        case 0x30: {
            if ((control & 1 << 15) && !(value & 1 << 15)) { locked = false; }
            control = value;
            begin();
            break;
        }
        case 0x34:
            levels = value & 63;
            break;
        case 0x38: mask = value & 0x7ff; break;
        case 0x44:
            if (value & 1 << 5) { sentNoted = false; }
            if (value & 1 << 6) { timeoutNoted = false; }
            break;
        case 0x48: dma = value; break;
        default: complain("a write to a register that cannot be written");
        }
    }

    bool interrupt() const { return stuck ? mask != 0 : !gone && there && (raw() & mask) != 0; }
    bool rts() const
    {
        const bool on = (control & 1 << 11) != 0 && !(control & 1 << 7);
        return control & 1 << 14 ? on && received.size() < receiveLevel() : on;
    }
    bool dtr() const { return (control & 1 << 10) != 0 && !(control & 1 << 7); }
    bool isOn() const { return control & 1; }
    uint32_t masks() const { return mask; }
    uint32_t baud() const { return divisor ? static_cast<uint32_t>((4ull * clock + divisor / 2) / divisor) : 0; }
    uint32_t frame() const { return 1 + 5 + (line >> 5 & 3) + (line >> 1 & 1) + (line & 8 ? 2 : 1); }
    uint32_t lineControl() const { return line; }
    size_t inside() const { return received.size(); }
    uint32_t front() const { return received.empty() ? 0 : received.front(); }
    bool loops() const { return control & 1 << 7; }
    /// Something will happen by itself.
    bool busy() const { return !quiet() || peerSending || !toUs.empty() || !received.empty() || interrupt(); }
    bool quiet() const { return sending.empty() && !shifting; }
    bool breaking() const { return line & 1; }

    /// As a firmware or somebody else may leave it
    void leaveBehind()
    {
        control = 0xc301; line = 0x70; whole = 3; part = 9; divisor = 201; mask = 0x7f0;
        sending = { 1, 2, 3 }; received = { 7, 8 };
        begin();
    }

    void run(uint64_t nanoseconds)
    {
        const uint64_t end = now + nanoseconds;
        for (;;) {
            begin();
            const uint64_t next = nextEvent();
            if (next > end) { break; }
            now = next > now ? next : now;
            happen();
        }
        now = end;
    }

private:
    static constexpr uint64_t kNever = UINT64_MAX / 2;

    uint32_t whole = 0, part = 0, divisor = 0, line = 0, control = 0x300, levels = 0x12, mask = 0, dma = 0, errors = 0;
    std::deque<uint32_t> received;
    std::deque<uint8_t> sending;
    bool shifting = false, looped = false, sentNoted = false, timeoutNoted = false, overran = false, locked = false;
    uint8_t shift = 0;
    uint64_t shiftEnds = 0, lastCame = 0, breakFrom = 0;
    bool peerSending = false;
    int peerByte = 0;
    uint64_t peerEnds = 0;
    uint32_t peerAfter = 0;

    uint32_t places() const { return line & 1 << 4 ? kDepth : 1; }
    static uint32_t level(uint32_t code) { constexpr uint32_t of[] = { 4, 8, 16, 24, 28, 28, 28, 28 }; return of[code & 7]; }
    uint32_t sendLevel() const { return line & 1 << 4 ? level(levels) : 0; }
    uint32_t receiveLevel() const { return line & 1 << 4 ? level(levels >> 3) : 1; }
    uint64_t bit() const { return 250'000'000ull * divisor / clock; }
    uint64_t ourFrame() const { return 250'000'000ull * divisor * frame() / clock; }
    uint64_t peersFrame() const { return 1'000'000'000ull * peerFrame / peerBaud; }
    bool cts() const { return control & 1 << 7 ? linesLoop && (control & 1 << 11) : peerReady; }
    uint32_t raw() const { return (received.size() >= receiveLevel() ? 1u << 4 : 0) | (sentNoted ? 1u << 5 : 0) | (timeoutNoted ? 1u << 6 : 0); }
    void complain(const char *what) { if (wrong.size() < 20) { wrong.push_back(what); } }
    void isOff(const char *what)
    {
        if (control & 1) { complain((std::string(what) + " changes while it is on").c_str()); }
        else if (shifting) { complain((std::string(what) + " changes while a byte is leaving").c_str()); }
    }

    void setBreak(bool on)
    {
        if (on) { breakFrom = now; return; }
        breaks.push_back({ breakFrom, now, fromUs.size() });
        if (heardBreak) { heardBreak(); }
    }

    void begin()
    {
        if (ctsLocks && !cts() && (control & 1 << 15) && !sending.empty()) { locked = true; }
        if (!shifting && !sending.empty() && (control & 1) && (control & 1 << 8) && divisor && (!(control & 1 << 15) || (cts() && !locked))) {
            if (breaking()) { complain("a byte during a break"); }
            shift = sending.front();
            sending.pop_front();
            shifting = true;
            looped = control & 1 << 7;
            shiftEnds = now + ourFrame();
            if (sending.size() == sendLevel()) {
                if (loseSent > 0) { loseSent--; } else { sentNoted = true; }
            }
        }
        if (!peerSending && !toUs.empty()) {
            const bool may = !peerHeedsRTS || rts();
            peerAfter = may ? 0 : peerAfter + 1;
            if (may || peerAfter <= peerLag) {
                peerByte = toUs.front();
                toUs.pop_front();
                peerSending = true;
                peerEnds = now + peersFrame();
            } else {
                peerAfter = peerLag;
            }
        }
    }

    uint64_t nextEvent() const
    {
        uint64_t next = kNever;
        if (shifting) { next = shiftEnds; }
        if (peerSending && peerEnds < next) { next = peerEnds; }
        if (!received.empty() && !timeoutNoted && divisor && lastCame + 32 * bit() < next && lastCame + 32 * bit() >= now) { next = lastCame + 32 * bit(); }
        return next;
    }

    void happen()
    {
        if (shifting && now >= shiftEnds) {
            shifting = false;
            if (looped) {
                come(shift);
            } else {
                const uint32_t want = peerBaud, got = baud();
                if (frame() != peerFrame || (got > want ? got - want : want - got) * 40ull > want) { garbled++; }
                fromUs.push_back(shift);
                times.push_back(now);
                if (heard) { heard(shift); }
            }
        }
        if (peerSending && now >= peerEnds) {
            peerSending = false;
            if (!(control & 1 << 7)) { come(peerByte); }
        }
        if (!received.empty() && divisor && now >= lastCame + 32 * bit()) { timeoutNoted = true; }
    }

    void come(int byte)
    {
        if (!(control & 1) || !(control & 1 << 9)) { return; }
        lastCame = now;
        if (received.size() >= places()) { overran = true; errors |= 8; lost++; return; }
        uint32_t one = byte & 0xff;
        if (byte & kBreak) { one = 1 << 10 | 1 << 8; }
        if (byte & kBadStop) { one |= 1 << 8; }
        if (byte & kBadParity) { one |= 1 << 9; }
        if (overran) { one |= 1 << 11; overran = false; }
        received.push_back(one);
    }
};

#endif /* SerialModel_hpp */
