//
//  GEMMap.hpp
//  RP1Ethernet
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  For the two models of the GEM, that of the unit tests and Tools/Ethernet/net/gem-plugin.cpp.
//

#ifndef GEMMap_hpp
#define GEMMap_hpp

#include <stdint.h>

/// The model's own map of the GEM, so that it does not see the chip with the driver's eyes. From FreeBSD's if_cgem_hw.h (BSD-2-Clause), and for kPipeline and kModeration
/// Microchip's SAMA7G5 data sheet.
namespace Chip {

constexpr uint32_t bit(unsigned n) { return 1u << n; }

enum : uint32_t {
    kControl = 0x000, kConfiguration = 0x004, kStatus = 0x008, kUser = 0x00c, kDMA = 0x010, kTransmitStatus = 0x014,
    kReceiveRing = 0x018, kTransmitRing = 0x01c, kReceiveStatus = 0x020, kInterruptStatus = 0x024, kInterruptEnable = 0x028,
    kInterruptDisable = 0x02c, kManagement = 0x034, kPipeline = 0x054, kModeration = 0x05c, kHashLow = 0x080, kHashHigh = 0x084,
    kAddressLow = 0x088, kAddressHigh = 0x08c, kModule = 0x0fc, kChecksumErrors = 0x1a8,
    kDesign6 = 0x294, kTransmitRingHigh = 0x4c8, kReceiveRingHigh = 0x4d4,
};

/// kControl
enum : uint32_t { kReceiverOn = bit(2), kTransmitterOn = bit(3), kManagementOn = bit(4), kClearCounters = bit(5), kStartTransmitter = bit(9) };

/// kConfiguration
enum : uint32_t {
    k100Megabits = bit(0), kFullDuplex = bit(1), kPromiscuous = bit(4), kMulticastHash = bit(6), kReceive1536 = bit(8),
    kGigabit = bit(10), kPause = bit(13), kRemoveChecksum = bit(17), kManagementClock96 = 5u << 18, kBus128 = 2u << 21,
    kCheckReceived = bit(24),
};

/// kDMA
enum : uint32_t { kBurst16 = 16, kReceiveMemory8K = 3u << 8, kTransmitMemoryAll = bit(10), kMakeChecksums = bit(11), k64BitAddresses = bit(30) };

/// Interrupts
enum : uint32_t {
    kReceived = bit(1), kNoReceiveBuffer = bit(2), kTransmitterIdle = bit(3), kUnderrun = bit(4), kCollisions = bit(5),
    kTransmitBusError = bit(6), kTransmitted = bit(7), kOverrun = bit(10), kBusError = bit(11),
    kFatal = kUnderrun | kCollisions | kTransmitBusError | kBusError,
    kInterrupts = kReceived | kNoReceiveBuffer | kTransmitterIdle | kTransmitted | kOverrun | kFatal,
};

/// An entry of a ring, in the 64-bit layout
struct Descriptor {
    volatile uint32_t address, control, high, unused;
};
static_assert(sizeof(Descriptor) == 16);

enum : uint32_t {
    kReceiveFull = bit(0), kReceiveWrap = bit(1),                                           // in `address`
    kReceiveLength = 0x1fff, kReceiveWhole = bit(14) | bit(15),                             // in `control`: first and last buffer
    kTransmitLast = bit(15), kTransmitWrap = bit(30), kTransmitDone = bit(31),              // in `control`
    kTransmitErrors = bit(26) | bit(27) | bit(29),                                          // late collision, bus, retries
};

/// Which of the filter's 64 bits a group's address falls on: bit j of it is the parity of the address's bits j, j + 6, j + 12, ... (SAMA7G5, 68.6.10)
constexpr uint32_t hash(const uint8_t *address)
{
    uint32_t index = 0;
    for (uint32_t n = 0; n < 48; n++) {
        index ^= uint32_t(address[n / 8] >> n % 8 & 1) << n % 6;
    }
    return index;
}

} // namespace Chip

#endif /* GEMMap_hpp */
