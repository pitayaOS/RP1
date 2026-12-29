// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

#include "Model.hpp"
#include "GEM.hpp"
#include <tuple>

using Device = GEM::Device<Registers, Platform>;

static std::vector<uint8_t> rings(Device::kRingsSize), in(Device::kBuffersSize), out(Device::kBuffersSize);
constexpr uint64_t kRings = 0x1f'c000'4000, kIn = 0x10'2000'0000, kOut = 0x1f'0010'0000;
static const uint8_t kOwn[6] = { 0x2c, 0xcf, 0x67, 0x12, 0x34, 0x56 };
static uint32_t refreshed;

void Platform::refresh(const uint8_t *bytes, size_t size) const
{
    ++refreshed;
    CHECK(bytes >= in.data() && bytes + size <= in.data() + in.size());
    for (size_t at = size_t(bytes - in.data()) / 2048 * 2048; at < size_t(bytes - in.data()) + size; at += 2048) m->stale[kIn + at] = false;
}

struct Rig {
    Model m;
    Device d;
    uint32_t next = 0;
    std::deque<Packet> expected, delivered, given;
    std::vector<GEM::Checked> found;
    GEM::Report total;
    bool refuse = false;

    explicit Rig(uint32_t seed = 1, bool begin = true, GEM::Options options = {})
    {
        m.random.seed(seed);
        m.regions = { { kRings, &rings }, { kIn, &in }, { kOut, &out } };
        std::fill(rings.begin(), rings.end(), 0xa5); std::fill(in.begin(), in.end(), 0x5a); std::fill(out.begin(), out.end(), 0x5a);
        d = Device(Registers{&m}, Platform{&m});
        if (!begin) return;
        CHECK(d.takeOver());
        d.setAddress(kOwn);
        d.setOptions(options);
        d.setMemory({ rings.data(), kRings }, { in.data(), kIn }, { out.data(), kOut });
        m.memoryIsOurs = true;
        d.start();
    }
    Packet make(uint32_t length)
    {
        Packet p(length);
        for (uint32_t i = 0; i < length; ++i) p[i] = i < 6 ? kOwn[i] : uint8_t(next * 31 + i * 7);
        if (length >= 12) memcpy(&p[6], &next, 4);
        ++next;
        return p;
    }
    bool inject(uint32_t length, uint32_t kind = 0) { Packet p = make(length); if (!m.arriveFromWire(p, kind)) return false; expected.push_back(p); return true; }
    bool give(uint32_t length)
    {
        const Packet p = make(length);
        if (!d.send(length, [&](uint8_t *buffer) { memcpy(buffer, p.data(), length); m.filled = true; return true; })) return false;
        given.push_back(p);
        return true;
    }
    GEM::Report service()
    {
        const auto r = d.service([&](const uint8_t *packet, uint32_t length, GEM::Checked checked) {
            if (m.cpuCaches) CHECK(!m.stale[kIn + uint64_t(packet - in.data())]);
            if (refuse) return false;
            delivered.push_back(Packet(packet, packet + length)); found.push_back(checked);
            m.interleave();
            return true;
        });
        total.received += r.received; total.receivedBytes += r.receivedBytes; total.receiveErrors += r.receiveErrors; total.noMemory += r.noMemory;
        if (!m.clearsOnRead && !m.dead) { m.read(0x30); CHECK(!(m.isr & m.mask & ~0x80u)); }     // no event that nobody asked for holds the line, but one of a sent packet may until the next call
        total.overruns += r.noBuffer + r.overruns; total.sent += r.sent; total.sendErrors += r.sendErrors;
        return r;
    }
    // As the interrupt would: only while the line is up. This is what shows a forgotten packet.
    void run() { for (int i = 0; i < 3000; ++i) { m.settle(); if (!m.line()) { m.settle(); if (!m.line()) return; } service(); } CHECK(!"the line never falls"); exit(1); }
};

static void takingOver()
{
    for (uint32_t module : { 0u, ~0u, 0x00020118u, 0x00080109u }) {
        Rig t(1, false); t.m.module = module; if (module == ~0u) t.m.dead = true;
        CHECK(!t.d.takeOver()); CHECK(t.m.writes == 0);
    }
    { Rig t(1, false); t.m.r[0] = 0x1c; t.m.tsr = 8; t.m.mask = 0; t.m.isr = 0x82; t.m.r[0x1a8] = 5; t.m.memoryIsOurs = true; t.m.r[0x1c] = uint32_t(kRings);
      t.m.r[0x4c8] = uint32_t(kRings >> 32); t.m.tx = kRings; memset(rings.data(), 0xff, 64); t.m.busyAfterStop = 60;
      CHECK(t.d.takeOver()); CHECK((t.m.read(0) & 0x1c) == 0x10); CHECK(!t.m.line() && t.m.mask == ~0u); CHECK(t.m.now > t.m.stoppedAt + 60);
      CHECK(t.d.checksumErrors() == 0); }
    for (auto [design, width] : { std::pair{ 1u, 0u }, { 2u, 1u }, { 4u, 2u } }) {
        Rig t(1, false); t.m.design1 = design << 25; CHECK(t.d.takeOver()); t.m.read(0); CHECK((t.m.r[4] >> 21 & 3) == width);
    }
    static_assert(GEM::kModule == 0xfc && GEM::kDesign6 == 0x294);
    uint8_t none[6] = {}, group[6] = { 1, 0, 0x5e, 0, 0, 1 }, all[6] = { 255, 255, 255, 255, 255, 255 }, small[6] = { 0, 0, 0, 0, 0, 1 };
    CHECK(GEM::isStationAddress(kOwn) && GEM::isStationAddress(small) && !GEM::isStationAddress(none) && !GEM::isStationAddress(group) && !GEM::isStationAddress(all));
}

static void management()
{
    Rig t(1, false);
    uint16_t v = 0;
    t.m.phy[2] = 0x600d; t.m.phy[31] = 0x1234;
    CHECK(t.d.takeOver());
    CHECK(t.d.phyRead(2, v) && v == 0x600d); CHECK(t.d.phyRead(31, v) && v == 0x1234);
    CHECK(t.d.phyWrite(4, 0xbeef)); t.m.read(0); CHECK(t.m.phy[4] == 0xbeef); CHECK(t.d.phyRead(4, v) && v == 0xbeef);
    CHECK(200.0 / t.m.divider() <= 2.5);
    CHECK(!t.d.phyRead(32, v) && !t.d.phyWrite(32, 1));
    v = 77; t.m.managementHangs = true; const double before = t.m.now; CHECK(!t.d.phyRead(2, v)); CHECK(v == 77); CHECK(t.m.now - before < 5000);
    t.m.managementHangs = false; t.m.managementDone = t.m.now; CHECK(t.d.phyRead(2, v) && v == 0x600d);
    for (int when = 0; when < 8; ++when) {                          // the link dies at any access of it
        struct Dying { Model *m; int *left; uint32_t read(uint32_t o) const { if (--*left < 0) m->dead = true; return m->read(o); } void write(uint32_t o, uint32_t v) const { m->write(o, v); } };
        Model m; m.phy[2] = 0x600d; int left = 1000; GEM::Device<Dying, Platform> d(Dying{ &m, &left }, Platform{ &m }); CHECK(d.takeOver());
        left = when; v = 77; const bool yes = d.phyRead(2, v); CHECK(yes ? v == 0x600d : v == 77); CHECK(yes == !m.dead);
    }
    t.m.dead = true; CHECK(!t.d.phyRead(2, v) && !t.d.phyWrite(2, 1));
    Rig s; CHECK(s.d.phyRead(5, v)); CHECK(s.inject(64)); s.run(); CHECK(s.delivered.size() == 1);
    s.d.stop(); CHECK(s.d.phyWrite(7, 9)); s.m.read(0); CHECK(s.m.phy[7] == 9);
}

static void receiving()
{
    for (uint32_t seed = 1; seed <= 12; ++seed) {                   // several times round, with bursts, and packets that come while it works
        Rig t(seed); t.m.clearsOnRead = seed % 3 == 0; t.m.stepsPerAccess = int(seed % 5) + 1; t.d.setGap(seed % 2 ? 0 : 50); if (seed > 6) t.m.writesWait = 200;
        for (uint32_t i = 0; i < 400; ++i) {
            for (uint32_t n = t.m.chance(12); n; --n) t.inject(14 + t.m.chance(1505));
            for (uint32_t n = t.m.chance(200); n; --n) { t.m.step(); t.m.now += 0.2; }
            if (t.m.line()) t.service();
        }
        t.run();
        CHECK(t.expected == t.delivered); CHECK(t.total.received == t.expected.size()); CHECK(t.next > 1500); CHECK(t.total.receiveErrors == 0);
        size_t bytes = 0; for (auto &p : t.delivered) bytes += p.size();
        CHECK(t.total.receivedBytes == bytes);
    }
    { Rig t; t.inject(1518); t.inject(60); t.run(); CHECK(t.delivered == t.expected && t.delivered.size() == 2); }
    { // The ring is full: what does not fit is lost and counted, and the rest is whole and in order.
        Rig t(3);
        for (uint32_t i = 0; i < 700; ++i) { t.inject(100); for (int n = 0; n < 60; ++n) t.m.step(); }
        t.m.settle(); CHECK(t.m.dropped >= 700 - 511);
        t.service(); CHECK(t.total.overruns == t.m.dropped); CHECK(t.delivered.size() == 511);
        for (size_t i = 0; i < t.delivered.size(); ++i) CHECK(t.delivered[i] == t.expected[i]);
        t.delivered.clear(); t.expected.clear();
        for (uint32_t i = 0; i < 1200; ++i) { t.inject(70); t.run(); }
        CHECK(t.delivered == t.expected && t.delivered.size() == 1200);
    }
    { Rig t; t.m.read(0); t.m.raise(1u << 10); t.service(); CHECK(t.total.overruns == 1); }                      // said, but not counted
    { Rig t; t.m.statusHolds = true; t.m.read(0); t.m.rsr = 4; t.run(); CHECK(t.total.overruns == 1); }
    { Rig t; t.refuse = true; t.inject(100); t.inject(100); t.run(); CHECK(t.total.noMemory == 2 && t.total.received == 0 && t.total.receivedBytes == 0);
      t.refuse = false; t.expected.clear(); t.inject(200); t.run(); CHECK(t.delivered == t.expected); }
    { // Descriptors that are not one whole packet.
        Rig t; t.m.read(0); uint32_t kinds[] = { 100u, 1u << 14 | 100, 2u << 14 | 100, 3u << 14, 3u << 14 | 4000 };
        for (uint32_t i = 0; i < 5; ++i) { t.m.setWord(kRings + 16 * i + 4, kinds[i]); t.m.setWord(kRings + 16 * i, t.m.word(kRings + 16 * i) | 1); }
        t.m.rx += 16 * 5; t.service(); CHECK(t.total.receiveErrors == 5 && t.delivered.empty()); t.inject(99); t.run(); CHECK(t.delivered == t.expected); }
    { // A flood never keeps service() for ever.
        Rig t(9); t.d.setGap(0); uint32_t count = 0;
        t.inject(80); t.m.settle();
        t.d.service([&](const uint8_t *, uint32_t, GEM::Checked) { if (++count < 3000) { t.inject(80); t.inject(80); for (int n = 0; n < 80; ++n) t.m.step(); } return true; });
        CHECK(count >= 512 && count < 528); t.m.settle(); CHECK(t.m.line()); }
    { Rig t(4, true, { true, false, false });
      for (uint32_t kind = 0; kind < 7; ++kind) t.inject(100, kind);
      t.run(); CHECK(t.found == (std::vector{ GEM::Checked::nothing, GEM::Checked::ip, GEM::Checked::tcp, GEM::Checked::udp }));
      CHECK(t.d.checksumErrors() == 3 && t.d.checksumErrors() == 0); t.inject(100, 5); t.d.stop(); t.d.start(); CHECK(t.d.checksumErrors() == 1); }
    { Rig t(4); t.m.read(0); t.m.setWord(kRings + 4, 3u << 14 | 60 | 3u << 22); t.m.setWord(kRings, t.m.word(kRings) | 1); t.m.rx += 16; t.service();
      CHECK(t.found == std::vector{ GEM::Checked::nothing }); }
    { Rig t(5, false); t.m.cpuCaches = true; CHECK(t.d.takeOver()); t.d.setAddress(kOwn); t.d.setOptions({ false, false, true }); CHECK(t.d.options().cachedBuffers);
      t.d.setMemory({ rings.data(), kRings }, { in.data(), kIn }, { out.data(), kOut }); t.m.memoryIsOurs = true; refreshed = 0; t.d.start(); CHECK(refreshed);
      for (int i = 0; i < 700; ++i) { t.inject(1000); t.run(); } CHECK(t.delivered == t.expected && t.delivered.size() == 700); }
    { refreshed = 0; Rig t; t.inject(100); t.run(); CHECK(!refreshed); }
}

static void sending()
{
    uint64_t lost = 0;
    for (uint32_t seed = 1; seed <= 40; ++seed) {
        Rig t(seed); t.m.clearsOnRead = seed % 4 == 0; t.m.stepsPerAccess = int(seed % 7) + 1; t.d.setMost(8 + seed * 13 % 504);
        t.m.whenDry = Model::Dry(seed % 3); t.m.atOnce = seed % 2 ? 1 : 4; t.m.readsAhead = seed % 5 ? 4 : 20;
        // The driver as it is: sends when it has something, reaps when full, and else only when the line is up.
        for (uint32_t i = 0; i < 600; ++i) {
            for (uint32_t n = t.m.chance(6); n; --n) { if (t.d.full()) t.d.reap(t.total); t.give(1 + t.m.chance(1518)); }
            for (uint32_t n = t.m.chance(30); n; --n) { t.m.step(); t.m.now += t.m.chance(30); }
            if (t.m.line()) t.service();
            if (!t.m.chance(20)) t.run();                           // it must run empty by itself, whatever was the last thing
        }
        t.run();
        CHECK(t.m.sentPackets == t.given); CHECK(t.total.sent == t.given.size()); CHECK(t.total.sendErrors == 0); CHECK(t.d.halfEmpty() && !t.d.full());
        CHECK(!t.m.line());
        lost += t.m.lostStarts;
    }
    { // The answer that the ring is empty takes longer than all the rest, so the packet before is done and reported when the next one is given.
        uint32_t starts = 0;
        for (uint32_t seed = 1; seed <= 30; ++seed) {
            Rig t(seed); t.m.slowReads = 2; t.m.writesWait = seed % 2 ? 2 : 50;
            for (int i = 0; i < 60; ++i) {
                t.give(100); const double until = t.m.now + t.m.chance(140);
                while (t.m.now < until) { t.m.step(); t.m.now += 0.1; if (t.m.line()) t.service(); }
                if (!t.m.chance(4)) t.run();
            }
            t.run(); CHECK(t.m.sentPackets == t.given); starts += t.m.lostStarts;
        }
        CHECK(starts > 50); }
    CHECK(lost > 50);                                               // the model did lose starts, else this shows nothing
    { // A start that is lost for certain, at each place where the GEM may just stand.
        for (int steps = 0; steps < 60; ++steps) for (int mode = 0; mode < 3; ++mode) {
            Rig t(uint32_t(100 + steps)); t.m.stepsPerAccess = 0;
            t.give(60); for (int i = 0; i < steps; ++i) t.m.step();
            if (mode == 1) { t.m.now += 100; t.service(); }
            if (mode == 2) { t.d.reap(t.total); }
            t.give(61); t.run(); CHECK(t.m.sentPackets == t.given && t.given.size() == 2);
        } }
    { Rig t(2); CHECK(!t.give(0)); CHECK(!t.give(1519)); CHECK(t.give(1518)); CHECK(t.give(1));
      CHECK(!t.d.send(100, [](uint8_t *) { return false; })); t.run(); CHECK(t.m.sentPackets.size() == 2 && t.m.sentPackets == t.given); }
    { // Bursts, and nothing after them. On a Pi 5 the last one to three packets can stay until the next is sent, if nobody looks after them.
        uint32_t starts = 0;
        for (uint32_t kind = 0; kind < 12; ++kind) {
            Rig t(kind + 1); t.m.whenDry = Model::Dry(kind % 3); t.m.usedOnce = kind % 6 >= 3; t.m.atOnce = 4; t.m.readsAhead = 20; t.m.slowReads = 1; t.m.slowest = 1.5;
            t.d.setMost(kind < 6 ? 64 : 48);
            for (int burst = 0; burst < 60; ++burst) {
                for (uint32_t left = 1 + t.m.chance(100); left;) {
                    if (t.give(1472)) --left;
                    for (uint32_t n = 4 + t.m.chance(8) + (t.m.chance(12) ? 0 : t.m.chance(700)); n; --n) { t.m.step(); t.m.now += 0.3; if (t.m.line()) t.service(); }
                }
                t.run(); CHECK(t.m.sentPackets.size() == t.given.size());
            }
            CHECK(t.m.sentPackets == t.given && t.total.sent == t.given.size() && !t.total.sendErrors); starts += t.m.lostStarts;
        }
        CHECK(starts > 1000); }
    { // The driver's net: while anything waits, service() is called each millisecond as well. Then no end stays behind, though the GEM ignores a start for
      // 12 us after its last packet, or the two assumptions do not hold. Without the net some do.
        uint32_t behind[2] = {};
        for (int kind = 0; kind < 8; ++kind) {
            for (bool net : { false, true }) {
                Rig t(uint32_t(kind) + 1); t.m.whenDry = Model::Dry(1 + kind % 2); t.m.usedOnce = kind & 2; t.m.atOnce = 4; t.m.readsAhead = 20; t.m.slowReads = 2;
                if (kind < 4) { t.m.whenDry = Model::Dry::goesOnAndIgnores; t.m.standsLate = 12; t.m.slowest = kind & 1 ? 1.5 : 0; } else t.m.orderly = false;
                double due = -1; uint32_t calls = 0;
                auto timer = [&] { if (due < 0 || t.m.now < due) return; due = -1; if (!t.d.empty()) { t.service(); ++calls; } if (!t.d.empty()) due = t.m.now + 1000; };
                for (int burst = 0; burst < 100; ++burst) {
                    for (uint32_t left = 1 + t.m.chance(40); left;) {
                        if (t.give(1472)) { --left; if (net && due < 0) due = t.m.now + 1000; }
                        for (uint32_t n = 4 + t.m.chance(8) + (t.m.chance(6) ? 0 : t.m.chance(700)); n; --n) { t.m.step(); t.m.now += 0.3; if (t.m.line()) t.service(); timer(); }
                    }
                    const double end = t.m.now;
                    while (t.m.now < end + 3500) { t.m.step(); t.m.now += 0.3; if (t.m.line()) t.service(); timer(); }
                    if (t.m.sentPackets.size() != t.given.size()) { CHECK(!net); ++behind[kind / 4]; t.d.stop(); t.d.start(); t.m.sentPackets.clear(); t.given.clear(); }
                    if (net) CHECK(t.d.empty() && due < 0);
                }
                CHECK(t.m.sentPackets == t.given); if (net) CHECK(calls < t.m.now / 1000 + 1);
            }
        }
        CHECK(behind[0] > 10 && behind[1] > 0); }
    { // Room, and its bounds.
        Rig t(2); t.m.stepsPerAccess = 0; CHECK(t.d.most() == 64);
        for (uint32_t most : { 0u, 8u, 9u, 32u, 511u, 512u, 100000u }) {
            t.d.setMost(most); const uint32_t real = most < 8 ? 8 : most > 511 ? 511 : most; CHECK(t.d.most() == real); CHECK(t.d.empty());
            uint32_t count = 0; while (count < 2000 && !t.d.full()) { CHECK(t.d.halfEmpty() == (count <= real / 2)); CHECK(t.give(100)); ++count; CHECK(!t.d.empty()); }
            CHECK(count == real); CHECK(!t.give(100)); t.run(); CHECK(!t.d.full() && t.d.halfEmpty());
        }
        CHECK(t.m.sentPackets == t.given);
        t.d.setMost(100); while (!t.d.full()) t.give(80); t.d.setMost(8); CHECK(t.d.full()); t.run(); CHECK(t.m.sentPackets == t.given); }
    { Rig t(6); t.m.collideAt = 3; for (int i = 0; i < 10; ++i) t.give(100); t.run(); CHECK(t.total.sent == 9 && t.total.sendErrors == 1); CHECK(t.m.sentPackets.size() == 9); }
    { Rig t(6, true, { false, true, false }); t.m.read(0); CHECK(t.m.r[0x10] & 1u << 11); t.give(100); t.run(); CHECK(t.total.sent == 1 && t.total.sendErrors == 0); }
    { Rig t(6, false); CHECK(t.d.takeOver()); CHECK(!t.give(100)); }
    { // Only sending single packets: not more than about one event for each.
        Rig t(8); uint32_t services = 0;
        for (int i = 0; i < 300; ++i) { t.give(100); for (int n = 0; n < 3000; ++n) { t.m.step(); t.m.now += 0.05; if (t.m.line()) { t.service(); ++services; } } }
        CHECK(services <= 330); }
}

// Many packets go out: quiet about them, but not to somebody who waits for room. What happens while an event is masked is forgotten here.
static void busy()
{
    for (uint32_t seed = 1; seed <= 24; ++seed) {                   // as the driver: a look each millisecond, busy or not as it likes, and nobody sends while the ring is full
        Rig t(seed); t.m.whenDry = Model::Dry(seed % 3); t.m.atOnce = seed & 1 ? 1 : 4; t.m.stepsPerAccess = int(seed % 3); t.m.readsAhead = 20;
        t.d.setMost(seed & 2 ? 48 : 8);
        double due = 0; bool waits = false; uint32_t room = 0, none = 0;
        const auto look = [&] { t.service(); t.d.setBusy(t.m.chance(5) != 0); due = t.m.now + 1000; };
        for (uint32_t i = 0; i < 6000; ++i) {
            if (waits && t.d.halfEmpty()) waits = false;
            for (uint32_t n = waits || t.m.chance(3) ? 0 : t.m.chance(60); n; --n) {
                if (t.d.full()) { GEM::Report r; const bool now = t.d.roomAfterAll(r); t.total.sent += r.sent; t.total.sendErrors += r.sendErrors; ++(now ? room : none); if (!now) { waits = true; break; } }
                CHECK(t.give(60 + t.m.chance(1400)));
            }
            if (!t.m.chance(4)) t.inject(60 + t.m.chance(1400));
            for (uint32_t n = t.m.chance(60); n; --n) { t.m.step(); t.m.now += 0.3; }
            if (t.m.line()) t.service();
            if (t.m.now >= due) look();
        }
        for (int i = 0; i < 40000 && !(t.d.empty() && !t.m.line()); ++i) { t.m.step(); t.m.now += 0.3; if (t.m.line()) t.service(); if (t.m.now >= due) look(); }
        CHECK(t.d.empty()); t.run();                                // what came in last may still wait for its gap; served only if the line says so
        CHECK(t.m.sentPackets == t.given && t.total.sent == t.given.size() && !t.total.sendErrors); CHECK(t.delivered == t.expected);
        CHECK(none > 20); CHECK(room > 0);
    }
    for (uint32_t seed = 1; seed <= 200; ++seed) {                  // without the look: whoever waits is woken by the line alone, wherever the packets are when they ask
        Rig t(seed); t.m.stepsPerAccess = int(seed % 3); t.m.atOnce = seed & 1 ? 1 : 4; t.d.setMost(20); t.d.setBusy(true); t.m.read(0); t.m.whenDry = Model::Dry(seed / 8 % 3);
        while (!t.d.full()) { t.give(1000); for (uint32_t n = seed & 4 ? t.m.chance(30) : 0; n; --n) { t.m.step(); t.m.now += 0.3; } }
        for (uint32_t n = seed * 7; n; --n) { t.m.step(); t.m.now += 0.3; }
        CHECK(!t.m.line());
        GEM::Report r; if (t.d.roomAfterAll(r)) { CHECK(r.sent > 0); t.total.sent += r.sent; while (!t.d.full()) t.give(1000); if (t.d.roomAfterAll(r)) continue; }
        for (int n = 0; n < 4000 && !t.d.halfEmpty(); ++n) { t.m.step(); t.m.now += 0.3; if (t.m.line()) t.service(); }
        CHECK(t.d.halfEmpty()); t.m.read(0); CHECK(t.m.mask & 0x80);     // and quiet again
    }
    for (uint32_t seed = 1; seed <= 50; ++seed) {                   // it gets busy while somebody waits
        Rig t(seed); t.m.stepsPerAccess = 0; t.d.setMost(20); while (!t.d.full()) t.give(1000);
        GEM::Report r; CHECK(!t.d.roomAfterAll(r));
        const uint32_t gone = seed % 10;                            // so many are out by then, and taken back
        while (r.sent < gone) { t.m.step(); t.m.now += 0.3; t.d.reap(r); }
        t.service(); if (t.d.halfEmpty()) continue;
        t.d.setBusy(true); t.m.read(0);
        for (int n = 0; n < 4000 && !t.d.halfEmpty(); ++n) { t.m.step(); t.m.now += 0.3; if (t.m.line()) t.service(); }
        CHECK(t.d.halfEmpty());
    }
    { // Busy, stopped, started, busy: quiet again.
        Rig t; t.d.setBusy(true); t.d.stop(); t.d.start(); t.d.setBusy(true); t.give(60); for (int n = 0; n < 4000; ++n) { t.m.step(); t.m.now += 0.3; CHECK(!t.m.line()); } }
    { // A stream out, and answers to a stream in: how many calls it takes, busy and not. Room comes in time: the wire never waits for long.
        for (bool answers : { false, true }) {
            uint32_t calls[2] = {}; size_t left[2] = {};
            for (bool on : { false, true }) {
                Rig t(3); t.m.stepsPerAccess = 0; t.m.atOnce = 4; t.d.setMost(48); t.d.setBusy(on); double due = 1000; bool waits = false; const double end = 100000;
                for (uint32_t i = 0; t.m.now < end; ++i) {
                    if (waits && t.d.halfEmpty()) waits = false;
                    if (answers) { if (i % 180 == 0) t.give(60); }
                    else while (!waits) { if (t.d.full()) { GEM::Report r; if (!t.d.roomAfterAll(r)) waits = true; } else t.give(1500); }
                    t.m.step(); t.m.now += answers ? 0.3 : 1.31;        // a packet of 1500 bytes takes some 9.4 steps, and 12.3 us at 1000 Mbit/s
                    if (t.m.line()) { t.service(); ++calls[on]; }
                    if (t.m.now >= due) { t.service(); t.d.setBusy(on); ++calls[on]; due = t.m.now + 1000; }
                }
                left[on] = t.m.sentPackets.size();
            }
            printf("busy, %s: %u calls became %u, %zu packets %zu\n", answers ? "answers" : "a stream out", calls[0], calls[1], left[0], left[1]);
            CHECK(calls[1] * 10 < calls[0] * (answers ? 1 : 6)); CHECK(left[1] * 100 >= left[0] * 99);
        }
    }
    { // How long the ring lasts depends on the packets' length, and the sender needs some time from the interrupt to the first new packet. Does the wire stand idle at a length in between?
        for (double delay : { 5.0, 15.0 }) {
            double worst = 2; uint32_t at = 0;
            for (uint32_t length = 300; length <= 1500; length += length < 700 ? 20 : 200) {
                size_t left[2] = {};
                for (bool on : { false, true }) {
                    Rig t(5); t.m.stepsPerAccess = 0; t.m.atOnce = 4; t.d.setMost(48); t.d.setBusy(on); double due = 1000, ready = 0; bool waits = false;
                    const double step = (length + 24) * 8 / 1000. / 9.4;            // us; the model takes some 9.4 steps for a packet of any length
                    while (t.m.now < 40000) {
                        if (waits && t.d.halfEmpty()) { waits = false; ready = t.m.now + delay; }
                        while (!waits && t.m.now >= ready) { if (t.d.full()) { GEM::Report r; if (!t.d.roomAfterAll(r)) waits = true; } else t.give(length); }
                        t.m.step(); t.m.now += step;
                        if (t.m.line()) t.service();
                        if (t.m.now >= due) { t.service(); t.d.setBusy(on); due = t.m.now + 1000; }
                    }
                    left[on] = t.m.sentPackets.size();
                }
                const double share = double(left[1]) / double(left[0]);
                if (share < worst) { worst = share; at = length; }
            }
            printf("busy, a stream out whose sender needs %.0f us to go on: at worst %.3f of the packets, at %u bytes\n", delay, worst, at);
            CHECK(worst > 0.9);
        }
    }
    { Rig t; t.d.setBusy(true); t.m.read(0); t.m.raise(1u << 11); CHECK(t.service().fatal); CHECK(t.d.running() && !t.d.busy()); t.m.read(0); CHECK((t.m.r[0x5c] >> 16 & 0xff) == 50); }     // an error, and a new start
    { Rig t; t.d.setBusy(true); t.m.read(0); CHECK((t.m.r[0x5c] >> 16 & 0xff) == 125); t.d.stop(); t.d.start(); t.m.read(0); CHECK(!t.d.busy() && (t.m.r[0x5c] >> 16 & 0xff) == 50);
      t.give(60); for (int n = 0; n < 4000 && !t.m.line(); ++n) { t.m.step(); t.m.now += 0.3; } CHECK(t.m.line()); }
}

// A stream comes in, or many small packets do.
static void streams()
{
    const auto windows = [](GEM::Stream &s, uint64_t &now, uint32_t ms, double rate, uint32_t bytes, uint32_t gap) {
        uint32_t seen = 0; double owed = 0;
        for (const uint64_t end = now + ms * 1000; now < end;) { now += gap; owed += rate * gap / 1e6; const uint32_t n = uint32_t(owed); owed -= n; seen += s.look(now, n, n * bytes) && s.runs(); }
        return seen; };
    for (uint32_t gap : { 50u, 200u, 3000u }) {
        for (auto [rate, bytes, stream] : { std::tuple{ 81000., 1514u, true }, { 74000., 1514u, true }, { 71000., 1514u, false }, { 40000., 1514u, false }, { 8100., 1514u, false }, { 31000., 130u, false }, { 390000., 290u, true }, { 420000., 290u, false }, { 1488000., 60u, false }, { 0., 0u, false } }) {
            GEM::Stream s; uint64_t now = 1000000; s.look(now, 0, 0); const uint32_t seen = windows(s, now, 600, rate, bytes, gap); CHECK(stream ? seen >= 48 : seen == 0);
        }
        GEM::Stream s; uint64_t now = 1; windows(s, now, 30, 81000, 1514, gap); CHECK(s.runs()); CHECK(windows(s, now, 300, 62000, 1514, gap) >= 22); windows(s, now, 30, 57000, 1514, gap); CHECK(!s.runs());
        CHECK(windows(s, now, 300, 62000, 1514, gap) == 0);
        windows(s, now, 30, 81000, 1514, gap); CHECK(s.runs()); s.look(now, 5, 5000, 2); CHECK(!s.runs()); CHECK(windows(s, now, 980, 81000, 1514, gap) == 0); CHECK(windows(s, now, 100, 81000, 1514, gap) >= 5);
    }
    GEM::Stream s; CHECK(s.look(20000, 0, 0) == 20000); CHECK(s.look(29999, 1000, 1200000) == 0 && !s.runs()); CHECK(s.look(30000, 0, 0) == 10000 && s.runs()); CHECK(s.look(40000, 0, 0) == 10000 && !s.runs());
    CHECK(s.look(9000000000, 1, 1514) == 1000000 && !s.runs()); CHECK(s.look(9000005000, 0, 0, 1) == 0); CHECK(s.look(9000010000, 900, 1300000) == 10000 && !s.runs());
}

// What it costs: reads over PCIe for an interrupt, barriers for a packet.
static void costs()
{
    { Rig t; t.m.read(0); const uint32_t before = t.m.barriers; t.service(); CHECK(t.m.barriers == before + 1); }     // nothing there: the look at the ring still comes after the read
    for (bool clears : { false, true }) { Rig t; t.m.clearsOnRead = clears; t.m.stepsPerAccess = 0; t.m.read(0);
      for (int i = 0; i < 100; ++i) { t.inject(100); t.m.settle(); CHECK(t.m.line()); const uint32_t before = t.m.reads; t.d.service([](const uint8_t *, uint32_t, GEM::Checked) { return true; }); CHECK(t.m.reads == before + 1); t.m.read(0); CHECK(!t.m.line()); } }
    { Rig t; t.m.stepsPerAccess = 0; t.m.read(0);                      // 160 packets at once
      for (int i = 0; i < 160; ++i) { t.inject(100); for (int n = 0; n < 200; ++n) t.m.step(); } const uint32_t before = t.m.barriers; t.service(); CHECK(t.delivered.size() == 160); CHECK(t.m.barriers - before == 21); }
    { Rig t; uint32_t services = 0; t.m.read(0);                       // sends without a pause
      uint32_t reads = 0;
      for (int i = 0; i < 20000; ++i) { if (t.d.halfEmpty()) while (t.give(1000)) {} t.m.step(); t.m.now += 1; if (t.m.line()) { const uint32_t before = t.m.reads; const auto r = t.d.service([](const uint8_t *, uint32_t, GEM::Checked) { return true; }); CHECK(!r.sendErrors); reads += t.m.reads - before; ++services; } }
      CHECK(services > 200); CHECK(reads == services); CHECK(t.m.sentPackets.size() > 1000); }
    { Rig t; t.m.stepsPerAccess = 0;                                   // one answer after each interrupt: one read, and no event of its own but the one for the sent packet
      for (int i = 0; i < 100; ++i) { t.give(60); t.inject(100); t.m.settle(); t.m.now += 100; t.m.settle(); const uint32_t before = t.m.reads; t.d.service([](const uint8_t *, uint32_t, GEM::Checked) { return true; }); CHECK(t.m.reads - before == 1); t.m.settle(); CHECK(!t.m.line()); } }
}

static void bothWays()
{
    for (uint32_t seed = 1; seed <= 12; ++seed) {
        Rig t(seed * 77); t.m.stepsPerAccess = int(seed % 4) + 1; t.m.clearsOnRead = seed & 1; if (seed % 3 == 0) t.m.design6 = 0; t.m.whenDry = Model::Dry(seed / 2 % 3); t.m.atOnce = seed % 4 < 2 ? 1 : 4;
        for (uint32_t i = 0; i < 700; ++i) {
            for (uint32_t n = t.m.chance(4); n; --n) t.inject(60 + t.m.chance(1400));
            for (uint32_t n = t.m.chance(4); n; --n) t.give(60 + t.m.chance(1400));
            for (uint32_t n = t.m.chance(60); n; --n) { t.m.step(); t.m.now += 1; }
            if (t.m.line()) t.service();
        }
        t.run(); CHECK(t.m.sentPackets == t.given && t.delivered == t.expected); CHECK(t.total.overruns == t.m.dropped);
    }
}

static void stoppingAndStarting()
{
    for (uint32_t seed = 1; seed <= 30; ++seed) {
        Rig t(seed); t.m.busyAfterStop = seed % 3 == 0 ? 5 : seed % 3 == 1 ? 90 : 600; t.m.showsPending = seed % 3 != 1; t.m.whenDry = Model::Dry::goesOnButStarts;
        for (int round = 0; round < 6; ++round) {
            t.expected.clear(); t.delivered.clear(); t.given.clear(); t.m.sentPackets.clear();
            for (uint32_t n = t.m.chance(700); n; --n) { t.inject(100); t.give(100); t.m.step(); t.m.step(); if (t.m.line() && !t.m.chance(3)) t.service(); }
            t.d.stop();
            CHECK(t.m.now >= t.m.stoppedAt + t.m.busyAfterStop); CHECK(!t.m.cut); CHECK(!t.m.line()); CHECK(t.m.posted.empty());
            t.m.memoryIsOurs = false; t.m.settle(); CHECK(!t.m.line()); CHECK(!t.give(100)); CHECK(t.service() .received == 0);
            std::fill(rings.begin(), rings.end(), 0xff);
            t.m.memoryIsOurs = true; t.d.setOptions({ round % 2 == 0, round % 3 == 0, false });
            t.d.start(); t.m.sentPackets.clear(); t.expected.clear(); t.delivered.clear(); t.given.clear();
            t.run(); CHECK(t.delivered.empty() && t.m.sentPackets.empty());                          // nothing old
            CHECK(!t.d.full() && t.d.halfEmpty());
            t.inject(300); t.give(301); t.run(); CHECK(t.delivered == t.expected && t.delivered.size() == 1); CHECK(t.m.sentPackets == t.given && t.given.size() == 1);
            CHECK(bool(t.m.r[4] >> 24 & 1) == (round % 2 == 0)); CHECK(bool(t.m.r[0x10] >> 11 & 1) == (round % 3 == 0));
        }
    }
    for (uint32_t seed = 1; seed <= 20; ++seed) {                   // a full ring: only what is on its way still goes out
        Rig t(seed); t.m.whenDry = Model::Dry::goesOnButStarts; t.d.setMost(511); while (t.give(100)) {}
        const size_t before = t.m.sentPackets.size(); CHECK(before < 400); t.d.stop(); CHECK(t.m.sentPackets.size() - before < 10); CHECK(!t.m.cut); }
    { Rig t; t.d.setOptions({ true, true, false }); t.d.setPromiscuous(true); t.m.read(0); CHECK(!(t.m.r[4] >> 24 & 1)); }       // only from the next start
    { Rig t; t.m.read(0); CHECK(t.m.r[0x54] == 0x10808); CHECK((t.m.r[0x10] & 0x1f) == 16); CHECK((t.m.r[0x10] >> 8 & 7) == 7); CHECK(!(t.m.r[0x10] & 0xc0)); }
    { // Filters that the firmware left on.
        Rig t(1, false); t.m.r[0xa8] = 0x80001234; for (uint32_t o : { 0x90u, 0x98u, 0xa0u }) { t.m.r[o] = 0x44332202 + (o << 8); t.m.r[o + 4] = 0x6655; t.m.r[0x1000 + o] = 1; }
        CHECK(t.d.takeOver()); t.d.setAddress(kOwn); t.d.setMemory({ rings.data(), kRings }, { in.data(), kIn }, { out.data(), kOut }); t.m.memoryIsOurs = true; t.d.start();
        for (uint32_t o : { 0x90u, 0x98u, 0xa0u }) { Packet p = t.make(100); p[0] = 2; p[1] = uint8_t(0x22 + o); p[2] = 0x33; p[3] = 0x44; p[4] = 0x55; p[5] = 0x66; p[12] = 0; CHECK(!t.m.arriveFromWire(p)); p[12] = 0x12; p[13] = 0x34; CHECK(!t.m.arriveFromWire(p)); }
        CHECK(t.inject(100)); }
    { Rig t(1, false); CHECK(t.d.takeOver()); t.d.start(); t.m.read(0); CHECK(!(t.m.r[0] & 0xc)); }                               // no memory yet
    { // Queues that we do not use, left on by the firmware.
        Rig t(1, false); t.m.design6 = 0x0880000e | 1u << 9; CHECK(t.d.takeOver()); t.d.setAddress(kOwn);
        t.d.setMemory({ rings.data(), kRings }, { in.data(), kIn }, { out.data(), kOut }); t.m.memoryIsOurs = true; t.d.start(); t.m.read(0);
        for (uint32_t q : { 1u, 2u, 3u, 9u }) {
            const uint32_t receive = t.m.r[q < 8 ? 0x480 + 4 * (q - 1) : 0x5c0 + 4 * (q - 8)], send = t.m.r[0x440 + 4 * (q - 1)];
            CHECK(receive & 1 && send & 1); CHECK((t.m.word((kRings >> 32 << 32) | (receive & ~3u)) & 3) == 3); CHECK(t.m.word(((kRings >> 32 << 32) | (send & ~3u)) + 4) >> 30 == 3);
            if (q < 8) CHECK(t.m.r[0x620 + 4 * (q - 1)] == ~0u);
        }
        t.give(100); t.inject(100); t.run(); CHECK(t.m.sentPackets == t.given && t.delivered == t.expected && t.given.size() == 1); }
}

static void breaking()
{
    for (uint32_t seed = 1; seed <= 20; ++seed) for (int way = 0; way < 2; ++way) {
        Rig t(seed); t.m.busErrorAt = int(seed % 5);
        for (int i = 0; i < 12; ++i) way ? (void)t.give(100) : (void)t.inject(100);
        uint32_t fatal = 0, times = 0;
        for (int i = 0; i < 50; ++i) { t.m.settle(); if (t.m.line()) if (const auto r = t.service(); r.fatal) { fatal |= r.fatal; ++times; } }
        CHECK(times == 1 && fatal & 1u << 11); if (way) { CHECK(t.total.sent + t.total.sendErrors == 12); CHECK(t.total.sendErrors > 0); }
        for (size_t i = 0; i < t.delivered.size(); ++i) CHECK(t.delivered[i] == t.expected[i]);
        if (!way) CHECK(t.delivered.size() >= seed % 5);
        t.expected.clear(); t.delivered.clear(); t.given.clear(); t.m.sentPackets.clear();
        for (int i = 0; i < 30; ++i) { t.inject(90); t.give(90); } t.run(); CHECK(t.delivered == t.expected && t.m.sentPackets == t.given && t.given.size() == 30);
    }
    for (int when = 0; when < 40; ++when) {                         // the link dies at any access
        Rig t(uint32_t(when + 1)); for (int i = 0; i < 5; ++i) { t.inject(100); t.give(100); } t.m.settle();
        struct Dying { Model *m; int *left; uint32_t read(uint32_t o) const { if (--*left < 0) m->dead = true; return m->read(o); } void write(uint32_t o, uint32_t v) const { m->write(o, v); } };
        int left = 1000000; GEM::Device<Dying, Platform> d(Dying{ &t.m, &left }, Platform{ &t.m });
        CHECK(d.takeOver()); d.setAddress(kOwn); d.setMemory({ rings.data(), kRings }, { in.data(), kIn }, { out.data(), kOut }); d.start();
        for (int i = 0; i < 5; ++i) { t.inject(100); d.send(100, [](uint8_t *) { return true; }); } t.m.settle();
        left = when % 12; const double before = t.m.now;
        bool gone = false; for (int i = 0; i < 20 && !gone; ++i) gone = d.service([](const uint8_t *, uint32_t, GEM::Checked) { return true; }).gone;
        CHECK(gone && !d.running()); CHECK(d.checksumErrors() == 0); d.stop(); d.start(); d.stop(); CHECK(t.m.now - before < 20000);
    }
    {                                                               // the link dies while the lost packets are counted
        Rig t; t.m.stepsPerAccess = 0;
        struct Dying { Model *m; int *left; uint32_t read(uint32_t o) const { if (--*left < 0) m->dead = true; return m->read(o); } void write(uint32_t o, uint32_t v) const { m->write(o, v); } };
        for (int when = 0; when < 8; ++when) {
            t.m.comeBack();
            int left = 1000000; GEM::Device<Dying, Platform> d(Dying{ &t.m, &left }, Platform{ &t.m });
            CHECK(d.takeOver()); d.setAddress(kOwn); d.setMemory({ rings.data(), kRings }, { in.data(), kIn }, { out.data(), kOut }); CHECK(d.start());
            for (int i = 0; i < 3; ++i) CHECK(d.send(100, [](uint8_t *) { return true; }));
            t.m.read(0); t.m.raise(1u << 10); left = when;
            const auto r = d.service([](const uint8_t *, uint32_t, GEM::Checked) { return true; });
            CHECK(r.gone == t.m.dead); CHECK(d.running() == !r.gone); if (r.gone) CHECK(d.empty() && r.sent + r.sendErrors == 3);
            if (!r.gone) { CHECK(when > 2); break; }
        }
    }
    for (int way = 0; way < 4; ++way) {                             // dead with packets waiting, and back: as it was, or reset
        Rig t(uint32_t(way + 1)); t.m.stepsPerAccess = 0; for (int i = 0; i < 20; ++i) CHECK(t.give(100));
        t.m.dead = true;
        if (way & 1) { const auto r = t.service(); CHECK(r.gone && r.sendErrors == 20 && !r.sent); CHECK(!t.d.running() && t.d.empty()); CHECK(!t.service().gone); }
        else { t.d.stop(); CHECK(t.d.empty()); }
        CHECK(!t.d.stillRuns()); CHECK(!t.d.start()); CHECK(!t.d.running() && !t.give(100)); t.d.reap(t.total); CHECK(t.total.sent == 0);
        if (way & 2) t.m.comeBack(); else t.m.dead = false;
        CHECK(!t.d.stillRuns()); CHECK(t.d.start() && t.d.running() && t.d.stillRuns());
        t.m.settle(); t.given.clear(); t.m.sentPackets.clear(); t.total = {};
        for (int i = 0; i < 30; ++i) { t.inject(90); t.give(90); } t.run(); CHECK(t.delivered == t.expected && t.m.sentPackets == t.given && t.total.sent == 30);
    }
    { Rig t; CHECK(t.d.stillRuns()); t.m.dead = true; CHECK(!t.d.stillRuns()); t.m.comeBack(); CHECK(!t.d.stillRuns()); CHECK(t.d.start() && t.d.stillRuns()); }      // nobody saw it dead
    { Rig t; uint16_t v; t.m.managementHangs = true; t.d.phyRead(1, v); CHECK(!t.d.phyRead(1, v)); CHECK(t.d.stillRuns()); t.inject(100); t.run(); CHECK(t.delivered == t.expected); }  // only the PHY is silent
    { // An error that is back at once: a few starts, then silence until somebody looks.
        Rig t; t.m.errorStays = true; uint32_t times = 0;
        for (uint32_t round = 1; round <= 3; ++round) {
            for (int i = 0; i < 40; ++i) { t.m.settle(); if (t.m.line()) times += t.service().fatal != 0; }
            CHECK(times == round * (Device::kMostRestarts + 1)); CHECK(!t.m.line() && !t.d.running() && !t.give(100));
            CHECK(!t.d.stillRuns() && t.d.start());
        }
        t.m.errorStays = false; t.run(); CHECK(t.d.running()); t.inject(100); t.give(100); t.run(); CHECK(t.delivered == t.expected && t.m.sentPackets == t.given); }
    { // Errors that are far apart may be as many as they like.
        Rig t; for (int i = 0; i < 50; ++i) { t.m.read(0); t.m.raise(1u << 11); CHECK(t.service().fatal); CHECK(t.d.running() && t.d.stillRuns()); } }
}

static void settings()
{
    auto passes = [](Rig &t, std::initializer_list<uint8_t> to) { Packet p = t.make(100); std::copy(to.begin(), to.end(), p.begin()); const bool yes = t.m.arriveFromWire(p); t.run(); if (yes) CHECK(t.delivered.back() == p); return yes; };
    const auto other = { uint8_t(0x2c), uint8_t(0xcf), uint8_t(0x67), uint8_t(0x12), uint8_t(0x34), uint8_t(0x57) }, own = { kOwn[0], kOwn[1], kOwn[2], kOwn[3], kOwn[4], kOwn[5] };
    const auto all = { uint8_t(255), uint8_t(255), uint8_t(255), uint8_t(255), uint8_t(255), uint8_t(255) };
    const auto group = { uint8_t(1), uint8_t(0), uint8_t(0x5e), uint8_t(0), uint8_t(0), uint8_t(0xfb) }, six = { uint8_t(0x33), uint8_t(0x33), uint8_t(0), uint8_t(0), uint8_t(0), uint8_t(1) };
    Rig t;
    CHECK(passes(t, own) && passes(t, all) && !passes(t, other) && !passes(t, group) && !passes(t, six));
    const uint8_t list[] = { 1, 0, 0x5e, 0, 0, 0xfb, 0x33, 0x33, 0, 0, 0, 1 };
    t.d.setMulticast(list, 2); CHECK(passes(t, group) && passes(t, six) && passes(t, own) && passes(t, all) && !passes(t, other));
    t.d.setAllMulticast(true); CHECK(passes(t, { 1, 2, 3, 4, 5, 6 }) && !passes(t, other));
    t.d.setMulticast(list, 1); CHECK(passes(t, { 1, 2, 3, 4, 5, 6 }));
    t.d.setPromiscuous(true); CHECK(passes(t, other)); t.d.setAllMulticast(false); CHECK(passes(t, six)); t.d.setPromiscuous(false);
    CHECK(passes(t, group) && !passes(t, six) && !passes(t, other) && passes(t, own));
    t.d.stop(); t.d.start(); CHECK(passes(t, group) && !passes(t, six)); t.d.setMulticast(nullptr, 0); CHECK(!passes(t, group));
    const uint8_t moved[6] = { 0x2c, 0xcf, 0x67, 0x12, 0x34, 0x57 }; t.d.setAddress(moved); CHECK(passes(t, other) && !passes(t, own));
    { // Each group of a long list passes.
        Rig s; std::vector<uint8_t> many; for (int i = 0; i < 40 * 6; ++i) many.push_back(uint8_t(i % 6 ? s.m.chance(256) : s.m.chance(128) * 2 + 1)); s.d.setMulticast(many.data(), 40);
        for (int i = 0; i < 40; ++i) { Packet p = s.make(64); memcpy(p.data(), &many[size_t(i) * 6], 6); CHECK(s.m.arriveFromWire(p)); s.run(); } }

    struct { PHY::Link link; uint32_t bits; } links[] = { { { 10, false, false }, 0x40000000 }, { { 10, true, true }, 0x2002 }, { { 100, false, false }, 0x40000001 }, { { 100, true, false }, 3 }, { { 1000, true, true }, 0x2403 }, { { 1000, true, false }, 0x403 } };
    for (auto &l : links) { t.d.setLink(l.link); t.m.read(0); CHECK((t.m.r[4] & 0x40002403) == l.bits); t.d.setLink({}); t.m.read(0); CHECK((t.m.r[4] & 0x40002403) == l.bits); }
    t.d.stop(); t.d.setLink({ 100, true, true }); t.d.start(); t.m.read(0); CHECK((t.m.r[4] & 0x40002403) == 0x2003);

    CHECK(t.d.gap() == 50);
    for (uint32_t us : { 0u, 1u, 7u, 50u, 125u, 200u, 201u, 5000u }) {
        t.d.setGap(us); const uint32_t real = us > 200 ? 200 : us; CHECK(t.d.gap() == real); t.m.read(0);
        const uint32_t units = t.m.r[0x5c] & 0xff; CHECK(units * 0.8 <= real && (units + 1) * 0.8 > real); CHECK(!us == !units); CHECK(!(t.m.r[0x5c] & 0xff00ff00));
        t.d.stop(); t.d.start(); t.m.read(0); CHECK((t.m.r[0x5c] & 0xff) == units && t.d.gap() == real);
    }
}

// The groups share nothing, so check.sh runs them side by side: without an argument all, with a number that one, with "count" how many there are.
int main(int count, char **arguments)
{
    void (*const groups[])() = { takingOver, management, receiving, sending, bothWays, stoppingAndStarting, breaking, settings, costs, busy, streams };
    const int all = int(sizeof groups / sizeof *groups);
    if (count > 1 && !strcmp(arguments[1], "count")) return printf("%d\n", all), 0;
    const int only = count > 1 ? atoi(arguments[1]) : -1;
    if (only >= all) return 2;
    for (int i = 0; i < all; ++i) if (only < 0 || only == i) groups[i]();
    printf("ethernet-mac%s%s: %d checks, %d failed\n", count > 1 ? " group " : "", count > 1 ? arguments[1] : "", checks, failures);
    return failures != 0;
}
