// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <map>
#include <string>
#include <utility>
#include <vector>

// An xHCI controller, with or without a DWC3's own registers, that follows the documents named in Documents/RP1XHCI.md, "Sources".
// It knows nothing of USBController.hpp. Every breach of a rule goes into `breaches`.
namespace Model {

constexpr uint32_t kNever = 0xffffffff;

enum class State {
    Running, HaltedWithOldValues, NotReady, InReset, InternalError, SystemError, SaveError, Saving, Halting, PortInReset
};

struct Setup {
    uint32_t window = 0x100000;
    uint8_t op = 0x20;
    uint16_t version = 0x0110;
    uint8_t slots = 64;
    uint16_t interrupters = 4;
    uint8_t ports = 3;
    uint32_t runtime = 0x460;      // behind the last port, which ends at 0x450
    uint32_t doorbells = 0x500;
    uint32_t pageSize = 1;
    bool wide = true;

    uint32_t listAt = 0x8a0;
    std::vector<std::pair<uint32_t, uint32_t>> list;   // filled by standardList()
    uint32_t legacyAt = 0;
    std::vector<uint32_t> usb2Ports;

    bool dwc3 = true;
    uint32_t core = 0x5533330b;
    bool resetClearsChip = false;
    uint32_t modeFound = 1;
    uint32_t modeAfterClear = 1;
    uint32_t coreReadyTime = 3000;  // how long the controller is not ready after a reset of the core
    // The host side in another mode than host: 1 never halted, 2 never ready, 3 gives ones, 4 "run" set and not halted,
    // 5 the reset's bit set. No document says how it looks.
    int unlessHost = 0;
    uint32_t modeReadyTime = 0;     // how long the controller is not ready after its mode was changed
    bool coreHeld = false;          // found in its soft reset
    bool heldLooksReady = false;    // and the status does not show it
    bool boardValues = false;       // the chip's settings as read on a board
    uint32_t stubborn = 0;          // a chip register that does not take writes
    uint32_t thresholdFound = 0;
    uint32_t burstsFound = 0xe;     // GSBUSCFG0, and what a reset that clears it leaves there: 0 in UG1087, 1 in AM012
    uint32_t burstsAfterClear = 0xe;

    State state = State::Running;
    bool firmwareOwns = false;
    bool semaphoreStays = true;     // false: the system's bit does not stay set
    uint32_t haltTime = 16000;
    uint32_t resetTime = 30000;
    uint32_t firstTime = 20000;     // how long the state found at the start lasts, if it ends by itself
    uint32_t ownerTime = 300000;
    uint32_t releaseReset = 0;      // a reset that the firmware starts when it lets go
    bool onesInReset = false;
    bool allOnesInReset = false;    // the capability registers too
    uint32_t errorAfterReset = 0;   // status bits that are there again
    std::map<uint32_t, uint32_t> afterReset;   // operational and runtime registers that a reset leaves at another value
    uint32_t haltAfterReset = 0;    // how long the controller is not halted after a reset
    bool indexRuns = false;         // the microframe index goes on while the controller is halted
    uint32_t chipOnes = 0;          // a chip register that always reads ones
    uint32_t plugAtCall = kNever;
    bool reservedNoise = true;

    bool mustBeHost = true;         // what missing() asks for: the tree says so
    bool lateWrites = true;
    uint32_t overshoot = 0;         // microseconds that each wait lasts longer
    uint32_t dieAt = kNever;        // number of the first access that finds a dead link
    uint32_t dieFor = kNever;       // for how many accesses
    uint32_t sleepAt = kNever;      // number of the call before which the thread sleeps
    uint64_t sleepFor = 0;

    void standardList(bool legacy) {
        list.clear();
        legacyAt = legacy ? listAt : 0;
        uint32_t at = listAt;
        auto put = [&](std::vector<uint32_t> words, bool last) {
            const uint32_t size = 0x20;
            for (uint32_t i = 0; i < words.size(); ++i)
                list.push_back({at + 4 * i, i == 0 ? words[0] | (last ? 0 : (size / 4) << 8) : words[i]});
            at += size;
        };
        if (legacy)
            put({0x00000001, 0x00002000}, false);
        put({0x02000002, 0x20425355, 0x00000201, 0}, false);
        put({0x03000002, 0x20425355, 0x00000103, 0}, false);
        put({0x000000c0}, true);
        usb2Ports = {1, 2};
    }
    Setup() { standardList(false); }
};

class Controller {
public:
    explicit Controller(const Setup& setup) : s(setup) { begin(); }

    // What the driver's part sees.
    uint32_t read32(uint32_t at) {
        call();
        ++now;
        arrive();
        const bool dead = access();
        if (at % 4 != 0 || uint64_t{at} + 4 > s.window)
            breach("read outside the window or not aligned", at);
        advance();
        if (dead || uint64_t{at} + 4 > s.window || at % 4 != 0)
            return 0xffffffff;
        return look(at);
    }
    void write32(uint32_t at, uint32_t value) {
        call();
        if (access()) {
            writeLost = true;
            return;
        }
        if (at % 4 != 0 || uint64_t{at} + 4 > s.window)
            breach("write outside the window or not aligned", at);
        send({at, value, false});
    }
    void write8(uint32_t at, uint8_t value) {
        call();
        if (access())
            return;
        send({at, value, true});
    }
    uint64_t microseconds() {
        call();
        return now;
    }
    void waitMicroseconds(uint32_t time) {
        call();
        ++waits;
        now += time + s.overshoot;
    }

    // What the tests see.
    std::vector<std::string> breaches;
    uint64_t now = 1000;
    uint32_t accesses = 0, calls = 0, waits = 0, bytesWritten = 0;
    bool died = false, writeLost = false;

    std::map<uint32_t, uint32_t> op, run, chip;
    bool halted = true, notReady = false, inReset = false;
    uint32_t errors = 0;
    uint32_t portStatus[256] = {};
    uint32_t legacy = 0;

    void settle() {
        arrive();
        advance();
    }
    bool running() const { return !halted; }
    bool coreCleared() const { return coreWasReset && s.stubborn != 0xc110; }
    uint32_t chipNow(uint32_t at) {
        if (s.chipOnes != 0 && at == s.chipOnes) return 0xffffffff;
        return chip.count(at) != 0 ? chip[at] : 0;
    }

    // What "right" claims, looked up behind its back. Empty: all holds.
    std::string missing() {
        settle();
        if (!halted) return "it runs";
        if (notReady) return "not ready";
        if (inReset) return "in reset";
        if (coreInReset) return "the core is in reset";
        if (s.dwc3 && s.mustBeHost && mode() != 1) return "the core is no host";
        if (hostResetMissing && !died) return "no host reset after the mode was changed";
        return "";
    }

    // The operational and runtime registers that are not at their default, each with its reading and its default.
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> surprising() {
        settle();
        std::map<uint32_t, std::pair<uint32_t, uint32_t>> all;
        auto compare = [&](uint32_t at, uint32_t mask, uint32_t normal, uint32_t shown) {
            const uint32_t value = look(at);
            if ((value & mask) != normal) all[at] = {value, shown};
        };
        auto address = [&](uint32_t at, uint32_t mask) {
            compare(at, mask, 0, 0);
            if (s.wide) compare(at + 4, 0xffffffff, 0, 0);
        };
        compare(s.op, 0x1ef8f, 0, 0);
        compare(s.op + 4u, 8, 0, 1);
        compare(s.op + 0x14u, 0xffff, 0, 0);
        compare(s.op + 0x18u, 0xf, 0, 0);
        address(s.op + 0x30u, 0xffffffc0);
        compare(s.op + 0x38u, 0x3ff, 0, 0);
        for (uint32_t i = 0; i < s.interrupters; ++i) {
            const uint32_t set = s.runtime + 0x20 + 0x20 * i;
            compare(set, 3, 0, 0);
            compare(set + 4, 0xffff, 4000, 4000);
            compare(set + 8, 0xffff, 0, 0);
            address(set + 0x10, 0xffffffc0);
            address(set + 0x18, 0xffffffff);
        }
        return all;
    }

    // The class driver's own reset, then its values. All of it by the rules, so nothing is checked here.
    void classDriverResets(bool andRuns) {
        settle();
        defaults();
        op[0x14] = 2;
        op[0x30] = 0x12340000;
        op[0x34] = 1;
        op[0x38] = 64;
        ring = 0x45670040;
        run[0x20] = 2;
        run[0x24] = 160;
        run[0x28] = 1;
        run[0x30] = 0x5550000;
        run[0x38] = 0x5560000;
        op[0] = andRuns ? 0xd : 0;
        halted = !andRuns;
        classDriver = true;
    }
    std::vector<uint32_t> classDriverValues() {
        settle();
        std::vector<uint32_t> all;
        for (auto& [at, value] : op) all.push_back(value);
        for (auto& [at, value] : run) all.push_back(value);
        all.push_back(status);
        all.push_back(ring);
        return all;
    }
    // UG1087 GCTL: a core reset clears all but these.
    void clearCore() {
        const auto before = chip;
        if (beforeCoreReset.empty())
            beforeCoreReset = chip;
        chipDefaults();
        for (uint32_t at : {0xc110u, 0xc12cu, 0xc200u, 0xc2c0u})
            chip[at] = before.at(at);
        opDefaults();
        halted = true;
        halting = false;
    }
    void startReset(uint32_t time) {
        inReset = true;
        resetEnds = later(time);
    }

private:
    struct Write {
        uint32_t at;
        uint32_t value;
        bool byte;
    };

    const Setup s;
    std::vector<Write> posted;
    bool coreInReset = false, coreWasReset = false, hostWasReset = false, hostResetMissing = false;
    std::map<uint32_t, uint32_t> beforeCoreReset;
    uint64_t coreResetAt = 0;
    uint32_t mode() { return chip[0xc110] >> 12 & 3; }
    int wrongMode() { return s.dwc3 && mode() != 1 ? s.unlessHost : 0; }
    uint32_t status = 0;            // event interrupt and port change only
    uint32_t ring = 0;
    bool classDriver = false;
    uint64_t askedAt = 0, haltEnds = 0, resetEnds = 0, readyAt = 0, ownerEnds = 0, saveEnds = 0, portEnds = 0;
    bool halting = false, owned = false, releasing = false, resettingPort = false;

    static constexpr uint32_t kSaving = 1u << 8, kInternal = 1u << 12, kSystem = 1u << 2, kSaveFault = 1u << 10;

    uint64_t later(uint32_t time) const { return time == kNever ? UINT64_MAX : now + time; }

    void begin() {
        chipDefaults();
        chip[0xc110] = 0x00690004u | s.modeFound << 12;
        chip[0xc104] = 0x00001300;
        chip[0xc108] = s.thresholdFound | (s.reservedNoise ? 0x5800 : 0);
        chip[0xc11c] = 0x00000109;
        chip[0xc12c] = 0x02004010;
        chip[0xc200] = 0x40102400;
        chip[0xc2c0] = 0x010e0002;
        chip[0xc630] = 0x0a87f0a0;
        if (s.boardValues)
            chip = {{0xc100, 0x0000000e}, {0xc104, 0x00000300}, {0xc108, 0x24080000}, {0xc10c, 0x24400000},
                    {0xc110, 0x61a80004u | s.modeFound << 12}, {0xc11c, 0x0007998a}, {0xc12c, 0x05030010},
                    {0xc200, 0x40102540}, {0xc2c0, 0x110e0002}, {0xc630, 0x00000020}};
        chip[0xc100] = s.burstsFound;
        if (s.coreHeld) {
            chip[0xc110] |= 1u << 11;
            coreInReset = true;
        }
        for (const auto& [at, word] : s.list)
            listWords[at] = word;
        if (s.legacyAt != 0) {
            legacy = listWords[s.legacyAt] | (s.reservedNoise && s.semaphoreStays ? 0x82040000 : 0);
            if (s.firmwareOwns)
                legacy |= 1u << 16;
            owned = s.firmwareOwns;
        }
        opDefaults();
        if (s.state != State::NotReady) {
            op[0x14] = 2;
            op[0x30] = 0xdead0040 & ~0x3fu;
            op[0x38] = 32;
            run[0] = 0x123;
            for (uint32_t i = 0; i < s.interrupters; ++i) {
                run[0x20 + 0x20 * i] = 3;
                run[0x24 + 0x20 * i] = 160;
                run[0x28 + 0x20 * i] = 1;
                run[0x30 + 0x20 * i] = 0xbeef0000;
                run[0x38 + 0x20 * i] = 0xbeef1008;
            }
            ring = 0xcafe0040;
        }
        status = 0x18;
        switch (s.state) {
        case State::PortInReset:
            portStatus[s.usb2Ports.empty() ? 1 : s.usb2Ports.back()] |= 1u << 4;   // the last one of the list
            resettingPort = true;
            portEnds = later(s.firstTime);
            [[fallthrough]];
        case State::Running:
            op[0] = 0xd;
            halted = false;
            break;
        case State::HaltedWithOldValues: op[0] = 0xc; break;
        case State::NotReady:
            notReady = true;
            readyAt = later(s.firstTime);
            break;
        case State::InReset: startReset(s.firstTime); break;
        case State::InternalError: errors = kInternal; break;
        case State::SystemError: errors = kSystem; break;
        case State::SaveError: errors = kSaveFault; break;
        case State::Saving:
            errors = kSaving;
            saveEnds = later(s.firstTime);
            break;
        case State::Halting:
            halted = false;
            halting = true;
            haltEnds = later(s.haltTime);
            break;
        }
    }

    void chipDefaults() {
        chip[0xc100] = s.burstsAfterClear;
        chip[0xc104] = 0x00000300;
        chip[0xc108] = 0;
        chip[0xc10c] = 0x00400000;
        chip[0xc110] = 0x30c10004u | s.modeAfterClear << 12;
        chip[0xc11c] = 0;
        chip[0xc12c] = 0x02004000;
        chip[0xc200] = 0x00002400;
        chip[0xc2c0] = 0x010c0002;
        chip[0xc630] = 0;
    }

    void opDefaults() {
        op = {{0, 0}, {0x14, 0}, {0x30, 0}, {0x34, 0}, {0x38, 0}};
        run.clear();
        run[0] = 0;
        for (uint32_t i = 0; i < s.interrupters; ++i)
            for (uint32_t j = 0; j < 0x20; j += 4)
                run[0x20 + 0x20 * i + j] = j == 4 ? 4000 : 0;
        ring = 0;
        status = 0;
        for (uint32_t& port : portStatus)
            port = 0x2a0;
    }

    void defaults() {
        opDefaults();
        for (const auto& [at, value] : s.afterReset)
            (at >= s.runtime ? run[at - s.runtime] : op[at - s.op]) = value;
        halting = s.haltAfterReset != 0;
        halted = !halting;
        haltEnds = later(s.haltAfterReset);
        resettingPort = false;
        errors = s.errorAfterReset;
        if (s.resetClearsChip)
            chipDefaults();
    }

    void breach(const char* what, uint32_t at) {
        char number[16];
        snprintf(number, sizeof number, " at %x", at);
        breaches.push_back(what + std::string(number));
    }

    void call() {
        if (calls == s.sleepAt)
            now += s.sleepFor;
        if (calls == s.plugAtCall && !inReset) {
            portStatus[1] |= 1u | 1u << 17;
            status |= 1u << 4;
        }
        ++calls;
    }

    bool access() {
        const bool dead = accesses >= s.dieAt && accesses - s.dieAt < s.dieFor;
        ++accesses;
        died |= dead;
        return dead;
    }

    void send(Write write) {
        posted.push_back(write);
        if (!s.lateWrites)
            arrive();
    }
    void arrive() {
        for (const Write& write : std::exchange(posted, {})) {
            advance();
            if (write.byte)
                takeByte(write.at, static_cast<uint8_t>(write.value));
            else
                take(write.at, write.value);
        }
    }

    void advance() {
        if (inReset && now >= resetEnds) {
            inReset = false;
            defaults();
        }
        if (halting && now >= haltEnds) {
            halting = false;
            halted = true;
        }
        if (notReady && now >= readyAt)
            notReady = false;
        if ((errors & kSaving) != 0 && now >= saveEnds)
            errors &= ~kSaving;
        if (resettingPort && now >= portEnds) {
            resettingPort = false;
            for (uint32_t& port : portStatus)
                port &= ~(1u << 4);
        }
        if (releasing && now >= ownerEnds) {
            releasing = owned = false;
            legacy &= ~(1u << 16);
            if (s.releaseReset != 0)
                startReset(s.releaseReset);
        }
    }

    uint32_t noise(uint32_t bits) const { return s.reservedNoise ? bits : 0; }
    bool isChip(uint32_t at) const { return at >= 0xc100 && at < 0xd000; }
    uint32_t runtimeEnd() const { return s.runtime + 0x20 + 0x20 * s.interrupters; }

    uint32_t look(uint32_t at) {
        if (inReset && (s.allOnesInReset || (s.onesInReset && at >= s.op)))
            return 0xffffffff;
        if (wrongMode() == 3 && at >= s.op && at < s.runtime)
            return 0xffffffff;
        if (at < 0x20) {
            switch (at) {
            case 0x00: return uint32_t{s.version} << 16 | s.op;
            case 0x04: return uint32_t{s.ports} << 24 | noise(0xa80000) | uint32_t{s.interrupters} << 8 | s.slots;
            case 0x10: return s.listAt / 4 << 16 | 0xfe4 | (s.wide ? 1 : 0);
            case 0x14: return s.doorbells | noise(1);
            case 0x18: return s.runtime | noise(0x11);
            default: return 0;
            }
        }
        if (s.legacyAt != 0 && at == s.legacyAt)
            return legacy;
        if (listWords.count(at) != 0)
            return listWords[at];
        if (isChip(at)) {
            if (!s.dwc3)
                breach("a chip register read where there is none", at);
            return at == 0xc120 ? s.core : chipNow(at);
        }
        if (at >= s.runtime && at < runtimeEnd())
            return lookRuntime(at - s.runtime);
        if (at >= s.op + 0x400u && at < s.op + 0x400u + 0x10u * s.ports)
            return portStatus[(at - s.op - 0x400) / 0x10 + 1];
        switch (at - s.op) {
        case 0x00: return op[0] | (wrongMode() == 4 ? 1 : 0) | (inReset || wrongMode() == 5 ? 2 : 0) | noise(0x00041050);
        case 0x04:
            return status | errors | (halted && wrongMode() != 1 && wrongMode() != 4 ? 1 : 0) |
                (notReady || wrongMode() == 2 || (coreInReset && !s.heldLooksReady) ? 1u << 11 : 0) | noise(0x000140a2);
        case 0x08: return s.pageSize | noise(0x00050000);
        case 0x14: return op[0x14] | noise(0x00070000);
        case 0x18: return ((op[0] & 1) != 0 && ring != 0 ? 8 : 0) | (op.count(0x18) != 0 ? op[0x18] : 0) | noise(0x30);
        case 0x1c: return 0;
        case 0x30: return op[0x30] | noise(0x15);
        case 0x34: return s.wide ? op[0x34] : noise(0x5a5a0000);
        case 0x38: return op[0x38] | noise(0x00004400);
        default: breach("a read of a register that no document names", at); return 0;
        }
    }

    uint32_t runtimeNoise(uint32_t at) const {
        if (at == 0) return noise(0x00300000);
        switch (at % 0x20) {
        case 0x00: return noise(0x40);
        case 0x04: return noise(0x01230000);   // the counter, undefined
        case 0x08: return noise(0x00020000);
        case 0x10: return noise(0x2a);
        case 0x14:
        case 0x1c: return s.wide ? 0 : noise(0x5a5a0000);
        default: return 0;
        }
    }
    uint32_t lookRuntime(uint32_t at) {
        if (at == 0) {
            breach("the microframe index was read", at);
            return !halted || s.indexRuns ? static_cast<uint32_t>(now / 125 & 0x3fff) : run[0];
        }
        return (at % 0x20 == 4 ? run[at] & 0xffff : run[at]) | runtimeNoise(at);
    }

    void preserved(uint32_t at, uint32_t value, uint32_t mask, uint32_t was) {
        if ((value & mask) != (was & mask))
            breach("a preserved bit was changed", at);
    }

    void take(uint32_t at, uint32_t value) {
        // Whoever has asked and waited the second that xHCI 4.22.1 names may go on.
        if (owned && !(releasing && now >= askedAt + 1000000))
            breach("a write while the firmware owns the controller", at);
        if (isChip(at)) {
            takeChip(at, value);
            return;
        }
        if (classDriver)
            breach("a write into the class driver's registers", at);
        if (inReset)
            breach("a write during a reset", at);
        if (at < 0x20 || listWords.count(at) != 0) {
            breach("a write to a read-only register or a whole write over the semaphores", at);
            return;
        }
        if (at == s.op + 4u) {
            if ((value & ~0x41cu) != 0)
                breach("a reserved status bit was not written as zero", at);
            status &= ~(value & 0x18);
            errors &= ~(value & 0x404);
            return;
        }
        if (notReady || (coreInReset && !s.heldLooksReady) || wrongMode() == 2 || wrongMode() == 3 || wrongMode() == 5)
            breach("a write while not ready", at);
        if (at == s.op) {
            takeCommand(value);
            return;
        }
        if (at >= s.runtime && at < runtimeEnd()) {
            const uint32_t place = at - s.runtime;
            if (place % 0x20 == 0) preserved(at, value, ~3u, runtimeNoise(place));
            if (place % 0x20 == 8) preserved(at, value, 0xffff0000, runtimeNoise(place));
            if (place % 0x20 == 0x10) preserved(at, value, 0x3f, runtimeNoise(place));
            run[place] = value;
            return;
        }
        if (at >= s.op + 0x400u && at < s.op + 0x400u + 0x10u * s.ports) {
            if (halted)
                breach("a port was written while halted", at);
            return;
        }
        switch (at - s.op) {
        case 0x14: preserved(at, value, 0xffff0000, noise(0x00070000)); op[0x14] = value & 0xffff; break;
        case 0x18: preserved(at, value, 0x30, noise(0x30)); ring = value & ~0x3fu; break;
        case 0x1c: break;
        case 0x30: if ((value & 0x3f) != 0) breach("a reserved bit was not zero", at); op[0x30] = value; break;
        case 0x34: op[0x34] = value; break;
        case 0x38: preserved(at, value, 0xfffffc00, noise(0x00004400)); op[0x38] = value & 0x3ff; break;
        default: breach("a write to a register that no document names", at);
        }
    }

    void takeCommand(uint32_t value) {
        preserved(s.op, value, ~0x1ef8fu, noise(0x00041050));
        if ((value & 1) != 0 && (op[0] & 1) == 0)
            breach("run was set", s.op);
        if ((value & 0x380) != 0)
            breach("a light reset, a save or a restore was started", s.op);
        if ((value & 2) != 0) {
            if (!halted || (op[0] & 1) != 0 || (value & 1) != 0)
                breach("a reset while running", s.op);
            op[0] = value & 0x1ec0c;
            startReset(s.resetTime);
            hostWasReset = true;
            hostResetMissing = false;
            return;
        }
        if ((op[0] & 1) != 0 && (value & 1) == 0) {
            if (resettingPort)
                breach("run was cleared while a USB 2 port was in reset", s.op);
            halting = true;
            haltEnds = later(s.haltTime);
        }
        op[0] = value & 0x1ec0d;
    }

    void takeChip(uint32_t at, uint32_t value) {
        if (!s.dwc3 || s.core >> 16 != 0x5533)
            breach("a chip register written on a core that is no DWC3", at);
        // The mode may be set while not ready, but not while the host runs or is in reset.
        // If the write that clears "run" was lost on a link that flickers, the host side looks like one that means nothing.
        if ((inReset || !halted || (notReady && at != 0xc110)) && !(writeLost && at == 0xc110 && mode() != 1))
            breach("a chip register written while the controller was not halted and ready", at);
        if (at == 0xc120)
            breach("the identification was written", at);
        // What our reset of the core has cleared may be put back as it was.
        const auto lost = beforeCoreReset.find(at);
        const bool back = lost != beforeCoreReset.end() && value == (at == 0xc108 ? lost->second & ~0x7800u : lost->second);
        if (at == 0xc100 && !back) preserved(at, value, 0xffffff00, chipNow(at));
        if (at == 0xc104 && !back) preserved(at, value, 0xffffe0ff, chipNow(at));
        if (at == 0xc11c && !back) preserved(at, value, 0xc0007a00, chipNow(at));
        if (at == 0xc108 && !back) {
            const uint32_t packets = value >> 24 & 0xf, burst = value >> 16 & 0xff;
            if ((value & 0x7800) != 0)
                breach("bits 14 to 11 are to be written as zero", at);
            if ((value & 1u << 29) != 0 && (packets == 0 || burst == 0 || burst > 16 || packets > burst))
                breach("a threshold that the document does not allow", at);
        }
        if (at == 0xc110 && !takeControl(value))
            return;
        if (at == 0xc2c0 && (value & 0x80800000) != 0)
            breach("a PHY reset or a receiver detection was started", at);
        if (at != s.stubborn)
            chip[at] = value;
    }

    // The order of UG1087 GCTL from device to host: core reset, mode, host reset.
    bool takeControl(uint32_t value) {
        const uint32_t next = value >> 12 & 3, was = mode();
        const bool resets = (value & 1u << 11) != 0;
        preserved(0xc110, value, ~0x3800u, chip[0xc110]);
        if (resets && (was == 1 || was == 3 || next != was || hostWasReset))
            breach("a core reset at the wrong moment", 0xc110);
        if (next != was && next != 1)
            breach("a mode that nobody asked for", 0xc110);
        if (next != was && (was == 0 || was == 2) && !coreWasReset && !hostWasReset && !died)
            breach("from device to host without a core reset", 0xc110);
        if (!resets && coreInReset && coreWasReset && now < coreResetAt + 1000)
            breach("the core reset was held for less than the header says", 0xc110);
        if (coreInReset && next != was && (was == 0 || was == 2) && !writeLost)
            breach("the mode was set before the core reset had ended", 0xc110);
        if (resets && !coreWasReset)
            coreResetAt = now;
        coreWasReset |= resets;
        if (s.stubborn == 0xc110)
            return false;
        if (resets && !coreInReset) {
            clearCore();
            notReady = true;
            readyAt = UINT64_MAX;
        }
        if (!resets && coreInReset)
            notReady = true, readyAt = later(s.coreReadyTime);
        coreInReset = resets;
        if (next != was && s.modeReadyTime != 0 && !(notReady && readyAt > later(s.modeReadyTime)))
            notReady = true, readyAt = later(s.modeReadyTime);
        if (next != was && !hostWasReset)
            hostResetMissing = true;
        return true;
    }

    void takeByte(uint32_t at, uint8_t value) {
        if (s.legacyAt == 0 || at != s.legacyAt + 3) {
            breach("a byte written that is not the system's semaphore", at);
            return;
        }
        if ((value & 0xfe) != (legacy >> 24 & 0xfe))
            breach("a preserved bit was changed", at);
        ++bytesWritten;
        legacy = (legacy & 0x00ffffff) | (s.semaphoreStays ? uint32_t{value} : value & 0xfeu) << 24;
        if (owned && !releasing && (value & 1) != 0) {
            releasing = true;
            askedAt = now;
            ownerEnds = later(s.ownerTime);
        }
    }

    std::map<uint32_t, uint32_t> listWords;
};

}
