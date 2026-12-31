//
//  RP1RequestPool.cpp
//  RP1XHCI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <libkern/c++/OSSharedPtr.h>
// Apple's public headers say that a driver for a device should be written with USBDriverKit. This one is for a controller
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#include <IOKit/usb/IOUSBHostPipe.h>
#include <IOKit/usb/IOUSBHostStream.h>
#pragma clang diagnostic pop
#include "RP1RequestPool.hpp"

OSDefineMetaClassAndStructors(RP1RequestPool, AppleUSBXHCIRequestPool)
OSDefineMetaClassAndStructors(RP1IsochronousRequestPool, AppleUSBXHCIIsochronousRequestPool)

/// One piece of memory becomes one transfer block, which takes 64 KiB: nobody above us cuts it.
static IODMACommand *makeCommand(IODMACommand::SegmentFunction segmentFunction, uint32_t alignment)
{
    constexpr uint32_t kLongestPiece = 64 * 1024;
    return IODMACommand::withSpecification(segmentFunction, 64, kLongestPiece, IODMACommand::kNonCoherent, 0, alignment, nullptr, nullptr);
}

// MARK: - Control, bulk and interrupt

RP1RequestPool *RP1RequestPool::withWorkLoop(IOWorkLoop *workLoop, AppleUSBHostController *controller, IODMACommand::SegmentFunction segmentFunction)
{
    OSSharedPtr<RP1RequestPool> pool(OSTypeAlloc(RP1RequestPool), OSNoRetain);
    if (!pool) {
        return nullptr;
    }
    pool->_segmentFunction = segmentFunction;       // before init, which may already ask for one of everything
    return pool->initWithWorkLoopAndController(workLoop, controller) ? pool.detach() : nullptr;
}

size_t RP1RequestPool::getCopyBufferCapacity() const
{
    return PAGE_SIZE;
}

/// Pages of its own, so that it shares no cache line.
IOBufferMemoryDescriptor *RP1RequestPool::allocateCopyBuffer()
{
    return __atomic_load_n(&_stopped, __ATOMIC_RELAXED) ? nullptr : IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, getCopyBufferCapacity(), PAGE_SIZE);
}

/// Null once the pool is stopped: Apple's gatedStop() takes commands out of the pool until it gets none.
IODMACommand *RP1RequestPool::allocateDMACommand()
{
    constexpr uint32_t kCacheLine = 64;
    return __atomic_load_n(&_stopped, __ATOMIC_RELAXED) ? nullptr : makeCommand(_segmentFunction, kCacheLine);
}

IOReturn RP1RequestPool::gatedStop()
{
    __atomic_store_n(&_stopped, true, __ATOMIC_RELAXED);
    return AppleUSBXHCIRequestPool::gatedStop();
}

// MARK: - Isochronous

RP1IsochronousRequestPool *RP1IsochronousRequestPool::withWorkLoop(IOWorkLoop *workLoop, AppleUSBHostController *controller, IODMACommand::SegmentFunction segmentFunction)
{
    OSSharedPtr<RP1IsochronousRequestPool> pool(OSTypeAlloc(RP1IsochronousRequestPool), OSNoRetain);
    if (!pool) {
        return nullptr;
    }
    pool->_segmentFunction = segmentFunction;
    return pool->initWithWorkLoopAndController(workLoop, controller) ? pool.detach() : nullptr;
}

/// Without an alignment, as the frames begin anywhere in one buffer.
IODMACommand *RP1IsochronousRequestPool::allocateDMACommand()
{
    return __atomic_load_n(&_stopped, __ATOMIC_RELAXED) ? nullptr : makeCommand(_segmentFunction, 1);
}

IOReturn RP1IsochronousRequestPool::gatedStop()
{
    __atomic_store_n(&_stopped, true, __ATOMIC_RELAXED);
    return AppleUSBXHCIIsochronousRequestPool::gatedStop();
}

// MARK: - Which one

AppleUSBRequestPool *makeRequestPool(IOWorkLoop *workLoop, IOUSBHostIOSource *source, AppleUSBHostController *controller, IODMACommand::SegmentFunction segmentFunction)
{
    auto pipe = OSDynamicCast(IOUSBHostPipe, source);
    if (pipe == nullptr) {
        auto stream = OSDynamicCast(IOUSBHostStream, source);
        pipe = stream != nullptr ? stream->getPipe() : nullptr;
    }
    const StandardUSB::EndpointDescriptor *endpoint = pipe != nullptr ? pipe->getEndpointDescriptor() : nullptr;
    if (endpoint == nullptr) {
        return nullptr;
    }
    if (StandardUSB::getEndpointType(endpoint) == kIOUSBEndpointTypeIsochronous) {
        return RP1IsochronousRequestPool::withWorkLoop(workLoop, controller, segmentFunction);
    }
    return RP1RequestPool::withWorkLoop(workLoop, controller, segmentFunction);
}
