//
//  I2CModel.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  RP1's I2C controller and what hangs on its bus, for the unit tests: command by command, in the bus's own time. Written from the RP2040 Datasheet, 4.3,
//  and not from the driver. Time passes with each access to a register and while the driver waits.
//

#ifndef I2CModel_hpp
#define I2CModel_hpp

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

struct Device {
    std::vector<uint8_t> memory = std::vector<uint8_t>(256);
    uint8_t pointer = 0;
    int refuseAt = -1;                      // the n-th byte of a write, from 0, gets no answer
    uint64_t stretch = 0;                   // ns, before each byte
    int stretchAt = -1;                     // or only before this byte of a message
    bool first = true;
    std::function<uint8_t(unsigned)> give;  // the n-th byte of a read, instead of the memory's
};

struct Bus {
    static constexpr uint64_t kNever = UINT64_MAX / 2;

    // What the tests set and look at
    std::map<uint32_t, Device> devices;
    uint32_t depth = 32, parameters = 0;
    bool quick = true, flushCounts = true;
    int loseAt = -1;                        // arbitration is lost at this byte on the wire
    uint64_t readCost = 900, writeCost = 100;
    std::string wire;                       // S, address and w or r, bytes, P; a refused one has a !
    uint64_t now = 0;
    unsigned registerReads = 0, lostWrites = 0, sendOver = 0, receiveOver = 0, manualStops = 0, wrongWrites = 0, sleeps = 0, wakes = 0, clears = 0;
    int stuckClocks = 0;                    // a device holds the data line until it has seen so many clocks
    int shifting = -1, shiftBit = 0;        // a device is in the middle of sending this byte, and its next bit is on the line. It goes on with the same byte if it gets an answer
    uint64_t clockHeldUntil = 0;            // a device holds the clock line
    std::function<void()> onSleep, onSend;
    std::function<void(uint32_t)> onRead;   // before the register is read
    bool end = false;

    uint32_t read(uint32_t at)
    {
        if (onRead) { onRead(at); }
        pass(readCost);
        registerReads++;
        switch (at) {
        case 0x04: return target;
        case 0x10: {
            if (received.empty()) { wrongWrites++; return 0; }
            const uint8_t byte = received.front();
            received.pop_front();
            return byte;
        }
        case 0x2c: return events() & mask;
        case 0x34: return events();
        case 0x40: clearAbort(); stopped = staysStopped = false; clears++; return 0;
        case 0x54: clearAbort(); return 0;
        case 0x60: stopped = false; return 0;
        case 0x6c: return enable;
        case 0x70: return (state != idle ? 0x21 : 0) | (sending.empty() ? 4 : 0) | (sending.size() < depth ? 2 : 0) | (!received.empty() ? 8 : 0);
        case 0x74: return static_cast<uint32_t>(sending.size());
        case 0x78: return static_cast<uint32_t>(received.size());
        case 0x80: return source;
        case 0x9c: return (enable & 1) != 0 || state != idle;
        case 0xf4: return parameters;
        case 0xfc: return 0x44570140;
        default: return other[at];
        }
    }

    void write(uint32_t at, uint32_t value)
    {
        pass(writeCost);
        const bool on = (enable & 1) != 0 || state != idle;
        switch (at) {
        case 0x04:
            on ? void(wrongWrites++) : void(target = value & (quick ? 0x10fff : 0xfff));
            break;
        case 0x10:
            if ((enable & 1) == 0 || abortHeld) { lostWrites++; break; }
            if (sending.size() >= depth) { sendOver++; break; }
            sending.push_back(value);
            if (onSend) { onSend(); }
            break;
        case 0x30: mask = value; break;
        case 0x38: receiveLevel = value; break;
        case 0x3c: sendLevel = value; break;
        case 0x6c:
            if ((value & 2) != 0 && (enable & 1) != 0) { abortAsked = true; enable |= 2; }
            enable = (enable & 2) | (value & 1);
            if ((value & 1) == 0) { sending.clear(); received.clear(); source = 0; abortHeld = false; stopped = staysStopped; }
            if (state == idle) { enable &= ~2u; abortAsked = false; }
            break;
        case 0x00: case 0x1c: case 0x20: case 0x7c: case 0xa0:
            on ? void(wrongWrites++) : void(other[at] = value);
            break;
        default: other[at] = value;
        }
        pass(0);
    }

    // MARK: time

    void pass(uint64_t nanoseconds)
    {
        const uint64_t until = now + nanoseconds;
        while (true) {
            begin();
            if (state == idle || state == waiting || due > until) { break; }
            now = std::max(now, due);
            step();
        }
        now = until;
    }

    bool interrupt() const { return (events() & mask) != 0; }
    bool isOff() const { return (enable & 1) == 0 && state == idle; }
    bool isMasked() const { return mask == 0; }
    bool isIdle() const { return state == idle; }
    /// The byte that a read of the data register would give.
    uint8_t front() const { return received.empty() ? 0 : received.front(); }
    /// Arbitration is lost at the n-th byte on the wire from now, from 1.
    void loseSoon(unsigned n) { loseAt = static_cast<int>(wireBytes + n) - 1; }
    /// What another start of the machine, or a stop that somebody else made on the bus, may leave.
    void leave(bool stop) { stopped = stop; staysStopped = stop; }

    /// As the kernel's sleep: until the interrupt or `until`. The interrupt's handler closes the mask.
    void sleep(uint64_t until)
    {
        sleeps++;
        if (onSleep) { onSleep(); }
        while (!interrupt() && now < until && !end) {
            begin();
            const uint64_t next = state == idle || state == waiting ? until : due;
            pass(std::max<uint64_t>(1, std::min(until, std::max(next, now + 1)) - now));
        }
        wakes += interrupt();
        mask = 0;
    }

    // MARK: the lines by hand

    bool data() const { return stuckClocks == 0 && !handData && !(shifting >= 0 && shiftBit < 8 && (shifting >> (7 - shiftBit) & 1) == 0); }
    bool isRefusing() const { return source != 0; }
    bool clock() const { return now >= clockHeldUntil && !handClock && !(state == moving && now < stretchUntil); }
    /// Switched off, and it cannot end what it does, as a device holds the clock line, or did until just now.
    bool cannotEnd() const { return (enable & 1) == 0 && state != idle && now < std::max(clockHeldUntil, stretchUntil) + 200'000; }
    void hold(bool dataLow, bool clockLow)
    {
        if (enable & 1) { wrongWrites++; }
        const bool wasData = data(), wasClock = clock();
        handData = dataLow;
        handClock = clockLow;
        if (!wasClock && clock() && stuckClocks > 0) { stuckClocks--; }
        if (shifting >= 0 && wasClock && !clock()) { shiftBit = shiftBit == 8 ? 0 : shiftBit + 1; }
        if (shifting >= 0 && !wasClock && clock() && shiftBit == 8 && data()) { shifting = -1; }      // no answer: it lets go
        manualStops += wasClock && clock() && !wasData && data();
    }

private:
    enum State { idle, waiting, starting, addressing, moving, stopping } state = idle;

    uint64_t bit() const { return 5 * ((get(0x1c) + (get(0xa0) + 7)) + get(0x20) + 1); }
    uint32_t get(uint32_t at) const { const auto it = other.find(at); return it == other.end() ? 0 : it->second; }

    uint32_t events() const
    {
        return ((enable & 1) != 0 && !received.empty() && received.size() > receiveLevel ? 4 : 0) | (sendOver ? 8 : 0) |
               ((enable & 1) != 0 && sending.size() <= sendLevel ? 16 : 0) | (source != 0 ? 64 : 0) | (stopped ? 512 : 0);
    }

    void clearAbort() { source = 0; abortHeld = false; }

    void begin()
    {
        if (abortAsked && (state == idle || state == waiting)) {
            state == idle ? void(abortDone()) : abort(1 << 16);
            return;
        }
        if (sending.empty() || abortHeld || (enable & 1) == 0) { return; }
        if (state == idle) {
            if (stuckClocks != 0 || shifting >= 0 || now < clockHeldUntil) { return; }      // the bus is not free
            wire += "S";
            state = starting;
            due = now + bit();
        } else if (state == waiting) {
            next();
        }
    }

    void abortDone() { abortAsked = false; enable &= ~2u; }

    void step()
    {
        switch (state) {
        case starting:
            command = sending.front();
            sending.pop_front();
            state = addressing;
            due = now + 9 * bit();
            byte = 0;
            break;
        case addressing: {
            char text[8];
            const uint32_t address = target & 0x7f;
            snprintf(text, sizeof(text), "%02x%c", address, (command & 0x100) ? 'r' : 'w');
            wire += text;
            wireBytes++;
            if (lost()) { return; }
            if (devices.count(address) == 0) { wire += "!"; abort(1 << 0); return; }
            devices[address].first = true;
            if ((target & 0x10800) == 0x10800) { stop(); return; }
            move();
            break;
        }
        case moving: {
            Device &device = devices[target & 0x7f];
            char text[8];
            wireBytes++;
            if (lost()) { return; }
            if (command & 0x100) {
                const uint8_t value = device.give ? device.give(byte) : device.memory[device.pointer++];
                if (received.size() >= depth) { receiveOver++; } else { received.push_back(value); }
                snprintf(text, sizeof(text), " %02x", value);
                wire += text;
            } else {
                snprintf(text, sizeof(text), " %02x", command & 0xff);
                wire += text;
                if (device.refuseAt == static_cast<int>(byte)) { wire += "!"; abort(1 << 3); return; }
                if (device.first) { device.pointer = command & 0xff; device.first = false; } else { device.memory[device.pointer++] = command & 0xff; }
            }
            byte++;
            if (command & 0x200) { stop(); } else { state = waiting; next(); }
            break;
        }
        case stopping:
            wire += "P ";
            stopped = true;
            state = idle;
            if (abortAsked) { abortDone(); }
            break;
        default: break;
        }
    }

    /// The controller holds the clock until there is a command.
    void next()
    {
        if (sending.empty()) { return; }
        const bool restart = (sending.front() & 0x400) != 0 || ((sending.front() ^ command) & 0x100) != 0;
        if (restart) {
            wire += " S";
            state = starting;
            due = now + bit();
            return;
        }
        command = sending.front();
        sending.pop_front();
        move();
    }

    void move()
    {
        const Device &device = devices[target & 0x7f];
        const uint64_t wait = device.stretchAt < 0 || device.stretchAt == static_cast<int>(byte) ? device.stretch : 0;
        state = moving;
        stretchUntil = now + wait;
        due = stretchUntil + 9 * bit();
    }

    bool lost()
    {
        if (static_cast<int>(wireBytes) - 1 != loseAt) { return false; }
        wire += "?";
        abort(1 << 12);
        return true;
    }

    void stop() { state = stopping; due = now + bit(); }

    void abort(uint32_t why)
    {
        source = why | (flushCounts ? static_cast<uint32_t>(sending.size()) << 23 : 0);
        sending.clear();
        received.clear();
        abortHeld = true;
        stop();
    }

    uint32_t enable = 0, target = 0x55, mask = 0, source = 0, sendLevel = 0, receiveLevel = 0, command = 0;
    std::map<uint32_t, uint32_t> other;
    std::deque<uint32_t> sending;
    std::deque<uint8_t> received;
    bool stopped = false, staysStopped = false, abortHeld = false, abortAsked = false, handData = false, handClock = false;
    unsigned byte = 0, wireBytes = 0;
    uint64_t due = 0, stretchUntil = 0;     // the second: a device holds the clock line before its byte
};

#endif /* I2CModel_hpp */
