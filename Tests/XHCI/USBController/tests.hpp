// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
#include <stdio.h>
#include <string.h>
#include <functional>
#include <set>

#include "Model.hpp"
#include "../../../RP1XHCI/USBController.hpp"

using namespace RP1USB;
using Model::Setup;
using Model::State;
using Model::kNever;

static int failures = 0;
static long runs = 0, checks = 0;
static std::set<Reason> seen;
static uint64_t longest = 0;

static void fail(const std::string& where, const std::string& what) {
    static std::set<std::string> told;
    ++failures;
    if (told.size() < 40 && told.insert(where + what).second)
        printf("FAILED %s: %s\n", where.c_str(), what.c_str());
}
static void check(bool good, const std::string& where, const std::string& what) {
    ++checks;
    if (!good)
        fail(where, what);
}

// The board's properties and what the documents make of each: register, mask, value.
struct Asked {
    const char* name;
    std::vector<uint8_t> data;
    uint32_t at, mask, bits;
};
static const std::vector<Asked> kBoard = {
    {"dr_mode", {'h', 'o', 's', 't', 0}, 0xc110, 0x3000, 0x1000},
    {"snps,axi-pipe-limit", {8}, 0xc104, 0xf00, 0x700},
    {"snps,dis_rxdet_inp3_quirk", {}, 0xc2c0, 0x10000000, 0x10000000},
    {"snps,enhanced-nak-fs-quirk", {}, 0xc11c, 0x00080000, 0x00080000},
    {"snps,parkmode-disable-ss-quirk", {}, 0xc11c, 0x00020000, 0x00020000},
    {"snps,parkmode-disable-fsls-quirk", {}, 0xc11c, 0x00008000, 0x00008000},
    {"snps,tx-max-burst", {8}, 0xc108, 0x20ff0000, 0x20080000},
    {"snps,tx-thr-num-pkt", {2}, 0xc108, 0x2f000000, 0x22000000},
};
static constexpr uint32_t kAll = 0xff;

static Wishes wishes(uint32_t which) {
    Wishes w;
    for (size_t i = 0; i < kBoard.size(); ++i)
        if ((which >> i & 1) != 0)
            check(w.take(kBoard[i].name, kBoard[i].data.data(), kBoard[i].data.size()) == Wishes::Taken::Wish,
                  kBoard[i].name, "not taken as a wish");
    return w;
}

using Usb = Controller<Model::Controller>;

static Chip chipOf(const Setup& s, uint32_t which) { return s.dwc3 ? Chip::dwc3(wishes(which)) : Chip::otherXhci(); }

static uint32_t countOf(const Report& report, Reason reason, uint32_t at = 0) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < report.noteCount; ++i)
        n += report.notes[i].reason == reason && (at == 0 || report.notes[i].at == at);
    return n;
}

// Each wish is in force, or there is a note about its register. No other setting was changed: `before` is what the chip held without the driver.
static void checkChip(const std::string& where, Model::Controller& model, const Report& report, uint32_t which,
                      const std::map<uint32_t, uint32_t>& before) {
    std::map<uint32_t, uint32_t> touched = {{0xc100, 0xff}};   // checkBursts() says what has to stand there
    for (size_t i = 0; i < kBoard.size(); ++i) {
        if ((which >> i & 1) == 0)
            continue;
        const Asked& a = kBoard[i];
        const bool inForce = (model.chipNow(a.at) & a.mask) == a.bits;
        check(inForce || countOf(report, Reason::WishNotTaken, a.at) == 1, where, std::string("not in force and no note: ") + a.name);
        touched[a.at] |= a.at == 0xc108 ? 0x2fff7800 : a.at == 0xc110 ? 0x3800 : a.mask;
    }
    if (model.died && model.coreCleared())
        return;   // the write that puts a value back may be the one that was lost
    for (const auto& [at, value] : before)
        check(((model.chipNow(at) ^ value) & ~touched[at]) == 0, where, "another setting was changed");
}

// 4, 8 and 16 beats, none longer, or a note that the chip does not keep it.
static void checkBursts(const std::string& where, Model::Controller& model, const Report& report) {
    check((model.chipNow(0xc100) & 0xff) == 0xe || countOf(report, Reason::WishNotTaken, 0xc100) == 1, where, "the bursts");
}

static void checkBreaches(const std::string& where, const Model::Controller& model) {
    ++checks;
    for (const std::string& breach : model.breaches)
        fail(where, "breach: " + breach);
}

static std::string said(const Report& report) {
    std::string all = std::string("got: ") + report.text();
    for (uint32_t i = 0; i < report.noteCount; ++i) {
        char numbers[64];
        snprintf(numbers, sizeof numbers, " (%x: %x, wanted %x)", report.notes[i].at, report.notes[i].reading,
                 report.notes[i].wanted);
        all += std::string("; note: ") + words(report.notes[i].reason) + numbers;
    }
    return all;
}

static void checkNotes(const std::string& where, const Report& report) {
    check(report.noteCount <= kNotes && (!report.moreNotes || report.noteCount == kNotes), where, "the count of notes");
    for (uint32_t i = 0; i < report.noteCount; ++i) {
        const Reason reason = report.notes[i].reason;
        seen.insert(reason);
        check(reason != Reason::Right && reason != Reason::NothingDone && reason != Reason::NoAnswer, where, "an empty note");
        check(countOf(report, reason, report.notes[i].at) == 1, where, "the same note twice");
    }
}

static void checkTruth(const std::string& where, const Setup& s, Model::Controller& model, const Report& report,
                       uint64_t took) {
    ++runs;
    seen.insert(report.reason);
    checkBreaches(where, model);
    checkNotes(where, report);
    if (s.sleepFor == 0) {
        check(took <= 3000000, where, "took longer than three seconds");
        longest = took > longest ? took : longest;
    }
    model.settle();
    check(!report.knownHalted || model.halted || model.inReset, where, "called halted while it runs");
    if (report.versionRead)
        check(report.version == s.version && report.operationalStart == s.op, where, "version or start");
    if (report.countsRead)
        check(report.ports == s.ports && report.slots == s.slots && report.interrupters == s.interrupters, where,
              "counts");
    if (report.right()) {
        const std::string missing = model.missing();
        check(missing.empty(), where, "called right, but " + missing);
        if (s.dwc3)
            checkBursts(where, model, report);
        check(report.versionRead && report.countsRead && report.capabilitiesRead && report.stateRead &&
                  report.knownHalted && !report.hasReading,
              where, "answers are not filled");
        check(report.only32BitAddresses == !s.wide, where, "addresses");
        check(report.hasLegacySupport == (s.legacyAt != 0), where, "legacy support");
        check(report.coreRead == s.dwc3 && report.nowRead == s.dwc3 && report.foundRead == s.dwc3, where,
              "chip values");
        // The notes on defaults are exactly the registers that the model finds to differ.
        const auto surprising = model.surprising();
        const uint32_t noted = countOf(report, Reason::NotAtDefault);
        check(report.moreNotes ? noted <= surprising.size() : noted == surprising.size(), where,
              "the notes do not fit the registers, " + said(report));
        for (uint32_t i = 0; i < report.noteCount; ++i) {
            const Note& note = report.notes[i];
            if (note.reason != Reason::NotAtDefault)
                continue;
            const auto found = surprising.find(note.at);
            check(found != surprising.end() && found->second == std::pair(note.reading, note.wanted), where,
                  "a note is not true, " + said(report));
        }
        for (const ChipSetting& setting : report.chip)
            check(!report.nowRead || setting.now == model.chipNow(setting.at), where, "the chip's values now");
    }
}

// What the chip holds before the wishes. The way from device to host goes through a reset of the core, but what that
// clears is put back, all but four bits that are always to be written as zero.
static std::map<uint32_t, uint32_t> chipBefore(const Setup& s, const Model::Controller& model) {
    Model::Controller other(s);
    if (model.coreCleared())
        other.chip[0xc108] &= ~0x7800u;
    return other.chip;
}

static Report run(const std::string& where, Setup s, uint32_t which = kAll) {
    s.mustBeHost = (which & 1) != 0;
    Model::Controller model(s);
    Usb usb(model, s.window, chipOf(s, which));
    const uint64_t begin = model.now;
    const Report report = usb.prepare();
    checkTruth(where, s, model, report, model.now - begin);
    if (report.right() && s.dwc3 && !s.resetClearsChip && s.chipOnes == 0)
        checkChip(where, model, report, which, chipBefore(s, model));
    return report;
}

static void expect(const std::string& where, const Setup& s, Reason reason, uint32_t which = kAll) {
    const Report report = run(where, s, which);
    check(report.reason == reason, where, said(report));
    check(reason != Reason::Right || report.noteCount == 0, where, "a note about nothing, " + said(report));
}

// Right, with nothing to report but a semaphore that does not stay.
static void expectState(const std::string& where, const Setup& s) {
    const Report report = run(where, s);
    const uint32_t notes = s.semaphoreStays ? 0 : 1;
    check(report.right() && report.noteCount == notes && countOf(report, Reason::OwnershipNotKept) == notes, where, said(report));
}

// Right, with this one thing to report.
static void expectNote(const std::string& where, const Setup& s, Reason reason, uint32_t at, uint32_t which = kAll) {
    const Report report = run(where, s, which);
    check(report.right() && report.noteCount == 1 && !report.moreNotes && report.notes[0].reason == reason &&
              report.notes[0].at == at, where, said(report));
}

// A refusal of a controller that could be stopped, with the register that led to it.
static void expectStopped(const std::string& where, const Setup& s, Reason reason, uint32_t at, uint32_t which = kAll) {
    Model::Controller model(s);
    Usb usb(model, s.window, chipOf(s, which));
    const uint64_t begin = model.now;
    const Report report = usb.prepare();
    checkTruth(where, s, model, report, model.now - begin);
    check(report.reason == reason, where, std::string("got: ") + report.text());
    check(at == 0 || (report.hasReading && report.at == at), where, "the register is not named");
    check(report.knownHalted && model.halted && model.surprising().empty(), where, "was not stopped and reset");
}

struct Named {
    std::string name;
    Setup setup;
};

static std::vector<Named> states() {
    std::vector<Named> all;
    auto add = [&](const char* name, auto change) {
        Setup s;
        change(s);
        all.push_back({name, s});
    };
    add("running", [](Setup&) {});
    add("halted", [](Setup& s) { s.state = State::HaltedWithOldValues; });
    add("not ready", [](Setup& s) { s.state = State::NotReady; });
    add("in reset", [](Setup& s) { s.state = State::InReset; });
    add("in reset, ones", [](Setup& s) { s.state = State::InReset; s.onesInReset = true; });
    add("in reset, all ones", [](Setup& s) { s.state = State::InReset; s.onesInReset = s.allOnesInReset = true; });
    add("internal error", [](Setup& s) { s.state = State::InternalError; });
    add("system error", [](Setup& s) { s.state = State::SystemError; });
    add("save error", [](Setup& s) { s.state = State::SaveError; });
    add("saving", [](Setup& s) { s.state = State::Saving; });
    add("halting", [](Setup& s) { s.state = State::Halting; });
    add("port in reset", [](Setup& s) { s.state = State::PortInReset; });
    add("firmware owns", [](Setup& s) { s.standardList(true); s.firmwareOwns = true; s.ownerTime = 30000; });
    add("firmware owns, in reset", [](Setup& s) {
        s.standardList(true); s.firmwareOwns = true; s.ownerTime = 30000;
        s.state = State::InReset; s.onesInReset = s.allOnesInReset = true;
    });
    add("nobody owns", [](Setup& s) { s.standardList(true); });
    add("OTG mode", [](Setup& s) { s.modeFound = 3; });
    add("device mode", [](Setup& s) { s.modeFound = 2; });
    add("no mode", [](Setup& s) { s.modeFound = 0; s.state = State::HaltedWithOldValues; });
    add("device mode, not halted", [](Setup& s) { s.modeFound = 2; s.state = State::HaltedWithOldValues; s.unlessHost = 1; });
    add("device mode, not ready", [](Setup& s) { s.modeFound = 2; s.state = State::HaltedWithOldValues; s.unlessHost = 2; });
    add("device mode, in reset", [](Setup& s) { s.modeFound = 2; s.state = State::InReset; });
    add("reset clears the chip", [](Setup& s) { s.resetClearsChip = true; s.modeAfterClear = 3; });
    add("ones in our reset", [](Setup& s) { s.onesInReset = s.allOnesInReset = true; });
    add("time goes on while halted", [](Setup& s) { s.indexRuns = true; });
    add("halted, time goes on", [](Setup& s) { s.state = State::HaltedWithOldValues; s.indexRuns = true; });
    add("halted a while after the reset", [](Setup& s) { s.haltAfterReset = 16000; });
    add("device mode, run set", [](Setup& s) { s.modeFound = 2; s.state = State::HaltedWithOldValues; s.unlessHost = 4; });
    add("OTG mode, reset bit set", [](Setup& s) { s.modeFound = 3; s.state = State::HaltedWithOldValues; s.unlessHost = 5; });
    add("core held", [](Setup& s) { s.coreHeld = true; s.state = State::HaltedWithOldValues; });
    add("reset brings OTG, not ready", [](Setup& s) { s.resetClearsChip = true; s.modeAfterClear = 3; s.unlessHost = 2; });
    add("as on the board, 01000000 does not stay", [](Setup& s) {
        s.boardValues = true; s.listAt = 0x900; s.standardList(true); s.semaphoreStays = false;
    });
    add("no DWC3", [](Setup& s) { s.dwc3 = false; });
    add("no DWC3, small window", [](Setup& s) { s.dwc3 = false; s.window = 0x4000; });
    return all;
}

static void testStates() {
    for (const Named& state : states())
        for (int variant = 0; variant < 8; ++variant) {
            Setup s = state.setup;
            s.lateWrites = (variant & 1) != 0;
            s.reservedNoise = (variant & 2) != 0;
            s.overshoot = (variant & 4) != 0 ? 7000 : 0;
            expectState(state.name, s);
        }
    for (uint32_t port : {1u, 2u, 3u}) {
        Setup s;
        s.state = State::PortInReset; s.usb2Ports = {port};
        expect("port in reset", s, Reason::Right);
    }
    Setup s;
    const Report report = run("as read on the Pi", s);
    check(report.tookMicroseconds < 60000, "as read on the Pi", "a plain start takes long");
    check(report.core == 0x5533330b && (report.commandFound & 0xffff & ~0x1050u) == 0xd &&
              (report.statusFound & 0x1f1d) == 0x18, "as read on the Pi", "found values");
    check(strcmp(report.chip[1].name, "GSBUSCFG1") == 0 && report.chip[1].found == 0x1300 &&
              report.chip[1].now == 0x1700, "as read on the Pi", "chip values");
    s.modeFound = 3;
    const Report otg = run("OTG mode", s);
    check((otg.chip[4].found & 0x3000) == 0x3000 && (otg.chip[4].afterReset & 0x3000) == 0x1000, "OTG mode",
          "the reset did not follow the change of the mode");
}

static void testRefusals() {
    Setup s;
    s.dieAt = 0;
    const Report dead = run("dead from the start", s);
    check(dead.reason == Reason::NoAnswer && !dead.versionRead && !dead.countsRead && !dead.knownHalted,
          "dead from the start", dead.text());

    s = Setup(); s.version = 0x0096;
    expectStopped("old version", s, Reason::OldVersion, 0);
    check(run("old version", s).hasReading, "old version", "no reading");
    s = Setup(); s.interrupters = 2;
    expectStopped("two interrupters", s, Reason::FewInterrupters, 4);
    s = Setup(); s.interrupters = 0;
    expectStopped("no interrupter", s, Reason::FewInterrupters, 4);
    s = Setup(); s.slots = 0;
    expectNote("no slot", s, Reason::NoSlot, 4);
    s = Setup(); s.ports = 0; s.usb2Ports.clear();
    const Report noPort = run("no port", s);
    check(noPort.right() && noPort.noteCount == 2 && countOf(noPort, Reason::NoPort, 4) == 1 &&
              countOf(noPort, Reason::NoProtocol, 0x10) == 1, "no port", said(noPort));
    s = Setup(); s.pageSize = 0;
    expectNote("no page size", s, Reason::BadPageSize, s.op + 8);
    for (uint32_t size : {3u, 0x8001u}) {
        s = Setup(); s.pageSize = size;
        expectStopped("page size", s, Reason::BadPageSize, s.op + 8);
    }
    for (uint8_t op : {0x00, 0x1c, 0x21, 0x22, 0x83}) {
        s = Setup(); s.op = op;
        expect("start of the operational registers", s, Reason::BadOperationalStart);
    }

    s = Setup(); s.dwc3 = false; s.window = 0x10;
    expect("tiny window", s, Reason::AreaOutside);
    s = Setup(); s.dwc3 = false; s.window = 0x440;
    expect("ports outside", s, Reason::AreaOutside);
    s = Setup(); s.dwc3 = false; s.window = 0x4000; s.runtime = 0x3f80;
    expectStopped("runtime outside", s, Reason::AreaOutside, 0x18);
    s = Setup(); s.dwc3 = false; s.window = 0x4000; s.doorbells = 0x3f00;
    expectStopped("doorbells outside", s, Reason::AreaOutside, 0x14);
    s = Setup(); s.doorbells = 0;
    expectStopped("doorbells over the fixed registers", s, Reason::AreaOutside, 0x14);
    s = Setup(); s.runtime = 0;
    check(run("runtime over the fixed registers", s).reason == Reason::AreaOutside, "runtime over the fixed registers", "reason");
    s = Setup(); s.doorbells = 0xfffffffc; s.reservedNoise = false;
    expectStopped("doorbells far outside", s, Reason::AreaOutside, 0x14);
    s = Setup(); s.dwc3 = false; s.window = 0x4000; s.doorbells = 0x4000 - 4 * 65;
    expect("doorbells end with the window", s, Reason::Right);
    s = Setup(); s.window = 0xc630;
    expectStopped("window ends before the chip's last register", s, Reason::AreaOutside, 0);
    s = Setup(); s.window = 0xc000;
    expectStopped("window without the chip's registers", s, Reason::AreaOutside, 0);

    s = Setup(); s.listAt = 0;
    expectNote("no list", s, Reason::NoProtocol, 0x10);
    s = Setup(); s.listAt = 0x10;
    expectNote("list inside the fixed registers", s, Reason::BadList, 0x10);
    s = Setup(); s.dwc3 = false; s.window = 0x4000; s.listAt = 0x4000; s.standardList(false);
    expectNote("list outside", s, Reason::BadList, 0x10);
    s = Setup(); s.dwc3 = false; s.window = 0x1000; s.listAt = 0xff8; s.list = {{0xff8, 0x02000002}, {0xffc, 0x20425355}};
    expectNote("capability cut off", s, Reason::BadList, 0xff8);
    s.listAt = 0xff4; s.list = {{0xff4, 0x02000002}, {0xff8, 0x20425355}, {0xffc, 0x0201}};
    expectNote("capability cut off by one word", s, Reason::BadList, 0xff4);
    s.listAt = 0xffc; s.list = {{0xffc, 0x00000001}};
    expectNote("semaphores cut off", s, Reason::BadList, 0xffc);
    s = Setup(); s.dwc3 = false; s.window = 0x1000; s.list = {{0x8a0, 0x0000ffc0}, {0xc9c, 0x0000ffc0}};
    expectNote("list runs out of the window", s, Reason::BadList, 0xc9c);
    s.list[1].second = 0x0000ffc1;
    check(run("list runs out of the window", s).notes[0].reading == 0x0000ffc1, "list runs out of the window", "the reading");
    s = Setup(); s.listAt = 0x1000; s.list.clear();
    for (uint32_t i = 0; i < 400; ++i)
        s.list.push_back({0x1000 + 4 * i, 0x000001c0});
    expectNote("list without an end", s, Reason::BadList, 0x1000 + 4 * 255);
    s = Setup(); s.list = {{s.listAt, 0xffffffff}};
    expectNote("list of ones", s, Reason::BadList, s.listAt);
    s = Setup(); s.list[1].second = 0xffffffff; s.list[2].second = 0xffffffff;
    expect("a protocol of ones beside a good one", s, Reason::Right);
    s = Setup(); s.standardList(true); s.list[0].second = 0x0000ff01; s.list.push_back({0x8a0 + 0x3fc, 0x0000ffc0});
    s.dwc3 = false; s.window = 0x1000;
    expectNote("broken list after the semaphores", s, Reason::BadList, 0x8a0 + 0x3fc);

    struct { uint32_t head, name, range; bool good; } protocols[] = {
        {0x02000002, 0x20425355, 0x0201, true},  {0x03000002, 0x20425355, 0x0201, true},
        {0x03100002, 0x20425355, 0x0201, true},  {0x03200002, 0x20425355, 0x0201, true},
        {0x03300002, 0x20425355, 0x0201, false}, {0x02100002, 0x20425355, 0x0201, false},
        {0x01000002, 0x20425355, 0x0201, false}, {0x02000002, 0x20425356, 0x0201, false},
        {0x02000002, 0x20425355, 0x0200, false}, {0x02000002, 0x20425355, 0x0001, false},
        {0x02000002, 0x20425355, 0x0401, false}, {0x02000003, 0x20425355, 0x0201, false},
    };
    for (const auto& p : protocols) {
        s = Setup();
        s.list = {{s.listAt, p.head}, {s.listAt + 4, p.name}, {s.listAt + 8, p.range}, {s.listAt + 12, 0}};
        if (p.good) expect("protocol", s, Reason::Right);
        else expectNote("protocol", s, Reason::NoProtocol, 0x10);
    }

    for (State state : {State::Running, State::HaltedWithOldValues, State::NotReady, State::InReset})
        for (uint32_t overshoot : {0u, 10000u}) {
            s = Setup(); s.standardList(true); s.firmwareOwns = true; s.ownerTime = kNever;
            s.state = state; s.overshoot = overshoot;
            expectNote("firmware keeps it", s, Reason::FirmwareKeepsIt, s.legacyAt);
            s.ownerTime = 1200000;
            expectNote("firmware lets go too late", s, Reason::FirmwareKeepsIt, s.legacyAt);
        }

    // Nobody holds it: no time is spent, and it is no surprise. A bit that does not stay is told in words of its own.
    for (bool stays : {true, false})
        for (uint32_t overshoot : {0u, 10000u}) {
            s = Setup(); s.listAt = 0x900; s.overshoot = overshoot; s.standardList(false);
            const uint64_t without = run("no legacy support", s).tookMicroseconds;
            s.standardList(true); s.semaphoreStays = stays; s.boardValues = true;
            const Report report = run("nobody holds it", s);
            check(report.right() && report.tookMicroseconds < without + 1000, "nobody holds it", "time was spent");
            check(report.noteCount == (stays ? 0 : 1) && (stays || (report.notes[0].reason == Reason::OwnershipNotKept &&
                      report.notes[0].at == 0x900 && report.notes[0].wanted == 0x01000000)), "nobody holds it", said(report));
            s.firmwareOwns = true; s.ownerTime = 5000;
            const Report given = run("given up, the bit does not stay", s);
            check(given.right() && given.noteCount == (stays ? 0 : 1) &&
                      countOf(given, Reason::OwnershipNotKept) == given.noteCount, "given up, the bit does not stay", said(given));
        }

    // The first cause stays, with its own reading.
    s = Setup(); s.version = 0x0096; s.haltTime = kNever;
    const Report twice = run("two causes", s);
    check(twice.reason == Reason::OldVersion && twice.at == 0 && twice.reading == 0x00960020 && !twice.knownHalted, "two causes",
          said(twice));

    // Slow, but it works.
    s = Setup(); s.state = State::NotReady; s.firstTime = 700000;
    expect("not ready for 700 ms", s, Reason::Right);
    s = Setup(); s.state = State::InReset; s.firstTime = 1000000;
    expect("someone's reset takes 1 s", s, Reason::Right);
    s = Setup(); s.resetTime = 900000; s.onesInReset = true;
    expect("our reset takes 900 ms", s, Reason::Right);
    s = Setup(); s.modeFound = 2; s.unlessHost = 2; s.state = State::HaltedWithOldValues;
    check(run("never ready unless host", s).tookMicroseconds < 150000, "never ready unless host", "waited too long");
    s = Setup(); s.modeFound = 2; s.coreReadyTime = kNever;
    const Report heldBack = run("never ready after the core's reset", s);
    check(heldBack.reason == Reason::NotReady && !heldBack.knownHalted, "never ready after the core's reset", said(heldBack));
    s = Setup(); s.modeFound = 2; s.coreReadyTime = 80000;
    expect("80 ms not ready after the core's reset", s, Reason::Right);

    s = Setup(); s.state = State::NotReady; s.firstTime = kNever;
    expect("never ready", s, Reason::NotReady);
    s = Setup(); s.state = State::InReset; s.firstTime = kNever;
    expect("found in an endless reset", s, Reason::ResetDoesNotEnd);
    s.onesInReset = true;
    expect("found in an endless reset with ones", s, Reason::NoAnswer);
    s = Setup(); s.haltTime = kNever;
    const Report runsOn = run("never halts", s);
    check(runsOn.reason == Reason::DoesNotHalt && !runsOn.knownHalted && runsOn.tookMicroseconds < 100000, "never halts",
          said(runsOn));
    s = Setup(); s.haltAfterReset = kNever;
    const Report runsAgain = run("not halted after the reset", s);
    check(runsAgain.reason == Reason::DoesNotHalt && !runsAgain.knownHalted, "not halted after the reset", said(runsAgain));
    s = Setup(); s.resetTime = kNever;
    expect("our reset never ends", s, Reason::ResetDoesNotEnd);
    s.onesInReset = true;
    expect("our reset never ends, ones", s, Reason::NoAnswer);
    s.allOnesInReset = true;
    expect("our reset never ends, all ones", s, Reason::NoAnswer);
    s = Setup(); s.errorAfterReset = 1u << 12;
    expectNote("internal error again", s, Reason::InternalError, s.op + 4);
    s = Setup(); s.errorAfterReset = 1u << 2;
    expectNote("system error again", s, Reason::SystemError, s.op + 4);
    s = Setup(); s.errorAfterReset = 1u << 10;
    expectNote("save error again", s, Reason::SaveOrRestoreError, s.op + 4);
    s = Setup(); s.errorAfterReset = 1u << 9;
    expectNote("restore without an end", s, Reason::SaveOrRestoreGoesOn, s.op + 4);
    s = Setup(); s.errorAfterReset = 1u << 3;
    expectNote("event interrupt after the reset", s, Reason::NotAtDefault, s.op + 4);
    s = Setup(); s.errorAfterReset = 1u << 2 | 1u << 3 | 1u << 9 | 1u << 10 | 1u << 12;
    const Report errors = run("all errors", s);
    check(errors.right() && errors.noteCount == 5, "all errors", said(errors));
    s = Setup(); s.state = State::Saving; s.firstTime = kNever;
    expect("a save that only a reset ends", s, Reason::Right);
    for (uint32_t core : {0u, 0x33313330u, 0x55323330u, 0x12345678u}) {
        s = Setup(); s.core = core;
        expectStopped("no DWC3 core", s, Reason::NotDwc3, 0xc120);
        check(run("no DWC3 core", s).wanted == 0x55330000, "no DWC3 core", "what was wanted");
    }
    s = Setup(); s.core = 0x33313330; s.modeFound = 2; s.state = State::HaltedWithOldValues;
    expectStopped("no DWC3 core, looks like device mode", s, Reason::NotDwc3, 0xc120);
    s = Setup(); s.core = 0x5533290a;
    expect("another release", s, Reason::Right);
    for (const Asked& a : kBoard) {
        s = Setup(); s.stubborn = a.at; s.modeFound = 3;
        if (a.at == 0xc110) {
            expectStopped("mode not taken", s, Reason::NotHostMode, a.at);
            continue;
        }
        expectNote("setting not taken", s, Reason::WishNotTaken, a.at);
        const Report lost = run("setting not taken", s);
        check(lost.notes[0].reading == Model::Controller(s).chip[a.at] && (lost.notes[0].wanted & a.mask) == a.bits,
              "setting not taken", "the reading or what was wanted, " + said(lost));
        s = Setup(); s.chipOnes = a.at;
        expectNote("setting reads ones", s, Reason::WishNotTaken, a.at);
        expect("setting reads ones, not asked for", s, Reason::Right, 0);
    }

    s = Setup(); s.chipOnes = 0xc630;
    expect("a register for the log reads ones", s, Reason::Right);
}

// Every operational and runtime register that has a default, with a value that surprises after the reset.
static std::vector<std::pair<uint32_t, uint32_t>> surprises(const Setup& s) {
    std::vector<std::pair<uint32_t, uint32_t>> all = {
        {s.op + 0x00u, 0xc}, {s.op + 0x14u, 2}, {s.op + 0x18u, 8}, {s.op + 0x30u, 0xdead0000},
        {s.op + 0x34u, 0xffffffff}, {s.op + 0x38u, 64}};
    for (uint32_t i = 0; i < s.interrupters; ++i)
        for (auto [at, value] : {std::pair{0x00u, 3u}, {0x04u, 160u}, {0x08u, 1u}, {0x10u, 0xbeef0000u},
                                 {0x14u, 0xffffffffu}, {0x18u, 0xbeef1008u}, {0x1cu, 1u}})
            all.push_back({s.runtime + 0x20 + 0x20 * i + at, value});
    return all;
}

// Each value of the mode field, found at the start and after a reset that clears the chip.
static void testModes() {
    for (uint32_t mode = 0; mode < 4; ++mode)
        for (uint32_t after = 0; after < 4; ++after)
            for (State state : {State::Running, State::HaltedWithOldValues, State::NotReady, State::InReset, State::Halting,
                                State::PortInReset, State::Saving, State::InternalError})
                for (int variant = 0; variant < 16; ++variant) {
                    Setup s;
                    s.modeFound = mode; s.modeAfterClear = after; s.state = state;
                    s.resetClearsChip = (variant & 1) != 0;
                    s.lateWrites = (variant & 2) != 0;
                    s.overshoot = (variant & 4) != 0 ? 10000 : 0;
                    s.reservedNoise = (variant & 8) != 0;
                    const std::string where = "mode " + std::to_string(mode) + ", then " + std::to_string(after);
                    const Report report = run(where, s);
                    // A reset that the firmware began may clear the chip before the first look.
                    const uint32_t found = state == State::InReset && s.resetClearsChip ? after : mode;
                    check(report.right() && report.noteCount == 0 && (report.chip[4].found >> 12 & 3) == found &&
                              (report.chip[4].now >> 12 & 3) == 1, where, said(report));
                    expect(where + ", host not asked for", s, Reason::Right, kAll & ~1u);
                    if (mode == 1 || state != State::HaltedWithOldValues)
                        continue;
                    // The host side comes to life only in host mode.
                    for (int kind : {1, 2, 3, 4, 5}) {
                        s.unlessHost = kind;
                        expect(where + ", dead unless host", s, Reason::Right);
                    }
                }
    for (uint32_t mode : {0u, 2u, 3u})
        for (State state : {State::Running, State::HaltedWithOldValues}) {
            Setup s;
            s.modeFound = mode; s.state = state; s.stubborn = 0xc110;
            expectStopped("mode not taken", s, Reason::NotHostMode, 0xc110);
            s.unlessHost = 2; s.state = State::HaltedWithOldValues;
            check(run("mode not taken, not ready", s).reason == Reason::NotHostMode, "mode not taken, not ready", "another reason");
        }
    // The same, while a reset that someone else began still goes on, and with a core that is held in its own reset.
    for (uint32_t mode = 0; mode < 4; ++mode)
        for (int kind = 0; kind < 6; ++kind)
            for (uint32_t time : {20000u, 200000u, 500000u})
                for (bool ones : {false, true}) {
                    Setup s;
                    s.modeFound = mode; s.unlessHost = kind; s.state = State::InReset; s.firstTime = time;
                    s.onesInReset = s.allOnesInReset = ones && time < 400000;
                    expect("mode " + std::to_string(mode) + ", someone's reset", s, Reason::Right);
                    if (time != 20000)
                        continue;
                    s.state = State::HaltedWithOldValues; s.coreHeld = true; s.heldLooksReady = ones;
                    expect("mode " + std::to_string(mode) + ", core held", s, Reason::Right);
                }
    // What the reset of the core clears is put back, also what the tree does not speak of.
    for (bool board : {false, true}) {
        Setup s;
        s.modeFound = 2; s.boardValues = board; s.coreReadyTime = 80000;
        const Model::Controller found(s);
        const Report report = run("put back", s, 1);
        for (const ChipSetting& setting : report.chip)
            check(setting.at == 0xc110 || (setting.now | 0x7800) == (found.chip.at(setting.at) | 0x7800), "put back", setting.name);
    }
    // A refusal for another reason keeps its reading through all of that.
    {
        Setup s;
        s.version = 0x0096; s.modeFound = 2; s.unlessHost = 1; s.state = State::HaltedWithOldValues;
        expectStopped("old version in device mode", s, Reason::OldVersion, 0);
        check(run("old version in device mode", s).reading >> 16 == 0x0096, "old version in device mode", "the reading");
    }
    // A mode that is lost later: renew sets it on a halted controller and only reports it on one that runs.
    for (uint32_t mode = 0; mode < 4; ++mode)
        for (bool running : {false, true}) {
            Setup s;
            Model::Controller model(s);
            Usb usb(model, s.window, chipOf(s, kAll));
            (void)usb.prepare();
            model.classDriverResets(running);
            model.chip[0xc110] = (model.chip[0xc110] & ~0x3000u) | mode << 12;
            const auto values = model.classDriverValues();
            const Report report = usb.renew();
            const uint32_t notes = running && mode != 1 ? 1 : 0;
            check(report.right() && report.noteCount == notes &&
                      countOf(report, Reason::RunsWithoutWishes, 0xc110) == notes, "renew, mode lost", said(report));
            check((model.chipNow(0xc110) >> 12 & 3) == (running ? mode : 1u) && model.classDriverValues() == values,
                  "renew, mode lost", "the mode or the class driver's values");
            checkBreaches("renew, mode lost", model);
        }
}

static void testSurprises() {
    for (const Named& state : states())
        for (int variant = 0; variant < 4; ++variant) {
            Setup s = state.setup;
            s.lateWrites = (variant & 1) != 0;
            s.reservedNoise = (variant & 2) != 0;
            const auto all = surprises(s);
            const uint32_t own = s.semaphoreStays ? 0 : 1;   // the board's own note
            for (const auto& [at, value] : all) {
                Setup one = s;
                one.afterReset[at] = value;
                const Report report = run(state.name + ", one surprise", one);
                check(report.right() && report.noteCount == 1 + own && countOf(report, Reason::NotAtDefault, at) == 1,
                      state.name + ", one surprise", said(report));
            }
            // One after the other joins, up to more than there is room for.
            for (size_t n = 1; n <= all.size(); ++n) {
                s.afterReset[all[n - 1].first] = all[n - 1].second;
                const Report report = run(state.name + ", more surprises", s);
                check(report.right() && report.noteCount == (n + own < kNotes ? n + own : kNotes) &&
                          report.moreNotes == (n + own > kNotes),
                      state.name + ", more surprises", said(report));
            }
        }
    // Whatever stands in the command register, too: the status says whether it is halted.
    Setup s;
    for (uint32_t bit : {0u, 2u, 3u, 7u, 8u, 9u, 10u, 11u, 13u, 14u, 15u, 16u}) {
        s = Setup(); s.afterReset[s.op] = 1u << bit;
        expectNote("command after the reset", s, Reason::NotAtDefault, s.op);
    }
    // Each end of the fields.
    for (auto [at, value] : {std::pair{s.op + 0x38u, 0x100u}, {s.op + 0x38u, 0x200u}, {s.op + 0x14u, 0x8000u},
                             {s.op + 0x30u, 0x40u}, {s.runtime + 0x20, 1u}, {s.runtime + 0x20, 2u}, {s.runtime + 0x28, 0x8000u},
                             {s.runtime + 0x30, 0x40u}, {s.runtime + 0x38, 1u}, {s.runtime + 0x38, 8u}}) {
        s = Setup(); s.afterReset[at] = value;
        expectNote("one bit after the reset", s, Reason::NotAtDefault, at);
    }
    // Without 64-bit addresses the upper halves say nothing.
    s = Setup(); s.wide = false;
    s.afterReset[s.op + 0x34] = s.afterReset[s.runtime + 0x34] = s.afterReset[s.runtime + 0x3c] = 5;
    expect("upper halves", s, Reason::Right);
    // Everything that is only for the log, at once.
    s = Setup(); s.standardList(true); s.firmwareOwns = true; s.ownerTime = kNever; s.indexRuns = true;
    s.list[2].second = 0x0200ff02; s.list.push_back({0x8c0 + 0x3fc, 0xffffffff});
    s.slots = 0; s.pageSize = 0; s.stubborn = 0xc104; s.errorAfterReset = 1u << 2 | 1u << 3 | 1u << 9 | 1u << 10 | 1u << 12;
    for (const auto& [at, value] : surprises(s))
        s.afterReset[at] = value;
    const Report report = run("everything at once", s);
    check(report.right() && report.moreNotes && report.noteCount == kNotes, "everything at once", said(report));
    for (Reason reason : {Reason::NoSlot, Reason::BadList, Reason::FirmwareKeepsIt, Reason::BadPageSize, Reason::WishNotTaken,
                          Reason::SystemError, Reason::InternalError, Reason::SaveOrRestoreError, Reason::SaveOrRestoreGoesOn})
        check(countOf(report, reason) == 1, "everything at once", words(reason));
}

static void testWishes() {
    using Taken = Wishes::Taken;
    // Every subset, on a chip whose reset keeps its settings and on one whose reset clears them.
    for (uint32_t which = 0; which <= kAll; ++which)
        for (int variant = 0; variant < 8; ++variant) {
            Setup s;
            s.resetClearsChip = (variant & 1) != 0;
            s.modeFound = s.modeAfterClear = (which & 1) != 0 && (variant & 2) != 0 ? 3 : 1;
            s.thresholdFound = (variant & 4) != 0 ? 0x030a0000 : 0;
            Setup cleared = s;
            cleared.dwc3 = true;
            Model::Controller model(s);
            const auto found = model.chip;
            Usb usb(model, s.window, Chip::dwc3(wishes(which)));
            const Report report = usb.prepare();
            const std::string where = "wishes " + std::to_string(which) + "/" + std::to_string(variant);
            checkTruth(where, s, model, report, report.tookMicroseconds);
            check(report.right(), where, report.text());
            std::map<uint32_t, uint32_t> basis = found;
            if (s.resetClearsChip) {
                Model::Controller other(s);
                other.classDriverResets(false);
                basis = other.chip;
            }
            checkChip(where, model, report, which, basis);

            const uint32_t threshold = model.chipNow(0xc108);
            const bool old = s.thresholdFound != 0 && !s.resetClearsChip;
            if ((which & 0xc0) == 0x40)
                check((threshold >> 16 & 0x2fff) == (old ? 0x2308 : 0x2108), where, "burst alone");
            if ((which & 0xc0) == 0x80)
                check((threshold >> 16 & 0x2fff) == (old ? 0x220a : 0x2210), where, "threshold alone");
            if ((which & 0xc0) == 0xc0)
                check((threshold >> 16 & 0x2fff) == 0x2208, where, "burst and threshold");

            for (int round = 0; round < 4; ++round) {
                model.classDriverResets(false);
                const auto basisNow = model.chip;
                const auto values = model.classDriverValues();
                for (int again = 0; again < 3; ++again) {
                    const auto chipBefore = model.chip;
                    const Report renewed = usb.renew();
                    check(renewed.right() && renewed.knownHalted && renewed.noteCount == 0, where, "renew " + said(renewed));
                    check(again == 0 || model.chip == chipBefore, where, "renew again changed something");
                }
                checkChip(where + " renewed", model, Report(), which, basisNow);
                check(model.classDriverValues() == values, where, "renew changed the class driver's values");
            }
            model.classDriverResets(true);
            const bool lost = s.resetClearsChip && which != 0 && !(which == 1 && s.modeAfterClear == 1);
            const auto values = model.classDriverValues();
            const Report late = usb.renew();
            checkNotes(where, late);
            check(late.right() && !late.knownHalted && (late.noteCount != 0) == lost &&
                      countOf(late, Reason::RunsWithoutWishes) == late.noteCount, where, "renew while running " + said(late));
            check(model.classDriverValues() == values, where, "renew while running changed something");
            checkBreaches(where, model);
        }

    struct { const char* name; std::vector<uint8_t> data; Taken taken; } odd[] = {
        {"dr_mode", {'h', 'o', 's', 't'}, Taken::Wish},
        {"dr_mode", {'o', 't', 'g', 0}, Taken::Malformed},
        {"dr_mode", {'h', 'o', 's', 't', 's'}, Taken::Malformed},
        {"dr_mode", {}, Taken::Malformed},
        {"snps,axi-pipe-limit", {0}, Taken::Malformed},
        {"snps,axi-pipe-limit", {1}, Taken::Wish},
        {"snps,axi-pipe-limit", {16}, Taken::Wish},
        {"snps,axi-pipe-limit", {17}, Taken::Malformed},
        {"snps,axi-pipe-limit", {0, 0, 0, 8}, Taken::Malformed},
        {"snps,tx-max-burst", {0}, Taken::Malformed},
        {"snps,tx-max-burst", {17}, Taken::Malformed},
        {"snps,tx-max-burst", {16}, Taken::Wish},
        {"snps,tx-thr-num-pkt", {0}, Taken::Malformed},
        {"snps,tx-thr-num-pkt", {16}, Taken::Malformed},
        {"snps,parkmode-disable-hs-quirk", {}, Taken::Unknown},
        {"snps,tx-max", {}, Taken::Unknown},
        {"usb3-lpm-capable", {}, Taken::NotForUs},
        {"reg", {1}, Taken::NotForUs},
        {"", {}, Taken::NotForUs},
        {nullptr, {}, Taken::NotForUs},
    };
    for (const auto& o : odd) {
        Wishes w;
        const std::string where = o.name != nullptr ? o.name : "no name";
        check(w.take(o.name, o.data.empty() ? nullptr : o.data.data(), o.data.size()) == o.taken, where, "taken wrongly");
        Setup s;
        Model::Controller model(s);
        Usb usb(model, s.window, Chip::dwc3(w));
        const Report report = usb.prepare();
        checkTruth(where, s, model, report, report.tookMicroseconds);
        const uint32_t bad = o.taken == Taken::Malformed ? 1 : 0;
        check(report.right() && report.noteCount == bad && countOf(report, Reason::BadWish) == bad, where, said(report));
    }
    // The tree's number counts requests, the chip's code is one less.
    for (uint8_t requests = 1; requests <= 16; ++requests) {
        Wishes limit;
        (void)limit.take("snps,axi-pipe-limit", &requests, 1);
        Setup s;
        Model::Controller model(s);
        Usb usb(model, s.window, Chip::dwc3(limit));
        check(usb.prepare().right() && model.chipNow(0xc104) == (0x1000u | (requests - 1u) << 8), "pipe limit", "the code");
    }
    // One threshold alone, beside a value in the chip that is not allowed with it.
    for (auto [found, name, now] : {std::tuple{0x03200000u, "snps,tx-thr-num-pkt", 0x22100000u},
                                    {0x0f040000u, "snps,tx-max-burst", 0x21020000u}}) {
        const uint8_t two = 2;
        Wishes alone;
        (void)alone.take(name, &two, 1);
        Setup s;
        s.thresholdFound = found;
        Model::Controller model(s);
        Usb usb(model, s.window, Chip::dwc3(alone));
        check(usb.prepare().right() && model.chipNow(0xc108) == now, name, "beside a value that is not allowed");
        checkBreaches(name, model);
    }
    Wishes w;
    const uint8_t two = 2, three = 3;
    (void)w.take("snps,tx-max-burst", &two, 1);
    (void)w.take("snps,tx-thr-num-pkt", &three, 1);
    const uint8_t eight = 8, wrong = 17;
    (void)w.take("snps,axi-pipe-limit", &eight, 1);
    (void)w.take("snps,axi-pipe-limit", &wrong, 1);
    Setup s;
    Model::Controller model(s);
    const uint32_t threshold = model.chipNow(0xc108);
    Usb usb(model, s.window, Chip::dwc3(w));
    const Report report = usb.prepare();
    checkTruth("threshold above burst", s, model, report, report.tookMicroseconds);
    check(report.right() && report.noteCount == 1 && countOf(report, Reason::BadWish) == 1, "threshold above burst", said(report));
    check(model.chipNow(0xc108) == threshold && (model.chipNow(0xc104) & 0xf00) == 0x700, "threshold above burst",
          "the bad wish was written or the good one was not granted");
}

// The driver's access with something between: a reading that changes, writes that are counted.
struct Hook {
    Model::Controller& model;
    std::function<uint32_t(uint32_t, uint32_t)> change = [](uint32_t, uint32_t value) { return value; };
    std::function<void()> onWait = [] {}, onWrite = [] {};
    std::function<bool(uint32_t)> lose = [](uint32_t) { return false; };
    uint32_t writes = 0;
    uint32_t read32(uint32_t at) { const uint32_t value = model.read32(at); return change(at, value); }
    void write32(uint32_t at, uint32_t value) { ++writes; onWrite(); if (!lose(at)) model.write32(at, value); }
    void write8(uint32_t at, uint8_t value) { ++writes; onWrite(); model.write8(at, value); }
    uint64_t microseconds() { return model.microseconds(); }
    void waitMicroseconds(uint32_t time) { model.waitMicroseconds(time); onWait(); }
};

// The class driver's reset is over, but the controller is not where it should be yet.
static void testRenewAfterReset() {
    for (uint32_t mode = 0; mode < 4; ++mode)
        for (int kind : {0, 1, 2, 3, 5})
            for (uint32_t halted : {0u, 5000u, 30000u})
                for (uint32_t ready : {0u, 5000u, 200000u})
                    for (uint32_t time : {1u, 30000u, 700000u}) {
                        Setup s;
                        s.resetClearsChip = true; s.modeAfterClear = mode; s.unlessHost = kind;
                        s.haltAfterReset = halted; s.modeReadyTime = ready;
                        Model::Controller model(s);
                        Usb usb(model, s.window, chipOf(s, kAll));
                        const std::string where = "renew after a reset, mode " + std::to_string(mode);
                        check(usb.prepare().right(), where, "prepare");
                        model.startReset(time);
                        const Report report = usb.renew();
                        check(report.right() && report.knownHalted && report.noteCount == 0, where, said(report));
                        check(model.missing().empty(), where, "called right, but " + model.missing());
                        checkChip(where, model, Report(), kAll, {});
                        checkBreaches(where, model);
                    }
    Setup s;
    s.resetClearsChip = true;
    {   // A restore that ends after 20 ms is waited for.
        Model::Controller model(s);
        Hook hook{model};
        Controller<Hook> usb(hook, s.window, chipOf(s, kAll));
        check(usb.prepare().right(), "renew in a restore", "prepare");
        model.classDriverResets(false);
        model.errors = 1u << 9;
        int waits = 0, early = 0;
        hook.onWait = [&] { if (++waits == 20) model.errors = 0; };
        hook.onWrite = [&] { early += model.errors != 0; };
        const Report report = usb.renew();
        check(report.right() && report.noteCount == 0 && early == 0 && waits >= 20, "renew in a restore", said(report));
    }
    {   // "Run" is set and "halted" has not gone yet: too late, nothing is written.
        Model::Controller model(s);
        Hook hook{model};
        Controller<Hook> usb(hook, s.window, chipOf(s, kAll));
        check(usb.prepare().right(), "renew, run just set", "prepare");
        model.classDriverResets(false);
        model.op[0] = 1;
        const uint32_t before = hook.writes;
        const Report report = usb.renew();
        check(!report.knownHalted && hook.writes == before && countOf(report, Reason::RunsWithoutWishes) == report.noteCount &&
                  report.noteCount != 0, "renew, run just set", said(report));
    }
    {   // All is still in force: nothing is written. And the report is about this call.
        Setup keeps;
        for (const auto& [at, value] : surprises(keeps))
            keeps.afterReset[at] = value;
        Model::Controller model(keeps);
        Hook hook{model};
        Controller<Hook> usb(hook, keeps.window, chipOf(keeps, kAll));
        check(usb.prepare().moreNotes, "renew, nothing lost", "prepare");
        model.classDriverResets(false);
        const uint32_t before = hook.writes;
        const uint64_t begin = model.now;
        const Report report = usb.renew();
        check(report.right() && hook.writes == before, "renew, nothing lost", "something was written");
        check(!report.moreNotes && report.noteCount == 0 && !report.afterResetRead && report.coreRead && report.foundRead &&
                  report.nowRead && report.stateRead && report.tookMicroseconds <= model.now - begin,
              "renew, nothing lost", "the report is an old one");
    }
    {   // After a refusal there is nothing to renew.
        Setup small;
        small.window = 0xc000;
        Model::Controller model(small);
        Usb usb(model, small.window, chipOf(small, kAll));
        check(!usb.prepare().right(), "renew after a refusal", "prepare");
        const uint32_t accesses = model.accesses;
        check(usb.renew().reason == Reason::NotPrepared && model.accesses == accesses, "renew after a refusal", "did something");
    }
    {   // The mode does not come back.
        Setup lost;
        Model::Controller model(lost);
        Hook hook{model};
        Controller<Hook> usb(hook, lost.window, chipOf(lost, kAll));
        check(usb.prepare().right(), "renew, mode not taken", "prepare");
        model.classDriverResets(false);
        model.chip[0xc104] = 0;
        hook.change = [](uint32_t at, uint32_t value) { return at == 0xc110 ? value | 0x3000 : value; };
        check(usb.renew().reason == Reason::NotHostMode && model.chipNow(0xc104) == 0, "renew, mode not taken",
              "another answer, or it went on");
    }
    {   // It does not stay ready after the wishes were written.
        Model::Controller model(s);
        Hook hook{model};
        Controller<Hook> usb(hook, s.window, chipOf(s, kAll));
        check(usb.prepare().right(), "renew, not ready at the end", "prepare");
        model.classDriverResets(false);
        bool written = false;
        hook.onWrite = [&] { written = true; };
        hook.change = [&](uint32_t at, uint32_t value) { return written && at == s.op + 4u ? value | 0x800 : value; };
        check(usb.renew().reason == Reason::NotReady && written, "renew, not ready at the end", "another answer");
    }
    // The link dies at each single point of a renew() that comes too late.
    for (uint32_t at = 0, end = 1; at < end; ++at) {
        Model::Controller model(s);
        Hook hook{model};
        Controller<Hook> usb(hook, s.window, chipOf(s, kAll));
        (void)usb.prepare();
        model.classDriverResets(true);
        const uint32_t first = model.accesses;
        if (at == 0) {
            (void)usb.renew();
            end = model.accesses - first;
        }
        const uint32_t dead = model.accesses + at;
        hook.change = [&](uint32_t, uint32_t value) { return model.accesses > dead ? 0xffffffff : value; };
        check(usb.renew().reason == Reason::NoAnswer, "renew too late, link dies", "another answer");
    }
}

// Every write to GSBUSCFG0 is counted.
static void testBursts() {
    constexpr uint32_t at = 0xc100;
    // Exactly the notes about this register that belong to the reading: none if it was right.
    auto told = [](const std::string& where, const Report& report, uint32_t reading, bool wasSet, bool isLost) {
        const uint32_t notes = (wasSet ? 1 : 0) + (isLost ? 1 : 0);
        check(report.right() && report.noteCount == notes && countOf(report, Reason::BurstsWereSet, at) == (wasSet ? 1 : 0) &&
                  countOf(report, Reason::WishNotTaken, at) == (isLost ? 1 : 0), where, said(report));
        for (uint32_t i = 0; i < report.noteCount; ++i)
            check(report.notes[i].reading == reading && report.notes[i].wanted == 0xe, where, "the numbers, " + said(report));
        checkNotes(where, report);
    };
    auto bad = [](uint32_t value) { return (value & 0xff) != 0xe; };
    auto good = [](uint32_t value) { return (value & 0xffffff00) | 0xe; };
    const uint32_t values[] = {0x0e, 0x00, 0x01, 0x0f, 0x02, 0x06, 0x08, 0x0a, 0x0c, 0x1e, 0x2e, 0x4e, 0x8e, 0x11, 0x81, 0xf1, 0xff,
                               0xa5c3fc0e, 0xa5c3fc00, 0xa5c3fc01, 0xa5c3fcf1, 0xffffff0e, 0xffffff00};
    for (uint32_t found : values)
        for (uint32_t cleared : {0x0eu, 0u, 1u, 0x0c00u, 0xffu})
            for (uint32_t which : {0u, kAll})
                for (int variant = 0; variant < 8; ++variant) {
                    Setup s;
                    s.burstsFound = found; s.burstsAfterClear = cleared;
                    s.mustBeHost = which != 0;
                    s.resetClearsChip = (variant & 1) != 0;
                    s.modeFound = (variant & 2) != 0 ? 2 : 1;   // 2: by way of the core's reset, which puts the old value back
                    s.lateWrites = (variant & 4) != 0;
                    char where[80];
                    snprintf(where, sizeof where, "bursts %x, cleared %x, wishes %x, variant %d", found, cleared, which, variant);
                    Model::Controller model(s);
                    Hook hook{model};
                    uint32_t writes = 0;
                    hook.lose = [&](uint32_t to) { writes += to == at; return false; };
                    Controller<Hook> usb(hook, s.window, chipOf(s, which));
                    const uint32_t before = s.resetClearsChip ? cleared : found;
                    const uint32_t putBack = s.modeFound == 2 && which != 0 && found != cleared ? 1 : 0;
                    Report report = usb.prepare();
                    checkTruth(where, s, model, report, report.tookMicroseconds);
                    told(where, report, before, bad(before), false);
                    check(writes == putBack + (bad(before) ? 1 : 0), where, "writes in prepare");
                    check(model.chipNow(at) == good(before), where, "what stands there after prepare");
                    if (s.modeFound == 2 && which == 0)
                        continue;

                    auto renews = [&](uint32_t value) {
                        writes = 0;
                        report = usb.renew();
                        told(where, report, value, bad(value), false);
                        check(writes == (bad(value) ? 1 : 0) && model.chipNow(at) == good(value), where, "renew");
                    };
                    model.classDriverResets(false);
                    renews(s.resetClearsChip ? cleared : good(before));
                    renews(model.chipNow(at));
                    model.chip[at] = found;   // lost in a sleep
                    renews(found);
                    renews(good(found));

                    // Too late: the controller runs, so it is only told.
                    model.classDriverResets(true);
                    model.chip[at] = found;
                    writes = 0;
                    report = usb.renew();
                    checkNotes(where, report);
                    check(report.right() && !report.knownHalted && writes == 0 && model.chipNow(at) == found &&
                              countOf(report, Reason::RunsWithoutWishes, at) == (bad(found) ? 1 : 0) &&
                              countOf(report, Reason::BurstsWereSet) == 0, where, "renew while running, " + said(report));
                    checkBreaches(where, model);
                }
    // A chip that does not keep it, and one that shows ones there.
    for (uint32_t found : values)
        for (uint32_t which : {0u, kAll})
            for (bool ones : {false, true}) {
                Setup s;
                s.burstsFound = found;
                s.mustBeHost = which != 0;
                (ones ? s.chipOnes : s.stubborn) = at;
                const uint32_t reading = ones ? 0xffffffff : found;
                Model::Controller model(s);
                Usb usb(model, s.window, chipOf(s, which));
                Report report = usb.prepare();
                checkTruth("bursts not kept", s, model, report, report.tookMicroseconds);
                told("bursts not kept", report, reading, !ones && bad(found), bad(reading));
                for (int again = 0; again < 2; ++again) {
                    model.classDriverResets(false);
                    report = usb.renew();
                    told("bursts not kept, renew", report, reading, !ones && bad(found), bad(reading));
                }
                checkBreaches("bursts not kept", model);
            }
    // No DWC3, by the tree or by the core's own word: the register is not written, and in the first case not read either.
    for (bool named : {false, true}) {
        Setup s;
        s.burstsFound = 1;
        s.dwc3 = named;
        if (named)
            s.core = 0x33313330;
        Model::Controller model(s);
        Hook hook{model};
        uint32_t reads = 0, writes = 0;
        hook.change = [&](uint32_t from, uint32_t value) { reads += from == at; return value; };
        hook.lose = [&](uint32_t to) { writes += to == at; return false; };
        Controller<Hook> usb(hook, s.window, chipOf(s, kAll));
        const Report report = usb.prepare();
        check(report.reason == (named ? Reason::NotDwc3 : Reason::Right) && report.noteCount == 0, "bursts, no DWC3", said(report));
        if (!named) {
            model.classDriverResets(false);
            const Report again = usb.renew();
            check(again.right() && again.noteCount == 0, "bursts, no DWC3", said(again));
        }
        check(writes == 0 && (named || reads == 0) && model.chip[at] == 1, "bursts, no DWC3", "the register was touched");
        checkBreaches("bursts, no DWC3", model);
    }
    // The link is lost for one access, or for good, at each point.
    for (uint32_t mode : {1u, 2u}) {
        Setup s;
        s.burstsFound = 0xf1; s.burstsAfterClear = 0; s.modeFound = mode;
        uint32_t end;
        {
            Model::Controller model(s);
            Usb usb(model, s.window, chipOf(s, kAll));
            (void)usb.prepare();
            end = model.accesses;
        }
        for (uint32_t first = 0; first < end; ++first)
            for (uint32_t time : {1u, 2u, 5u, kNever}) {
                s.dieAt = first;
                s.dieFor = time;
                (void)run("bursts, link flickers", s);
            }
    }
}

// Something changes while the notes are taken: "right" has to rest on what is read after them.
static void testLastLook() {
    struct { const char* name; std::function<uint32_t(uint32_t)> status; Reason reason; } late[] = {
        {"ones in the status", [](uint32_t) { return 0xffffffffu; }, Reason::NoAnswer},
        {"ones in the status, one look later", [](uint32_t value) { static thread_local int n; return n++ % 1000000 == 0 ? value : 0xffffffffu; }, Reason::NoAnswer},
        {"not halted any more", [](uint32_t value) { return value & ~1u; }, Reason::DoesNotHalt},
        {"not ready any more", [](uint32_t value) { return value | 0x800; }, Reason::NotReady},
    };
    for (const auto& l : late) {
        Setup s;
        Model::Controller model(s);
        Hook hook{model};
        bool now = false;
        hook.change = [&](uint32_t at, uint32_t value) {
            now |= at == s.runtime + 0x20 + 0x60 + 0x1c;   // the last register that is looked at
            return now && at == s.op + 4u ? l.status(value) : value;
        };
        Controller<Hook> usb(hook, s.window, chipOf(s, kAll));
        const Report report = usb.prepare();
        check(now && report.reason == l.reason, l.name, said(report));
        checkBreaches(l.name, model);
    }
    // Nobody can say who holds it until the firmware's second is over: it is told by the last look.
    for (bool keeps : {true, false}) {
        Setup s;
        s.standardList(true); s.firmwareOwns = keeps; s.ownerTime = kNever;
        Model::Controller model(s);
        Hook hook{model};
        int looks = 0;   // the first one is for the list
        hook.change = [&](uint32_t at, uint32_t value) {
            return at == s.legacyAt && looks++ > 0 && model.now < 1030000 ? 0xffffffff : value;
        };
        Controller<Hook> usb(hook, s.window, chipOf(s, kAll));
        const Report report = usb.prepare();
        check(report.right() && report.noteCount == 1 &&
                  countOf(report, keeps ? Reason::FirmwareKeepsIt : Reason::OwnershipNotKept) == 1, "an owner seen late", said(report));
    }
    // On the way from device to host: a write to the mode's register is lost, or a setting could not be read before.
    for (int lost = 0; lost < 4; ++lost) {
        Setup s;
        s.modeFound = 2;
        Model::Controller model(s);
        Hook hook{model};
        int writes = 0;
        if (lost < 3)
            hook.lose = [&](uint32_t at) { return at == 0xc110 && writes++ == lost; };
        else
            hook.change = [&](uint32_t at, uint32_t value) {
                return at == 0xc10c && (model.chip[0xc110] & 0x3000) == 0x2000 ? 0xffffffff : value;
            };
        Controller<Hook> usb(hook, s.window, chipOf(s, kAll));
        const Report report = usb.prepare();
        check(report.right() && report.noteCount == 0 && (model.chip[0xc110] & 0x3800) == 0x1000, "from device to host", said(report));
        check(lost == 3 ? model.chip[0xc10c] == 0x00400000 : model.chip[0xc100] == report.chip[0].found, "from device to host",
              "what the core's reset cleared");
    }
    // A dead link does not cost the whole budget.
    {
        Setup s;
        s.dieAt = 60;
        const Report report = run("dead link", s);
        check(report.reason == Reason::NoAnswer && report.tookMicroseconds < 800000, "dead link", said(report));
        s.resetTime = kNever; s.dieAt = 200;   // in our reset
        const Report later = run("dead link in our reset", s);
        check(later.reason == Reason::NoAnswer && later.tookMicroseconds < 1000000, "dead link in our reset", said(later));
    }
    // A port that never ends its reset takes its 100 ms and no more.
    {
        Setup s;
        s.state = State::PortInReset; s.firstTime = kNever;
        Model::Controller model(s);
        Usb usb(model, s.window, chipOf(s, kAll));
        const Report report = usb.prepare();
        check(report.right() && report.tookMicroseconds < 200000, "a port that stays in reset", said(report));
    }
    // A light reset that is found going on gets its time before anything is written.
    Setup s;
    s.state = State::HaltedWithOldValues;
    Model::Controller model(s);
    Hook hook{model};
    int early = 0;
    hook.change = [&](uint32_t at, uint32_t value) { return at == s.op && model.now < 51000 ? value | 0x80 : value; };
    hook.onWrite = [&] { early += model.now < 51000; };
    Controller<Hook> usb(hook, s.window, chipOf(s, kAll));
    check(usb.prepare().right() && early == 0, "a light reset going on", "was not waited for");
}

static void testRenew() {
    Setup s;
    s.resetClearsChip = true;
    s.modeAfterClear = 3;
    {
        Model::Controller model(s);
        Usb usb(model, s.window, chipOf(s, kAll));
        check(usb.renew().reason == Reason::NotPrepared && model.accesses == 0, "renew first", "did something");
        seen.insert(Reason::NotPrepared);
        check(usb.prepare().right(), "prepare", "not right");
        const uint32_t accesses = model.accesses;
        check(usb.prepare().reason == Reason::AlreadyPrepared && model.accesses == accesses, "prepare twice", "did something");
        seen.insert(Reason::AlreadyPrepared);
    }
    for (uint32_t time : {5000u, 500000u, kNever}) {
        Model::Controller model(s);
        Usb usb(model, s.window, chipOf(s, kAll));
        check(usb.prepare().right(), "prepare", "not right");
        model.startReset(time);
        const Report report = usb.renew();
        check(report.reason == (time == kNever ? Reason::ResetDoesNotEnd : Reason::Right), "renew in a reset", report.text());
        checkBreaches("renew in a reset", model);
    }
    testRenewAfterReset();
    // The link dies, or the thread sleeps, at each single point of renew.
    uint32_t firstAccess, lastAccess, firstCall, lastCall;
    {
        Model::Controller model(s);
        Usb usb(model, s.window, chipOf(s, kAll));
        (void)usb.prepare();
        model.classDriverResets(false);
        firstAccess = model.accesses;
        firstCall = model.calls;
        check(usb.renew().right(), "renew", "not right");
        lastAccess = model.accesses;
        lastCall = model.calls;
    }
    for (uint32_t at = firstAccess; at < lastAccess; ++at)
        for (uint32_t time : {1u, kNever}) {
            Setup dying = s;
            dying.dieAt = at;
            dying.dieFor = time;
            Model::Controller model(dying);
            Usb usb(model, s.window, chipOf(s, kAll));
            (void)usb.prepare();
            model.classDriverResets(false);
            const auto basis = model.chip;
            const uint64_t begin = model.now;
            const Report report = usb.renew();
            check(model.now - begin <= 3000000, "renew, link dies", "took too long");
            check(time == 1 || report.reason == Reason::NoAnswer, "renew, link dies", report.text());
            if (report.right())
                checkChip("renew, link flickers", model, report, kAll, basis);
            checkBreaches("renew, link dies", model);
        }
    for (uint32_t at = firstCall; at < lastCall; ++at) {
        Setup sleepy = s;
        sleepy.sleepAt = at;
        sleepy.sleepFor = 10000000;
        Model::Controller model(sleepy);
        Usb usb(model, s.window, chipOf(s, kAll));
        (void)usb.prepare();
        model.classDriverResets(false);
        check(usb.renew().right(), "renew, thread sleeps", "not right");
    }
    // What renew only reports, and the one mode that it refuses.
    for (const Asked& a : kBoard) {
        if (a.at == 0xc110)
            continue;
        Setup keeps;
        keeps.stubborn = a.at;
        Model::Controller model(keeps);
        Usb usb(model, keeps.window, chipOf(keeps, kAll));
        (void)usb.prepare();
        for (int again = 0; again < 3; ++again) {
            model.classDriverResets(false);
            const Report report = usb.renew();
            checkNotes("renew, setting not taken", report);
            check(report.right() && report.noteCount == 1 && countOf(report, Reason::WishNotTaken, a.at) == 1,
                  "renew, setting not taken", said(report));
        }
        checkBreaches("renew, setting not taken", model);
    }
    {
        Setup plain;
        Model::Controller model(plain);
        Usb usb(model, plain.window, chipOf(plain, kAll));
        (void)usb.prepare();
        model.classDriverResets(false);
        model.errors = 1u << 9;
        Report report = usb.renew();
        check(report.right() && report.noteCount == 1 && countOf(report, Reason::SaveOrRestoreGoesOn, plain.op + 4) == 1,
              "renew, restore without an end", said(report));
        model.errors = 1u << 2 | 1u << 10 | 1u << 12;
        report = usb.renew();
        check(report.right() && report.noteCount == 0, "renew, errors", said(report));
        checkBreaches("renew, what is only reported", model);
    }
    // On another xHCI controller renew reads two registers and changes nothing.
    s = Setup();
    s.dwc3 = false;
    Model::Controller model(s);
    Usb usb(model, s.window, Chip::otherXhci());
    check(usb.prepare().right(), "no DWC3", "prepare");
    model.classDriverResets(true);
    const auto values = model.classDriverValues();
    check(usb.renew().right() && model.classDriverValues() == values, "no DWC3", "renew");
    checkBreaches("no DWC3", model);
}

static void testEachPoint() {
    for (const Named& state : states()) {
        uint32_t accesses, calls;
        {
            Model::Controller model(state.setup);
            Usb usb(model, state.setup.window, chipOf(state.setup, kAll));
            (void)usb.prepare();
            accesses = model.accesses;
            calls = model.calls;
        }
        for (uint32_t at = 0; at < accesses; ++at) {
            Setup s = state.setup;
            s.dieAt = at;
            s.overshoot = 5000;
            Model::Controller model(s);
            Usb usb(model, s.window, chipOf(s, kAll));
            const Report report = usb.prepare();
            checkTruth(state.name + ", link dies", s, model, report, report.tookMicroseconds);
            check(!model.died || report.reason == Reason::NoAnswer, state.name + ", link dies", report.text());

            // Ones for a short while: whatever is answered, "right" has to be true.
            for (uint32_t time : {1u, 2u, 5u}) {
                s = state.setup;
                s.dieAt = at;
                s.dieFor = time;
                (void)run(state.name + ", link flickers", s);
            }
        }
        for (uint32_t at = 0; at < calls; ++at)
            for (uint64_t time : {uint64_t{60000}, uint64_t{450000}, uint64_t{20000000}})
                for (bool late : {false, true}) {
                    Setup s = state.setup;
                    s.sleepAt = at;
                    s.sleepFor = time;
                    s.lateWrites = late;
                    expectState(state.name + ", thread sleeps", s);
                }
        for (uint32_t at = 0; at < calls; ++at) {
            Setup s = state.setup;
            s.plugAtCall = at;
            expectState(state.name + ", device plugged in", s);
        }
    }
}

static void testTime() {
    // Everything as slow as it may be, and every wait 10 ms longer than asked.
    for (uint32_t overshoot : {0u, 3000u, 10000u}) {
        Setup s;
        s.standardList(true);
        s.firmwareOwns = true;
        s.overshoot = overshoot;
        s.ownerTime = 1000000;
        s.haltTime = 16000;
        s.resetTime = 600000;
        s.state = State::PortInReset;
        s.firstTime = 1090000;
        expect("all slow", s, Reason::Right);
        s.resetTime = kNever;
        expect("all slow, then no end", s, Reason::ResetDoesNotEnd);
        s.resetTime = 600000;
        s.state = State::InReset;
        s.firstTime = 390000;
        s.allOnesInReset = s.onesInReset = true;
        expect("slow first reset", s, Reason::Right);
        s.resetTime = 500000;
        s.releaseReset = 390000;
        s.ownerTime = 990000;
        expect("a second reset by the firmware", s, Reason::Right);
        // Every wait that has an end of its own is used up, and the rest goes into resets.
        s = Setup();
        s.standardList(true);
        s.firmwareOwns = true;
        s.ownerTime = kNever;
        s.overshoot = overshoot;
        s.state = State::InReset;
        s.firstTime = 1700000;
        s.resetTime = 900000;
        s.haltAfterReset = 45000;
        s.errorAfterReset = 1u << 9;
        const Report full = run("nearly the whole budget", s);
        check(full.right() && full.tookMicroseconds > 2650000, "nearly the whole budget", said(full));
        s.resetTime = kNever;
        expect("the whole budget", s, Reason::ResetDoesNotEnd);
        s.state = State::NotReady;
        s.firstTime = kNever;
        expect("the whole budget, not ready", s, Reason::NotReady);
        s = Setup();
        s.overshoot = overshoot;
        s.interrupters = 1024;
        s.doorbells = 0x9000;
        s.listAt = 0xa000;
        s.standardList(false);
        expect("1024 interrupters", s, Reason::Right);
    }
}

// A clock that stands still must not hang the caller.
struct StoppedClock {
    Model::Controller& model;
    uint32_t read32(uint32_t at) { return model.read32(at); }
    void write32(uint32_t at, uint32_t value) { model.write32(at, value); }
    void write8(uint32_t at, uint8_t value) { model.write8(at, value); }
    uint64_t microseconds() { return 5; }
    void waitMicroseconds(uint32_t time) { model.waitMicroseconds(time); }
};

static void testShapes() {
    int n = 0;
    for (uint8_t op : {0x20, 0x40, 0x80, 0xfc})
        for (uint8_t ports : {1, 2, 31, 32, 255})
            for (uint8_t slots : {1, 32, 255})
                for (uint16_t interrupters : {3, 8, 1024}) {
                    Setup s;
                    s.op = op; s.ports = ports; s.slots = slots; s.interrupters = interrupters;
                    s.version = ++n % 2 != 0 ? 0x0120 : 0x0100;
                    s.wide = n % 3 != 0;
                    s.pageSize = 1u << (n % 16);
                    s.runtime = 0x2000; s.doorbells = 0xb000; s.listAt = 0xb800;
                    s.standardList(n % 5 == 0);
                    s.firmwareOwns = n % 10 == 0;
                    s.ownerTime = 3000;
                    if (ports < 3) {
                        s.list = {{s.listAt, 0x02000002}, {s.listAt + 4, 0x20425355},
                                  {s.listAt + 8, uint32_t{ports} << 8 | 1}, {s.listAt + 12, 0}};
                        s.legacyAt = 0;
                    }
                    s.dwc3 = n % 2 == 0;
                    expect("shape", s, Reason::Right);
                }
    Setup s;
    s.resetTime = kNever;
    Model::Controller model(s);
    StoppedClock hardware{model};
    Controller<StoppedClock> usb(hardware, s.window, Chip::dwc3(wishes(kAll)));
    check(usb.prepare().reason == Reason::ResetDoesNotEnd, "stopped clock", "wrong answer");
}

// Two controllers at once: the second runs completely between two accesses of the first.
struct Interrupting {
    Model::Controller& model;
    Usb& other;
    Report& answer;
    uint32_t at, n = 0;
    uint32_t read32(uint32_t where) {
        if (n++ == at)
            answer = other.prepare();
        return model.read32(where);
    }
    void write32(uint32_t where, uint32_t value) { model.write32(where, value); }
    void write8(uint32_t where, uint8_t value) { model.write8(where, value); }
    uint64_t microseconds() { return model.microseconds(); }
    void waitMicroseconds(uint32_t time) { model.waitMicroseconds(time); }
};

static void testTwo() {
    for (uint32_t at = 0; at < 60; ++at) {
        Setup s;
        Model::Controller a(s), b(s);
        Usb second(b, s.window, Chip::dwc3(wishes(kAll)));
        Report answer;
        Interrupting hardware{a, second, answer, at};
        Controller<Interrupting> first(hardware, s.window, Chip::dwc3(wishes(kAll)));
        check(first.prepare().right() && answer.right(), "two controllers", "not right");
        check(a.missing().empty() && b.missing().empty(), "two controllers", "not true");
    }
}

static void testWords() {
    std::set<std::string> all;
    for (int i = 0; i < static_cast<int>(Reason::Count); ++i) {
        const Reason reason = static_cast<Reason>(i);
        check(all.insert(words(reason)).second, words(reason), "the same words twice");
        check(reason == Reason::NothingDone || seen.count(reason) != 0, words(reason), "never reached by a test");
    }
    check(all.count(words(Reason::Count)) == 0, "words", "a reason has none");
    check(!Report().right(), "empty report", "is right");
}

// The model has to complain, or its silence means nothing.
static void testModel() {
    auto complains = [](const char* what, State state, auto act) {
        Setup s;
        s.state = state;
        s.standardList(true);
        Model::Controller model(s);
        act(model);
        model.settle();
        check(model.breaches.size() == 1, what, "the model noted " + std::to_string(model.breaches.size()) + " breaches");
    };
    using M = Model::Controller;
    const State running = State::Running, halted = State::HaltedWithOldValues;
    complains("reset while running", running, [](M& m) { m.write32(0x20, 0x41052); });
    complains("run", halted, [](M& m) { m.write32(0x20, 0x41051); });
    complains("preserved", halted, [](M& m) { m.write32(0x20, 0); });
    complains("light reset", halted, [](M& m) { m.write32(0x20, 0x410d0); });
    complains("status reserved", halted, [](M& m) { m.write32(0x24, 0x20); });
    complains("not ready", State::NotReady, [](M& m) { m.write32(0x34, 0x70000); });
    complains("in reset", State::InReset, [](M& m) { m.write32(0x24, 0x8); });
    complains("port in reset", State::PortInReset, [](M& m) { m.write32(0x20, 0x41050); });
    complains("read-only", halted, [](M& m) { m.write32(0x04, 0); });
    complains("semaphores", halted, [](M& m) { m.write32(0x8a0, 0x01000001); });
    complains("firmware's byte", halted, [](M& m) { m.write8(0x8a2, 0); });
    complains("semaphore's neighbours", halted, [](M& m) { m.write8(0x8a3, 1); });
    complains("chip while running", running, [](M& m) { m.write32(0xc104, 0x1800); });
    complains("chip reserved", halted, [](M& m) { m.write32(0xc104, 0x1801); });
    complains("bursts' neighbours", halted, [](M& m) { m.write32(0xc100, 0x10e); });
    complains("chip zero bits", halted, [](M& m) { m.write32(0xc108, 0x22080800); });
    complains("chip threshold", halted, [](M& m) { m.write32(0xc108, 0x29080000); });
    complains("detection", halted, [](M& m) { m.write32(0xc2c0, 0x118e0002); });
    complains("core reset of a host", halted, [](M& m) { m.write32(0xc110, m.chip[0xc110] | 0x800); });
    complains("mode without a core reset", halted, [](M& m) {
        m.chip[0xc110] = (m.chip[0xc110] & ~0x3000u) | 0x2000;
        m.write32(0xc110, (m.chip[0xc110] & ~0x3000u) | 0x1000);
    });
    complains("identification", halted, [](M& m) { m.write32(0xc120, 0); });
    complains("outside", halted, [](M& m) { (void)m.read32(0x100000); });
    complains("not aligned", halted, [](M& m) { (void)m.read32(0x2); });
}

int USBControllerMain() {
    testModel();
    testStates();
    testRefusals();
    testModes();
    testSurprises();
    testWishes();
    testRenew();
    testBursts();
    testLastLook();
    testTime();
    testShapes();
    testTwo();
    testEachPoint();
    testWords();
    printf("%ld checks in %ld runs, the longest without a sleep took %llu us, %d failures\n", checks, runs,
           static_cast<unsigned long long>(longest), failures);
    return failures == 0 ? 0 : 1;
}
