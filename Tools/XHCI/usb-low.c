// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// usb-low: does data that a USB device below RP1 sends reach pages of the low memory ("lowmem=1")? As root, with Shared's LowPages.kext, which says where a program's own pages lie.
//
//   usb-low        takes memory until 64 pages of it lie low, lets each device's status be read into three places of each, and compares
//   usb-low any    the same with pages that lie anywhere: for a start without low memory
//
// Only the standard request GET_STATUS, two bytes, as in rp1check: nothing is written to a device, and none is opened or reset. macOS gives the controller the address in the caller's own page for it, and never
// answers it from memory, as it does for descriptors; usb-low-test.py shows both by QEMU's trace. This is the one way on which RP1 meets scattered pages: the controllers' rings and all of Ethernet's
// memory are single physical pieces, which the kernel never takes from the low memory. This program says nothing of the other direction, from low pages to a device.
// Ends with 0: right; 1: something was WRONG; 3: NO RESULT, no low page or no device took part.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>

enum { kPage = 16384, kChunk = 1024, kPages = 64, kStatus = 2 };       // kChunk: pages taken at once
typedef IOUSBDeviceInterface320 **Device;

/// Asks LowPages.kext where pages lie; without pages, where the low memory begins and how long it is
static int where(const void *pages, uint64_t count, void *answer)
{
    uint64_t question[3] = { (uint64_t)pages, count, (uint64_t)answer };
    return sysctlbyname("debug.lowpages", NULL, NULL, question, sizeof(question)) == 0;
}

static int is_ours(io_service_t service)
{
    io_registry_entry_t at = service, parent;
    int ours = 0;
    IOObjectRetain(at);
    while (!(ours = IOObjectConformsTo(at, "RP1XHCI")) && IORegistryEntryGetParentEntry(at, kIOServicePlane, &parent) == KERN_SUCCESS) {
        IOObjectRelease(at);
        at = parent;
    }
    IOObjectRelease(at);
    return ours;
}

static Device interface_of(io_service_t service)
{
    IOCFPlugInInterface **plugin = NULL;
    Device device = NULL;
    SInt32 score;
    if (IOCreatePlugInInterfaceForService(service, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plugin, &score) != KERN_SUCCESS || plugin == NULL) return NULL;
    (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&device);
    IODestroyPlugInInterface(plugin);
    return device;
}

static IOReturn status(Device device, uint8_t *to, uint32_t *got)
{
    IOUSBDevRequestTO request = { .bmRequestType = USBmakebmRequestType(kUSBIn, kUSBStandard, kUSBDevice), .bRequest = kUSBRqGetStatus, .wValue = 0, .wIndex = 0, .wLength = kStatus,
                                  .pData = to, .noDataTimeout = 3000, .completionTimeout = 3000 };
    IOReturn result = (*device)->DeviceRequestTO(device, &request);
    *got = request.wLenDone;
    return result;
}

static const uint32_t places[] = { 0, 4094, kPage - kStatus };             // where in a page

/// What a page holds before: never 0 to 3, which a status has in its first byte, and never the 0 of its second
static uint8_t pattern(uint32_t page, uint32_t i) { return (uint8_t)(0x80 | (page * 7 ^ i ^ i >> 8)); }

int main(int count, char **arguments)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const int any = count > 1 && strcmp(arguments[1], "any") == 0;
    uint64_t low[2] = { 0, 0 }, memory = 0;
    size_t size = sizeof(memory);
    if (!where(NULL, 0, low)) { printf("usb-low: NO RESULT: no answer from LowPages.kext. Root?\n"); return 3; }
    if (low[1] == 0 && !any) { printf("usb-low: NO RESULT: this start has no low memory\n"); return 3; }
    sysctlbyname("hw.memsize", &memory, &size, NULL, 0);

    static uint8_t *pages[kPages];
    static uint32_t numbers[kPages], lies[kChunk];
    int have = 0;
    for (uint64_t taken = 0; have < kPages && taken + 700e6 < memory; taken += kChunk * kPage) {
        uint8_t *chunk = mmap(NULL, kChunk * kPage, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (chunk == MAP_FAILED) break;
        for (int i = 0; i < kChunk; i++) chunk[i * kPage] = 1;
        if (!where(chunk, kChunk, lies)) { printf("usb-low: NO RESULT: LowPages.kext did not say where the pages lie\n"); return 3; }
        // From all over the chunk, so that they are not one physical piece. What is not used stays taken until the end, or the kernel would give the same pages again
        for (int i = 0; i < kChunk && have < kPages; i += any ? 16 : 1) {
            const uint64_t at = (uint64_t)lies[i] * kPage;
            if ((any || (at >= low[0] && at < low[0] + low[1])) && mlock(chunk + i * kPage, kPage) == 0) { pages[have] = chunk + i * kPage; numbers[have++] = lies[i]; }
        }
    }
    printf("usb-low: low memory 0x%llx, length 0x%llx; %d pages:", low[0], low[1], have);
    for (int i = 0; i < have; i++) printf(" %llx", (uint64_t)numbers[i] * kPage);
    printf("\n");
    if (have == 0) { printf("usb-low: NO RESULT: none of the pages taken lies low\n"); return 3; }

    io_iterator_t found;
    int devices = 0, wrong = 0, moved = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &found) != KERN_SUCCESS) return 3;
    for (io_service_t service; (service = IOIteratorNext(found)) != 0; IOObjectRelease(service)) {
        uint8_t right[kStatus];
        uint32_t got = 0;
        if (!is_ours(service)) continue;
        Device device = interface_of(service);
        if (device == NULL || status(device, right, &got) != kIOReturnSuccess || got != kStatus) {
            printf("usb-low: a device does not say its status, left out\n");
            if (device != NULL) (*device)->Release(device);
            continue;
        }
        UInt16 vendor = 0, product = 0;
        (*device)->GetDeviceVendor(device, &vendor);
        (*device)->GetDeviceProduct(device, &product);
        devices++;
        int bad = 0;
        for (int p = 0; p < have; p++) {
            for (unsigned k = 0; k < sizeof(places) / sizeof(places[0]); k++) {
                for (uint32_t i = 0; i < kPage; i++) pages[p][i] = pattern(numbers[p], i);
                const IOReturn result = status(device, pages[p] + places[k], &got);
                const int arrived = memcmp(pages[p] + places[k], right, kStatus) == 0;
                uint32_t other = 0;
                for (uint32_t i = 0; i < kPage; i++) other += (i < places[k] || i >= places[k] + kStatus) && pages[p][i] != pattern(numbers[p], i);
                if (result != kIOReturnSuccess || got != kStatus || !arrived || other) {
                    if (bad++ < 4) printf("usb-low: WRONG: at 0x%llx: result 0x%x, %u bytes, the status %s, %u other bytes changed\n", (uint64_t)numbers[p] * kPage + places[k], result, got, arrived ? "arrived" : "did NOT arrive", other);
                }
            }
            uint32_t now = 0;
            moved += !where(pages[p], 1, &now) || now != numbers[p];
        }
        printf("usb-low: %04x:%04x: its status %02x%02x into %d pages, at three places in each, %d wrong\n", vendor, product, right[1], right[0], have, bad);
        wrong += bad;
        (*device)->Release(device);
    }
    if (devices == 0) { printf("usb-low: NO RESULT: no device below RP1\n"); return 3; }
    if (moved) { printf("usb-low: NO RESULT: %d pages no longer lie where they did\n", moved); return wrong ? 1 : 3; }
    printf("usb-low: %d devices, %d pages%s, %d wrong: %s\n", devices, have, any ? "" : ", all low", wrong, wrong ? "WRONG" : "right");
    return wrong != 0;
}
