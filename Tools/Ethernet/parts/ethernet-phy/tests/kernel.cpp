// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// Compiled only, as the kernel would.

#include "PHY.hpp"

struct Bus { bool phyRead(uint32_t which, uint16_t &value); bool phyWrite(uint32_t which, uint16_t value); };
struct Pin { void hold() const; void release() const; };
struct Clock { void delay(uint32_t microseconds) const; };

bool useAll(Bus &bus, const Pin &pin, const Clock &clock, PHY::Link &link, const char *&text)
{
    uint32_t waited = 0, identifier = 0;
    text = PHY::describe(PHY::reset(bus, pin, clock, waited));
    return PHY::setUp(bus, identifier, PHY::Offer::everything()) && PHY::negotiate(bus, PHY::Offer::only(100, true)) && PHY::readLink(bus, link);
}
