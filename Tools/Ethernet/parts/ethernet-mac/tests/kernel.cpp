// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// Compiled only, as the kernel would.

#include "GEM.hpp"

struct Registers { uint32_t read(uint32_t offset) const; void write(uint32_t offset, uint32_t value) const; };
struct Platform { void barrier() const; void delay(uint32_t microseconds) const; void refresh(const uint8_t *bytes, size_t size) const; };
struct Plain { void barrier() const; void delay(uint32_t microseconds) const; };        // without refresh()
bool deliver(const uint8_t *packet, uint32_t length, GEM::Checked);
bool fill(uint8_t *buffer);

template class GEM::Device<Registers, Platform>;
template class GEM::Device<Registers, Plain>;

GEM::Report useAll(GEM::Device<Registers, Platform> &device, PHY::Link &link)
{
    uint32_t identifier = 0;
    device = GEM::Device<Registers, Platform>(Registers(), Platform());
    PHY::setUp(device, identifier, PHY::Offer::everything());
    PHY::readLink(device, link);
    device.send(60, fill);
    return device.service(deliver);
}
