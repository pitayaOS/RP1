//
//  RP1Chip.hpp
//  RP1Ethernet
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Where RP1, the Raspberry Pi 5's I/O chip behind PCIe, sees the Pi's memory. Nothing here is about the network. The way there, and
//  that of the interrupts, the clock and the pin are the base driver's, RP1.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac. In the other files a block of registers is any type with
//  `uint32_t read(uint32_t offset) const` and `void write(uint32_t offset, uint32_t value) const`, offsets in bytes.
//

#ifndef RP1Chip_hpp
#define RP1Chip_hpp

#include <stdint.h>

namespace RP1Chip {

constexpr uint32_t bit(unsigned n) { return 1u << n; }

// MARK: - Memory

/// RP1 sees the Pi's memory through a window, not at the CPU's addresses. The layout is that of a nub's property `dma-window`.
struct Window {
    uint64_t base;                                      ///< Where RP1 sees physical address 0
    uint64_t size;

    /// Where RP1 sees `length` bytes at `physical`; 0 if they are not all in the window.
    constexpr uint64_t toBus(uint64_t physical, uint64_t length) const
    {
        return length != 0 && physical < size && length <= size - physical ? base + physical : 0;
    }
};

} // namespace RP1Chip

#endif /* RP1Chip_hpp */
