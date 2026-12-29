//
//  RP1DMAMapper.cpp
//  RP1XHCI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include "RP1DMAMapper.hpp"
#include "Log.hpp"
#include "../RP1/Uncached.hpp"

#define super IOMapper
OSDefineMetaClassAndStructors(RP1DMAMapper, IOMapper)

OSSharedPtr<RP1DMAMapper> RP1DMAMapper::withWindow(const RP1Chip::Window &window)
{
    OSSharedPtr<RP1DMAMapper> mapper(OSTypeAlloc(RP1DMAMapper), OSNoRetain);
    if (mapper && !mapper->init()) {
        return nullptr;
    }
    if (mapper) {
        mapper->_window = window;
    }
    return mapper;
}

bool RP1DMAMapper::initHardware(IOService *provider)
{
    return true;
}

uint64_t RP1DMAMapper::getPageSize() const
{
    return PAGE_SIZE;
}

IOReturn RP1DMAMapper::iovmMapMemory(IOMemoryDescriptor *memory, uint64_t descriptorOffset, uint64_t length, uint32_t mapOptions,
                                     const IODMAMapSpecification *mapSpecification, IODMACommand *dmaCommand,
                                     const IODMAMapPageList *pageList, uint64_t *mapAddress, uint64_t *mapLength)
{
    if (memory == nullptr || length == 0) {
        return kIOReturnBadArgument;
    }
    IOByteCount run = 0;
    const uint64_t first = memory->getPhysicalSegment(descriptorOffset, &run, kIOMemoryMapperNone);
    for (uint64_t done = run; first != 0 && done < length; done += run) {
        run = 0;
        if (memory->getPhysicalSegment(descriptorOffset + done, &run, kIOMemoryMapperNone) != first + done || run == 0) {
            PiError("%llu bytes for the controller are not in one piece", length);
            return kIOReturnNoResources;
        }
    }
    auto buffer = OSDynamicCast(IOBufferMemoryDescriptor, memory);
    if (buffer == nullptr || !isUncached(static_cast<const uint8_t *>(buffer->getBytesNoCopy()) + descriptorOffset)) {
        PiError("%llu bytes for the controller are cached", length);
        return kIOReturnNotPermitted;
    }
    if (first == 0 || !_window.toBus(first, length, *mapAddress)) {
        PiError("the controller cannot reach 0x%llx", first);
        return kIOReturnNoSpace;
    }
    *mapLength = length;
    return kIOReturnSuccess;
}

IOReturn RP1DMAMapper::iovmUnmapMemory(IOMemoryDescriptor *memory, IODMACommand *dmaCommand, uint64_t mapAddress, uint64_t mapLength)
{
    return kIOReturnSuccess;
}

IOReturn RP1DMAMapper::iovmInsert(uint32_t options, uint64_t mapAddress, uint64_t offset, uint64_t physicalAddress, uint64_t length)
{
    return kIOReturnUnsupported;
}

uint64_t RP1DMAMapper::mapToPhysicalAddress(uint64_t mappedAddress)
{
    return _window.toPhysical(mappedAddress);
}
