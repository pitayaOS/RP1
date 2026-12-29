// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// isochronous.m <packets> [<bytes>]: sends numbered packets of 192 bytes, or fewer, to QEMU's USB sound device, one each millisecond, as sound and cameras do it (isochronous
// transfers), through Apple's USB family and our controller's driver. As root in macOS. It takes the device away from macOS's sound first, and plans its packets a
// quarter of a second ahead: macOS's own sound plans so tightly that an emulated Mac is late (kIOReturnIsoTooOld). isochronous-test.py compares what arrived.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOUSBHost/IOUSBHost.h>
#include <stdatomic.h>

static uint32_t gPacket = 192;
enum { kPerRequest = 32, kInFlight = 12, kLead = 250 };

static void fail(NSString *what, NSError *error)
{
    printf("ISOCHRONOUS FAILED: %s: %s\n", what.UTF8String, error.description.UTF8String ?: "-");
    exit(1);
}

/// The same in isochronous-test.py
static void fill(uint16_t *words, uint32_t number)
{
    words[0] = 0x4d52;
    words[1] = (uint16_t)number;
    uint32_t x = number * 2654435761u + 1;
    for (uint32_t i = 2; i < gPacket / 2; i++) {
        x = x * 1664525u + 1013904223u;
        words[i] = (uint16_t)(x >> 16);
    }
}

static io_service_t interfaceBelow(io_service_t device, int number)
{
    for (int tries = 0; tries < 100; tries++, usleep(100000)) {
        io_iterator_t all = 0;
        if (IORegistryEntryCreateIterator(device, kIOServicePlane, kIORegistryIterateRecursively, &all) != KERN_SUCCESS) return 0;
        for (io_service_t it; (it = IOIteratorNext(all)) != 0; IOObjectRelease(it)) {
            NSNumber *n = CFBridgingRelease(IORegistryEntryCreateCFProperty(it, CFSTR("bInterfaceNumber"), NULL, 0));
            if (IOObjectConformsTo(it, "IOUSBHostInterface") && n != nil && n.intValue == number) {
                IOObjectRelease(all);
                return it;
            }
        }
        IOObjectRelease(all);
    }
    return 0;
}

int main(int argc, char **argv)
{
    setlinebuf(stdout);
    const uint32_t packets = argc > 1 ? (uint32_t)atoi(argv[1]) / kPerRequest * kPerRequest : 0;
    if (argc > 2) gPacket = (uint32_t)atoi(argv[2]);
    if (packets == 0 || gPacket < 8 || gPacket > 192 || gPacket % 4 != 0) return 64;
    NSError *error = nil;
    NSMutableDictionary *match = CFBridgingRelease(IOServiceMatching("IOUSBHostDevice"));
    match[@"idVendor"] = @0x46f4;
    match[@"idProduct"] = @2;
    const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, (CFDictionaryRef)CFBridgingRetain(match));
    if (service == 0) fail(@"no such device", nil);
    IOUSBHostDevice *device = [[IOUSBHostDevice alloc] initWithIOService:service options:IOUSBHostObjectInitOptionsDeviceCapture queue:nil error:&error interestHandler:nil];
    if (device == nil) fail(@"taking the device", error);
    if (![device configureWithValue:1 matchInterfaces:NO error:&error]) fail(@"its configuration", error);
    const io_service_t streaming = interfaceBelow(service, 1);
    if (streaming == 0) fail(@"no streaming interface", nil);
    IOUSBHostInterface *interface = [[IOUSBHostInterface alloc] initWithIOService:streaming options:IOUSBHostObjectInitOptionsNone queue:nil error:&error interestHandler:nil];
    if (interface == nil) fail(@"the interface", error);
    for (uint16_t channel = 1; channel <= 2; channel++) {                          // the loudest: QEMU then leaves the data as it is
        const uint16_t loudest = 0x0800;
        NSMutableData *data = [NSMutableData dataWithBytes:&loudest length:2];
        const IOUSBDeviceRequest request = { .bmRequestType = 0x21, .bRequest = 1, .wValue = (uint16_t)(2 << 8 | channel), .wIndex = 2 << 8, .wLength = 2 };
        if (![device sendDeviceRequest:request data:data bytesTransferred:nil completionTimeout:5 error:&error]) fail(@"the volume", error);
    }
    if (![interface selectAlternateSetting:1 error:&error]) fail(@"switching the stream on", error);
    IOUSBHostPipe *pipe = [interface copyPipeWithAddress:1 error:&error];
    if (pipe == nil) fail(@"the pipe", error);

    static _Atomic uint32_t whole, wrong, requestsFailed;
    static _Atomic int lastStatus;
    dispatch_semaphore_t room = dispatch_semaphore_create(0);       // and not kInFlight: it must not end with less than it was made with
    for (int i = 0; i < kInFlight; i++) dispatch_semaphore_signal(room);
    uint32_t late = 0;
    uint64_t next = [interface frameNumberWithTime:nil] + kLead;
    const uint64_t first = next;
    const NSTimeInterval begun = NSProcessInfo.processInfo.systemUptime;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    for (uint32_t number = 0; number < packets; number += kPerRequest) {
        if (dispatch_semaphore_wait(room, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC)) != 0) fail(@"a request does not end", nil);
        NSMutableData *data = [interface ioDataWithCapacity:kPerRequest * gPacket error:&error];   // has this length, and does not let it be set
        if (data == nil) fail(@"memory", error);
        IOUSBHostIsochronousFrame *frames = calloc(kPerRequest, sizeof(*frames));
        for (uint32_t i = 0; i < kPerRequest; i++) {
            fill((uint16_t *)((char *)data.mutableBytes + i * gPacket), number + i);
            frames[i].requestCount = gPacket;
        }
        for (int tries = 0;; tries++) {
            if ([pipe enqueueIORequestWithData:data frameList:frames frameListCount:kPerRequest firstFrameNumber:next error:&error
                             completionHandler:^(IOReturn status, IOUSBHostIsochronousFrame *list) {
                    if (status != kIOReturnSuccess) { requestsFailed++; lastStatus = status; }
                    for (int i = 0; i < kPerRequest; i++) {
                        if (list[i].status == kIOReturnSuccess && list[i].completeCount == gPacket) whole++;
                        else { wrong++; if (list[i].status != kIOReturnSuccess) lastStatus = list[i].status; }
                    }
                    free(frames);
                    (void)data.length;                                              // it lives until here
                    dispatch_semaphore_signal(room);
                }]) break;
            if (error.code != kIOReturnIsoTooOld || tries == 20) fail(@"a request is refused", error);
            late++;                                                                 // this machine was too slow: a new start, further ahead
            next = [interface frameNumberWithTime:nil] + kLead;
        }
        next += kPerRequest;
    }
#pragma clang diagnostic pop
    for (int i = 0; i < kInFlight; i++) if (dispatch_semaphore_wait(room, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC)) != 0) fail(@"the last requests do not end", nil);
    printf("ISOCHRONOUS: %u packets, %u whole, %u not, %u requests failed, last error 0x%x, %u new starts, %llu frames, %.1f s\n", packets, whole, wrong, requestsFailed, lastStatus, late,
           next - first, NSProcessInfo.processInfo.systemUptime - begun);
    sleep(2);                                                                       // the device plays what it has
    [interface selectAlternateSetting:0 error:nil];
    [interface destroy];
    [device destroy];
    return 0;
}
