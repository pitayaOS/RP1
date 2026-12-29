//
//  RP1Access.hpp
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  How this driver reaches RP1, and nothing else about it: the provider is a nub of the base driver RP1. Range 0 of its device
//  memory is the controller, range 1 the chip select's two registers. The base has set the pins up.
//

#ifndef RP1Access_hpp
#define RP1Access_hpp

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include "KernelClock.hpp"
#include "SSI.hpp"

class RP1Access
{
public:
    /// Device memory: the CPU keeps the order of accesses by itself.
    struct Registers {
        volatile UInt8 *base;

        uint32_t read(uint32_t offset) const { return *reinterpret_cast<volatile uint32_t *>(base + offset); }
        void write(uint32_t offset, uint32_t value) const { *reinterpret_cast<volatile uint32_t *>(base + offset) = value; }
    };
    using Pin = Registers;

    using Clock = KernelClock;

    bool open(IOService *provider)
    {
        return provider->propertyExists("rp1-nub") && map(provider, 0, 0x100, _registers) && map(provider, 1, 0x8, _pin);
    }

    void close()
    {
        for (IOMemoryMap *&map : _maps) {
            OSSafeReleaseNULL(map);
        }
    }

    const Registers &registers() const { return _registers; }
    const Pin &chipSelect() const { return _pin; }

private:
    IOMemoryMap *_maps[2] = {};
    Registers _registers {};
    Pin _pin {};

    bool map(IOService *provider, unsigned index, IOByteCount size, Registers &registers)
    {
        IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(index, kIOMapInhibitCache);
        if (map == nullptr || map->getLength() < size) {
            OSSafeReleaseNULL(map);
            return false;
        }
        _maps[index] = map;
        registers.base = reinterpret_cast<volatile UInt8 *>(map->getVirtualAddress());
        return true;
    }
};

#endif /* RP1Access_hpp */
