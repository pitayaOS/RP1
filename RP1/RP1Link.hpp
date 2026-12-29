// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// RP1Link.hpp: opens RP1's way to the Pi's memory and its interrupts' way to the GIC, and serves single interrupt lines.
// Where every number and every order of steps comes from: Documents/RP1.md, "Sources".
#pragma once

#include "RP1Chip.hpp"      // isDevicesLine(), kLines, Leftover
#include <stddef.h>
#include <stdint.h>

namespace RP1Chip {

constexpr uint64_t kWindow = 0x10'0000'0000, kWindowSize = 64ull << 30;     // the bus address of physical address 0
constexpr uint64_t kMessages = 0xff'ffff'f000;                              // where RP1's messages go on the bus

enum class LinkStatus : uint32_t { ok, noRP1, doesNotHalt, windowRefused, noMessages, badLine };

constexpr const char *describe(LinkStatus status)
{
    switch (status) {
    case LinkStatus::ok: return "ok";
    case LinkStatus::noRP1: return "RP1 does not answer";
    case LinkStatus::doesNotHalt: return "a device that the firmware left running does not stop";
    case LinkStatus::windowRefused: return "the bridge's window is taken, or does not keep what is written";
    case LinkStatus::noMessages: return "RP1's MSI-X cannot be used";
    case LinkStatus::badLine: return "no interrupt line of a device";
    }
    return "unknown status";
}

struct Master { uint32_t offset, kind; bool ours; };    // something in RP1 that writes to memory by itself. kind 1: an xHCI controller, 2: a Cadence GEM

template <class Registers, class Clock> class Link {
public:
    Link(const Registers &rp1, const Registers &table, const Registers &bridge, const Registers &mip, uint64_t mipAddress, const Clock &clock)
        : rp1(rp1), table(table), bridge(bridge), mip(mip), mipAddress(mipAddress), clock(clock) {}

    bool windowIsOpen() const { return isOpen(memory()); }

    // ok: RP1 reaches the memory. doesNotHalt, noRP1 before the window: nothing was opened. The window comes before the bus master, so a failure of the latter leaves RP1 without access.
    LinkStatus openMemory(const Master *masters, size_t count) const
    {
        const Configuration space(bridge);
        if (!space.isThere()) { return LinkStatus::noRP1; }
        const bool inUse = windowIsOpen() && space.isMaster();        // then a device that is not ours may be at work for its own driver
        const LinkStatus still = stop(space, masters, count, inUse);
        if (still != LinkStatus::ok) { return still; }
        if (!open(memory())) { return LinkStatus::windowRefused; }
        return makeMaster(space);
    }

    // After it openLine() may be called. `agrees`: RP1's configuration space has the table at `tableOffset` too.
    LinkStatus openMessages(const Master *masters, size_t count, uint32_t tableOffset, bool &agrees) const
    {
        agrees = false;
        const Configuration space(bridge);
        if (!space.isThere()) { return LinkStatus::noRP1; }
        const uint32_t capability = findMSIX(space);
        if (capability == 0) { return space.isThere() ? LinkStatus::noMessages : LinkStatus::noRP1; }
        const uint32_t control = space.read(capability);
        if ((control >> 16 & kTableSize) + 1 < kLines) { return LinkStatus::noMessages; }
        agrees = tableIsAt(space, capability, tableOffset);

        const bool master = space.isMaster();
        const bool openAlready = master && isOpen(messages()) && (control & (kMSIXEnable | kMSIXMaskAll)) == kMSIXEnable;
        if (!openAlready) {
            if (!master) {
                const LinkStatus still = stop(space, masters, count, false);
                if (still != LinkStatus::ok) { return still; }
            }
            silenceLines();
        }
        setUpMIP();
        if (openAlready) { return LinkStatus::ok; }
        if (!open(messages())) { return LinkStatus::windowRefused; }
        const LinkStatus status = makeMaster(space);
        if (status != LinkStatus::ok) { return status; }
        space.write(capability, (control & ~kMSIXMaskAll) | kMSIXEnable);
        const uint32_t now = space.read(capability);
        if (now == kNoAnswer) { return LinkStatus::noRP1; }
        return (now & (kMSIXEnable | kMSIXMaskAll)) == kMSIXEnable ? LinkStatus::ok : LinkStatus::noMessages;
    }

    LinkStatus openLine(uint32_t line, bool level, bool uart0Free = false) const
    {
        if (!isDevicesLine(line, uart0Free)) { return LinkStatus::badLine; }
        closeLine(line, uart0Free);
        // While the line is closed: its whole register, so that nothing of an earlier user stays in it. The acknowledge lifts a hold that may be left.
        rp1.write(lineAt(line), (level ? kHoldEnable : 0) | kAcknowledge);
        const uint32_t entry = entryAt(line);
        table.write(entry + kEntryAddress, uint32_t(kMessages));
        table.write(entry + kEntryAddressHigh, uint32_t(kMessages >> 32));
        table.write(entry + kEntryData, line);
        table.write(entry + kEntryControl, 0);                  // unmasked
        if (!isOurs(line)) { return rp1.read(lineAt(line)) == kNoAnswer ? LinkStatus::noRP1 : LinkStatus::noMessages; }
        rp1.write(lineAt(line) + kSet, kEnable);
        return rp1.read(lineAt(line)) == kNoAnswer ? LinkStatus::noRP1 : LinkStatus::ok;
    }

    void closeLine(uint32_t line, bool uart0Free = false) const
    {
        if (!isDevicesLine(line, uart0Free)) { return; }
        rp1.write(lineAt(line) + kClear, kEnable | kTest);
        // A read's answer does not overtake the writes that RP1 sent before it, and messages are such writes: with the answer they have arrived.
        if (rp1.read(lineAt(line)) == kNoAnswer) { return; }
        maskEntry(line);
        (void)table.read(entryAt(line) + kEntryControl);
    }

    // One write to an alias that only sets: no lock is needed.
    void acknowledge(uint32_t line) const
    {
        if (mayServe(line)) { rp1.write(lineAt(line) + kSet, kAcknowledge); }
    }

    void cause(uint32_t line) const
    {
        if (!mayServe(line)) { return; }
        rp1.write(lineAt(line) + kSet, kTest);
        (void)rp1.read(lineAt(line));                           // the line is up before it goes down again
        rp1.write(lineAt(line) + kClear, kTest);
    }

private:
    static constexpr uint32_t kNoAnswer = ~0u;

    // The bridge
    static constexpr uint32_t kBusNumbers = 0x18, kConfigurationData = 0x8000, kConfigurationIndex = 0x9000;
    static constexpr uint32_t kWindowAt = 0x402c, kRemapAt = 0x40ac, kWindowStep = 8;
    static constexpr uint32_t kSizeCode = 0x1f, kAddressLow = 0xffff'f000, kRemapEnable = 1;
    static constexpr uint32_t kCode64GiB = 36 - 15, kCode4KiB = 0x1c;

    // RP1's configuration space
    static constexpr uint32_t kIdentification = 0x00011de4;
    static constexpr uint32_t kCommand = 0x04, kMemorySpace = 1u << 1, kBusMaster = 1u << 2, kHasCapabilities = 1u << 20;
    static constexpr uint32_t kBAR = 0x10, kFirstCapability = 0x34, kMSIX = 0x11;
    static constexpr uint32_t kTableSize = 0x7ff, kMSIXMaskAll = 1u << 30, kMSIXEnable = 1u << 31;

    // RP1's interrupt lines, from 0x4000_0000 on, and the entries of the MSI-X table
    static constexpr uint32_t kLineRegisters = 0x10'8008, kSet = 0x800, kClear = 0xc00;
    static constexpr uint32_t kEnable = 1u << 0, kTest = 1u << 1, kAcknowledge = 1u << 2, kHoldEnable = 1u << 3;
    static constexpr uint32_t kEntryAddress = 0, kEntryAddressHigh = 4, kEntryData = 8, kEntryControl = 12, kEntryMasked = 1;

    // The MIP
    static constexpr uint32_t kEdgeLow = 0x20, kEdgeHigh = 0x30, kMaskLow = 0x40, kMaskHigh = 0x50, kMaskLowVPU = 0x60, kMaskHighVPU = 0x70;

    // Devices, and how long to wait for them, in microseconds
    static constexpr uint32_t kRun = 1u << 0, kReset = 1u << 1, kInterrupts = 1u << 2, kSystemErrors = 1u << 3, kHalted = 1u << 0, kNotReady = 1u << 11;
    static constexpr uint32_t kReceive = 1u << 2, kTransmit = 1u << 3;
    static constexpr uint32_t kReadyLimit = 500'000, kHaltLimit = 100'000, kSettle = 100, kPause = 100;

    static constexpr uint32_t lineAt(uint32_t line) { return kLineRegisters + 4 * line; }
    static constexpr uint32_t entryAt(uint32_t line) { return 16 * line; }

    // --- The bridge's windows. The firmware has the second (index 1).

    struct Window { uint32_t index; uint64_t bus, physical; uint32_t code; };
    static constexpr Window memory() { return { 0, kWindow, 0, kCode64GiB }; }
    Window messages() const { return { 2, kMessages, mipAddress, kCode4KiB }; }

    struct Place { uint32_t offset, wanted, mask; };            // the bits outside `mask` are not known and not judged
    static constexpr Place place(const Window &w, uint32_t which)
    {
        const uint32_t window = kWindowAt + w.index * kWindowStep, remap = kRemapAt + w.index * kWindowStep;
        switch (which) {
        case 0: return { remap + 4, uint32_t(w.physical >> 32), ~0u };
        case 1: return { remap, uint32_t(w.physical) | kRemapEnable, kAddressLow | kRemapEnable };
        case 2: return { window + 4, uint32_t(w.bus >> 32), ~0u };
        default: return { window, uint32_t(w.bus) | w.code, kAddressLow | kSizeCode };      // last: with its size the window is open
        }
    }
    bool isRight(const Place &p) const { return (bridge.read(p.offset) & p.mask) == p.wanted; }
    bool isOpen(const Window &w) const { return isRight(place(w, 0)) && isRight(place(w, 1)) && isRight(place(w, 2)) && isRight(place(w, 3)); }

    bool open(const Window &w) const
    {
        const Place last = place(w, 3);
        if (!isRight(last) && (bridge.read(last.offset) & kSizeCode) != 0) { return false; }    // somebody else's
        for (uint32_t which = 0; which < 4; which++) {
            const Place p = place(w, which);
            if (isRight(p)) { continue; }
            bridge.write(p.offset, p.wanted);
            if (!isRight(p)) { return false; }                  // before the last one: the window is still closed
        }
        return true;
    }

    // --- RP1's configuration space, seen through the bridge's index.

    // Others read through the same index and expect it as they left it. If RP1 shows with it as it is found, it is not written at all; otherwise it is put back at the end.
    class Configuration {
    public:
        explicit Configuration(const Registers &bridge) : bridge(bridge), found(bridge.read(kConfigurationIndex)), index(found)
        {
            if (isThere()) { return; }
            index = 0;                                          // so the firmware leaves it, and RP1 shows
            if (isThere()) { return; }
            const uint32_t secondary = bridge.read(kBusNumbers) >> 8 & 0xff;
            index = (secondary ? secondary : 1) << 20;          // device 0, function 0
        }
        ~Configuration() { if (index != found) { select(found); } }
        Configuration(const Configuration &) = delete;
        Configuration &operator=(const Configuration &) = delete;

        uint32_t read(uint32_t offset) const { select(index); return bridge.read(kConfigurationData + offset); }
        void write(uint32_t offset, uint32_t value) const { select(index); bridge.write(kConfigurationData + offset, value); }

        bool isThere() const { return read(0) == kIdentification; }
        bool isMaster() const { return isThere() && (read(kCommand) & kBusMaster); }
        bool allow(uint32_t bits) const
        {
            const uint32_t value = read(kCommand);
            if ((value & bits) == bits) { return value != kNoAnswer; }
            write(kCommand, (value & 0xffff) | bits);           // zeros above: the status bits there are cleared by ones
            const uint32_t now = read(kCommand);
            return now != kNoAnswer && (now & bits) == bits;
        }

    private:
        void select(uint32_t wanted) const
        {
            if (bridge.read(kConfigurationIndex) == wanted) { return; }
            bridge.write(kConfigurationIndex, wanted);
            (void)bridge.read(kConfigurationIndex);
        }
        const Registers &bridge;
        const uint32_t found;
        uint32_t index;
    };
    static LinkStatus makeMaster(const Configuration &space) { return space.allow(kMemorySpace | kBusMaster) ? LinkStatus::ok : space.isThere() ? LinkStatus::windowRefused : LinkStatus::noRP1; }

    static uint32_t findMSIX(const Configuration &space)
    {
        if (!(space.read(kCommand) & kHasCapabilities)) { return 0; }
        uint32_t at = space.read(kFirstCapability) & 0xfc;
        for (uint32_t steps = 0; at >= 0x40 && steps < 48; steps++) {       // so many fit; a ring of them ends here
            const uint32_t head = space.read(at);
            if (head == kNoAnswer) { return 0; }
            if ((head & 0xff) == kMSIX) { return at; }
            at = head >> 8 & 0xfc;
        }
        return 0;
    }
    static bool tableIsAt(const Configuration &space, uint32_t capability, uint32_t tableOffset)
    {
        const uint32_t where = space.read(capability + 4), bar = where & 7;
        if (bar > 5) { return false; }
        const uint32_t base = space.read(kBAR + 4 * bar) & ~0xfu, peripherals = space.read(kBAR + 4) & ~0xfu;
        return base + (where & ~7u) - peripherals == tableOffset;
    }

    // --- What the firmware left running.

    LinkStatus stop(const Configuration &space, const Master *masters, size_t count, bool onlyOurs) const
    {
        if (!space.allow(kMemorySpace)) { return LinkStatus::noRP1; } // without it no device can be looked at
        for (size_t i = 0; i < count; i++) {
            if ((!onlyOurs || masters[i].ours) && !stop(masters[i])) { return space.isThere() ? LinkStatus::doesNotHalt : LinkStatus::noRP1; }
        }
        return space.isThere() ? LinkStatus::ok : LinkStatus::noRP1;  // a link that died looks like devices that do not run
    }
    bool stop(const Master &master) const
    {
        const auto runs = [&] { const Leftover now = Leftover::read(rp1, master.offset, master.kind); return now.answers && now.runs; };
        if (!runs()) { return true; }
        if (master.kind == Leftover::xHCI) {
            const uint32_t command = master.offset + (rp1.read(master.offset) & 0xff), status = command + 4;
            if (!until(command, kReset, 0, kReadyLimit) || !until(status, kNotReady, 0, kReadyLimit)) { return false; }     // before that nothing may be written
            const uint32_t value = rp1.read(command), active = kRun | kInterrupts | kSystemErrors;
            if (value == kNoAnswer) { return false; }
            if (value & active) { rp1.write(command, value & ~active); }
            if (!until(status, kHalted, kHalted, kHaltLimit)) { return false; }
        } else if (master.kind == Leftover::GEM) {
            rp1.write(master.offset, rp1.read(master.offset) & ~(kReceive | kTransmit));
            (void)rp1.read(master.offset);
            clock.delay(kSettle);                               // for what its DMA had begun
            (void)rp1.read(master.offset);                      // and this answer comes after its last write
        }
        return !runs();
    }
    bool until(uint32_t offset, uint32_t mask, uint32_t wanted, uint32_t limit) const
    {
        for (const uint64_t start = clock.microseconds();;) {
            const uint64_t waited = clock.microseconds() - start;       // before the read: who slept too long still looks once more
            const uint32_t value = rp1.read(offset);
            if (value == kNoAnswer) { return false; }
            if ((value & mask) == wanted) { return true; }
            if (waited >= limit) { return false; }
            clock.delay(kPause);
        }
    }

    // --- Messages.

    void maskEntry(uint32_t line) const
    {
        const uint32_t control = table.read(entryAt(line) + kEntryControl);
        if (!(control & kEntryMasked)) { table.write(entryAt(line) + kEntryControl, control | kEntryMasked); }
    }
    void silenceLines() const
    {
        for (uint32_t line = 0; line < kLines; line++) {
            if (!isDevicesLine(line)) { continue; }             // the console's is the kernel's
            if (rp1.read(lineAt(line)) & (kEnable | kTest)) { rp1.write(lineAt(line) + kClear, kEnable | kTest); }
            maskEntry(line);
        }
        (void)rp1.read(lineAt(0));
        (void)table.read(entryAt(0) + kEntryControl);
    }
    void setUpMIP() const
    {
        const struct { uint32_t offset, value; } wanted[] = {   // nothing for the VPU; each message an edge; then all of them for the processor
            { kMaskLowVPU, ~0u }, { kMaskHighVPU, ~0u }, { kEdgeLow, ~0u }, { kEdgeHigh, ~0u }, { kMaskLow, 0 }, { kMaskHigh, 0 } };
        for (const auto &w : wanted) {
            if (mip.read(w.offset) != w.value) { mip.write(w.offset, w.value); }
        }
    }
    bool isOurs(uint32_t line) const                            // its table entry is as openLine() makes it
    {
        const uint32_t entry = entryAt(line);
        return table.read(entry + kEntryAddress) == uint32_t(kMessages) && table.read(entry + kEntryAddressHigh) == uint32_t(kMessages >> 32)
            && table.read(entry + kEntryData) == line && !(table.read(entry + kEntryControl) & kEntryMasked);
    }
    // The console's line only if openLine() was allowed to open it: whoever calls here cannot say so.
    bool mayServe(uint32_t line) const { return isDevicesLine(line) || (isDevicesLine(line, true) && isOurs(line)); }

    const Registers rp1, table, bridge, mip;
    const uint64_t mipAddress;
    const Clock clock;
};

} // namespace RP1Chip
