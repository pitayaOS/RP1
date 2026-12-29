//
//  Spin.hpp
//  RP1Test
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Waits without sleeping. IODelay() may put the thread to sleep on a kernel for this board, however short the delay.
//

#ifndef Spin_hpp
#define Spin_hpp

#include <IOKit/IOLib.h>

static inline void spin(uint32_t microseconds)
{
    uint64_t now, end;
    clock_interval_to_deadline(microseconds, NSEC_PER_USEC, &end);
    do {
        clock_get_uptime(&now);
    } while (now < end);
}

#endif /* Spin_hpp */
