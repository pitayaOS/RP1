// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// watch.c: does every USB device lose its power when RP1's pin 42 goes low, and after how long? A device pulls a data line up (or ends the lines) out of its own supply; without it, the
// controller's port says "not connected". The cut writes nothing in the controllers, so a port that is awake (its power bit is on, no over-current) and says so has a device without power.
// Only for ports below RP1's controllers, through the property `Ports` of RP1XHCI, which reads the registers anew each time. As root, with rp1-test=1.
//
//   watch <ms>     looks for a second, takes the ports' power away for <ms> (1 to 5000), and looks until 6 s after. One line for each port that had a device
//   watch 0        the control: looks as long, without a cut. Nothing may change
//
// 0: every device went, and came back (watch 0: nothing changed). 1: not so. 3: refused, there is a USB disk. 4: too hot, as the fan may stand still meanwhile.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

enum { kControllers = 2, kPorts = 8 };
struct Port { bool before, gone, asleep; uint32_t status; double went, back; };

static double now(void)
{
    static mach_timebase_info_data_t base;
    if (base.denom == 0) mach_timebase_info(&base);
    return (double)mach_absolute_time() * base.numer / base.denom / 1e6;       // ms
}

static int number(io_service_t service, CFStringRef key)
{
    int value = 0;
    CFTypeRef found = service != 0 ? IORegistryEntryCreateCFProperty(service, key, NULL, 0) : NULL;
    if (found != NULL && CFGetTypeID(found) == CFNumberGetTypeID()) CFNumberGetValue(found, kCFNumberIntType, &value);
    if (found != NULL) CFRelease(found);
    return value;
}

/// PORTSC of each port; false if there is none
static bool look(io_service_t controller, uint32_t (*status)[kPorts])
{
    CFDictionaryRef ports = IORegistryEntryCreateCFProperty(controller, CFSTR("Ports"), NULL, 0);
    bool any = false;
    for (int n = 0; ports != NULL && n < kPorts; n++) {
        CFStringRef name = CFStringCreateWithFormat(NULL, NULL, CFSTR("%d"), n + 1);
        CFDictionaryRef port = CFDictionaryGetValue(ports, name);
        CFNumberRef value = port != NULL ? CFDictionaryGetValue(port, CFSTR("PORTSC")) : NULL;
        long long wide = 0;
        if (value != NULL) any |= CFNumberGetValue(value, kCFNumberLongLongType, &wide);
        (*status)[n] = (uint32_t)wide;
        CFRelease(name);
    }
    if (ports != NULL) CFRelease(ports);
    return any;
}

static io_service_t chip;
static int length;
static IOReturn result;
static volatile double began, ended;

static void *cut(void *nothing)
{
    CFNumberRef value = CFNumberCreate(NULL, kCFNumberIntType, &length);
    began = now();
    result = IORegistryEntrySetCFProperty(chip, CFSTR("TestPortPower"), value);
    ended = now();
    CFRelease(value);
    return nothing;
}

int main(int count, char **words)
{
    char *rest = NULL;
    length = count == 2 ? (int)strtol(words[1], &rest, 10) : -1;
    if (length < 0 || length > 5000 || *rest != 0 || rest == words[1]) return fprintf(stderr, "watch <ms, 0 to 5000>\n"), 2;
    if (IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOBlockStorageDriver")) != 0) {
        io_iterator_t disks;                            // one below a USB device?
        io_service_t disk;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOBlockStorageDriver"), &disks) != kIOReturnSuccess) return 3;
        while ((disk = IOIteratorNext(disks)) != 0) {
            CFTypeRef device = IORegistryEntrySearchCFProperty(disk, kIOServicePlane, CFSTR("idVendor"), NULL, kIORegistryIterateRecursively | kIORegistryIterateParents);
            const bool usb = device != NULL;
            if (device != NULL) CFRelease(device);
            IOObjectRelease(disk);
            if (usb && length > 0) return printf("refused: there is a USB disk\n"), 3;
        }
        IOObjectRelease(disks);
    }
    const int hot = number(IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RP1Fan")), CFSTR("Temperature"));
    if (hot >= 70000 && length > 0) return printf("not begun, it is %d degrees\n", hot / 1000), 4;

    io_service_t controllers[kControllers] = { 0 };
    char names[kControllers][128] = { "" };
    io_iterator_t found;
    int there = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("RP1XHCI"), &found) != kIOReturnSuccess) return 1;
    for (io_service_t one; there < kControllers && (one = IOIteratorNext(found)) != 0; there++) {
        io_registry_entry_t nub = 0;
        controllers[there] = one;
        if (IORegistryEntryGetParentEntry(one, kIOServicePlane, &nub) == KERN_SUCCESS) IORegistryEntryGetName(nub, names[there]);
    }
    chip = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RP1"));
    if (there == 0 || chip == 0) return printf("no USB controller of RP1's\n"), 1;

    static struct Port ports[kControllers][kPorts];
    pthread_t thread;
    bool started = false, wrong = false;
    const double start = now();
    unsigned long looks = 0;
    double longest = 0, last = start;
    for (double at = start; at < start + 1000 + length + 6000; at = now(), looks++) {
        if (!started && at >= start + 1000 && length > 0) started = pthread_create(&thread, NULL, cut, NULL) == 0;
        for (int c = 0; c < there; c++) {
            uint32_t status[kPorts] = { 0 };
            if (!look(controllers[c], &status)) return printf("%s does not tell its ports\n", names[c]), 1;
            const double when = now();
            for (int n = 0; n < kPorts; n++) {
                struct Port *port = &ports[c][n];
                const bool connected = status[n] & 1, awake = (status[n] & 0x208) == 0x200;
                if (looks == 0) port->before = connected;
                if (!port->before) continue;
                if (!connected && !port->gone) {
                    *port = (struct Port) { true, true, !awake, status[n], when, 0 };
                } else if (connected && port->gone && port->back == 0) {
                    port->back = when;
                }
            }
        }
        longest = now() - last > longest ? now() - last : longest;
        last = now();
        usleep(500);
    }
    if (started) pthread_join(thread, NULL);
    if (length > 0 && result != kIOReturnSuccess) return printf("the power stayed on: 0x%x. rp1-test=1? root?\n", result), 1;
    printf("%s: %lu looks, %.1f ms between two at most", length > 0 ? "cut" : "no cut", looks, longest);
    length > 0 ? printf("; the call took %.0f ms for %d\n", ended - began, length) : printf("\n");
    int devices = 0;
    for (int c = 0; c < there; c++) {
        for (int n = 0; n < kPorts; n++) {
            const struct Port *port = &ports[c][n];
            if (!port->before) continue;
            devices++;
            if (!port->gone) {
                printf("%s port %d: was there all the time\n", names[c], n + 1);
                wrong |= length > 0;
            } else {
                const double zero = length > 0 ? began : start;
                const bool during = length > 0 && port->went >= began && port->went <= ended;
                printf("%s port %d: gone after %.1f ms%s, PORTSC %08x%s; ", names[c], n + 1, port->went - zero, during ? "" : " (NOT DURING A CUT)", port->status,
                       port->asleep ? " (THE PORT WAS NOT AWAKE: no proof)" : "");
                port->back != 0 ? printf("back after %.1f ms\n", port->back - zero) : printf("IT DID NOT COME BACK\n");
                wrong |= !during || port->asleep || port->back == 0;
            }
        }
    }
    if (devices == 0) printf("nothing is plugged in\n");
    printf("%s\n", wrong || devices == 0 ? "NOT AS IT SHOULD BE" : length > 0 ? "all devices lost their power and came back" : "nothing changed");
    return wrong || devices == 0;
}
