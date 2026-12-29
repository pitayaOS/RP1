// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// The BCM54213PE behind the Raspberry Pi 5's network connector: reset, set-up, negotiation, the state of the link.
// Documents/RP1Ethernet.md, "Sources", says where each number and each order comes from.

#ifndef RP1ETHERNET_PHY_HPP
#define RP1ETHERNET_PHY_HPP

#include <stdint.h>

namespace PHY {

struct Link {
    uint32_t megabits = 0;                                      // 0: no link
    bool fullDuplex = false, pause = false;
    bool operator==(const Link &) const = default;
};

namespace Detail {

// Registers of IEEE 802.3 clause 22.
enum : uint32_t { kControl = 0, kIdentifierHigh = 2, kIdentifierLow = 3, kOffer = 4, kGigabitOffer = 9 };
enum : uint16_t { kControlReset = 0x8000, kControlNegotiate = 0x1000, kControlPowerDown = 0x0800, kControlRestart = 0x0200 };
enum : uint16_t {
    kOfferEthernet = 0x0001, kOffer10Half = 0x0020, kOffer10Full = 0x0040, kOffer100Half = 0x0080, kOffer100Full = 0x0100,
    kOfferPause = 0x0400, kOfferPauseOneWay = 0x0800
};
enum : uint16_t { kGigabitOfferFull = 0x0200 };

// Broadcom's own.
enum : uint32_t { kAuxiliaryControl = 0x18, kAuxiliaryStatus = 0x19, kShadow = 0x1c };
enum : uint16_t {
    kMiscellaneousRead = 0x7007,                                // have the next read of 0x18 give the miscellaneous control
    kMiscellaneousWrite = 0x8007, kMiscellaneousKept = 0x0ff8,
    kMiscellaneousReceiveDelay = 0x0100
};
enum : uint16_t { kClockRead = 0x0c00, kClockWrite = 0x8c00, kClockKept = 0x03ff, kClockTransmitDelay = 0x0200 };
enum : uint16_t { kStatusNegotiated = 0x8000, kStatusMode = 0x0700, kStatusUp = 0x0004, kStatusPauseBoth = 0x0003 };

constexpr uint16_t kNobody = 0xffff;                            // the pulled-up data line, when no PHY drives it
constexpr uint32_t kBroadcom = 0x600d84a2 >> 10;                // the maker's part of the identification

constexpr uint32_t kHold = 5000, kBeforeFirstAccess = 1000, kLongestReset = 500000;    // microseconds

// Offers no speed at all, so no PHY has it in its register after a reset.
constexpr uint16_t kMark = kOfferEthernet | kOfferPauseOneWay;

template <class Bus> bool identify(Bus &bus, uint32_t &identifier)
{
    uint16_t high = 0, low = 0;
    identifier = 0;
    if (!bus.phyRead(kIdentifierHigh, high) || !bus.phyRead(kIdentifierLow, low))
        return false;
    identifier = uint32_t(high) << 16 | low;
    return high != 0 && high != kNobody;
}

// False: no answer, or still in its reset. A PHY that is powered down promises nothing about any register but its control.
template <class Bus> bool wake(Bus &bus)
{
    uint16_t control = 0;
    if (!bus.phyRead(kControl, control) || control == kNobody || control & kControlReset)
        return false;
    if (!(control & kControlPowerDown))
        return true;
    if (!bus.phyWrite(kControl, kControlNegotiate))
        return false;
    // It needs 40 us now. Each access takes at least 25.6 us (64 bits at 2.5 MHz).
    return bus.phyRead(kControl, control) && bus.phyRead(kControl, control);
}

template <class Bus> bool isReady(Bus &bus, bool &marked)
{
    uint32_t identifier;
    uint16_t offer = 0;
    if (!wake(bus) || !identify(bus, identifier) || !bus.phyRead(kOffer, offer) || offer == kNobody)
        return false;
    marked = offer == kMark;
    return true;
}

template <class Bus, class Clock> bool waitUntilReady(Bus &bus, const Clock &clock, uint32_t &waited, bool &marked)
{
    uint32_t step = kBeforeFirstAccess;
    for (waited = 0; waited < kLongestReset;) {
        clock.delay(step);
        waited += step;
        if (isReady(bus, marked))
            return true;
        if (waited >= 10 * kBeforeFirstAccess)
            step = 10 * kBeforeFirstAccess;
    }
    return false;
}

} // namespace Detail

struct Offer {
    uint16_t base, gigabit;                                     // registers 4 and 9
    bool operator==(const Offer &) const = default;

    static constexpr Offer everything()
    {
        using namespace Detail;
        return { kOfferEthernet | kOffer10Half | kOffer10Full | kOffer100Half | kOffer100Full | kOfferPause, kGigabitOfferFull };
    }

    static constexpr Offer only(uint32_t megabits, bool fullDuplex)
    {
        using namespace Detail;
        if (megabits == 1000 && fullDuplex)
            return { kOfferEthernet | kOfferPause, kGigabitOfferFull };
        if (megabits == 100)
            return { uint16_t(kOfferEthernet | (fullDuplex ? kOffer100Full | kOfferPause : kOffer100Half)), 0 };
        if (megabits == 10)
            return { uint16_t(kOfferEthernet | (fullDuplex ? kOffer10Full | kOfferPause : kOffer10Half)), 0 };
        return everything();
    }
};

enum class Reset : uint32_t { done, unknown, bySoftware, failed };

constexpr const char *describe(Reset reset)
{
    switch (reset) {
    case Reset::done: return "reset by its pin";
    case Reset::unknown: return "answers, but whether its pin has reset it cannot be told";
    case Reset::bySoftware: return "reset by software, as its pin did nothing";
    case Reset::failed: return "did not come back from its reset";
    }
    return "?";
}

// Leaves a mark in the PHY, resets it, and looks whether the mark is gone.
template <class Bus, class Pin, class Clock> Reset reset(Bus &bus, const Pin &pin, const Clock &clock, uint32_t &waited)
{
    using namespace Detail;
    bool before = false, after = false;
    if (wake(bus) && bus.phyWrite(kOffer, kMark))
        (void)isReady(bus, before);

    pin.hold();
    clock.delay(kHold);
    pin.release();
    if (!waitUntilReady(bus, clock, waited, after))
        return Reset::failed;
    if (!after)
        return before ? Reset::done : Reset::unknown;

    if (!bus.phyWrite(kControl, kControlReset) || !waitUntilReady(bus, clock, waited, after) || after)
        return Reset::failed;
    return Reset::bySoftware;
}

template <class Bus> bool negotiate(Bus &bus, const Offer &offer)
{
    using namespace Detail;
    return wake(bus) && bus.phyWrite(kOffer, offer.base) && bus.phyWrite(kGigabitOffer, offer.gigabit)
        && bus.phyWrite(kControl, kControlNegotiate | kControlRestart);
}

template <class Bus> bool setUp(Bus &bus, uint32_t &identifier, const Offer &offer)
{
    using namespace Detail;
    const bool awake = wake(bus);
    if (!identify(bus, identifier) || !awake)
        return false;
    // This chip comes out of its reset with both delays on. They are set nonetheless, for whatever ran before; every other bit stays as it is found.
    if (identifier >> 10 == kBroadcom) {                        // another maker's registers there mean something else
        uint16_t value = 0;
        if (!bus.phyWrite(kAuxiliaryControl, kMiscellaneousRead) || !bus.phyRead(kAuxiliaryControl, value))
            return false;
        value = uint16_t((value & kMiscellaneousKept) | kMiscellaneousReceiveDelay);
        if (!bus.phyWrite(kAuxiliaryControl, kMiscellaneousWrite | value))
            return false;
        if (!bus.phyWrite(kShadow, kClockRead) || !bus.phyRead(kShadow, value))
            return false;
        value = uint16_t((value & kClockKept) | kClockTransmitDelay);
        if (!bus.phyWrite(kShadow, kClockWrite | value))
            return false;
    }
    return negotiate(bus, offer);
}

// One read, so that all of it is from the same moment; and this register does not hold on to a link that was lost.
template <class Bus> bool readLink(Bus &bus, Link &link)
{
    using namespace Detail;
    uint16_t status = 0;
    if (!bus.phyRead(kAuxiliaryStatus, status) || status == kNobody)
        return false;

    constexpr struct { uint16_t megabits; bool fullDuplex; } modes[8] = {
        { 0, false }, { 10, false }, { 10, true }, { 100, false }, { 100, false }, { 100, true }, { 1000, false }, { 1000, true }
    };
    const auto &mode = modes[(status & kStatusMode) >> 8];
    link = Link();
    if (status & kStatusUp && mode.megabits) {
        link.megabits = mode.megabits;
        link.fullDuplex = mode.fullDuplex;
        link.pause = mode.fullDuplex && status & kStatusNegotiated && (status & kStatusPauseBoth) == kStatusPauseBoth;
    }
    return true;
}

} // namespace PHY

#endif
