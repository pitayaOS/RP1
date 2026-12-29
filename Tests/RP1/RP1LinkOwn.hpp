// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// RP1LinkOwn.hpp: runs RP1Link.hpp against a model of the bridge, the MIP and RP1.
// The model writes down whatever must not happen: memory opened while something runs, others' registers touched, a line's setup changed while it is open.
#include "../../RP1/RP1Link.hpp"
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <vector>

using namespace RP1Chip;

namespace {

int failed = 0;
void check(bool good, const std::string &what)
{
    if (!good) { failed++; }
    printf("%s %s\n", good ? "ok    " : "FAILED", what.c_str());
}

constexpr uint64_t kMIP = 0x10'0013'0000, kNever = ~0ull;
constexpr uint32_t kUSB0 = 0x200000, kUSB1 = 0x300000, kEthernet = 0x100000, kTable = 0x410000;

struct USB { uint32_t command = 0xd, status = 0x18; uint64_t haltTakes = 900, haltAt = kNever; };
struct Model {
    uint64_t now = 0;
    bool dead = false;
    uint64_t dies = kNever;
    std::map<uint32_t, uint32_t> bridge, mip, configuration;
    uint32_t shows = 0;                                         // the only index that shows RP1; ~0: 0 and bus 1 both do
    uint32_t keepsNot = 0;                                      // a bridge register that does not keep what is written
    std::map<uint32_t, USB> usb;
    uint32_t gem = 0;
    struct Line { uint32_t setup = 0, address = 0xdead0000, high = 0, data = 77, control = 0; bool up = false, held = false, was = false, pending = false; } lines[64];
    std::vector<uint32_t> flight, arrived;
    std::vector<std::string> wrong;
    bool consoleFree = false, quiet = true;                     // quiet: no line may be written (another driver's lines are open)
    unsigned lineWrites = 0, bridgeWrites = 0, indexWrites = 0, mipWrites = 0, usbWrites = 0, gemWrites = 0;

    Model()
    {
        quiet = false;
        bridge = { { 0x18, 0x00010100 }, { 0x4034, 0x3b000000 | 0x12 }, { 0x4038, 0 }, { 0x40b4, 0x3b000001 }, { 0x40b8, 0 }, { 0x40ac, 1 } };
        configuration = { { 0, 0x00011de4 }, { 4, 0x00100006 }, { 0x10, 0x80410000 }, { 0x14, 0x80000000 }, { 0x18, 0x80400000 }, { 0x34, 0x40 },
            { 0x40, 0x00005001 }, { 0x50, 0x00007005 }, { 0x70, 0x00000010 | 0xb0 << 8 }, { 0xb0, 0x003c0011 }, { 0xb4, 0 }, { 0xb8, 0x2000 } };
        usb[kUSB0]; usb[kUSB1];
    }
    bool window(uint32_t i, uint64_t bus, uint64_t physical, uint32_t code)
    {
        return bridge[0x402c + 8 * i] == (uint32_t(bus) | code) && bridge[0x4030 + 8 * i] == uint32_t(bus >> 32) && bridge[0x40ac + 8 * i] == (uint32_t(physical) | 1) && bridge[0x40b0 + 8 * i] == uint32_t(physical >> 32);
    }
    bool visible() { const uint32_t index = bridge[0x9000]; return shows == ~0u ? index == 0 || index == 1u << 20 : index == shows; }
    bool memoryOpen() { return (bridge[0x402c] & 0x1f) != 0; }
    bool master() { return configuration[4] & 4; }
    bool anythingRuns() { bool runs = gem & 0xc; for (auto &u : usb) { runs = runs || !(u.second.status & 1); } return runs; }
    void time(uint64_t us)
    {
        now += us;
        dead = dead || now >= dies;
        for (auto &u : usb) { if (now >= u.second.haltAt) { u.second.status |= 1; u.second.haltAt = kNever; } }
    }
    void send(uint32_t n)
    {
        Line &l = lines[n];
        if (!(configuration[0xb0] >> 31)) { return; }
        if (l.control & 1 || configuration[0xb0] >> 30 & 1) { l.pending = true; return; }
        l.pending = false;
        const uint64_t to = uint64_t(l.high) << 32 | l.address;
        if (!master() || to != kMessages || !window(2, kMessages, kMIP, 0x1c)) { wrong.push_back("a message goes astray"); return; }
        const uint32_t word = l.data / 32 * 0x10, bit = 1u << l.data % 32;
        if (l.data > 63 || mip[0x40 + word] & bit || !(mip[0x20 + word] & bit) || !(mip[0x60 + word] & bit)) { wrong.push_back("the MIP is not ready for a message"); return; }
        flight.push_back(l.data);
    }
    void look(uint32_t n)
    {
        Line &l = lines[n];
        const bool is = (l.setup & 1) && (l.up || (l.setup & 2)) && !l.held;
        const bool rises = is && !l.was;
        l.was = is;
        if (rises) { if (l.setup & 8) { l.held = true; l.was = false; } send(n); }
    }
    void raise(uint32_t n, bool up) { lines[n].up = up; look(n); }
    void land() { for (uint32_t m : flight) { arrived.push_back(m); } flight.clear(); }
    std::vector<uint32_t> take() { land(); auto a = arrived; arrived.clear(); return a; }

    uint32_t readRP1(uint32_t at)
    {
        time(1);
        if (dead) { return ~0u; }
        land();
        for (auto &u : usb) {
            if (at == u.first) { return 0x01100020; }
            if (at == u.first + 0x20) { return u.second.command; }
            if (at == u.first + 0x24) { return u.second.status; }
        }
        if (at == kEthernet) { return gem; }
        if (at == kEthernet + 8) { return 4; }
        if (at >= 0x108008 && at < 0x108108) { return lines[(at - 0x108008) / 4].setup; }
        return 0;
    }
    void lineTouched(uint32_t n)
    {
        lineWrites++;
        if (n == 25 && !consoleFree) { wrong.push_back("the console's line is written"); }
        if (quiet) { wrong.push_back("a line is written although others use them"); }
    }
    void writeRP1(uint32_t at, uint32_t value)
    {
        time(1);
        if (dead) { return; }
        for (auto &u : usb) {
            if (at == u.first + 0x20) {
                usbWrites++;
                if (value & 2) { wrong.push_back("a controller is reset"); }
                if ((u.second.command & 1) && !(value & 1)) { u.second.haltAt = u.second.haltTakes == kNever ? kNever : now + u.second.haltTakes; }
                u.second.command = value;
                return;
            }
        }
        if (at == kEthernet) { gemWrites++; gem = value; return; }
        const uint32_t base = at & 0xfff, kind = base >= 0xc08 ? 0xc00 : base >= 0x808 ? 0x800 : 0;
        if (at >> 12 != 0x108 || base - kind < 8 || base - kind >= 0x108) { wrong.push_back("a write to an unknown place of RP1"); return; }
        const uint32_t n = (base - kind - 8) / 4;
        Line &l = lines[n];
        lineTouched(n);
        const uint32_t before = l.setup;
        const uint32_t next = kind == 0x800 ? before | value : kind == 0xc00 ? before & ~value : value;
        if (kind != 0xc00 && (value & 4)) { l.held = false; }
        if (kind == 0 && (before & 1)) { wrong.push_back("a line's whole register is written while it is open"); }
        l.setup = next & ~4u;
        look(n);
    }
    uint32_t readTable(uint32_t at)
    {
        time(1);
        if (dead) { return ~0u; }
        land();
        const Line &l = lines[at / 16];
        return at % 16 == 0 ? l.address : at % 16 == 4 ? l.high : at % 16 == 8 ? l.data : l.control;
    }
    void writeTable(uint32_t at, uint32_t value)
    {
        time(1);
        if (dead) { return; }
        Line &l = lines[at / 16];
        lineTouched(at / 16);
        if (at % 16 != 12 && !(l.control & 1)) { wrong.push_back("a table entry is changed while it is not masked"); }
        (at % 16 == 0 ? l.address : at % 16 == 4 ? l.high : at % 16 == 8 ? l.data : l.control) = value;
        if (l.pending && !(l.control & 1)) { send(at / 16); }
    }
    uint32_t readBridge(uint32_t at)
    {
        time(1);
        if (at >= 0x8000 && at < 0x9000) { return dead || !visible() ? ~0u : configuration[at - 0x8000]; }
        return bridge[at];
    }
    void writeBridge(uint32_t at, uint32_t value)
    {
        time(1);
        bridgeWrites++;
        if (at == 0x9000) { indexWrites++; }
        const bool wasOpen = memoryOpen(), wasMaster = master();
        if (at >= 0x8000 && at < 0x9000) {
            if (dead) { return; }
            if (!visible()) { wrong.push_back("another device's configuration space is written"); return; }
            const uint32_t reg = at - 0x8000;
            if (reg == 4) { if (value >> 16 & 0xf900) { wrong.push_back("status bits are cleared"); } configuration[4] = (configuration[4] & 0xffff0000) | (value & 0xffff); }
            else if (reg == 0xb0) { configuration[reg] = (configuration[reg] & 0x3fffffff) | (value & 0xc0000000); }
            else { wrong.push_back("an unknown register of the configuration space is written"); }
        } else if (at == 0x9000 || (at >= 0x402c && at < 0x4044) || (at >= 0x40ac && at < 0x40c4)) {
            if (at == 0x4034 || at == 0x4038 || at == 0x40b4 || at == 0x40b8) { wrong.push_back("the firmware's window is written"); }
            if (bridge.count(at) && bridge[at] == value) { wrong.push_back("something is written that was right already"); }
            if (at != keepsNot) { bridge[at] = value; }
        } else { wrong.push_back("an unknown register of the bridge is written"); }
        if (((memoryOpen() && !wasOpen) || (master() && !wasMaster)) && anythingRuns()) { wrong.push_back("RP1 gets a way to memory while something runs"); }
        if (memoryOpen() && !window(0, kWindow, 0, 21)) { wrong.push_back("the memory's window is open with wrong values"); }
    }
    uint32_t readMIP(uint32_t at) { time(1); return mip[at]; }
    void writeMIP(uint32_t at, uint32_t value) { time(1); mipWrites++; mip[at] = value; }
};
enum Block { rp1, table, bridge, mip };
struct Registers {
    Model *m;
    Block block;
    uint32_t read(uint32_t at) const { return block == rp1 ? m->readRP1(at) : block == table ? m->readTable(at) : block == bridge ? m->readBridge(at) : m->readMIP(at); }
    void write(uint32_t at, uint32_t v) const { block == rp1 ? m->writeRP1(at, v) : block == table ? m->writeTable(at, v) : block == bridge ? m->writeBridge(at, v) : m->writeMIP(at, v); }
};
struct Clock {
    Model *m;
    uint64_t microseconds() const { return m->now; }
    void delay(uint32_t us) const { m->time(us); }
};
using TheLink = Link<Registers, Clock>;
TheLink link(Model &m) { return TheLink({ &m, rp1 }, { &m, table }, { &m, bridge }, { &m, mip }, kMIP, { &m }); }

const Master kAll[] = { { kUSB0, 1, true }, { kUSB1, 1, true }, { kEthernet, 2, false } };
bool agreed;
LinkStatus openAll(Model &m)
{
    const LinkStatus status = link(m).openMemory(kAll, 3);
    return status == LinkStatus::ok ? link(m).openMessages(kAll, 3, kTable, agreed) : status;
}
void clean(Model &m, const std::string &what)
{
    for (const auto &w : m.wrong) { check(false, what + ": " + w); }
    check(m.wrong.empty(), what + ": nothing that must not happen");
}
using Numbers = std::vector<uint32_t>;

} // namespace

int RP1LinkOwn()
{
    {
        Model m;
        m.gem = 0xc | 0x10;
        for (auto &l : m.lines) { l.setup = 9; l.up = true; l.was = true; }                 // whatever the firmware left
        check(!link(m).windowIsOpen(), "as the firmware leaves it the window is closed");
        check(link(m).openMemory(kAll, 3) == LinkStatus::ok && link(m).windowIsOpen() && m.window(0, kWindow, 0, 21), "the memory is open");
        check(!m.anythingRuns() && m.gem == 0x10, "both controllers and the MAC stand still, the MAC's other bits are as they were");
        check(link(m).openMessages(kAll, 3, kTable, agreed) == LinkStatus::ok && agreed, "messages are open, and the two places of the table agree");
        check(m.take().empty(), "no line sends yet");
        check(m.window(2, kMessages, kMIP, 0x1c), "their window leads to the MIP");
        const unsigned bridgeWrites = m.bridgeWrites, mipWrites = m.mipWrites;
        m.quiet = true;
        check(openAll(m) == LinkStatus::ok && m.bridgeWrites == bridgeWrites && m.mipWrites == mipWrites, "a second time writes nothing at all");
        clean(m, "opening");
    }
    {
        Model m;
        openAll(m);
        m.usb[kUSB0] = USB(); m.usb[kUSB1] = USB(); m.gem = 0xc;                            // everybody's drivers are at work
        const Master one[] = { { kUSB0, 1, true }, { kUSB1, 1, false }, { kEthernet, 2, false } };
        check(link(m).openMemory(one, 3) == LinkStatus::ok && (m.usb[kUSB0].status & 1) && !(m.usb[kUSB1].status & 1) && m.gem == 0xc, "with the window open only our own device is stopped");
        clean(m, "with the window open");
    }
    {
        Model m;
        m.usb[kUSB1].haltTakes = kNever;
        const uint64_t start = m.now;
        check(link(m).openMemory(kAll, 3) == LinkStatus::doesNotHalt && !m.memoryOpen() && m.now - start < 500'000, "a controller that does not stop: nothing is opened");
        m.usb[kUSB1].status |= 1;
        check(link(m).openMemory(kAll, 3) == LinkStatus::ok, "called again when it has stopped: open");
        clean(m, "a controller that does not stop");
    }
    for (bool stops : { true, false }) {
        Model m;
        openAll(m);
        m.configuration[4] &= ~4u;
        m.usb[kUSB1] = USB();
        m.usb[kUSB1].haltTakes = stops ? 900 : kNever;
        const LinkStatus status = link(m).openMessages(kAll, 3, kTable, agreed);
        check(stops ? status == LinkStatus::ok && m.master() : status == LinkStatus::doesNotHalt && !m.master(), stops ? "RP1 was no bus master: what runs is stopped first" : "RP1 was no bus master and one does not stop: it stays none");
        clean(m, "no bus master before");
    }
    for (uint32_t at : { 0x402cu, 0x4030u, 0x40acu, 0x40b0u, 0x403cu, 0x4040u, 0x40bcu, 0x40c0u }) {
        Model m;
        m.keepsNot = at;
        if (at == 0x4030 || at == 0x40b0 || at == 0x40ac) { m.bridge[at] = 0x5000; }
        const LinkStatus status = openAll(m);
        check(status == LinkStatus::windowRefused || (at == 0x40b0 && status == LinkStatus::ok), "the bridge does not keep register " + std::to_string(at));
        check(at >= 0x403c || at == 0x40bc || !m.memoryOpen() || at > 0x40b0, "and no half window is open");
    }
    {
        Model m;
        m.bridge[0x402c] = 0x80000000 | 0x10;
        check(link(m).openMemory(kAll, 3) == LinkStatus::windowRefused && m.bridge[0x402c] == (0x80000000 | 0x10), "a window that somebody else has open is left alone");
    }
    {
        Model m;
        m.dead = true;
        check(link(m).openMemory(kAll, 3) == LinkStatus::noRP1 && link(m).openMessages(kAll, 3, kTable, agreed) == LinkStatus::noRP1 && !agreed && !m.memoryOpen(), "a dead link: noRP1");
        check(link(m).openLine(5, true) == LinkStatus::noRP1, "a dead link: no line opens");
        link(m).closeLine(5); link(m).acknowledge(5); link(m).cause(5);
        Model n;
        n.configuration[0] = 0x12345678;
        check(openAll(n) == LinkStatus::noRP1 && n.bridgeWrites == 2 && n.bridge[0x9000] == 0, "another device there: noRP1, only the index is tried, and put back");
        bool returns = true;
        for (uint64_t at = 1; at < 3'000; at += 13) {
            Model d;
            d.dies = at;
            const LinkStatus status = openAll(d);
            if (!d.dead) { break; }                             // it was through before the link died
            returns = returns && status != LinkStatus::ok && d.now < 1'000'000 && d.wrong.empty() && d.bridge[0x9000] == 0;
        }
        check(returns, "a link that dies at any moment of the opening is never called ok, it comes back soon, and the index is as it was");
    }
    for (uint32_t found : { 0u, 1u << 20, 7u << 20 }) {
        for (uint32_t shows : { 0u, 1u << 20, ~0u }) {
            Model m;
            m.shows = shows;
            m.bridge[0x9000] = found;
            const bool atOnce = m.visible();
            const std::string what = "index " + std::to_string(found >> 20) + (shows == ~0u ? ", RP1 at both" : shows ? ", RP1 at bus 1" : ", RP1 at 0") + ": ";
            const LinkStatus status = openAll(m);
            check(status == LinkStatus::ok, what + describe(status));
            check(m.bridge[0x9000] == found && (m.indexWrites == 0) == atOnce, what + (atOnce ? "never written" : "put back by each function"));
            clean(m, what);
        }
    }
    {
        Model m;
        m.configuration[0xb4] = 0x3000;
        check(openAll(m) == LinkStatus::ok && !agreed, "the table is elsewhere by the configuration space: only `agrees` says so");
        Model n;
        n.configuration[0x70] = 0x10 | 0x40 << 8;
        check(openAll(n) == LinkStatus::noMessages, "no MSI-X, and the list of capabilities is a ring: noMessages");
    }
    {
        Model m;
        for (auto &l : m.lines) { l.held = true; l.setup = 0x7008; }
        openAll(m);
        const auto l = link(m);
        check(l.openLine(5, true) == LinkStatus::ok && m.take().empty(), "a line that is down sends nothing when it is opened");
        check(m.lines[5].setup == 9, "nothing of the firmware's setup stays");
        m.raise(5, true);
        check(m.take() == Numbers { 5 }, "it goes up: one message, with its number");
        m.raise(5, false); m.raise(5, true);
        check(m.take().empty(), "held back until it is acknowledged");
        l.acknowledge(5);
        check(m.take() == Numbers { 5 }, "acknowledged and still up: again");
        m.raise(5, false);
        l.acknowledge(5);
        check(m.take().empty(), "acknowledged and down: nothing");
        l.cause(5);
        check(m.take() == Numbers { 5 }, "cause(): one message");
        l.acknowledge(5);

        m.raise(40, true);
        check(l.openLine(40, true) == LinkStatus::ok && m.take() == Numbers { 40 }, "opened while it is up: it sends at once, and once");
        m.raise(33, true);
        check(l.openLine(33, false) == LinkStatus::ok && m.take() == Numbers { 33 }, "the same for one without acknowledge");
        m.raise(33, false); m.raise(33, true); m.raise(33, false); m.raise(33, true);
        check(m.take() == Numbers({ 33, 33 }), "which sends each time it goes up");
        m.raise(33, false);
        l.cause(33); l.cause(33);
        check(m.take() == Numbers({ 33, 33 }), "and for each cause()");
        m.raise(33, true);
        check(m.flight.size() == 1, "a message is on its way");
        l.closeLine(33);
        check(m.flight.empty() && m.arrived == Numbers { 33 }, "it has arrived when closeLine() returns");
        m.take();
        m.raise(33, false); m.raise(33, true); l.cause(33); l.acknowledge(33);
        check(m.take().empty(), "a closed line sends nothing");
        check(l.openLine(33, true) == LinkStatus::ok && m.take() == Numbers { 33 }, "opened again, now with acknowledge: one message, none left from before");
        check(l.openLine(33, true) == LinkStatus::ok && m.take() == Numbers { 33 }, "opened while it is open and held: one message");

        const unsigned writes = m.lineWrites;
        check(l.openLine(25, true) == LinkStatus::badLine && l.openLine(61, true) == LinkStatus::badLine && l.openLine(~0u, true) == LinkStatus::badLine, "the console's line and lines that do not exist: badLine");
        for (uint32_t n : { 25u, 61u, 64u, ~0u }) { l.closeLine(n); l.acknowledge(n); l.cause(n); }
        check(m.lineWrites == writes, "and nothing touches them");
        clean(m, "the lines");
        m.consoleFree = true;
        m.lines[25].held = true;
        m.raise(25, true);
        check(l.openLine(25, true, true) == LinkStatus::ok && m.take() == Numbers { 25 }, "the console's line, once it is free");
        l.acknowledge(25);
        check(m.take() == Numbers { 25 }, "it is acknowledged like the others");
        l.closeLine(25, true);
        l.acknowledge(25); l.cause(25);
        check(m.take().empty(), "and closed");
        clean(m, "the console's line");
    }
    printf(failed ? "%d FAILED\n" : "all right\n", failed);
    return failed != 0;
}
