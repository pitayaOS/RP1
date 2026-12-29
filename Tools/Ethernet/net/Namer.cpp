// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// Namer.cpp: a kext for the network test in QEMU only. Names network interfaces (en0), which configd does in a whole macOS: as the
// kernel does it for itself when it boots from the network. Then it watches a counter of the interface that a program cannot read easily.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkData.h>
#include <IOKit/network/IONetworkStats.h>

class RP1EthernetTestNamer : public IOService
{
    OSDeclareDefaultStructors(RP1EthernetTestNamer)

public:
    bool start(IOService *interface) override
    {
        if (!IOService::start(interface)) {
            return false;
        }
        retain();
        thread_t thread;
        if (kernel_thread_start([](void *self, wait_result_t) { static_cast<RP1EthernetTestNamer *>(self)->name(); }, this, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
        }
        return true;
    }

private:
    /// The driver has to leave IONetworkStats alone (see its countOutput).
    void watch()
    {
        auto interface = OSDynamicCast(IOEthernetInterface, getProvider());
        IONetworkData *all = interface != nullptr ? interface->getNetworkData(kIONetworkStatsKey) : nullptr;
        if (all == nullptr) {
            IOLog("Namer: FAILED: no counters\n");
            return;
        }
        auto stats = static_cast<const volatile IONetworkStats *>(all->getBuffer());
        IOLog("Namer: watches the counters\n");
        for (; !isInactive(); IOSleep(200)) {
            if (stats->outputPackets != 0 || stats->outputErrors != 0) {
                IOLog("Namer: FAILED: the driver counts %u packets where the family reads without a lock\n", stats->outputPackets);
                return;
            }
        }
    }

    void name()
    {
        OSDictionary *matching = serviceMatching("IONetworkStack");
        IOService *stack = waitForMatchingService(matching, 30ull * NSEC_PER_SEC);
        matching->release();
        char path[512];
        int length = sizeof(path);
        if (stack != nullptr && getProvider()->getPath(path, &length, gIOServicePlane)) {
            OSDictionary *request = OSDictionary::withCapacity(2);
            OSString *where = OSString::withCString(path);
            OSNumber *unit = OSNumber::withNumber(0ull, 32);
            request->setObject("IOInterfaceUnit", unit);
            request->setObject("IOPathMatch", where);
            for (int i = 0; i < 50 && getProvider()->getProperty("BSD Name") == nullptr; i++) {
                stack->setProperties(request);
                IOSleep(100);
            }
            unit->release();
            where->release();
            request->release();
        }
        OSSafeReleaseNULL(stack);
        watch();
        release();
        thread_terminate(current_thread());
    }
};

OSDefineMetaClassAndStructors(RP1EthernetTestNamer, IOService)
