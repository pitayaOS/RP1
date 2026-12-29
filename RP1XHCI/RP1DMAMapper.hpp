//
//  RP1DMAMapper.hpp
//  RP1XHCI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Gives AppleUSBXHCI the bus addresses of its rings and contexts. There is no IOMMU behind it: a mapping is the physical address
//  plus the offset of RP1's window, so the memory must lie in one piece. It must be uncached as well, since PCIe does not look into
//  the caches on this machine. Memory that is not both is refused: a failed allocation is better than a controller that reads old
//  memory.
//

#ifndef RP1DMAMapper_hpp
#define RP1DMAMapper_hpp

#include <IOKit/IOMapper.h>
#include "RP1Hardware.hpp"

class RP1DMAMapper : public IOMapper
{
    OSDeclareDefaultStructors(RP1DMAMapper)

public:
    static OSSharedPtr<RP1DMAMapper> withWindow(const RP1Chip::Window &window);

    bool initHardware(IOService *provider) override;
    uint64_t getPageSize() const override;
    IOReturn iovmMapMemory(IOMemoryDescriptor *memory, uint64_t descriptorOffset, uint64_t length, uint32_t mapOptions,
                           const IODMAMapSpecification *mapSpecification, IODMACommand *dmaCommand, const IODMAMapPageList *pageList,
                           uint64_t *mapAddress, uint64_t *mapLength) override;
    IOReturn iovmUnmapMemory(IOMemoryDescriptor *memory, IODMACommand *dmaCommand, uint64_t mapAddress, uint64_t mapLength) override;
    IOReturn iovmInsert(uint32_t options, uint64_t mapAddress, uint64_t offset, uint64_t physicalAddress, uint64_t length) override;
    uint64_t mapToPhysicalAddress(uint64_t mappedAddress) override;

private:
    RP1Chip::Window _window;
};

#endif /* RP1DMAMapper_hpp */
