// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// A model of the GEM, from the documents that Documents/RP1Ethernet.md names under "Sources", and not from GEM.hpp. It does its work in small steps, and a step may fall between any two
// accesses of the driver. Register writes are posted: they arrive in order, at some later step, and at the latest with the next read.

#include <array>
#include <deque>
#include <functional>
#include <map>
#include <random>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

inline int failures, checks;
#define CHECK(what) do { ++checks; if (!(what)) { printf("FAILED line %d: %s\n", __LINE__, #what); if (++failures == 40) exit(1); } } while (0)

using Packet = std::vector<uint8_t>;

struct Model {
    // How it behaves.
    bool dead = false, clearsOnRead = false, statistics = true, managementHangs = false;
    uint32_t module = 0x00070109, design1 = 4u << 25, design6 = 0x08820000;
    uint32_t busyAfterStop = 5;                 // microseconds in which accesses that were on their way still reach memory
    bool showsPending = true;                   // and the status says so while they do
    uint32_t slowReads = 0;                     // each so manieth read of a descriptor has its answer only after slowest us (0: none),
    double slowest = 150;                       // but no later than the answer to a register read that began after it: an assumption, no document says it
    // When the sender finds a used descriptor while packets that it fetched before are still going out: does the status say at once that it stands, or
    // only when the last of them is out? And if so, does a start count in between? The documents do not say.
    enum class Dry { standsAtOnce, goesOnButStarts, goesOnAndIgnores } whenDry = Dry::standsAtOnce;
    double standsLate = 0;                      // the status goes on for so many us after the last packet is out
    bool orderly = true;                        // the two assumptions hold: the one on slowest, and the one in the step that sends
    bool usedOnce = false;                      // the event "used bit read" does not come again until the send status is cleared
    uint32_t readsAhead = 4;                    // so many packets fit into the GEM
    uint32_t atOnce = 1;                        // so many send descriptors are read at once, and used later as they were then
    uint32_t writesWait = 2;                    // a posted write arrives with one step in so many
    int stepsPerAccess = 3;                     // up to so many steps between two accesses of the driver
    std::mt19937 random { 1 };
    uint16_t phy[32] = {};
    uint32_t phyAddress = 1;

    // The memory on the bus.
    struct Region { uint64_t bus; std::vector<uint8_t> *bytes; };
    std::vector<Region> regions;
    bool memoryIsOurs = false;                  // the driver gave it to the GEM
    std::function<void()> wire;                 // called after each packet that was sent

    // Its state.
    std::map<uint32_t, uint32_t> r;
    std::deque<std::pair<uint32_t, uint32_t>> posted;
    uint32_t isr = 0, mask = ~0u, tsr = 0, rsr = 0;
    bool statusHolds = false;                   // an overrun is raised again as long as the receive status says it
    double now = 0, managementDone = 0, lastOut = -1e9, receivedAt = -1, sentAt = -1, stoppedAt = -1000, lastReceiveEvent = -1e9;
    uint32_t managementData = 0;
    bool halt = false, broken = false;     // broken: after a bus error, until it is switched off
    uint64_t rx = 0, tx = 0;
    bool dry = false;                           // found a used descriptor, and what was fetched before still goes out
    bool fetched = false; std::array<uint32_t, 4> fetchedWords {}; uint64_t fetchedFrom = 0;
    std::deque<std::array<uint32_t, 4>> ahead;   // descriptors read and not looked at yet
    std::deque<Packet> incoming, sentPackets;
    struct Out { Packet packet; uint64_t descriptor; };
    std::deque<Out> outgoing;
    bool onWire = false;                        // the first of `outgoing` has begun
    uint32_t cut = 0;                           // packets that were switched off on the wire
    double answerAt = 0;
    bool written = false;                       // a received packet is in memory, its event is not raised yet
    int busErrorAt = -1, collideAt = -1;        // counts down with each packet that is fetched
    bool errorStays = false;                    // a bus error that is back as soon as the receiver is on
    uint32_t writes = 0, starts = 0, lostStarts = 0, dropped = 0, reads = 0, barriers = 0;
    std::vector<uint32_t> written_offsets;
    // What the driver wrote may still be on its way in the processor until a barrier: the rings as they were at the last one, whether a packet was filled in since,
    // and the control word that was written last.
    std::vector<uint8_t> ordered; bool filled = false; uint32_t issued = 0;
    bool cpuCaches = false; std::map<uint64_t, bool> stale;    // buffers that the processor's caches may hold wrongly

    Model() { r[0x4] = 0x00080000; r[0x10] = 0x00020784; }

    bool on(uint32_t bit) { return r[0] & bit; }
    uint32_t chance(uint32_t n) { return uint32_t(random() % n); }

    uint8_t *memory(uint64_t bus, size_t size)
    {
        CHECK(memoryIsOurs);
        for (auto &region : regions)
            if (bus >= region.bus && bus + size <= region.bus + region.bytes->size())
                return region.bytes->data() + (bus - region.bus);
        CHECK(!"the GEM reaches outside of its memory");
        static uint8_t nowhere[65536];
        return nowhere;
    }
    uint32_t word(uint64_t bus) { uint32_t v; memcpy(&v, memory(bus, 4), 4); return v; }
    void setWord(uint64_t bus, uint32_t v)
    {
        memcpy(memory(bus, 4), &v, 4);
        if (!ordered.empty() && bus >= regions[0].bus && bus + 4 <= regions[0].bus + ordered.size()) memcpy(&ordered[bus - regions[0].bus], &v, 4);
    }
    bool same(size_t from, size_t to) { return !ordered.empty() && !memcmp(&ordered[from], &(*regions[0].bytes)[from], to - from); }
    void barrier()
    {
        ++barriers;
        if (!regions.empty()) {
            CHECK(!filled || same(8192, 16384));        // the packet's bytes are in order before its descriptor's control word is written
            ordered = *regions[0].bytes;
        }
        filled = false;
        interleave();
    }
    void issue(uint32_t control)
    {
        if (control & 0xc & ~(issued | r[0])) CHECK(!filled && same(0, regions[0].bytes->size()));      // it reads both rings from here on
        if (control & 0x200) CHECK(!filled && same(8192, 16384));
        issued = control;
    }

    // It answers again after it was dead, and has lost everything.
    void comeBack()
    {
        dead = false; posted.clear(); r.clear(); r[0x4] = 0x00080000; r[0x10] = 0x00020784; issued = isr = tsr = rsr = 0; mask = ~0u; sentAt = -1;
        written = broken = halt = onWire = fetched = dry = false; ahead.clear(); incoming.clear(); outgoing.clear();
    }

    void raise(uint32_t bits) { isr |= bits & ~mask; }
    bool line() { return isr != 0; }

    // Register side.
    void arrive()
    {
        auto [offset, value] = posted.front();
        posted.pop_front();
        apply(offset, value);
    }
    void apply(uint32_t offset, uint32_t value)
    {
        if (dead) return;
        switch (offset) {
        case 0x000: {
            const uint32_t before = r[0], bits = value & 0x1c;
            if (value & 0x20) for (uint32_t o = 0x100; o < 0x1b4; o += 4) r[o] = 0;
            r[0] = bits;
            if ((before & 0xc) && !(bits & 0xc)) stoppedAt = now;
            if (!(bits & 8)) { broken = false; tsr &= ~8u; tx = base(0x1c, 0x4c8); fetched = dry = false; ahead.clear(); outgoing.clear(); if (onWire) ++cut; onWire = halt = false; }
            if (!(bits & 4)) { if (before & 4) incoming.clear(); }
            if (value & 0x400) halt = true;
            if (value & 0x200 && bits & 8) { ++starts; if (tsr & 8 && !(dry && whenDry == Dry::goesOnButStarts)) { if (dry || (fetched && fetchedWords[1] >> 31)) ++lostStarts; } else { tsr |= 8; fetched = dry = false; ahead.clear(); } }
            break; }
        case 0x004: CHECK(!(value & 0xfe00d02c & ~(1u << 30))); r[4] = value; break;
        case 0x010: CHECK(!(on(0xc))); r[0x10] = value; break;
        case 0x014: tsr &= ~(value & ~8u); break;
        case 0x020: rsr &= ~value; break;
        case 0x018: if (!on(4)) { r[0x18] = value; rx = base(0x18, 0x4d4); } break;
        case 0x4d4: r[offset] = value; if (!on(4)) rx = base(0x18, 0x4d4); break;
        case 0x01c: if (!on(8)) { r[0x1c] = value; tx = base(0x1c, 0x4c8); } break;
        case 0x4c8: r[offset] = value; if (!on(8)) tx = base(0x1c, 0x4c8); break;
        case 0x024: if (!clearsOnRead) isr &= ~value; break;
        case 0x028: mask &= ~value; break;
        case 0x02c: mask |= value; break;
        case 0x034:
            CHECK(now >= managementDone); CHECK((value & 0xc0000000) == 0x40000000); CHECK((value >> 16 & 3) == 2);
            CHECK(on(0x10));
            managementDone = managementHangs ? 1e18 : now + 64 / 200.0 * divider();
            managementData = value;
            { const uint32_t which = value >> 18 & 31; const bool here = (value >> 23 & 31) == phyAddress;
              if ((value >> 28 & 3) == 2) managementData = (value & 0xffff0000) | (here ? phy[which] : 0xffff);
              else if (here) phy[which] = uint16_t(value); }
            break;
        case 0x088: case 0x090: case 0x098: case 0x0a0: r[offset] = value; r[0x1000 + offset] = 0; break;
        case 0x08c: case 0x094: case 0x09c: case 0x0a4: r[offset] = value & 0xffff; r[0x1000 + offset - 4] = 1; break;
        default: r[offset] = value;
        }
    }
    uint32_t divider() { static const uint32_t d[] = { 8, 16, 32, 48, 64, 96, 128, 224 }; return d[r[4] >> 18 & 7]; }
    uint64_t base(uint32_t low, uint32_t high) { return uint64_t(r[high]) << 32 | (r[low] & ~3u); }

    uint32_t read(uint32_t offset)
    {
        ++reads;
        const bool asked = fetched;
        const uint64_t askedFor = fetchedFrom;
        interleave();
        now += 1;
        while (!posted.empty()) arrive();
        if (orderly && asked && fetched && fetchedFrom == askedFor) { answerAt = now; fetch(); }
        if (dead) return ~0u;
        uint32_t v = r[offset];
        switch (offset) {
        case 0x008: v = (now >= managementDone ? 4 : 0) | (showsPending && now < stoppedAt + busyAfterStop ? 0x100 : 0); break;
        case 0x014: v = tsr; break;
        case 0x020: v = rsr; break;
        case 0x024: v = isr; if (clearsOnRead) isr = 0; break;
        case 0x028: case 0x02c: v = 0; break;
        case 0x030: v = mask; break;
        case 0x034: v = managementData; CHECK(now >= managementDone); break;
        case 0x0fc: v = module; break;
        case 0x280: v = design1; break;
        case 0x294: v = design6; break;
        default: if (offset >= 0x100 && offset < 0x1b4) r[offset] = 0;
        }
        interleave();
        return v;
    }
    void write(uint32_t offset, uint32_t value)
    {
        ++writes;
        written_offsets.push_back(offset);
        if (!offset) issue(value);
        now += 0.05;
        posted.push_back({ offset, value });
        interleave();
    }
    void delay(uint32_t us)
    {
        for (uint32_t i = 0; i < us && i < 50; ++i) step();
        now += us;
        interleave();
    }

    void interleave() { for (uint32_t n = chance(uint32_t(stepsPerAccess) + 1); n; --n) step(); }
    void settle() { for (int i = 0; i < 20000; ++i) { step(); now += 0.1; } }

    // One small step of the GEM.
    void step()
    {
        if (dead) return;
        if (!posted.empty() && !chance(writesWait)) arrive();
        switch (chance(4)) {
        case 0: receive(); break;
        case 1: fetch(); break;
        case 2: transmit(); break;
        default: events(); break;
        }
    }
    void events()
    {
        const double rxGap = (r[0x5c] & 0xff) * 0.8, txGap = (r[0x5c] >> 16 & 0xff) * 0.8;
        if (written && now >= receivedAt + rxGap) { written = false; raise(2); lastReceiveEvent = now; }
        if (statusHolds && rsr & 4) raise(1u << 10);
        if (errorStays && on(4)) raise(1u << 11);
        if (sentAt >= 0 && now >= sentAt + txGap) { sentAt = -1; raise(0x80); }
    }

    uint32_t hashOf(const Packet &p)
    {
        uint32_t index = 0;
        for (uint32_t bit = 0; bit < 48; ++bit) index ^= uint32_t(p[bit / 8] >> bit % 8 & 1) << bit % 6;
        return index;
    }
    bool passes(const Packet &p)
    {
        const uint32_t c = r[4];
        if (p.size() + 4 > (c & 0x100 ? 1536u : 1518u)) return false;
        if (c & 0x10) return true;
        static const uint8_t all[6] = { 255, 255, 255, 255, 255, 255 };
        if (!memcmp(p.data(), all, 6)) return !(c & 0x20);
        const uint32_t low = uint32_t(p[0] | p[1] << 8 | p[2] << 16) | uint32_t(p[3]) << 24, high = uint32_t(p[4] | p[5] << 8);
        for (uint32_t o = 0x88; o < 0xa8; o += 8) if (r[0x1000 + o] && low == r[o] && high == r[o + 4]) return true;
        for (uint32_t o = 0xa8; o < 0xb8; o += 4) if (r[o] >> 31 && (r[o] & 0xffff) == uint32_t(p[12] << 8 | p[13])) return true;
        const uint32_t h = hashOf(p);
        const bool hit = r[h < 32 ? 0x80 : 0x84] >> h % 32 & 1;
        return hit && c & (p[0] & 1 ? 0x40u : 0x80u);
    }
    // For the tests: a packet from the wire. checksum: 0 none, 1 to 3 as in the descriptor, 4 to 6 wrong.
    std::deque<uint32_t> kinds;
    bool arriveFromWire(Packet p, uint32_t kind = 0)
    {
        while (!posted.empty()) arrive();
        if (dead || !on(4) || !passes(p)) return false;
        if (r[4] & 1u << 24) { if (kind > 3) { ++r[0x1a8 + 4 * (kind - 4)]; return false; } } else kind = 0;
        if (incoming.size() >= 20) { ++r[0x1a4]; rsr |= 4; raise(1u << 10); ++dropped; return false; }
        p.push_back(uint8_t(kind));
        incoming.push_back(p);
        return true;
    }
    void receive()
    {
        if (incoming.empty()) return;
        if (!on(4)) { CHECK(!"receives while it is off"); return; }
        CHECK(r[0x10] & 1u << 30);
        const uint32_t first = word(rx);
        if (first & 1) {
            CHECK(r[0x10] & 1u << 24);
            incoming.pop_front(); ++r[0x1a0]; rsr |= 1; raise(4); ++dropped;
            return;
        }
        Packet p = incoming.front(); incoming.pop_front();
        const uint32_t kind = p.back(); p.pop_back();
        if (busErrorAt == 0) { busErrorAt = -1; rsr |= 8; raise(1u << 11); r[0] &= ~4u; incoming.clear(); return; }
        if (busErrorAt > 0) --busErrorAt;
        const uint32_t size = (r[0x10] >> 16 & 0xff) * 64, crc = r[4] & 1u << 17 ? 0 : 4;
        CHECK(p.size() + crc <= size);
        const uint64_t to = uint64_t(word(rx + 8)) << 32 | (first & ~3u);
        memcpy(memory(to, size), p.data(), p.size());
        if (cpuCaches) stale[to] = true;
        setWord(rx + 4, uint32_t(p.size() + crc) | 3u << 14 | kind << 22 | (chance(2) ? 1u << 27 : 0));
        setWord(rx, first | 1);
        rx = first & 2 ? base(0x18, 0x4d4) : rx + 16;
        if (!written) { written = true; receivedAt = now; }
        rsr |= 2;
    }
    void fetch()
    {
        if (broken || !(tsr & 8) || !on(8)) return;
        if (dry) { if (allOut()) stand(); return; }
        if (outgoing.size() >= readsAhead) return;
        for (uint32_t q = 1; q < 16; ++q)       // queues that are there but not switched off are looked at first
            if (design6 >> q & 1) {
                const uint32_t pointer = r[0x440 + 4 * (q - 1)];
                CHECK(pointer & ~3u);
                if (!(pointer & 1)) CHECK(word(uint64_t(r[0x4c8]) << 32 | (pointer & ~3u)) >> 31);
            }
        if (!fetched) {                         // the read of the descriptor and what it leads to are two steps
            if (halt) { if (outgoing.empty()) { halt = false; tsr &= ~8u; } return; }
            answerAt = now;
            if (ahead.empty()) {
                if (slowReads && !chance(slowReads)) answerAt = now + slowest;
                uint64_t from = tx;
                for (uint32_t n = 0; n < atOnce; ++n) {
                    ahead.push_back({ word(from), word(from + 4), word(from + 8), word(from + 12) });
                    if (ahead.back()[1] >> 31) break;               // the end, as far as it can know
                    from = ahead.back()[1] & 1u << 30 ? base(0x1c, 0x4c8) : from + 16;
                }
            }
            fetchedWords = ahead.front(); ahead.pop_front();
            fetched = true; fetchedFrom = tx;
            return;
        }
        if (now < answerAt) return;
        fetched = false;
        const uint32_t control = fetchedWords[1];
        if (control >> 31) {
            if (!usedOnce || !(tsr & 1)) raise(8);
            tsr |= 1;
            dry = true;
            if (whenDry == Dry::standsAtOnce || allOut()) stand();
            return;
        }
        if (busErrorAt == 0) { busErrorAt = -1; broken = true; tsr = (tsr & ~8u) | 0x110; raise(1u << 11 | 1u << 6); return; }
        if (busErrorAt > 0) --busErrorAt;
        CHECK(control & 1u << 15);
        const uint32_t length = control & 0x3fff;
        const uint64_t from = uint64_t(fetchedWords[2]) << 32 | fetchedWords[0];
        const uint8_t *bytes = memory(from, length);
        outgoing.push_back({ Packet(bytes, bytes + length), tx });
        tx = control & 1u << 30 ? base(0x1c, 0x4c8) : tx + 16;
    }
    bool allOut() { return outgoing.empty() && now >= lastOut + standsLate; }
    void stand() { dry = halt = false; tsr &= ~8u; }
    void transmit()
    {
        if (outgoing.empty()) return;
        if (!onWire) { if (!halt) onWire = true; else { outgoing.clear(); } return; }
        // It looks at the next descriptor as soon as it has fetched a packet, not after that is out: the second assumption, no document says it either.
        if (orderly && outgoing.size() == 1 && !fetched && !dry && !halt) fetch();
        onWire = false;
        const Out out = outgoing.front(); outgoing.pop_front();
        const uint32_t control = word(out.descriptor + 4);
        CHECK(!(control >> 31));
        if (collideAt == 0) {
            collideAt = -1;
            setWord(out.descriptor + 4, control | 1u << 31 | 1u << 29);
            tsr = (tsr & ~8u) | 4; raise(1u << 5);
            fetched = dry = false; ahead.clear(); outgoing.clear(); tx = control & 1u << 30 ? base(0x1c, 0x4c8) : out.descriptor + 16;
            return;
        }
        if (collideAt > 0) --collideAt;
        sentPackets.push_back(out.packet);
        // Without checksums made it says why; that is no failure.
        setWord(out.descriptor + 4, control | 1u << 31 | (r[0x10] & 1u << 11 ? 4u << 20 : 0));
        lastOut = now;
        if (dry && allOut()) stand();
        if (sentAt < 0) sentAt = now;
        tsr |= 0x20;
        if (wire) wire();
    }
};

struct Registers {
    Model *m = nullptr;
    uint32_t read(uint32_t offset) const { return m->read(offset); }
    void write(uint32_t offset, uint32_t value) const { m->write(offset, value); }
};
struct Platform {
    Model *m = nullptr;
    void barrier() const { m->barrier(); }
    void delay(uint32_t us) const { m->delay(us); }
    void refresh(const uint8_t *bytes, size_t size) const;
};
