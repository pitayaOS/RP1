//
//  PHYExtra.hpp
//  RP1Ethernet
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  What the driver knows of the PHY beside PHY.hpp: its reset pin, energy saving (EEE), and what the other end offers. A bus is any type with
//  `bool phyRead(uint32_t register, uint16_t &value)` and `bool phyWrite(uint32_t register, uint16_t value)`.
//
//  Sources: IEEE 802.3 clause 22 (registers 1 to 14), 28.2.1.2, 40.5.1.1, and 45.2.7.13 and .14 (EEE); RP1 Peripherals 3.1 for the pin.
//

#ifndef PHYExtra_hpp
#define PHYExtra_hpp

#include "PHY.hpp"

namespace PHY {

/// The PHY's reset is GPIO 32, low for a reset: here through the pin's own two registers, which is all that a nub of RP1
/// gives. The RP1 document describes the override bits for the pins of bank 0 only.
template <class Registers>
struct OwnPin {
    Registers pin;

    void hold() const { pin.write(4, 0xe09f); }     // CTRL: output on (OEOVER 3), low (OUTOVER 2), filter time 4, no function
    void release() const { pin.write(4, 0xf09f); }  // high (OUTOVER 3)
};

enum : uint32_t { kStatus = 0x01, kPartner = 0x05, kExpansion = 0x06, kPartnerGigabit = 0x0a, kExtendedControl = 0x0d, kExtendedData = 0x0e };

/// The registers for auto-negotiation that clause 45 adds, reached through two of clause 22.
enum : uint16_t { kNegotiation = 7, kEnergyAdvertised = 60, kEnergyPartner = 61 };

template <class Bus>
bool extendedRead(Bus &bus, uint16_t which, uint16_t &value)
{
    return bus.phyWrite(kExtendedControl, kNegotiation) && bus.phyWrite(kExtendedData, which) &&
        bus.phyWrite(kExtendedControl, 1 << 14 | kNegotiation) && bus.phyRead(kExtendedData, value);
}

template <class Bus>
bool extendedWrite(Bus &bus, uint16_t which, uint16_t value)
{
    return bus.phyWrite(kExtendedControl, kNegotiation) && bus.phyWrite(kExtendedData, which) &&
        bus.phyWrite(kExtendedControl, 1 << 14 | kNegotiation) && bus.phyWrite(kExtendedData, value);
}

/// Energy Efficient Ethernet: the speeds at which each end offers to let the link sleep. Bit 1 is 100 Mbit/s, bit 2 is 1000.
struct Energy {
    uint16_t advertised = 0, partner = 0;
    constexpr bool agreed(const Link &link) const
    {
        return link.fullDuplex && (advertised & partner & (link.megabits == 1000 ? 4 : link.megabits == 100 ? 2 : 0)) != 0;
    }
};

template <class Bus>
bool readEnergy(Bus &bus, Energy &energy)
{
    return extendedRead(bus, kEnergyAdvertised, energy.advertised) && extendedRead(bus, kEnergyPartner, energy.partner);
}

/// For the next negotiation: the speeds at which we offer to let the link sleep, 0 for none.
template <class Bus>
bool offerEnergy(Bus &bus, uint16_t advertised) { return extendedWrite(bus, kEnergyAdvertised, advertised); }

/// All that the PHY offers, and it negotiates anew. `energy` below zero: not known, and left as it is. False: some of it may be written, so all has to be written again.
template <class Bus>
bool offerAll(Bus &bus, int32_t energy, const Offer &offer)
{
    uint32_t identifier;
    return (energy < 0 || offerEnergy(bus, static_cast<uint16_t>(energy))) && setUp(bus, identifier, offer);
}

/// What the other end offered when it last negotiated with us (registers 5 and 10, IEEE 802.3, 28.2.1.2 and 40.5.1.1). All zero: not known.
struct Partner {
    uint16_t base = 0, gigabit = 0;

    bool operator==(const Partner &) const = default;
    constexpr bool known() const { return base != 0; }
    constexpr bool offers(uint32_t megabits, bool fullDuplex) const
    {
        return megabits == 1000 ? (gigabit & (fullDuplex ? 1 << 11 : 1 << 10)) != 0 :
            megabits == 100 ? (base & (fullDuplex ? 1 << 8 : 1 << 7)) != 0 :
            megabits == 10 && (base & (fullDuplex ? 1 << 6 : 1 << 5)) != 0;
    }
};

/// To be asked while there is a link that was negotiated with every speed offered: without our gigabit the other end's may be missing too.
/// False: the PHY did not answer, or the other end does not negotiate, and `partner` is as it was.
template <class Bus>
bool readPartner(Bus &bus, Partner &partner)
{
    uint16_t expansion = 0, base = 0, gigabit = 0;
    if (!bus.phyRead(kExpansion, expansion) || !bus.phyRead(kPartner, base) || !bus.phyRead(kPartnerGigabit, gigabit) ||
        (expansion & 1) == 0 || expansion == 0xffff || base == 0) {
        return false;
    }
    partner = { base, gigabit };
    return true;
}

} // namespace PHY

#endif /* PHYExtra_hpp */
