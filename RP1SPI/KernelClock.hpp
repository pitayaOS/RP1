//
//  KernelClock.hpp
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#ifndef KernelClock_hpp
#define KernelClock_hpp

#include <IOKit/IOLib.h>

/// The clock that SSI.hpp asks for.
struct KernelClock {
    uint64_t microseconds() const { return nanoseconds() / 1000; }

    /// Short delays are waited out here. IODelay() lets the thread sleep, for half a millisecond or more, as long as the kernel does not
    /// know how long a processor takes to wake (cpu_idle_latency): that is so on the Pi, and we have the controller's gate closed.
    void delay(uint32_t microseconds) const
    {
        if (microseconds > 100) {
            IODelay(microseconds);
            return;
        }
        const uint64_t start = nanoseconds();
        while (nanoseconds() - start < uint64_t(microseconds) * 1000) {
        }
    }

private:
    static uint64_t nanoseconds()
    {
        uint64_t now, ns;
        clock_get_uptime(&now);
        absolutetime_to_nanoseconds(now, &ns);
        return ns;
    }
};

#endif /* KernelClock_hpp */
