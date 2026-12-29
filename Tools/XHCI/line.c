// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// line.c: does what a USB device sends arrive when its place shares a cache line with something that the processor writes meanwhile? The controller does not see the caches, so a driver has to give such a
// piece a buffer of its own; RP1XHCI does since 1.4.2. In macOS on a Pi, as root, with any devices plugged in; in QEMU it is always right, as its memory has no caches that a device does not see.
//
//   line [<rounds>]          each device below RP1 is asked for its status, 2000 times or <rounds>: into a line of its own, and into the middle of one that a second thread writes to
//
// Only the standard request GET_STATUS, two bytes, as in rp1check and usb-low.c: nothing is written to a device, and none is opened or reset.
// Ends with 0: right; 1: old bytes where the answer should be; 3: NO RESULT: no device, or requests failed, or already the line of its own was wrong.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { kLine = 64, kStatus = 2, kAt = 32, kOld = 0xa5 };
typedef IOUSBDeviceInterface320 **Device;

static _Alignas(16384) uint8_t gPage[16384];
static _Atomic(_Atomic uint64_t *) gNeighbour;          // what the second thread writes to; NULL: it rests
static atomic_bool gOver;

static void *writer(void *unused)
{
    (void)unused;
    for (uint64_t n = 1; !atomic_load(&gOver); n++) {
        _Atomic uint64_t *to = atomic_load(&gNeighbour);
        if (to != NULL) atomic_store(to, n);
    }
    return NULL;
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

static int status(Device device, uint8_t *to)
{
    IOUSBDevRequestTO request = { .bmRequestType = USBmakebmRequestType(kUSBIn, kUSBStandard, kUSBDevice), .bRequest = kUSBRqGetStatus, .wLength = kStatus, .pData = to,
                                  .noDataTimeout = 3000, .completionTimeout = 3000 };
    return (*device)->DeviceRequestTO(device, &request) == kIOReturnSuccess && request.wLenDone == kStatus;
}

/// How many of `rounds` answers did not arrive; -1: a request failed. The bytes before are such as no status has
static int wrong(Device device, const uint8_t *right, int rounds, int shared)
{
    int bad = 0;
    for (int i = 0; i < rounds; i++) {
        uint8_t *line = gPage + (i % 200) * kLine;
        memset(line, kOld, kLine);
        atomic_store(&gNeighbour, shared ? (_Atomic uint64_t *)line : NULL);
        const int done = status(device, line + kAt);
        atomic_store(&gNeighbour, NULL);
        if (!done) return -1;
        bad += memcmp(line + kAt, right, kStatus) != 0;
    }
    return bad;
}

int main(int count, char **arguments)
{
    const int rounds = count > 1 ? atoi(arguments[1]) : 2000;
    setvbuf(stdout, NULL, _IOLBF, 0);
    pthread_t second;
    io_iterator_t found;
    int devices = 0, old = 0, failed = 0;
    if (rounds < 1 || pthread_create(&second, NULL, writer, NULL) != 0) return 3;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &found) != KERN_SUCCESS) return 3;
    for (io_service_t service; (service = IOIteratorNext(found)) != 0; IOObjectRelease(service)) {
        if (!is_ours(service)) continue;
        Device device = interface_of(service);
        uint8_t right[kStatus] = { kOld, kOld };
        UInt16 vendor = 0, product = 0;
        if (device == NULL || !status(device, right) || right[1] != 0) {
            printf("line: a device does not say its status, left out\n");
            if (device != NULL) (*device)->Release(device);
            continue;
        }
        (*device)->GetDeviceVendor(device, &vendor);
        (*device)->GetDeviceProduct(device, &product);
        const int alone = wrong(device, right, rounds, 0), beside = wrong(device, right, rounds, 1);
        printf("line: %04x:%04x: of %d answers %d did not arrive in a line of their own, %d in one that is written to\n", vendor, product, rounds, alone, beside);
        devices++;
        failed += alone != 0 || beside < 0;
        old += beside > 0;
        (*device)->Release(device);
    }
    atomic_store(&gOver, true);
    pthread_join(second, NULL);
    if (devices == 0 || failed) { printf("line: NO RESULT: %s\n", devices == 0 ? "no device below RP1" : "requests failed, or were wrong in a line of their own too"); return 3; }
    printf("line: %d devices: %s\n", devices, old ? "WRONG: old bytes where the answer should be" : "right");
    return old != 0;
}
