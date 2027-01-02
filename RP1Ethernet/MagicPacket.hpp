// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// The packet that wakes a sleeping machine: six bytes ff and then the machine's own address sixteen times, anywhere in it.
// (AMD, "Magic Packet Technology", publication 20213.) The GEM can look for it by itself, but by its documents only in
// packets to its own address, and most programs send them to everybody. So the driver looks.

#ifndef RP1ETHERNET_MAGICPACKET_HPP
#define RP1ETHERNET_MAGICPACKET_HPP

#include <stddef.h>
#include <stdint.h>

namespace MagicPacket {

constexpr size_t kHeader = 14, kAhead = 6, kTimes = 16, kLength = kAhead + kTimes * 6;

/// `packet` with its Ethernet header. Reads each byte a few times at most, whatever is in it.
inline bool isIn(const uint8_t *packet, size_t length, const uint8_t (&address)[6])
{
    size_t ahead = 0;                                   // so many ff directly before `at`
    for (size_t at = kHeader; at < length; ++at) {
        if (ahead >= kAhead && length - at >= kTimes * 6) {
            size_t same = 0;
            while (same < kTimes * 6 && packet[at + same] == address[same % 6])
                ++same;
            if (same == kTimes * 6)
                return true;
        }
        ahead = packet[at] == 0xff ? ahead + 1 : 0;
    }
    return false;
}

} // namespace MagicPacket

#endif
