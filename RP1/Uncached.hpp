//
//  Uncached.hpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  For the drivers that share memory with RP1: PCIe does not look into the caches on this machine.
//

#ifndef Uncached_hpp
#define Uncached_hpp

#include <stdint.h>

/// Whether the CPU's mapping of `address` is Normal memory that is not cacheable.
static inline bool isUncached(const void *address)
{
    uint64_t interrupts, result;
    // The translation changes nothing but PAR_EL1, which an interrupt could overwrite, so they are off in between.
    __asm__ volatile ("mrs %0, daif\n"
                      "msr daifset, #3\n"
                      "at s1e1r, %2\n"
                      "isb\n"
                      "mrs %1, par_el1\n"
                      "msr daif, %0"
                      : "=&r" (interrupts), "=&r" (result) : "r" (address));
    // Bit 0: no translation. The upper byte is the attribute, as in MAIR_EL1.
    return (result & 1) == 0 && result >> 56 == 0x44;
}

#endif /* Uncached_hpp */
