//
//  PullModel.hpp
//  RP1Ethernet
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The way of sending that IONetworkingFamily of macOS 26 has beside IOOutputQueue, and its public headers do not name: the kernel keeps the packets and slows
//  their senders down, and one thread fetches them through outputStart(). Names and arguments are those of the symbols that the family exports; what they do
//  was read in its machine code. Include this before any other header of the family.
//

#ifndef PullModel_hpp
#define PullModel_hpp

#include <libkern/c++/OSMetaClass.h>
#include <IOKit/IOService.h>

class IONetworkInterface;

// In the public header the place of outputStart() in the table of virtual methods is "reserved, unused", number 2. Here it gets its declaration back, since both
// the place and the signature of the pointer, which is made from the name, have to be those that the family calls.
#pragma push_macro("OSMetaClassDeclareReservedUnused")
#undef OSMetaClassDeclareReservedUnused
#define PullModelSecond(a, b, ...) b
#define PullModelPick(...) PullModelSecond(__VA_ARGS__)
#define PullModelIONetworkController2 , virtual IOReturn outputStart(IONetworkInterface *interface, IOOptionBits options)
#define PullModelSlot(cls, i) PullModelPick(x PullModel##cls##i, virtual void _RESERVED##cls##i(), )
#define OSMetaClassDeclareReservedUnused(cls, i) PullModelSlot(cls, i)
#include <IOKit/network/IONetworkController.h>
#pragma pop_macro("OSMetaClassDeclareReservedUnused")
#include <IOKit/network/IONetworkInterface.h>

namespace PullModel {

/// Before the interface is attached. With `kOnWorkLoop` outputStart() runs with the gate of the driver's work loop closed. A queue size of 0: the kernel's own.
enum : IOOptionBits { kOnWorkLoop = 1 };
IOReturn configure(IONetworkInterface *, UInt32 ringSize, IOOptionBits options, UInt32 queueSize, UInt32 scheduling, UInt32 reserved)
    __asm("__ZN18IONetworkInterface24configureOutputPullModelEjjjjj");
/// From here on outputStart() is called for each packet that comes to the kernel's queue. What it returns:
/// - kIOReturnSuccess: it is called again at once, with the gate still closed, until the kernel's queue is empty
/// - kIOReturnNoResources: signal() has it called again; a new packet does, too
/// - any other error: only a new packet does, or the time when a limit of the interface's speed allows the next one
IOReturn start(IONetworkInterface *, IOOptionBits options) __asm("__ZN18IONetworkInterface17startOutputThreadEj");
/// With the gate closed it does not wait: outputStart() may still be called once more.
IOReturn stop(IONetworkInterface *, IOOptionBits options) __asm("__ZN18IONetworkInterface16stopOutputThreadEj");
void signal(IONetworkInterface *, IOOptionBits options) __asm("__ZN18IONetworkInterface18signalOutputThreadEj");
/// Throws away what the kernel has kept for this interface.
void flush(IONetworkInterface *, IOOptionBits options) __asm("__ZN18IONetworkInterface16flushOutputQueueEj");
/// Up to `most` packets as a list. It counts their bytes for the interface.
IOReturn fetch(IONetworkInterface *, UInt32 most, mbuf_t *first, mbuf_t *last, UInt32 *count, UInt64 *bytes)
    __asm("__ZN18IONetworkInterface20dequeueOutputPacketsEjPP6__mbufS2_PjPy");

}

#endif /* PullModel_hpp */
