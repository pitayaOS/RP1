//
//  DeviceRegisters.hpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  What the kernel gives to RP1Chip.hpp and RP1Link.hpp.
//

#ifndef DeviceRegisters_hpp
#define DeviceRegisters_hpp

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include "LineState.hpp"
#include "RP1Link.hpp"

/// Device memory, mapped uncached.
class DeviceRegisters
{
public:
    explicit DeviceRegisters(const OSSharedPtr<IOMemoryMap> &map) : _base(reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress())) { }
    uint32_t read(uint32_t offset) const { return *reinterpret_cast<volatile uint32_t *>(_base + offset); }
    void write(uint32_t offset, uint32_t value) const { *reinterpret_cast<volatile uint32_t *>(_base + offset) = value; }

private:
    volatile uint8_t *_base;
};

struct KernelClock {
    uint64_t microseconds() const
    {
        uint64_t now, nanoseconds;
        clock_get_uptime(&now);
        absolutetime_to_nanoseconds(now, &nanoseconds);
        return nanoseconds / NSEC_PER_USEC;
    }
    void delay(uint32_t microseconds) const
    {
        if (microseconds >= 1000) {
            IOSleep((microseconds + 999) / 1000);
        } else {
            IODelay(microseconds);
        }
    }
};

using DeviceLink = RP1Chip::Link<DeviceRegisters, KernelClock>;

#endif /* DeviceRegisters_hpp */
