// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// A model of the PHY, from clause 22 and the B50610's data sheet, and the tests over it.

#include "PHY.hpp"
#include <initializer_list>
#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(what) do { ++checks; if (!(what)) { ++failures; printf("FAILED line %d: %s\n", __LINE__, #what); } } while (0)

struct Model {
    // How this one behaves.
    bool present = true, pinWorks = true, comesBack = true, softwareResets = true, keeps = true, downAfterReset = false, showsReset = false;
    uint32_t needs = 20;                    // microseconds from the end of a reset until it answers
    uint32_t identifier = 0x600d84a2;
    int busFailsAfter = -1;                 // accesses until the GEM gives no answer any more
    // Its state.
    uint16_t r[32] = {}, miscellaneous = 0, clock = 0, power = 0;
    uint8_t shadow18 = 0, shadow1c = 0;
    bool held = false, up = false, everReset = false;
    uint64_t now = 0, readyAt = 0, releasedAt = 0, heldAt = 0, heldFor = 0, firstAccess = 0, awakeAt = 0;
    bool latchedDown = true, unpredictable = false;
    int accesses = 0, restarts = 0;
    uint16_t offered[2] = {}, partner[2] = {};

    Model() { defaults(); }
    void defaults()
    {
        memset(r, 0, sizeof r);
        r[0] = downAfterReset ? 0x1800 : 0x1000; r[4] = 0x01e1; r[9] = 0x0300;
        miscellaneous = 0x01e0; clock = 0x0200;            // as read on a Pi 5
         shadow18 = 0; shadow1c = 0; up = false; latchedDown = true;
        offered[0] = offered[1] = 0;
    }
    void softReset() { if (softwareResets) defaults(); everReset = true; readyAt = now + needs; if (!comesBack) readyAt = ~0ull; }
    bool inReset() const { return present && !held && now < readyAt && readyAt != ~0ull && showsReset; }
    bool answers() const { return present && !held && now >= readyAt; }

    uint16_t status19() const
    {
        const uint16_t common = offered[0] & partner[0], fast = offered[1] & uint16_t(partner[1]);
        if (!up) return 0;
        uint16_t mode = fast & 0x200 ? 7 : common & 0x100 ? 5 : common & 0x80 ? 3 : common & 0x40 ? 2 : common & 0x20 ? 1 : 0;
        return uint16_t(0x8000 | mode << 8 | 4 | (common & 0x400 ? 3 : 0));
    }
    bool access() { ++accesses; now += 26; if (!firstAccess && releasedAt) firstAccess = now; return busFailsAfter < 0 || accesses <= busFailsAfter; }

    bool phyRead(uint32_t which, uint16_t &value)
    {
        if (!access()) return false;
        if (inReset() && !which) { value = 0x9000; return true; }
        if (!answers()) { value = 0xffff; return true; }
        if (which && (r[0] & 0x800 || now < awakeAt)) { unpredictable = true; value = 0x5555; return true; }
        switch (which) {
        case 1: value = uint16_t(0x7949 | (up && !latchedDown ? 4 : 0)); latchedDown = !up; break;
        case 2: value = uint16_t(identifier >> 16); break;
        case 3: value = uint16_t(identifier); break;
        case 0x18: value = shadow18 == 7 ? uint16_t(miscellaneous | 7) : 0x0400; break;
        case 0x19: value = status19(); break;
        case 0x1c: value = uint16_t(shadow1c << 10 | (shadow1c == 3 ? clock : 0x155)); break;
        default: value = r[which];
        }
        return true;
    }
    bool phyWrite(uint32_t which, uint16_t value)
    {
        if (!access()) return false;
        if (!answers()) return true;
        if (which && (r[0] & 0x800 || now < awakeAt)) { unpredictable = true; return true; }
        switch (which) {
        case 0:
            if (value & 0x8000) { softReset(); break; }
            if (r[0] & 0x800 && !(value & 0x800)) awakeAt = now + 40;
            r[0] = value & 0xfdff;
            if (value & 0x200 && value & 0x1000) { ++restarts; offered[0] = r[4]; offered[1] = r[9]; }
            break;
        case 0x18:
            if ((value & 7) == 7) { shadow18 = value >> 12 & 7; if (value & 0x8000) miscellaneous = value & 0x0ff8; }
            break;
        case 0x1c:
            shadow1c = value >> 10 & 31;
            if (value & 0x8000 && shadow1c == 3) clock = value & 0x3ff;
            break;
        default: if (keeps) r[which] = value;
        }
        return true;
    }
    void pin(bool low)
    {
        if (low) { heldAt = now; if (pinWorks) held = true; return; }
        heldFor = now - heldAt; releasedAt = now; firstAccess = 0;
        if (pinWorks) { held = false; defaults(); everReset = true; readyAt = comesBack ? now + needs : ~0ull; }
    }
};
struct Pin { Model *m; void hold() const { m->pin(true); } void release() const { m->pin(false); } };
struct Clock { Model *m; void delay(uint32_t us) const { m->now += us; } };

static PHY::Reset run(Model &m, uint32_t &waited) { waited = 12345678; return PHY::reset(m, Pin{&m}, Clock{&m}, waited); }

static void resets()
{
    uint32_t waited;
    { Model m; CHECK(run(m, waited) == PHY::Reset::done); CHECK(m.heldFor >= 5000 && m.heldFor < 6000); CHECK(waited == 1000);
      CHECK(m.firstAccess - m.releasedAt >= 1000); CHECK(m.r[4] == 0x01e1); }
    for (uint32_t needs : { 900u, 1500u, 9999u, 10001u, 123456u, 300000u, 489000u, 499900u }) {
        Model m; m.needs = needs; CHECK(run(m, waited) == PHY::Reset::done);
        CHECK(waited <= 500000 && waited + 6000 >= needs && waited <= needs + 11000);
    }
    { Model m; m.needs = 70000; m.showsReset = true; CHECK(run(m, waited) == PHY::Reset::done); CHECK(waited >= 60000 && waited <= 80000); }
    { Model m; m.needs = 600000; CHECK(run(m, waited) == PHY::Reset::failed); CHECK(waited == 500000); CHECK(m.now < 540000); }
    { Model m; m.pinWorks = false; CHECK(run(m, waited) == PHY::Reset::bySoftware); CHECK(m.everReset); CHECK(m.r[4] == 0x01e1); CHECK(waited == 1000); }
    { Model m; m.pinWorks = false; m.needs = 30000; CHECK(run(m, waited) == PHY::Reset::bySoftware); CHECK(waited == 40000 || waited == 30000); }
    { Model m; m.comesBack = false; CHECK(run(m, waited) == PHY::Reset::failed); CHECK(waited == 500000); }
    { Model m; m.pinWorks = false; m.comesBack = false; CHECK(run(m, waited) == PHY::Reset::failed); CHECK(waited == 500000); }
    { Model m; m.pinWorks = false; m.softwareResets = false; CHECK(run(m, waited) == PHY::Reset::failed); }
    { Model m; m.keeps = false; CHECK(run(m, waited) == PHY::Reset::unknown); }
    { Model m; m.present = false; CHECK(run(m, waited) == PHY::Reset::failed); }
    { Model m; m.readyAt = ~0ull; CHECK(run(m, waited) == PHY::Reset::unknown); }                    // silent until its pin is used
    { Model m; m.readyAt = ~0ull; m.pinWorks = false; CHECK(run(m, waited) == PHY::Reset::failed); }
    { Model m; m.r[0] |= 0x800; CHECK(run(m, waited) == PHY::Reset::done); CHECK(!m.unpredictable); }  // firmware left it powered down
    { Model good; run(good, waited);
      for (int n = 0; n < good.accesses; ++n) {                                                      // the GEM stops answering
          Model m; m.busFailsAfter = n; CHECK(run(m, waited) == PHY::Reset::failed); CHECK(waited == 500000);
      } }
    { Model m; m.downAfterReset = true; CHECK(run(m, waited) == PHY::Reset::done); CHECK(!m.unpredictable); }
    // Its registers come back one after the other: the control first, the offer last; and while its reset bit is up, it answers with old values.
    struct Slow : Model {
        bool phyRead(uint32_t which, uint16_t &value)
        {
            if (!Model::phyRead(which, value)) return false;
            if (!releasedAt) return true;
            const uint64_t since = now - releasedAt;
            if (since < 100000) { if (!which) value = 0x9000; if (which == 4) value = 0x0801; }
            else if (since < 200000) { if (which == 2 || which == 3) value = 0xffff; if (which == 4) value = 0x0801; }
            else if (since < 300000 && which == 4) value = 0xffff;
            return true;
        }
    };
    { Slow m; waited = 0; CHECK(PHY::reset(m, Pin{&m}, Clock{&m}, waited) == PHY::Reset::done); CHECK(waited >= 280000 && waited <= 310000); }
    for (auto each : { PHY::Reset::done, PHY::Reset::unknown, PHY::Reset::bySoftware, PHY::Reset::failed })
        for (auto other : { PHY::Reset::done, PHY::Reset::unknown, PHY::Reset::bySoftware, PHY::Reset::failed })
            CHECK(each == other || strcmp(PHY::describe(each), PHY::describe(other)));
}

static void offers()
{
    using PHY::Offer;
    static_assert(Offer::everything() == Offer{ 0x05e1, 0x0200 });
    static_assert(Offer::only(1000, true) == Offer{ 0x0401, 0x0200 });
    static_assert(Offer::only(100, true) == Offer{ 0x0501, 0 });
    static_assert(Offer::only(100, false) == Offer{ 0x0081, 0 });
    static_assert(Offer::only(10, true) == Offer{ 0x0441, 0 });
    static_assert(Offer::only(10, false) == Offer{ 0x0021, 0 });
    static_assert(Offer::only(1000, false) == Offer::everything());
    static_assert(Offer::only(2500, true) == Offer::everything());
    static_assert(Offer::only(0, false) == Offer::everything());
}

static void setUps()
{
    uint32_t identifier = 1;
    { Model m; m.miscellaneous = 0x08e0; m.clock = 0x0011;
      CHECK(PHY::setUp(m, identifier, PHY::Offer::everything())); CHECK(identifier == 0x600d84a2);
      CHECK(m.miscellaneous == 0x09e0); CHECK(m.clock == 0x0211);       // both delays, and nothing else changed
      CHECK(m.r[4] == 0x05e1 && m.r[9] == 0x0200 && m.restarts == 1); CHECK(m.r[0] == 0x1000); }
    { Model m; CHECK(PHY::setUp(m, identifier, PHY::Offer::everything())); CHECK(m.miscellaneous == 0x01e0 && m.clock == 0x0200); }    // nothing to change
    { Model m; m.miscellaneous = 0x03e0; CHECK(PHY::setUp(m, identifier, PHY::Offer::everything())); CHECK(m.miscellaneous == 0x03e0); }  // bit 9 as found
    { Model m; m.miscellaneous = 0x00e0; m.clock = 0; m.r[0] = 0x4c00;                                         // loop, power down, isolated
      CHECK(PHY::setUp(m, identifier, PHY::Offer::only(100, true))); CHECK(!m.unpredictable);
      CHECK(m.miscellaneous == 0x01e0 && m.clock == 0x0200); CHECK(m.offered[0] == 0x0501 && m.offered[1] == 0); CHECK(m.r[0] == 0x1000); }
    { Model m; m.r[0] = 0x0800; CHECK(PHY::negotiate(m, PHY::Offer::only(10, false))); CHECK(!m.unpredictable && m.offered[0] == 0x21); }
    { Model m; m.present = false; CHECK(!PHY::setUp(m, identifier, PHY::Offer::everything())); CHECK(!PHY::negotiate(m, PHY::Offer::everything())); }
    { Model m; m.identifier = 0; CHECK(!PHY::setUp(m, identifier, PHY::Offer::everything())); }
    { Model m; m.miscellaneous = 0x00e0; m.clock = 0; m.identifier = 0x00221622; CHECK(PHY::setUp(m, identifier, PHY::Offer::everything())); CHECK(identifier == 0x00221622);
      CHECK(m.miscellaneous == 0x00e0 && m.clock == 0 && m.restarts == 1); }
    Model whole; PHY::setUp(whole, identifier, PHY::Offer::everything());
    for (int n = 0; n < whole.accesses; ++n) { Model m; m.busFailsAfter = n; CHECK(!PHY::setUp(m, identifier, PHY::Offer::everything())); }
}

static void links()
{
    using PHY::Link;
    uint32_t identifier;
    Link link;
    Model m;
    PHY::setUp(m, identifier, PHY::Offer::everything());
    CHECK(PHY::readLink(m, link) && link == Link());
    struct { uint16_t base, gigabit; Link want; } partners[] = {
        { 0x05e1, 0x0200, { 1000, true, true } }, { 0x01e1, 0x0200, { 1000, true, false } }, { 0x09e1, 0x0200, { 1000, true, false } },
        { 0x0501, 0, { 100, true, true } }, { 0x0481, 0, { 100, false, false } }, { 0x0441, 0, { 10, true, true } }, { 0x0021, 0, { 10, false, false } },
    };
    for (const auto &partner : partners) {
        m.partner[0] = partner.base; m.partner[1] = partner.gigabit; m.up = true;
        CHECK(PHY::readLink(m, link) && link == partner.want);
    }
    m.partner[0] = 0x05e1; m.partner[1] = 0x0200;
    m.latchedDown = true; CHECK(PHY::readLink(m, link) && link == (Link{ 1000, true, true }));      // lost and back
    m.up = false; CHECK(PHY::readLink(m, link) && link == Link());                                  // lost just now
    m.up = true; m.offered[0] = 1; m.offered[1] = 0; CHECK(PHY::readLink(m, link) && link == Link());   // up without a mode
    const Link before{ 100, true, false };
    link = before; m.busFailsAfter = 0; CHECK(!PHY::readLink(m, link) && link == before);
    m.busFailsAfter = -1; m.present = false; CHECK(!PHY::readLink(m, link) && link == before);
    struct Fixed { uint16_t v; bool phyRead(uint32_t, uint16_t &value) { value = v; return true; } };
    Fixed down{ 0x8700 }; link = before; CHECK(PHY::readLink(down, link) && link == Link());        // a mode, but no link
    Fixed pi{ 0x871f }; CHECK(PHY::readLink(pi, link) && link == (Link{ 1000, true, true }));       // as read on a Pi 5
    Fixed oneWay{ 0x8706 }, early{ 0x0707 }, half{ 0x8607 };
    CHECK(PHY::readLink(oneWay, link) && link == (Link{ 1000, true, false }));
    CHECK(PHY::readLink(early, link) && !link.pause);
    CHECK(PHY::readLink(half, link) && link == (Link{ 1000, false, false }));
}

int main()
{
    resets(); offers(); setUps(); links();
    printf("ethernet-phy: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
