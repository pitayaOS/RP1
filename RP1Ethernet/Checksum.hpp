//
//  Checksum.hpp
//  RP1Ethernet
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Which packets the GEM may compute the checksums of, and where those are. No kernel dependencies.
//
//  The GEM looks for the headers itself and has no switch per packet. Only what it surely understands is left to it: IPv4 without
//  options or fragments, and IPv6 without extension headers, each with TCP or UDP and without a VLAN tag. For the rest the kernel
//  computes what was asked for. The fields must be zero for the GEM: OpenBSD's if_cad.c says of the one in the Zynq that it gets UDP
//  with less than three bytes of data wrong otherwise.
//

#ifndef Checksum_hpp
#define Checksum_hpp

#include <stdint.h>

namespace Checksum {

/// How many bytes of a packet find() needs, if it has that many.
constexpr uint32_t kHeaders = 72;

/// Offsets in the packet; 0: none.
struct Fields {
    uint32_t ip = 0, transport = 0;
    constexpr bool found() const { return transport != 0; }
};

/// `headers` has the first kHeaders bytes of a packet of `length`, or all of a shorter one.
constexpr Fields find(const uint8_t *headers, uint32_t length)
{
    constexpr uint32_t ethernet = 14, tcp = 6, udp = 17;
    if (length < ethernet + 20) {
        return { };
    }
    const uint32_t type = uint32_t(headers[12]) << 8 | headers[13];
    const uint8_t *ip = headers + ethernet;
    uint32_t protocol = 0, transport = 0;
    if (type == 0x0800 && ip[0] == 0x45 && (ip[6] & 0x3f) == 0 && ip[7] == 0) {
        protocol = ip[9];
        transport = ethernet + 20;
    } else if (type == 0x86dd && length >= ethernet + 40 && ip[0] >> 4 == 6) {
        protocol = ip[6];
        transport = ethernet + 40;
    }
    const uint32_t field = protocol == tcp ? 16 : protocol == udp ? 6 : 0, size = protocol == tcp ? 20 : 8;
    if (field == 0 || length < transport + size) {
        return { };
    }
    return { type == 0x0800 ? ethernet + 10 : 0, transport + field };
}

/// Makes the fields zero.
constexpr void clear(uint8_t *packet, const Fields &fields)
{
    const uint32_t offsets[] = { fields.ip, fields.transport };
    for (uint32_t offset : offsets) {
        if (offset != 0) {
            packet[offset] = packet[offset + 1] = 0;
        }
    }
}

} // namespace Checksum

#endif /* Checksum_hpp */
