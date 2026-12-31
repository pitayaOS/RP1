//
//  RP1RequestPool.hpp
//  RP1XHCI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Only for macOS 27: the program for macOS 26 is built without this file's .cpp. In macOS 27 each endpoint has a pool of requests, and the pool makes the DMA commands of its transfers: AppleUSBXHCI no longer asks the controller for one. Apple's pools make commands that go
//  through the controller's mapper, for machines with an IOMMU. RP1 has none, and its devices do not see the caches, so these pools differ from Apple's in two things:
//
//    DMA commands        the kernel does the cache maintenance, and our segment function the addresses
//    short transfers     up to a page goes through a buffer of its own. Apple's pools do that too, but only up to 4096 bytes: else a cache line that the data shares with something that a program
//                        writes meanwhile could be written back over what has just arrived
//
//  Isochronous transfers have no such buffer, as with Apple. Everything else, and the requests themselves, are Apple's.
//

#ifndef RP1RequestPool_hpp
#define RP1RequestPool_hpp

#include "AppleUSBRequestPool27.hpp"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
class IOUSBHostIOSource;

class RP1RequestPool : public AppleUSBXHCIRequestPool
{
    OSDeclareDefaultStructors(RP1RequestPool)

public:
    static RP1RequestPool *withWorkLoop(IOWorkLoop *workLoop, AppleUSBHostController *controller, IODMACommand::SegmentFunction segmentFunction);

    IOBufferMemoryDescriptor *allocateCopyBuffer() override;
    IODMACommand *allocateDMACommand() override;
    size_t getCopyBufferCapacity() const override;
    IOReturn gatedStop() override;

private:
    IODMACommand::SegmentFunction _segmentFunction;
    bool _stopped;
};

class RP1IsochronousRequestPool : public AppleUSBXHCIIsochronousRequestPool
{
    OSDeclareDefaultStructors(RP1IsochronousRequestPool)

public:
    static RP1IsochronousRequestPool *withWorkLoop(IOWorkLoop *workLoop, AppleUSBHostController *controller, IODMACommand::SegmentFunction segmentFunction);

    IODMACommand *allocateDMACommand() override;
    IOReturn gatedStop() override;

private:
    IODMACommand::SegmentFunction _segmentFunction;
    bool _stopped;
};

/// The pool for a pipe or a stream, or null if `source` is neither. The caller releases it.
AppleUSBRequestPool *makeRequestPool(IOWorkLoop *workLoop, IOUSBHostIOSource *source, AppleUSBHostController *controller, IODMACommand::SegmentFunction segmentFunction);
#pragma clang diagnostic pop

#endif /* RP1RequestPool_hpp */
