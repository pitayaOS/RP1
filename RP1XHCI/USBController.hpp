// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

// Takes one xHCI controller from the firmware and leaves it halted, reset and set as the board asks.
//
//     Wishes wishes;                        // each property of the device tree's node goes through take()
//     Controller usb(access, window, Chip::dwc3(wishes));
//     Report report = usb.prepare();        // once, before the class driver starts
//     report = usb.renew();                 // after each later reset or wake, while the controller is halted
//
// A controller that is out of its reset, ready, halted and answers is right, whatever else its registers hold.
// What is odd about it stands in the report's notes, for the log.
//
// Where the numbers are from: Documents/RP1XHCI.md, "Sources". "Ones" means a reading of 0xffffffff, which is what a dead link gives.
namespace RP1USB {

enum class Reason : uint8_t {
    Right,
    NothingDone,
    AlreadyPrepared,
    NotPrepared,
    BadWish,
    NoAnswer,
    AreaOutside,
    BadOperationalStart,
    OldVersion,
    NoSlot,
    NoPort,
    FewInterrupters,
    BadPageSize,
    BadList,
    NoProtocol,
    FirmwareKeepsIt,
    NotReady,
    ResetDoesNotEnd,
    SaveOrRestoreGoesOn,
    DoesNotHalt,
    InternalError,
    SystemError,
    SaveOrRestoreError,
    NotAtDefault,
    NotDwc3,
    NotHostMode,
    WishNotTaken,
    RunsWithoutWishes,
    OwnershipNotKept,
    BurstsWereSet,
    Count
};

constexpr const char* words(Reason reason) {
    switch (reason) {
    case Reason::Right: return "ready for the class driver";
    case Reason::NothingDone: return "nothing was tried yet";
    case Reason::AlreadyPrepared: return "prepare was called twice, the second call did nothing";
    case Reason::NotPrepared: return "renew was called without a successful prepare";
    case Reason::BadWish: return "the device tree asks for something the chip has no setting for";
    case Reason::NoAnswer: return "the controller does not answer, reads give ones";
    case Reason::AreaOutside: return "a register area leaves the register window or lies over the fixed registers";
    case Reason::BadOperationalStart: return "the operational registers begin at an impossible place";
    case Reason::OldVersion: return "the interface version is below 1.0.0";
    case Reason::NoSlot: return "the controller has no device slot";
    case Reason::NoPort: return "the controller has no port";
    case Reason::FewInterrupters: return "the controller has fewer than 3 interrupters";
    case Reason::BadPageSize: return "the page size register does not name exactly one size";
    case Reason::BadList: return "the list of extended capabilities leaves the window or does not end";
    case Reason::NoProtocol: return "no USB 2.0 or 3.x protocol is announced";
    case Reason::FirmwareKeepsIt: return "the firmware does not give up its ownership";
    case Reason::NotReady: return "the controller stays not ready";
    case Reason::ResetDoesNotEnd: return "a reset of the controller does not end";
    case Reason::SaveOrRestoreGoesOn: return "a save or restore of the state does not end";
    case Reason::DoesNotHalt: return "the controller does not halt";
    case Reason::InternalError: return "an internal error is reported after the reset";
    case Reason::SystemError: return "a host system error is reported after the reset";
    case Reason::SaveOrRestoreError: return "a save or restore error is reported after the reset";
    case Reason::NotAtDefault: return "a register is not at its default after the reset";
    case Reason::NotDwc3: return "the device tree says DWC3, the core's identification does not";
    case Reason::NotHostMode: return "the core was told to be a host and does not read back as one";
    case Reason::WishNotTaken: return "the chip does not keep a setting the board asks for";
    case Reason::RunsWithoutWishes: return "a setting the board asks for is lost and the controller already runs";
    case Reason::OwnershipNotKept: return "nobody holds the controller, but the system's ownership bit does not stay set";
    case Reason::BurstsWereSet: return "the bursts on the chip's bus had to be set to 4, 8 and 16 beats";
    case Reason::Count: break;
    }
    return "unknown reason";
}

// For the log: how the tree's number is read.
inline constexpr const char* kPipeLimitReading = "snps,axi-pipe-limit counts requests: 8 means 8, the field's code is 7";

// The board's wishes, taken property by property as they stand in the device tree.
class Wishes {
public:
    enum class Taken : uint8_t {
        Wish,          // it is a wish and was noted
        NotForUs,      // it asks nothing of this piece
        Unknown,       // a chip property that this piece does not know: worth a line in the log
        Malformed      // it is a wish that cannot be met: prepare() notes BadWish and grants the others
    };

    Taken take(const char* name, const void* data, size_t length) {
        if (same(name, "dr_mode")) {
            const char* mode = static_cast<const char*>(data);
            const bool isHost = mode != nullptr && (length == 4 || (length == 5 && mode[4] == 0)) &&
                mode[0] == 'h' && mode[1] == 'o' && mode[2] == 's' && mode[3] == 't';
            if (!isHost)
                return malformed();
            host_ = true;
            return Taken::Wish;
        }
        if (!same(name, "snps,", 5))
            return Taken::NotForUs;
        if (same(name, "snps,dis_rxdet_inp3_quirk"))
            return flag(noDetectionInP3_);
        if (same(name, "snps,enhanced-nak-fs-quirk"))
            return flag(enhancedNakFullSpeed_);
        if (same(name, "snps,parkmode-disable-ss-quirk"))
            return flag(noParkSuper_);
        if (same(name, "snps,parkmode-disable-fsls-quirk"))
            return flag(noParkFullLow_);
        if (same(name, "snps,axi-pipe-limit"))
            return number(pipeLimit_, data, length, 1, 16);
        if (same(name, "snps,tx-max-burst"))
            return number(burst_, data, length, 1, 16);
        if (same(name, "snps,tx-thr-num-pkt"))
            return number(threshold_, data, length, 1, 15);
        return Taken::Unknown;
    }

private:
    template <class> friend class Controller;

    struct Number {
        bool wished = false;
        uint8_t value = 0;
    };

    bool contradictory() const { return burst_.wished && threshold_.wished && threshold_.value > burst_.value; }
    bool possible() const { return !malformed_ && !contradictory(); }

    Taken malformed() {
        malformed_ = true;
        return Taken::Malformed;
    }
    static Taken flag(bool& wish) {
        wish = true;
        return Taken::Wish;
    }
    Taken number(Number& wish, const void* data, size_t length, uint8_t least, uint8_t most) {
        if (data == nullptr || length != 1)
            return malformed();
        const uint8_t value = *static_cast<const uint8_t*>(data);
        if (value < least || value > most)
            return malformed();
        wish = {true, value};
        return Taken::Wish;
    }
    static bool same(const char* a, const char* b, size_t most = SIZE_MAX) {
        if (a == nullptr)
            return false;
        for (size_t i = 0; i < most; ++i) {
            if (a[i] != b[i])
                return false;
            if (a[i] == 0)
                break;
        }
        return true;
    }

    bool malformed_ = false;
    bool host_ = false;
    bool noDetectionInP3_ = false;
    bool enhancedNakFullSpeed_ = false;
    bool noParkSuper_ = false;
    bool noParkFullLow_ = false;
    Number pipeLimit_;
    Number burst_;
    Number threshold_;
};

// Only a DWC3 can be given wishes, and it cannot be named without them.
class Chip {
public:
    static Chip dwc3(const Wishes& wishes) { return Chip(true, wishes); }
    static Chip otherXhci() { return Chip(false, Wishes()); }

private:
    template <class> friend class Controller;
    Chip(bool isDwc3, const Wishes& wishes) : isDwc3_(isDwc3), wishes_(wishes) {}
    bool isDwc3_;
    Wishes wishes_;
};

// One of the chip's own settings at three moments. Each column counts only if the report says it was read.
struct ChipSetting {
    const char* name;
    uint32_t at;
    uint32_t found;
    uint32_t afterReset;
    uint32_t now;
};

inline constexpr size_t kChipSettings = 10;

// Something for the log that is no reason to refuse the controller. The text is words(reason).
struct Note {
    Reason reason = Reason::NothingDone;
    uint32_t at = 0;                  // 0: no register led to it
    uint32_t reading = 0;
    uint32_t wanted = 0;              // the default, or what the board asks for
};

inline constexpr uint32_t kNotes = 16;

struct [[nodiscard]] Report {
    Reason reason = Reason::NothingDone;
    bool right() const { return reason == Reason::Right; }
    const char* text() const { return words(reason); }

    // False means: it may be running and may still use the memory of whoever had it before.
    bool knownHalted = false;

    // The register, its reading and what was wanted there, if a reading led to the reason.
    bool hasReading = false;
    uint32_t at = 0;
    uint32_t reading = 0;
    uint32_t wanted = 0;

    // Filled whether the answer is right or not. Each call of prepare() or renew() begins with none.
    uint32_t noteCount = 0;
    bool moreNotes = false;           // there were more than the room holds
    Note notes[kNotes];

    // Each group counts only if its flag is set.
    bool versionRead = false;
    uint16_t version = 0;             // 0x0110 is 1.1.0
    uint32_t operationalStart = 0;

    bool countsRead = false;
    uint8_t ports = 0;
    uint8_t slots = 0;
    uint16_t interrupters = 0;

    bool capabilitiesRead = false;
    bool only32BitAddresses = false;  // no failure, but the class driver then needs memory below 4 GB

    bool stateRead = false;           // as found, before anything was changed
    uint32_t commandFound = 0;
    uint32_t statusFound = 0;
    bool hasLegacySupport = false;    // counts once capabilitiesRead is set, and if BadList is not among the notes

    bool coreRead = false;
    uint32_t core = 0;                // 0x5533330b is "U3", release 3.30b

    bool foundRead = false;
    bool afterResetRead = false;
    bool nowRead = false;
    ChipSetting chip[kChipSettings] = {
        {"GSBUSCFG0", 0xc100, 0, 0, 0},    {"GSBUSCFG1", 0xc104, 0, 0, 0},   {"GTXTHRCFG", 0xc108, 0, 0, 0},
        {"GRXTHRCFG", 0xc10c, 0, 0, 0},    {"GCTL", 0xc110, 0, 0, 0},        {"GUCTL1", 0xc11c, 0, 0, 0},
        {"GUCTL", 0xc12c, 0, 0, 0},        {"GUSB2PHYCFG0", 0xc200, 0, 0, 0}, {"GUSB3PIPECTL0", 0xc2c0, 0, 0, 0},
        {"GFLADJ", 0xc630, 0, 0, 0},
    };

    uint64_t tookMicroseconds = 0;
};

// What the caller lends. Offsets count from the start of this controller's register window.
// - waitMicroseconds waits at least as long as asked and may sleep.
// - The clock never runs backwards.
// - write8 is a true single byte access: the firmware's semaphore is the byte next to ours.
template <class A>
concept Access = requires(A& a, uint32_t at, uint32_t value, uint8_t byte) {
    requires __is_same(decltype(a.read32(at)), uint32_t);
    a.write32(at, value);
    a.write8(at, byte);
    requires __is_same(decltype(a.microseconds()), uint64_t);
    a.waitMicroseconds(value);
};

// One object for one controller, one caller at a time. Two objects share nothing.
template <class Hardware>
class Controller {
    static_assert(Access<Hardware>);

public:
    Controller(Hardware& hardware, uint64_t windowBytes, const Chip& chip)
        : hw_(hardware), window_(windowBytes), chip_(chip) {}
    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;

    // Once for each object, and never while a class driver uses the controller: it halts and resets it.
    Report prepare() {
        Report report;
        if (tried_) {
            report.reason = Reason::AlreadyPrepared;
            return report;
        }
        tried_ = true;
        work(true);
        prepared_ = report_.right();
        return report_;
    }

    // As often as needed. Touches only the chip's own registers, and writes only what is not in force.
    // To be called after a reset or a wake has ended and before "run" is set; nobody may set "run" meanwhile.
    // Called too late, on a controller that runs, it writes nothing: right() with knownHalted == false, and a note for
    // each wish that is not in force.
    Report renew() {
        Report report;
        if (!prepared_) {
            report.reason = Reason::NotPrepared;
            return report;
        }
        report_.reason = Reason::NothingDone;
        report_.knownHalted = report_.hasReading = report_.moreNotes = false;
        report_.noteCount = 0;
        report_.stateRead = report_.coreRead = false;
        report_.foundRead = report_.afterResetRead = report_.nowRead = false;
        work(false);
        return report_;
    }

private:
    static constexpr uint32_t kOnes = 0xffffffff;

    static constexpr uint32_t kCapabilityBytes = 0x20;
    static constexpr uint32_t kCounts = 0x04, kCapabilities1 = 0x10, kDoorbells = 0x14, kRuntime = 0x18;

    static constexpr uint32_t kCommand = 0x00, kStatus = 0x04, kPageSize = 0x08, kNotifications = 0x14;
    static constexpr uint32_t kCommandRing = 0x18, kContexts = 0x30, kConfigure = 0x38, kPorts = 0x400;
    static constexpr uint32_t kPortReset = 1u << 4;

    static constexpr uint32_t kRun = 1u << 0, kReset = 1u << 1, kInterrupts = 1u << 2, kErrorSignal = 1u << 3;
    static constexpr uint32_t kLightReset = 1u << 7, kSave = 1u << 8, kRestore = 1u << 9;
    static constexpr uint32_t kCommandDefined = 0x1ef8f;

    static constexpr uint32_t kHalted = 1u << 0, kSystemError = 1u << 2, kEvent = 1u << 3;
    static constexpr uint32_t kSaving = 1u << 8, kRestoring = 1u << 9, kSaveError = 1u << 10;
    static constexpr uint32_t kNotReady = 1u << 11, kInternalError = 1u << 12;

    static constexpr uint32_t kCore = 0xc120, kCoreName = 0x5533;
    static constexpr uint32_t kChipEnd = 0xc634;              // the end of GFLADJ, the last one used
    static constexpr uint32_t kBus0 = 0xc100, kBurstMask = 0xff, kBursts = 0x0e;   // 4, 8 and 16 beats, the most of AXI3
    static constexpr uint32_t kBus1 = 0xc104, kTxThreshold = 0xc108, kControl = 0xc110, kUser1 = 0xc11c;
    static constexpr uint32_t kPipe = 0xc2c0;
    static constexpr uint32_t kTxZero = 0xfu << 11;           // to be written as zero
    static constexpr uint32_t kFirmwareOwns = 1u << 16, kSystemOwns = 1u << 24;
    static constexpr uint32_t kModeMask = 3u << 12, kModeHost = 1u << 12, kModeOtg = 3u << 12;
    static constexpr uint32_t kCoreReset = 1u << 11;

    // Microseconds. One budget for all the waiting of a call; a limit of its own only where one is needed.
    static constexpr uint32_t kBudget = 2900000;
    static constexpr uint32_t kPoll = 1000;
    static constexpr uint32_t kLongestPause = 20000;
    static constexpr uint32_t kFirstAnswerLimit = 400000;
    static constexpr uint32_t kFirmwareLimit = 1000000;
    static constexpr uint32_t kHaltLimit = 50000;
    static constexpr uint32_t kPortResetLimit = 100000;
    static constexpr uint32_t kSaveLimit = 100000;            // for saves, restores and light resets together
    static constexpr uint32_t kOtherModeReadyLimit = 50000;
    static constexpr uint32_t kOtherModeResetLimit = 600000;  // also for a link that gives only ones

    // Places in Report::chip: UG1087 does not name them among what a reset of the core leaves alone.
    static constexpr uint8_t kLostInCoreReset[] = {0, 1, 2, 3, 5, 9};

    static constexpr uint32_t kLongestList = 256;

    static constexpr uint32_t kMostSettings = 6;

    struct Setting {
        uint32_t at = 0;
        uint32_t mask = 0;
        uint32_t bits = 0;
        uint32_t neverWrite = 0;
    };

    void work(bool prepares) {
        const uint64_t begin = hw_.microseconds();
        left_ = kBudget;
        saveLeft_ = kSaveLimit;
        if (prepares)
            prepareSteps();
        else
            renewSteps();
        if (!refused())
            report_.reason = Reason::Right;
        report_.tookMicroseconds = hw_.microseconds() - begin;
    }

    // Begins a wait of its own: the time is up when left_ has come down to the answer. Each loop looks first and asks
    // for the time after it, so one look is always taken, and what was done in time is seen.
    uint32_t until(uint32_t limit) {
        stamp_ = hw_.microseconds();
        return left_ > limit ? left_ - limit : 0;
    }

    // Only pauses use up the time. If the thread sleeps in one, or the clock stands still, it still counts as one pause.
    uint32_t pause() {
        hw_.waitMicroseconds(kPoll);
        const uint64_t now = hw_.microseconds(), took = now - stamp_;
        stamp_ = now;
        const uint32_t counted = took < kPoll ? kPoll : took > kLongestPause ? kLongestPause : static_cast<uint32_t>(took);
        left_ -= counted < left_ ? counted : left_;
        return counted;
    }

    bool refused() const { return report_.reason != Reason::NothingDone; }

    // The first reason stays; what comes after it is only cleaning up.
    bool refuse(Reason reason) {
        if (!refused())
            report_.reason = reason;
        return false;
    }
    bool refuse(Reason reason, uint32_t at, uint32_t reading, uint32_t wanted = 0) {
        if (!refused()) {
            report_.hasReading = true;
            report_.at = at;
            report_.reading = reading;
            report_.wanted = wanted;
        }
        return refuse(reason);
    }

    void note(Reason reason, uint32_t at = 0, uint32_t reading = 0, uint32_t wanted = 0) {
        if (report_.noteCount == kNotes)
            report_.moreNotes = true;
        else
            report_.notes[report_.noteCount++] = {reason, at, reading, wanted};
    }

    // The first register never holds ones, so it tells a dead link from a register that does.
    bool answers() { return hw_.read32(0) != kOnes; }

    // False: no answer. Ones are handed out only where the caller can live with them.
    bool read(uint32_t at, uint32_t& value, bool mayBeOnes = false) {
        value = hw_.read32(at);
        if (value != kOnes)
            return true;
        if (answers()) {
            value = hw_.read32(at);
            if (value != kOnes || (mayBeOnes && answers()))
                return true;
        }
        forgetHostSide();   // a link that fails explains it
        return refuse(Reason::NoAnswer, at, value);
    }

    // While someone's reset may still go on, ones need not mean that the link is dead.
    bool readPatiently(uint32_t end, uint32_t at, uint32_t& value, bool mayBeOnes = false) {
        while ((value = hw_.read32(at)) == kOnes) {
            if (left_ <= end)
                return (mayBeOnes && answers()) || refuse(Reason::NoAnswer, at, value);
            pause();
        }
        return true;
    }

    // A controller that is refused for what it is, is still stopped and reset.
    void prepareSteps() {
        if (!readCapabilities())
            return;
        takeOwnership();
        if (!bringToRest(true) || !reset() || !bringToRest(false) || !checkPageSize() || refused())
            return;
        if (chip_.isDwc3_) {
            if (!readChip(&ChipSetting::afterReset, report_.afterResetRead))
                return;
            if (!chip_.wishes_.possible())
                note(Reason::BadWish);
            if (!grantWishes(true) || !readChip(&ChipSetting::now, report_.nowRead))
                return;
        }
        // The last look comes after everything else: it is what "right" rests on.
        if (noteSurprises() && settle())
            waitUntilHalted();
    }

    void renewSteps() {
        const bool runs = settle() && noteState() && (report_.commandFound & kRun) != 0;
        if ((!runs && !bringToRest(false)) || refused())
            return;
        if (chip_.isDwc3_ && ((runs && (!readCore() || !readChip(&ChipSetting::found, report_.foundRead))) ||
                              !grantWishes(!runs) || !readChip(&ChipSetting::now, report_.nowRead)))
            return;
        uint32_t status;
        if (!read(op_ + kStatus, status))
            return;
        if ((status & (kSaving | kRestoring)) != 0)
            note(Reason::SaveOrRestoreGoesOn, op_ + kStatus, status);
        if (!runs && settle())
            waitUntilHalted();
    }

    // False: nothing more can be touched safely. A refusal that returns true still lets the controller be stopped.
    bool readCapabilities() {
        if (window_ < kCapabilityBytes)
            return refuse(Reason::AreaOutside);

        const uint32_t end = until(kFirstAnswerLimit);
        uint32_t first, counts, capabilities, doorbells, runtime;
        if (!readPatiently(end, 0, first))
            return false;
        report_.version = static_cast<uint16_t>(first >> 16);
        report_.operationalStart = op_ = first & 0xff;
        report_.versionRead = true;

        if (!readPatiently(end, kCounts, counts))
            return false;
        report_.slots = static_cast<uint8_t>(counts);
        report_.interrupters = static_cast<uint16_t>((counts >> 8) & 0x7ff);
        report_.ports = static_cast<uint8_t>(counts >> 24);
        report_.countsRead = true;

        if (!readPatiently(end, kCapabilities1, capabilities) || !readPatiently(end, kDoorbells, doorbells) ||
            !readPatiently(end, kRuntime, runtime))
            return false;

        if (op_ < kCapabilityBytes || op_ % 4 != 0)
            return refuse(Reason::BadOperationalStart, 0, first);
        if (uint64_t{op_} + kPorts + 0x10 * uint64_t{report_.ports} > window_)
            return refuse(Reason::AreaOutside, 0, first);

        if (report_.version < 0x0100)
            refuse(Reason::OldVersion, 0, first);
        if (report_.slots == 0)
            note(Reason::NoSlot, kCounts, counts);
        if (report_.ports == 0)
            note(Reason::NoPort, kCounts, counts);
        if (report_.interrupters < 3)
            refuse(Reason::FewInterrupters, kCounts, counts);

        runtime_ = runtime & ~0x1fu;
        if (runtime_ < kCapabilityBytes || uint64_t{runtime_} + 0x20 + 0x20 * uint64_t{report_.interrupters} > window_)
            refuse(Reason::AreaOutside, kRuntime, runtime);
        const uint32_t bells = doorbells & ~3u;
        if (bells < kCapabilityBytes || uint64_t{bells} + 4 * (uint64_t{report_.slots} + 1) > window_)
            refuse(Reason::AreaOutside, kDoorbells, doorbells);
        if (chip_.isDwc3_ && window_ < kChipEnd)
            refuse(Reason::AreaOutside);

        report_.only32BitAddresses = (capabilities & 1) == 0;
        return walkList(end, capabilities);
    }

    bool walkList(uint32_t end, uint32_t capabilities) {
        bool usable = false;
        bool broken = false;
        uint64_t at = uint64_t{capabilities >> 16} * 4;
        uint32_t holder = kCapabilities1, link = capabilities;
        for (uint32_t steps = 0; at != 0; ++steps) {
            if (at < kCapabilityBytes || at + 4 > window_ || steps == kLongestList) {
                broken = true;
                break;
            }
            const uint32_t here = static_cast<uint32_t>(at);
            uint32_t head;
            if (!readPatiently(end, here, head, true))
                return false;
            holder = here;
            link = head;
            const uint32_t id = head & 0xff;
            if (head == kOnes || (id == 1 && at + 8 > window_) || (id == 2 && at + 16 > window_)) {
                broken = true;
                break;
            }
            if (id == 1 && legacy_ == 0)
                legacy_ = here;
            if (id == 2) {
                uint32_t name, range;
                if (!readPatiently(end, here + 4, name, true) || !readPatiently(end, here + 8, range, true))
                    return false;
                usable |= isUsable(head >> 16, name, range & 0xff, (range >> 8) & 0xff);
            }
            const uint32_t next = (head >> 8) & 0xff;
            at = next == 0 ? 0 : at + uint64_t{next} * 4;
        }
        report_.hasLegacySupport = legacy_ != 0;
        report_.capabilitiesRead = true;
        if (broken)
            note(Reason::BadList, holder, link);
        else if (!usable)
            note(Reason::NoProtocol, kCapabilities1, capabilities);
        return true;
    }

    bool isUsable(uint32_t revision, uint32_t name, uint32_t first, uint32_t count) const {
        return name == 0x20425355 &&
            (revision == 0x0200 || revision == 0x0300 || revision == 0x0310 || revision == 0x0320) &&
            first != 0 && count != 0 && first + count - 1 <= report_.ports;
    }

    // Asks the firmware and waits, but only if its bit is set. One that does not let go had the time that the
    // specification gives it. After that the work goes on.
    void takeOwnership() {
        if (legacy_ == 0)
            return;
        bool asked = false;
        for (uint32_t end = until(kFirmwareLimit);;) {
            // Ones: a reset may be going on, the firmware's too. noteSurprises() looks again.
            const uint32_t value = hw_.read32(legacy_);
            if (value != kOnes) {
                const bool isFree = (value & kFirmwareOwns) == 0;
                if (left_ <= end || (isFree && (asked || (value & kSystemOwns) != 0)))
                    return noteOwner(value);
                if ((value & kSystemOwns) == 0) {   // again, if the last time was lost
                    hw_.write8(legacy_ + 3, static_cast<uint8_t>(value >> 24 | 1));
                    hw_.read32(legacy_);
                }
                if (!asked)
                    end = until(kFirmwareLimit);   // its second begins when it was asked
                asked = true;
                if (isFree)
                    continue;
            }
            if (left_ <= end)
                return;
            pause();
        }
    }

    void noteOwner(uint32_t value) {
        if ((value & (kFirmwareOwns | kSystemOwns)) == kSystemOwns)
            return;
        note((value & kFirmwareOwns) != 0 ? Reason::FirmwareKeepsIt : Reason::OwnershipNotKept, legacy_, value, kSystemOwns);
        legacy_ = 0;   // noted once is enough
    }

    bool hasChip() const { return chip_.isDwc3_ && window_ >= kChipEnd; }
    bool shallBeHost() const { return hasChip() && chip_.wishes_.host_; }
    // A core that is held in its own reset is no host either.
    static bool isHost(uint32_t control) { return (control & (kModeMask | kCoreReset)) == kModeHost; }
    bool isInOtherMode() {
        if (!shallBeHost())
            return false;
        const uint32_t control = hw_.read32(kControl);
        return control != kOnes && !isHost(control);
    }

    // Waits until no reset goes on and the controller is ready: from then on its registers may be written.
    // In another mode than host these bits may mean nothing, so they get less time then.
    bool settle() {
        for (uint32_t readyEnd = 0, resetEnd = until(kOtherModeResetLimit);;) {
            Reason reason = Reason::NoAnswer;
            uint32_t at = op_ + kCommand;
            const uint32_t command = hw_.read32(at);
            uint32_t value = command;
            if ((command & kReset) == 0) {
                at = op_ + kStatus;
                value = hw_.read32(at);
                if (value != kOnes && (value & kNotReady) == 0) {
                    if (((command & kLightReset) | (value & (kSaving | kRestoring))) == 0 || saveLeft_ == 0 || left_ == 0)
                        return true;
                    const uint32_t took = pause();
                    saveLeft_ -= took < saveLeft_ ? took : saveLeft_;
                    continue;
                }
                if (value != kOnes)
                    reason = Reason::NotReady;
            } else if (command != kOnes) {
                reason = Reason::ResetDoesNotEnd;
            }
            if (reason != Reason::NotReady || readyEnd == 0)
                readyEnd = until(kOtherModeReadyLimit);
            if (left_ == 0 || (reason == Reason::NotReady && left_ <= readyEnd && isInOtherMode()) ||
                (left_ <= resetEnd && (!answers() || isInOtherMode())))
                return refuse(reason, at, value);
            pause();
        }
    }

    // Ready and halted, and a host if the tree asks for one. What the host side says in another mode counts for nothing:
    // then the mode is set and the host side is asked again, twice in case a write was lost.
    // False: it is not at rest, or it does not answer.
    bool bringToRest(bool beforeReset) {
        for (uint32_t tries = 0;; ++tries) {
            const bool isSettled = settle();
            const bool rests = noteState() && isSettled && (beforeReset ? halt() : waitUntilHalted());
            if (isSettled && report_.reason == Reason::NoAnswer)
                return false;
            if (!hasChip() || !readCore() || (!report_.foundRead && !readChip(&ChipSetting::found, report_.foundRead)) ||
                !chip_.wishes_.host_)
                return rests;
            uint32_t control;
            if (!read(kControl, control))
                return false;
            if (isHost(control))
                return rests && (tries == 0 || !beforeReset || putBack());
            forgetHostSide();
            if (tries == 2) {
                refuse(Reason::NotHostMode, kControl, control, kModeHost);
                return rests;
            }
            setHostMode(control, beforeReset);
        }
    }

    void forgetHostSide() {
        const Reason reason = report_.reason;
        if (reason != Reason::NoAnswer && reason != Reason::NotReady && reason != Reason::ResetDoesNotEnd &&
            reason != Reason::DoesNotHalt)
            return;
        report_.reason = Reason::NothingDone;
        report_.hasReading = false;
    }

    // The document's way from device to host: reset the core, set the mode, reset the host. The last is for reset().
    // The same way is taken from the mode 0, which has no meaning. From OTG, and after our reset, only the mode is set.
    void setHostMode(uint32_t control, bool beforeReset) {
        report_.knownHalted = false;
        const uint32_t mode = control & kModeMask;
        control &= ~kCoreReset;
        if (beforeReset && mode != kModeOtg && mode != kModeHost) {
            hw_.write32(kControl, control | kCoreReset);
            hw_.read32(kControl);
            hw_.waitMicroseconds(kPoll);
            hw_.write32(kControl, control);
        }
        hw_.write32(kControl, (control & ~kModeMask) | kModeHost);
    }

    // The reset of the core is ours, so what it cleared is ours to put back.
    bool putBack() {
        for (const uint8_t i : kLostInCoreReset) {
            const ChipSetting& setting = report_.chip[i];
            uint32_t value;
            if (!read(setting.at, value, true))
                return false;
            if (setting.found != kOnes && value != setting.found)
                hw_.write32(setting.at, setting.at == kTxThreshold ? setting.found & ~kTxZero : setting.found);
        }
        return true;
    }

    // As found, before anything was changed.
    bool noteState() {
        if (!report_.stateRead)
            report_.stateRead = read(op_ + kCommand, report_.commandFound) && read(op_ + kStatus, report_.statusFound);
        return report_.stateRead;
    }

    bool checkPageSize() {
        uint32_t value;
        if (!read(op_ + kPageSize, value))
            return false;
        const uint32_t sizes = value & 0xffff;
        if ((sizes & (sizes - 1)) != 0)
            return refuse(Reason::BadPageSize, op_ + kPageSize, value);
        if (sizes == 0)
            note(Reason::BadPageSize, op_ + kPageSize, value);
        return true;
    }

    bool readCore() {
        if (!read(kCore, report_.core))
            return false;
        report_.coreRead = true;
        return report_.core >> 16 == kCoreName || refuse(Reason::NotDwc3, kCore, report_.core, kCoreName << 16);
    }

    bool readChip(uint32_t ChipSetting::* moment, bool& done) {
        for (ChipSetting& setting : report_.chip)
            if (!read(setting.at, setting.*moment, true))
                return false;
        done = true;
        return true;
    }

    bool halt() {
        uint32_t command;
        if (!read(op_ + kCommand, command))
            return false;
        if ((command & kRun) != 0) {
            if (!waitForPortResets() || !read(op_ + kCommand, command))
                return false;
            hw_.write32(op_ + kCommand,
                        command & ~(kRun | kReset | kInterrupts | kErrorSignal | kLightReset | kSave | kRestore));
        }
        return waitUntilHalted();
    }

    bool waitUntilHalted() {
        report_.knownHalted = false;
        for (const uint32_t end = until(kHaltLimit);; pause()) {
            uint32_t status;
            if (!read(op_ + kStatus, status))
                return false;
            if ((status & kHalted) != 0)
                return report_.knownHalted = true;
            if (left_ <= end)
                return refuse(Reason::DoesNotHalt, op_ + kStatus, status, kHalted);
        }
    }

    // "Run" may not be cleared while a USB 2 port is in reset. A port that never ends its reset does not keep it running.
    bool waitForPortResets() {
        const uint32_t end = until(kPortResetLimit);
        for (uint32_t port = 0; port < report_.ports; ++port)
            for (;; pause()) {
                uint32_t value;
                if (!read(op_ + kPorts + 0x10 * port, value, true))
                    return false;
                if ((value & kPortReset) == 0 || left_ <= end)
                    break;
            }
        return true;
    }

    bool reset() {
        uint32_t command;
        if (!read(op_ + kCommand, command))
            return false;
        hw_.write32(op_ + kCommand, (command & ~kCommandDefined) | kReset);
        // Readings during a reset may time out, so the first one waits a little.
        hw_.waitMicroseconds(kPoll);
        return true;
    }

    // The settings that the wishes come to, given what a register holds now. The first one is no wish: the chip's bus
    // needs it, whatever the tree says.
    uint32_t settings(Setting (&list)[kMostSettings], uint32_t threshold) const {
        const Wishes& wishes = chip_.wishes_;
        uint32_t count = 0;
        list[count++] = {kBus0, kBurstMask, kBursts, 0};
        if (wishes.host_)
            list[count++] = {kControl, kModeMask | kCoreReset, kModeHost, 0};
        if (wishes.pipeLimit_.wished)
            list[count++] = {kBus1, 0xfu << 8, (wishes.pipeLimit_.value - 1u) << 8, 0};
        if ((wishes.burst_.wished || wishes.threshold_.wished) && !wishes.contradictory()) {
            // Both fields count only together. One that was not asked for stays if it is legal beside the
            // other, else it gets the value that limits nothing: 1 packet to start, 16 for the longest burst.
            uint32_t packets = (threshold >> 24) & 0xf;
            uint32_t burst = (threshold >> 16) & 0xff;
            if (wishes.burst_.wished)
                burst = wishes.burst_.value;
            if (wishes.threshold_.wished)
                packets = wishes.threshold_.value;
            if (!wishes.burst_.wished && (burst < packets || burst > 16))
                burst = 16;
            if (!wishes.threshold_.wished && (packets == 0 || packets > burst))
                packets = 1;
            list[count++] = {kTxThreshold, 1u << 29 | 0xfu << 24 | 0xffu << 16, 1u << 29 | packets << 24 | burst << 16,
                             kTxZero};
        }
        const uint32_t user = (wishes.enhancedNakFullSpeed_ ? 1u << 19 : 0) | (wishes.noParkSuper_ ? 1u << 17 : 0) |
            (wishes.noParkFullLow_ ? 1u << 15 : 0);
        if (user != 0)
            list[count++] = {kUser1, user, user, 0};
        if (wishes.noDetectionInP3_)
            list[count++] = {kPipe, 1u << 28, 1u << 28, 1u << 23};
        return count;
    }

    // Writes only what is not in force, then looks again and notes what the chip did not keep.
    // On a controller that runs nothing is written, only noted.
    bool grantWishes(bool halted) {
        for (bool write = halted;; write = false) {
            uint32_t threshold;
            if (!read(kTxThreshold, threshold, true))
                return false;
            Setting list[kMostSettings];
            const uint32_t count = settings(list, threshold);
            bool all = true;
            for (uint32_t i = 0; i < count; ++i) {
                const Setting& setting = list[i];
                uint32_t value;
                if (!read(setting.at, value, true))
                    return false;
                if (value != kOnes && (value & setting.mask) == setting.bits)
                    continue;
                all = false;
                if (!write)
                    note(halted ? Reason::WishNotTaken : Reason::RunsWithoutWishes, setting.at, value, setting.bits);
                else if (value != kOnes) {
                    if (setting.at == kBus0)
                        note(Reason::BurstsWereSet, setting.at, value, setting.bits);
                    hw_.write32(setting.at, ((value & ~setting.mask) | setting.bits) & ~setting.neverWrite);
                }
            }
            if (all || !write)
                return true;
        }
    }

    // These return false only if there is no answer.
    bool noteUnless(uint32_t at, uint32_t mask, uint32_t wanted = 0) {
        uint32_t value;
        if (!read(at, value, true))
            return false;
        if ((value & mask) != wanted)
            note(Reason::NotAtDefault, at, value, wanted);
        return true;
    }
    bool noteUnlessZeroAddress(uint32_t at, uint32_t lowMask) {
        return noteUnless(at, lowMask) && (report_.only32BitAddresses || noteUnless(at + 4, kOnes));
    }

    // The errors come first, so that a long row of registers does not take their room.
    bool noteSurprises() {
        uint32_t value;
        if (legacy_ != 0) {
            if (!read(legacy_, value, true))
                return false;
            noteOwner(value);
        }
        if (!read(op_ + kStatus, value))
            return false;
        const auto noteIf = [&](uint32_t bits, Reason reason) {
            if ((value & bits) != 0)
                note(reason, op_ + kStatus, value, kHalted);
        };
        noteIf(kSystemError, Reason::SystemError);
        noteIf(kInternalError, Reason::InternalError);
        noteIf(kSaveError, Reason::SaveOrRestoreError);
        noteIf(kSaving | kRestoring, Reason::SaveOrRestoreGoesOn);
        noteIf(kEvent, Reason::NotAtDefault);
        if (!noteUnless(op_ + kCommand, kCommandDefined) || !noteUnless(op_ + kNotifications, 0xffff) ||
            !noteUnless(op_ + kCommandRing, 0xf) || !noteUnlessZeroAddress(op_ + kContexts, ~0x3fu) ||
            !noteUnless(op_ + kConfigure, 0x3ff))
            return false;
        for (uint32_t i = 0; i < report_.interrupters; ++i) {
            const uint32_t set = runtime_ + 0x20 + 0x20 * i;
            if (!noteUnless(set, 3) || !noteUnless(set + 4, 0xffff, 4000) || !noteUnless(set + 8, 0xffff) ||
                !noteUnlessZeroAddress(set + 0x10, ~0x3fu) || !noteUnlessZeroAddress(set + 0x18, kOnes))
                return false;
        }
        return true;
    }

    Hardware& hw_;
    const uint64_t window_;
    const Chip chip_;
    Report report_;
    uint32_t op_ = 0;
    uint32_t runtime_ = 0;
    uint32_t legacy_ = 0;
    uint32_t left_ = 0;
    uint32_t saveLeft_ = 0;
    uint64_t stamp_ = 0;
    bool tried_ = false;
    bool prepared_ = false;
};

}
