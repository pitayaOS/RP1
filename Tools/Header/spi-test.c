// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  spi-test.c: calls RP1Header's SPI as an app does. As root.
//
//  spi-test             everything, in macOS in QEMU, where i2c-plugin.cpp plays SPI1 with a device at each chip select
//  spi-test free        the same machine without the flash: SPI0 is a bus like SPI1
//  spi-test hold        sets SPI1 up, begins a transfer that takes 9 s, and waits to be killed
//  spi-test bus <name>  on a Pi, with nothing connected: everything, only that each byte that comes back is 0xff. It drives the bus's clock, data out and chip selects:
//                       GPIO 21, 20, 18, 17 and 16 of SPI1, one after the other and together, with 12 mA
//  spi-test away <0|1>  in QEMU: the devices are taken off, so that "bus" can be tried there
//  spi-test wire <name> on a Pi, with a wire between the two data pins (header pins 19 and 21 of SPI0, 35 and 38 of SPI1): every byte has to come back
//  spi-test pico        on a Pi with the Pico 2 of Tools/Pico at I2C1 and SPI1, after its "on": every mode up to 8.3 MHz, what it heard, and rests of the clock.
//                       It drives GPIO 18, 20 and 21, which the Pico only reads, and begins only if the Pico says that it is off
//
#include <errno.h>
#include <IOKit/IOKitLib.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "pico.h"
#include "wires.h"

enum { NONE = kSPINoChipSelect, BOTH = kSPIRead | kSPIWrite };

typedef struct { const char *name; uint32_t clock, out, in, selects[3], count; } Bus;
static const Bus buses[] = { { "SPI1", 21, 20, 19, { 18, 17, 16 }, 3 }, { "SPI0", 11, 10, 9, { 8, 7 }, 2 } };
static const Bus *the_bus = &buses[0];
static bool wired;                                          // what comes back is what went out, and not what the devices say
static bool empty;                                          // nothing is there: the data-in pin's pull-up makes each byte 0xff
static bool alone;                                          // one of the two: nobody tells what it heard
static int good, bad;

static void check(bool right, const char *what) {
    *(right ? &good : &bad) += 1;
    printf("%s %s\n", right ? "ok    " : "FAILED", what);
    fflush(stdout);
}

static double now(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;       // ms
}

static io_service_t find(const char *class, const char *name) {
    CFMutableDictionaryRef matching = IOServiceMatching(class);
    CFStringRef text = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(properties, CFSTR(kHeaderNameProperty), text);
    CFDictionarySetValue(matching, CFSTR(kIOPropertyMatchKey), properties);
    CFRelease(properties);
    CFRelease(text);
    return IOServiceGetMatchingService(kIOMainPortDefault, matching);
}

static kern_return_t open_bus(const char *name, uint32_t type, io_connect_t *connection) {
    io_service_t service = find(kHeaderSPIService, name);
    if (!service) return kIOReturnNotFound;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), type, connection);
    IOObjectRelease(service);
    return result;
}

static io_connect_t opened(void) {
    io_connect_t bus = 0;
    kern_return_t result = open_bus(the_bus->name, 0, &bus);
    if (result) printf("       not opened: %x\n", result);
    return bus;
}

static bool held_back(const char *name, char *why, size_t size) {
    io_service_t service = find(kHeaderSPIService, name);
    CFTypeRef text = service ? IORegistryEntryCreateCFProperty(service, CFSTR(kHeaderHeldBackProperty), NULL, 0) : NULL;
    bool is = text && CFGetTypeID(text) == CFStringGetTypeID() && CFStringGetCString(text, why, (CFIndex)size, kCFStringEncodingUTF8);
    if (text) CFRelease(text);
    if (service) IOObjectRelease(service);
    return is;
}

static kern_return_t set_up(io_connect_t bus, uint64_t select, uint64_t mode, uint64_t speed, uint64_t flags, uint64_t *real) {
    uint64_t in[4] = { select, mode, speed, flags }, out = 0;
    uint32_t count = 1;
    kern_return_t result = IOConnectCallMethod(bus, kSPISetUp, in, 4, NULL, 0, &out, &count, NULL, NULL);
    if (real) *real = out;
    return result;
}

typedef struct { kern_return_t result; uint64_t outcome, bytes, gaps; double time; } Said;

static Said transfer(io_connect_t bus, uint32_t count, const SPIPart *parts, const void *bytes, size_t size, void *in, size_t room) {
    static _Thread_local uint8_t out[kSPIParts * sizeof(SPIPart) + kSPIBytes + 64];
    memcpy(out, parts, count * sizeof(*parts));
    if (size) memcpy(out + count * sizeof(*parts), bytes, size);
    uint64_t scalar = count, said[3] = { 99, 99, 99 };
    uint32_t saids = 3;
    size_t got = room;
    double start = now();
    kern_return_t result = IOConnectCallMethod(bus, kSPITransfer, &scalar, 1, out, count * sizeof(*parts) + size, said, &saids, in, &got);
    return (Said){ result, said[0], said[1], said[2], now() - start };
}

static bool ended(Said said, uint64_t bytes) {
    bool right = said.result == kIOReturnSuccess && said.outcome == kTransferDone && said.bytes == bytes;
    if (!right) printf("       result %x, outcome %llu after %llu bytes, %.0f ms\n", said.result, said.outcome, said.bytes, said.time);
    return right;
}

// What has to come back for what went out since the chip select went down; `at` is where in that
static uint8_t answer(const uint8_t *out, size_t at) { return empty ? 0xff : wired ? out[at] : at == 0 ? 0xa5 : (uint8_t)~out[at - 1]; }

static bool answers(const uint8_t *in, const uint8_t *out, size_t size) {
    for (size_t i = 0; i < size; i++) {
        if (in[i] != answer(out, i)) {
            printf("       byte %zu is %02x and not %02x\n", i, in[i], answer(out, i));
            return false;
        }
    }
    return true;
}

static void fill(uint8_t *bytes, size_t size, unsigned seed) {
    for (size_t i = 0; i < size; i++) bytes[i] = (uint8_t)rand_r(&seed);
}

static uint32_t hash(const uint8_t *bytes, size_t size) {
    uint32_t value = 2166136261u;
    for (size_t i = 0; i < size; i++) value = (value ^ bytes[i]) * 16777619u;
    return value;
}

static Said both(io_connect_t bus, const uint8_t *out, uint8_t *in, uint32_t size) {
    memset(in, 0, size);
    return transfer(bus, 1, &(SPIPart){ size, 0, 0, BOTH }, out, size, in, size);
}

// MARK: the pins

static bool look(HeaderPin *pins) {
    io_connect_t gpio;
    size_t size = kHeaderPins * sizeof(HeaderPin);
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kHeaderGPIOService));
    if (!service || IOServiceOpen(service, mach_task_self(), 0, &gpio)) return false;
    IOObjectRelease(service);
    kern_return_t result = IOConnectCallMethod(gpio, kGPIOLook, NULL, 0, NULL, 0, NULL, NULL, pins, &size);
    IOServiceClose(gpio);
    return result == kIOReturnSuccess && size == kHeaderPins * sizeof(HeaderPin);
}

static uint32_t held(void) {
    HeaderPin pins[kHeaderPins];
    uint32_t mask = 0;
    if (!look(pins)) return ~0u;
    for (uint32_t i = 0; i < kHeaderPins; i++) mask |= pins[i].holder == kPinBus && !strcmp(pins[i].name, the_bus->name) ? 1u << i : 0;
    return mask;
}

static uint32_t mains(void) { return 1u << the_bus->clock | 1u << the_bus->out | 1u << the_bus->in; }
static uint32_t select_pin(int number) { return 1u << the_bus->selects[number]; }

static bool has_pins(uint32_t want) {
    uint32_t has = held();
    if (has != want) printf("       the bus has the pins %07x and not %07x\n", has, want);
    return has == want;
}

/// The clock's pin as the pad reads it: high in the modes 2 and 3
static bool clock_rests(uint64_t mode) {
    HeaderPin pins[kHeaderPins];
    bool can = look(pins), right = can && pins[the_bus->clock].level == (mode > 1);
    if (can && !right) printf("       mode %llu, and the clock rests %s\n", mode, mode > 1 ? "low" : "high");
    return right;
}

static bool soon_free(void) {
    for (int i = 0; i < 100 && held(); i++) usleep(20000);
    return has_pins(0);
}

static HeaderPin first[kHeaderPins];
static bool as_before(void) {
    HeaderPin pins[kHeaderPins];
    if (!soon_free() || !look(pins)) return false;
    for (uint32_t i = 0; i < kHeaderPins; i++) {
        if (!((mains() | select_pin(0) | select_pin(1) | select_pin((int)the_bus->count - 1)) & 1u << i)) continue;
        pins[i].level = first[i].level;                     // nothing may be connected
        if (memcmp(&pins[i], &first[i], sizeof(HeaderPin))) {
            printf("       pin %u is not what it was\n", i);
            return false;
        }
    }
    return true;
}

/// On a Pi, before the bus drives its pins: whether that harms anybody. Only the two data pins may be joined, and have to be for `wire`
static bool may_drive(void) {
    io_connect_t gpio = 0;
    uint32_t joined[kHeaderPins], outputs = 1u << the_bus->clock | 1u << the_bus->out;
    for (uint32_t i = 0; i < the_bus->count; i++) outputs |= select_pin((int)i);
    const uint64_t pins = outputs | 1u << the_bus->in;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kHeaderGPIOService));
    if (IOServiceOpen(service, mach_task_self(), 0, &gpio)) return false;
    IOObjectRelease(service);
    bool right = !IOConnectCallMethod(gpio, kGPIOClaim, &pins, 1, NULL, 0, NULL, NULL, NULL, NULL);
    if (right) {
        right = (wires_look(gpio, (uint32_t)pins, joined) & outputs) == outputs;
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) right = right && (!(outputs & 1u << pin) || !(joined[pin] & outputs));
        right = right && joined[the_bus->in] == (wired ? 1u << the_bus->out : 0);
    }
    IOServiceClose(gpio);
    return right;
}

// MARK: the devices in QEMU, which tell over I2C what they heard

typedef struct { uint32_t bytes, hash, selects, mode, divider, pauses, longest; } Heard;
static void order(uint8_t what, uint8_t number) { pico_order(what, number); }

static Heard heard(uint8_t device) {
    Heard in = { 0 };
    order(1, (uint8_t)(4 * (the_bus - buses) + device));
    pico_read(96, &in, sizeof(in));
    return in;
}

static bool hears(uint8_t device, const uint8_t *bytes, size_t size, uint32_t selects, uint32_t mode) {
    Heard was = heard(device);
    bool right = was.bytes == size && was.hash == hash(bytes, size) && was.selects == selects && was.mode == mode;
    if (!right) printf("       device %u heard %u bytes (%08x), was selected %u times, mode %u\n", device, was.bytes, was.hash, was.selects, was.mode);
    return right;
}

// MARK: the parts

static void calls(void) {
    io_connect_t bus = 0;
    check(open_bus(the_bus->name, 1, &bus) == kIOReturnUnsupported, "another type is refused");
    bus = opened();
    check(bus && has_pins(0), "it opens, and that takes no pins");
    uint64_t out[2] = { 0 }, real = 0;
    uint32_t count = 2;
    check(!IOConnectCallMethod(bus, kHeaderInterface, NULL, 0, NULL, 0, out, &count, NULL, NULL) && out[0] == kHeaderVersion && out[1] == kSPISelectors, "the interface");
    check(transfer(bus, 1, &(SPIPart){ 1, 0, 0, kSPIWrite }, "x", 1, NULL, 0).result == kIOReturnNotOpen, "no transfer before it is set up");
    check(set_up(bus, the_bus->count, 0, 1000000, 0, NULL) == kIOReturnBadArgument && set_up(bus, 1ull << 32, 0, 1000000, 0, NULL) == kIOReturnBadArgument && set_up(bus, 0, 4, 1000000, 0, NULL) == kIOReturnBadArgument &&
          set_up(bus, 0, 0, 0, 0, NULL) == kIOReturnBadArgument && set_up(bus, 0, 0, 1000000, 8, NULL) == kIOReturnBadArgument && set_up(bus, 0, 1ull << 32, 1000000, 0, NULL) == kIOReturnBadArgument, "kSPISetUp refuses wrong numbers");
    check(set_up(bus, 0, 0, 3000, 0, NULL) == kIOReturnUnsupported && has_pins(0), "and a speed that the chip cannot do; that took no pins");
    static const uint64_t speeds[][2] = { { 1000000, 1000000 }, { 50000000, 50000000 }, { 4000000000, 50000000 }, { 49000000, 33333333 }, { 2400000, 2380952 }, { 4000, 4000 } };
    bool right = true;
    for (size_t i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) right = right && !set_up(bus, 0, 0, speeds[i][0], 0, &real) && real == speeds[i][1];
    check(right, "speeds, rounded down");
    static const uint64_t asked[] = { 49000000, 9000000, 8333333, 7000000, 2400000, 1100000, 123456 };
    for (size_t i = 0; i < sizeof(asked) / sizeof(asked[0]); i++) {
        uint64_t again = 0;
        right = right && !set_up(bus, 0, 0, asked[i], 0, &real) && !set_up(bus, 0, 0, real, 0, &again) && again == real;
    }
    check(right, "the speed that it says, asked for, gives the same again");
    check(has_pins(mains() | select_pin(0)), "it has its three pins and the chip select");
    HeaderPin pins[kHeaderPins];
    check(look(pins) && pins[the_bus->selects[0]].output && pins[the_bus->selects[0]].level && pins[the_bus->selects[0]].function == 5 && pins[the_bus->clock].function == 0 && !pins[the_bus->in].output &&
          pins[the_bus->in].pull == kGPIOPullUp && pins[the_bus->in].holder == kPinBus, "the chip select is a high output, the data-in pin is no output and has a pull-up");
    check(!set_up(bus, 1, 0, 1000000, kSPIOnlyWrites, NULL) && has_pins((mains() | select_pin(1)) & ~(1u << the_bus->in)), "set up anew: another chip select, and no data-in pin");
    check(transfer(bus, 1, &(SPIPart){ 1, 0, 0, kSPIRead }, NULL, 0, &pins, 1).result == kIOReturnBadArgument, "then nothing can be read");
    check(!set_up(bus, NONE, 0, 1000000, kSPIOnlyWrites | kSPINoClock, NULL) && has_pins(1u << the_bus->out), "one pin only, for an LED strip");
    IOServiceClose(bus);
    check(as_before(), "closed: the pins are what they were");

    // Where the clock rests. On a Pi this is the pin itself: it says whether the chip moves the clock before it is switched on
    bus = opened();
    bool rests = true, moves = true;
    for (uint64_t mode = 0; mode < 4; mode++) {
        io_connect_t only = opened();
        rests = rests && !set_up(only, 0, mode, 1000000, 0, NULL) && clock_rests(mode);
        IOServiceClose(only);
    }
    check(rests, "the clock rests as the mode wants it, from the first set-up on");
    static const uint64_t modes[] = { 0, 3, 1, 2, 0, 2, 3, 0 };
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) moves = moves && !set_up(bus, NONE, modes[i], 1000000, 0, NULL) && clock_rests(modes[i]);
    check(moves, "and moves at once with another mode, although nothing is sent");
    io_connect_t next = opened();
    check(!set_up(bus, NONE, 3, 1000000, 0, NULL) && clock_rests(3) && !set_up(next, 0, 0, 1000000, 0, NULL) && clock_rests(3) && !set_up(next, 0, 3, 1000000, 0, NULL), "not while another connection has the bus set up");
    IOServiceClose(bus);
    check(clock_rests(3) && has_pins(mains() | select_pin(0)), "that one closes: the clock stays where it is");
    check(!set_up(next, 0, 0, 1000000, 0, NULL) && clock_rests(0), "and moves again for the one that is left");
    IOServiceClose(next);
    check(as_before(), "the pins are what they were");

    // One connection is one device, and a pin has one owner
    io_connect_t one = opened(), two = opened();
    check(!set_up(one, 0, 0, 1000000, 0, NULL) && set_up(two, 0, 0, 1000000, 0, NULL) == kIOReturnExclusiveAccess && !set_up(two, 1, 3, 1000000, 0, NULL), "a chip select has one connection, and the bus several");
    check(set_up(two, 0, 0, 500000, 0, NULL) == kIOReturnExclusiveAccess && has_pins(mains() | select_pin(0) | select_pin(1)), "what is refused leaves all as it was");
    IOServiceClose(one);
    check(!set_up(two, 0, 0, 500000, 0, NULL) && has_pins(mains() | select_pin(0)), "closed: then the other one gets it");
    IOServiceClose(two);
    check(as_before(), "the pins are what they were");
    io_connect_t gpio = 0;
    uint64_t pin = 1u << the_bus->in;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kHeaderGPIOService));
    check(!IOServiceOpen(service, mach_task_self(), 0, &gpio) && !IOConnectCallMethod(gpio, kGPIOClaim, &pin, 1, NULL, 0, NULL, NULL, NULL, NULL), "the data-in pin is claimed as GPIO");
    IOObjectRelease(service);
    bus = opened();
    check(set_up(bus, 0, 0, 1000000, 0, NULL) == kIOReturnExclusiveAccess && has_pins(0), "the bus is refused, also to this process, and takes nothing");
    check(!set_up(bus, 0, 0, 1000000, kSPIOnlyWrites, NULL), "without that pin it is not");
    IOServiceClose(gpio);
    check(!set_up(bus, 0, 0, 1000000, 0, NULL) && has_pins(mains() | select_pin(0)), "and once it is let go it has all");
    IOServiceClose(bus);
    check(as_before(), "the pins are what they were");
}

static void transfers(void) {
    static uint8_t in[kSPIBytes], out[kSPIBytes];
    io_connect_t bus = opened();
    for (uint32_t mode = 0; mode < 4; mode++) {
        bool right = !set_up(bus, 0, mode, 1000000, 0, NULL);
        for (uint32_t size = 1; size < 700 && right; size = size * 2 + 1) {
            fill(out, size, size + mode);
            if (!alone) order(2, 0);
            right = ended(both(bus, out, in, size), size) && answers(in, out, size) && (alone || hears(0, out, size, 1, mode));
        }
        char text[64];
        snprintf(text, sizeof(text), "mode %u, 1 to 511 bytes, both ways", mode);
        check(right, text);
    }
    static const uint32_t speeds[] = { 100000, 400000, 1000000, 2400000, 5000000, 8000000, 10000000, 20000000, 33333333, 50000000 };
    fill(out, sizeof(out), 1);
    for (size_t i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) {
        uint32_t size = speeds[i] < 1000000 ? 4099 : kSPIBytes;
        uint64_t real = 0;
        set_up(bus, 0, 0, speeds[i], 0, &real);
        Said said = both(bus, out, in, size);
        char text[96];
        snprintf(text, sizeof(text), "%u bytes both ways at %u", size, speeds[i]);
        check(ended(said, size) && answers(in, out, size), text);
        printf("       %.1f ms, the wire needs %.1f; the clock stood still %llu times\n", said.time, real ? size * 8e3 / (double)real : 0, said.gaps);
    }
    if (!alone) {
        order(2, 0);
        fill(out, sizeof(out), 2);
        set_up(bus, 1, 0, 8000000, kSPIOnlyWrites, NULL);
        check(ended(transfer(bus, 1, &(SPIPart){ kSPIBytes, 0, 0, kSPIWrite }, out, kSPIBytes, NULL, 0), kSPIBytes) && hears(1, out, kSPIBytes, 1, 0) && hears(0, NULL, 0, 0, 0), "65536 bytes to the second device, and the first hears nothing");
    }
    // A command and its answer, as most chips have it, with pauses, another speed and the chip select up in between
    set_up(bus, 0, 0, 1000000, 0, NULL);
    if (!alone) order(2, 0);
    fill(out, 64, 3);
    memset(in, 0, 64);
    SPIPart parts[] = { { 3, 0, 0, kSPIWrite }, { 20, 0, 0, kSPIRead }, { 1, 0, 0, kSPIWrite | kSPIDeselectAfter }, { 5, 4000000, 2000, BOTH }, { 0, 0, 3000, 0 }, { 2, 0, 0, 0 } };
    Said said = transfer(bus, 6, parts, out, 9, in, 25);
    const uint8_t wire[31] = { out[0], out[1], out[2], [23] = out[3], out[4], out[5], out[6], out[7], out[8] };
    bool right = ended(said, 31) && said.time >= 5;
    for (int i = 0; i < 20; i++) right = right && in[i] == answer(wire, (size_t)i + 3);
    for (int i = 0; i < 5; i++) right = right && in[20 + i] == answer(wire + 24, (size_t)i);
    check(right && (alone || hears(0, wire, 31, 2, 0)), "six parts: write, read, up and down, another speed, two pauses, zeros");
    SPIPart many[kSPIParts];
    for (int i = 0; i < kSPIParts; i++) many[i] = (SPIPart){ 3, i % 2 ? 0 : 10000000, 0, BOTH | (i % 4 == 3 ? kSPIDeselectAfter : 0) };
    fill(out, 3 * kSPIParts, 4);
    if (!alone) order(2, 0);
    right = ended(transfer(bus, kSPIParts, many, out, 3 * kSPIParts, in, 3 * kSPIParts), 3 * kSPIParts);
    for (size_t i = 0; i < 3 * kSPIParts && right; i++) right = in[i] == answer(out + i / 12 * 12, i % 12);
    check(right && (alone || hears(0, out, 3 * kSPIParts, kSPIParts / 4, 0)), "128 parts in one transfer");
    // An LED strip: nobody is selected
    set_up(bus, NONE, 0, 2400000, kSPIOnlyWrites | kSPINoClock, NULL);
    if (!alone) order(2, 0);
    fill(out, 9000, 5);
    said = transfer(bus, 1, &(SPIPart){ 9000, 0, 0, kSPIWrite }, out, 9000, NULL, 0);
    check(ended(said, 9000) && (alone || hears(3, out, 9000, 0, 0)), "9000 bytes at 2.4 MHz out of one pin, as for 1000 LEDs");
    printf("       %.2f ms, the wire needs %.2f; the clock stood still %llu times\n", said.time, 9000 * 8e3 / 2380952, said.gaps);
    if (the_bus->count == 3 && !alone) {
        check(!set_up(bus, 2, 2, 1000000, kSPISelectHigh, NULL), "a device that a high level selects");
        order(2, 0);
        check(ended(both(bus, out, in, 100), 100) && answers(in, out, 100) && hears(2, out, 100, 1, 2), "100 bytes both ways");
    }
    IOServiceClose(bus);
    check(as_before(), "closed: the pins are what they were");
}

// The Pico answers as the devices in QEMU do, but in one mode at a time, which it has to be told
static void pico(void) {
    static uint8_t in[kSPIBytes], out[kSPIBytes];
    static const uint32_t speeds[] = { 100000, 1000000, 2400000, 5000000, 8333333 }, sizes[] = { 1, 2, 3, 4, 5, 63, 64, 65, 257, 4099 };
    io_connect_t bus = opened();
    const bool played = pico_is_played();
    order(5, 50);                                           // a rest is more than 5 us
    for (uint32_t mode = 0; mode < 4; mode++) {
        bool sound = true, told = true;
        uint64_t last = 1;
        char line[96];
        order(7, 0);
        sound = !set_up(bus, 0, mode, 1000000, 0, NULL);    // the clock rests as this mode has it before the Pico listens
        check(sound && clock_rests(mode), "the clock rests as the mode wants it before anything is sent");
        order(6, (uint8_t)mode);
        order(7, 1);
        for (size_t s = 0; s < sizeof(speeds) / sizeof(speeds[0]) && sound && told; s++) {
            uint64_t real = 0;
            sound = !set_up(bus, 0, mode, speeds[s], 0, &real);
            last = real;
            for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]) && sound && told; i++) {
                order(2, 0);
                fill(out, sizes[i], (unsigned)(100 * mode + 10 * s + i));
                sound = ended(both(bus, out, in, sizes[i]), sizes[i]) && answers(in, out, sizes[i]);
                told = hears(0, out, sizes[i], 1, mode);
            }
            if (!sound || !told) printf("       at %llu Hz\n", real);
        }
        snprintf(line, sizeof(line), "mode %u, up to 8.33 MHz: every byte came back right", mode);
        check(sound, line);
        check(told, "and the Pico heard the same bytes, under one chip select each time");
        order(2, 0);
        fill(out, kSPIBytes, mode);
        double began = now();
        Said said = both(bus, out, in, kSPIBytes);
        double took = now() - began;
        check(ended(said, kSPIBytes) && answers(in, out, kSPIBytes) && hears(0, out, kSPIBytes, 1, mode), "65536 bytes at 8.33 MHz");
        Heard was = heard(0);
        printf("       %.1f ms, the wire needs %.1f; the driver says %llu gaps, the Pico %u rests over 5 us, the longest %u us\n", took, 8e3 * kSPIBytes / (double)last, said.gaps, was.pauses, was.longest);
        order(2, 0);
        const SPIPart parts[2] = { { .length = 100, .pause = 300, .flags = BOTH }, { .length = 100, .flags = BOTH } };
        said = transfer(bus, 2, parts, out, 200, in, 200);
        was = heard(0);
        check(ended(said, 200) && answers(in, out, 200) && was.selects == 1 && was.pauses >= 1 && was.longest >= 300 && was.longest < (played ? 20000 : 2000), "a pause of 300 us between two parts, as the Pico measures it");
        printf("       %u rests, the longest %u us\n", was.pauses, was.longest);
    }
    order(7, 0);
    IOServiceClose(bus);
    check(as_before(), "closed: the pins are what they were");
}

static void wrong_lists(void) {
    static uint8_t in[kSPIBytes + 64], out[kSPIParts * sizeof(SPIPart) + kSPIBytes + 64];
    io_connect_t bus = opened();
    check(!set_up(bus, 0, 0, 10000000, 0, NULL), "set up for wrong lists");
#define REFUSED(...) (transfer(bus, __VA_ARGS__).result == kIOReturnBadArgument)
    check(REFUSED(0, NULL, NULL, 0, NULL, 0) && REFUSED(1, &(SPIPart){ 2, 0, 0, kSPIWrite }, out, 1, NULL, 0) && REFUSED(1, &(SPIPart){ 1, 0, 0, kSPIWrite }, out, 2, NULL, 0), "no part, and sizes that do not match");
    check(REFUSED(1, &(SPIPart){ 4, 0, 0, kSPIRead }, NULL, 0, in, 3) && REFUSED(1, &(SPIPart){ 4, 0, 0, kSPIRead }, NULL, 0, in, 5) && REFUSED(1, &(SPIPart){ 1, 0, 0, 8 }, NULL, 0, NULL, 0), "room that does not match, and a flag that does not exist");
    check(REFUSED(2, ((SPIPart[]){ { kSPIBytes, 0, 0, kSPIRead }, { 1, 0, 0, 0 } }), NULL, 0, in, kSPIBytes) && REFUSED(2, ((SPIPart[]){ { ~0u, 0, 0, 0 }, { 2, 0, 0, 0 } }), NULL, 0, NULL, 0), "more than 65536 bytes");
    check(REFUSED(1, &(SPIPart){ 0, 0, 10000001, 0 }, NULL, 0, NULL, 0) && REFUSED(1, &(SPIPart){ kSPIBytes, 4000, 0, 0 }, NULL, 0, NULL, 0) && REFUSED(1, &(SPIPart){ 1, 3000, 0, 0 }, NULL, 0, NULL, 0), "longer than ten seconds, and a speed that cannot be");
    unsigned taken = 0;
    srandom(1);
    for (int i = 0; i < 20000; i++) {
        SPIPart parts[4];
        uint64_t numbers[5] = { (uint64_t)random() % 5, (uint64_t)random() % 5, (uint64_t)random(), (uint64_t)random() % 9, 0 }, back[4];
        size_t head = 0, writes = 0, reads = 0;
        for (uint64_t k = 0; k < numbers[0] && k < 4; k++) {
            parts[k] = (SPIPart){ (uint32_t)random() % (random() % 50 ? 100 : 70000), random() % 3 ? 0 : (uint32_t)random() % 60000000, random() % 9 ? 0 : (uint32_t)random() % 300, (uint32_t)random() % 9 };
            writes += parts[k].flags & kSPIWrite ? parts[k].length : 0;
            reads += parts[k].flags & kSPIRead ? parts[k].length : 0;
            head += sizeof(SPIPart);
        }
        memcpy(out, parts, head);
        uint32_t selector = (uint32_t)random() % 5, backs = random() % 8 ? (selector == kHeaderInterface ? 2 : selector == kSPISetUp ? 1 : 3) : (uint32_t)random() % 5;
        size_t size = random() % 8 ? head + writes : (size_t)random() % sizeof(out), room = random() % 8 ? reads : (size_t)random() % sizeof(in);
        size = size > sizeof(out) ? sizeof(out) : size, room = room > sizeof(in) ? sizeof(in) : room;
        taken += IOConnectCallMethod(bus, selector, numbers, random() % 8 ? (selector == kSPISetUp ? 4 : selector == kSPITransfer) : (uint32_t)random() % 5, out, size, back, &backs, in, &room) == kIOReturnSuccess;
    }
    printf("       20000 calls at random, %u of them taken\n", taken);
    check(taken > 1000, "enough of them were right to reach the bus");
    fill(out, 1000, 6);
    if (!alone) order(2, 0);
    check(!set_up(bus, 0, 0, 1000000, 0, NULL) && ended(both(bus, out, in, 1000), 1000) && answers(in, out, 1000), "after 20000 calls at random the bus works");
    IOServiceClose(bus);
    check(as_before(), "closed: the pins are what they were");
}

typedef struct { io_connect_t bus; SPIPart part; Said said; pthread_t thread; } Later;

static void *run_later(void *argument) {
    Later *later = argument;
    later->said = transfer(later->bus, 1, &later->part, NULL, 0, NULL, 0);
    return NULL;
}

static void begin(Later *later) {
    pthread_create(&later->thread, NULL, run_later, later);
    usleep(150000);
}

static void closing(void) {
    uint8_t in[100], out[100];
    HeaderPin pins[kHeaderPins];
    for (int kind = 0; kind < 2; kind++) {
        static const char *const kinds[] = { "a slow one", "a long pause" };
        printf("       %s:\n", kinds[kind]);
        io_connect_t bus = opened(), second = opened(), third = 0;
        check(!set_up(bus, 0, 0, 100000, 0, NULL) && !set_up(second, 1, 0, 1000000, 0, NULL), "two connections");
        Later runs = { .bus = bus, .part = kind == 0 ? (SPIPart){ kSPIBytes, 0, 0, 0 } : (SPIPart){ 1, 0, 9000000, 0 } }, waits = { .bus = second, .part = { 1, 0, 0, 0 } };
        begin(&runs);
        begin(&waits);
        check(look(pins) && !pins[the_bus->selects[0]].level && pins[the_bus->selects[1]].level, "the chip select of the one is low, the other's high");
        double start = now();
        check((third = opened()) && !set_up(third, NONE, 0, 50000, 0, NULL) && !IOServiceClose(third) && now() - start < 200, "opening, setting up and closing do not wait for somebody else's transfer");
        start = now();
        IOServiceClose(second);
        pthread_join(waits.thread, NULL);
        check(waits.said.result == kIOReturnAborted && now() - start < 300, "a close ends the call that waits in line");
        start = now();
        IOServiceClose(bus);
        double closed = now() - start;
        pthread_join(runs.thread, NULL);
        printf("       closed after %.1f ms, the call back after %.1f ms: %x\n", closed, now() - start, runs.said.result);
        check(runs.said.result == kIOReturnAborted && now() - start < 300 && as_before(), "a close ends the transfer that runs, and then the pins go back");
    }
    io_connect_t bus = opened();
    fill(out, 100, 7);
    check(!set_up(bus, 0, 0, 1000000, 0, NULL) && ended(both(bus, out, in, 100), 100) && answers(in, out, 100), "the next one finds a bus that works");
    // Setting up waits for the connection's own transfer
    Later own = { .bus = bus, .part = { 1, 0, 700000, 0 } };
    begin(&own);
    double start = now();
    check(!set_up(bus, 0, 0, 2000000, 0, NULL) && now() - start > 300, "setting up waits for the transfer of its own connection");
    pthread_join(own.thread, NULL);
    check(ended(own.said, 1), "which comes to its end");
    IOServiceClose(bus);
    check(as_before(), "closed: the pins are what they were");
}

static void killed(const char *program) {
    for (int i = 0; i < 5; i++) {
        pid_t child = fork();
        if (child == 0) {
            execl(program, program, "hold", the_bus->name, NULL);
            _exit(1);
        }
        bool has = false;
        for (int k = 0; k < 200 && !has; k++) {
            usleep(20000);
            has = held() == (mains() | select_pin(0));
        }
        usleep(200000 + 50000 * (useconds_t)i);
        kill(child, SIGKILL);
        int status = 0;
        double start = now();
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) { }
        check(has && WIFSIGNALED(status) && now() - start < 1000 && as_before(), "a program killed in the middle of a transfer: it ends, and the pins go back");
    }
}

static void rights(void) {
    pid_t child = fork();
    if (child == 0) {
        io_connect_t bus = 0;
        if (setgid((gid_t)-2) || setuid((uid_t)-2)) _exit(9);
        _exit(open_bus(the_bus->name, 0, &bus) == kIOReturnNotPrivileged ? 0 : 1);
    }
    int status = 0;
    waitpid(child, &status, 0);
    check(status == 0, "a user who is not at the screen may not open the bus");
}

static atomic_uint transfers_done, transfers_wrong, times_opened, times_taken;
static atomic_bool stress_over;

static void *stress(void *argument) {
    unsigned seed = (unsigned)(uintptr_t)argument;
    static const uint32_t speeds[] = { 1000000, 4000000, 10000000, 50000000 };
    while (!atomic_load(&stress_over)) {
        io_connect_t bus = opened();
        uint32_t select = (uint32_t)rand_r(&seed) % the_bus->count;
        kern_return_t result = set_up(bus, select, (uint64_t)rand_r(&seed) % 4, speeds[rand_r(&seed) % 4], the_bus->count == 3 && select == 2 ? kSPISelectHigh : 0, NULL);
        atomic_fetch_add(result ? &times_taken : &times_opened, 1);
        if (result && result != kIOReturnExclusiveAccess) {
            printf("       stress: not set up: %x\n", result);
            atomic_fetch_add(&transfers_wrong, 1);
        }
        for (int i = result ? -1 : rand_r(&seed) % 20; i >= 0; i--) {
            uint8_t in[300], out[300];
            uint32_t size = 1 + (uint32_t)rand_r(&seed) % sizeof(in);
            fill(out, size, (unsigned)rand_r(&seed));
            Said said = both(bus, out, in, size);
            if (!ended(said, size) || !answers(in, out, size)) atomic_fetch_add(&transfers_wrong, 1);
            atomic_fetch_add(&transfers_done, 1);
        }
        IOServiceClose(bus);
    }
    return NULL;
}

static void many_at_once(void) {
    pthread_t threads[8];
    for (uintptr_t i = 0; i < 8; i++) pthread_create(&threads[i], NULL, stress, (void *)(i + 1));
    sleep(60);
    atomic_store(&stress_over, true);
    for (int i = 0; i < 8; i++) pthread_join(threads[i], NULL);
    printf("       eight threads for a minute: %u transfers, %u times set up, %u times somebody had the device, %u wrong\n", transfers_done, times_opened, times_taken, transfers_wrong);
    check(transfers_done > 200 && times_taken && !transfers_wrong, "eight threads at once, opening and closing");
    check(as_before(), "afterwards the pins are what they were");
}

// Keeps a processor busy, so that time passes for the model of the hardware
static void *spin(void *stop) {
    while (!atomic_load((atomic_bool *)stop)) { }
    return NULL;
}

int main(int count, char **arguments) {
    const char *what = count > 1 ? arguments[1] : "", *name = count > 2 && strcmp(what, "away") ? arguments[2] : !strcmp(what, "free") ? "SPI0" : "SPI1";
    bool pi = !strcmp(what, "bus") || !strcmp(what, "wire");
    the_bus = !strcmp(name, "SPI0") ? &buses[1] : &buses[0];
    if (strcmp(name, the_bus->name) || (*what && !pi && strcmp(what, "free") && strcmp(what, "hold") && strcmp(what, "pico") && strcmp(what, "away")) || (pi && count < 3)) {
        printf("spi-test [free | hold | bus <name> | wire <name> | pico]\n");
        return 2;
    }
    if (!strcmp(what, "away")) return !(pico_open() && pico_order(9, count > 2 && *arguments[2] == '1'));
    if (!strcmp(what, "hold")) {
        io_connect_t bus = opened();
        if (!bus || set_up(bus, 0, 0, 100000, 0, NULL)) return 1;
        while (true) transfer(bus, 1, &(SPIPart){ kSPIBytes, 0, 0, 0 }, NULL, 0, NULL, 0);
    }
    if (!strcmp(what, "pico")) {
        check(pico_open() && look(first), "I2C1 opens, over which the Pico takes orders");
        check(pico_state() == PICO_OFF, "it answers, and says that it is off at SPI's wires");
        if (!bad) check(may_drive(), "no two of the bus's outputs are joined, and nothing holds any of them");
        if (!bad) {
            pico();
            check(pico_state() == PICO_OFF, "the Pico is off again");
        }
        IOServiceClose(pico_bus);
        printf("spi-test: %d ok, %d failed\n", good, bad);
        return bad != 0;
    }
    static atomic_bool over;
    pthread_t spinner;
    char why[128] = "";
    if (!pi) {
        pthread_create(&spinner, NULL, spin, &over);
        check(pico_open(), "I2C1 opens, over which the devices tell what they heard");
        io_connect_t none = 0;
        bool back = held_back("SPI0", why, sizeof(why)), refused = open_bus("SPI0", 0, &none) == kIOReturnExclusiveAccess;
        if (*what) check(!back, "SPI0 is not held back, as there is no flash");
        else check(back && refused && !strcmp(why, "NVRAM flash, which does not answer"), "SPI0 is held back for the flash, which QEMU does not have, and says so");
    }
    check(!held_back(the_bus->name, why, sizeof(why)) && look(first), "the bus is offered");
    if (*why) printf("       held back: %s\n", why);
    wired = !strcmp(what, "wire");
    empty = !strcmp(what, "bus");
    alone = wired || empty;
    if (pi) check(may_drive(), "no two of the bus's outputs are joined, and nothing else holds them");
    if (bad) {
        printf("spi-test: %d ok, %d failed\n", good, bad);
        return 1;
    }
    calls();
    transfers();
    wrong_lists();
    closing();
    killed(arguments[0]);
    rights();
    many_at_once();
    if (!pi) {
        order(1, (uint8_t)(4 * (the_bus - buses)));
        order(4, *what ? 2 : 1);
        IOServiceClose(pico_bus);
        atomic_store(&over, true);
        pthread_join(spinner, NULL);
    }
    printf("spi-test: %d ok, %d failed\n", good, bad);
    return bad != 0;
}
