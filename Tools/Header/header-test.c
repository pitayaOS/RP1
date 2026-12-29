// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  header-test.c: calls RP1Header as an app does, in macOS in QEMU, where i2c-plugin.cpp plays I2C1 and the devices on it. As root.
//
//  header-test             everything
//  header-test flash <name> only looks whether pins 8 to 11 are that driver's
//  header-test hold        opens I2C1, begins a transfer that takes minutes, and waits to be killed
//
#include <errno.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../RP1Header/HeaderCalls.h"

enum { PLAIN = 0x50, REFUSES = 0x51, SLOW = 0x52, COUNTED = 0x53, ORDERS = 0x54, NOBODY = 0x33 };
enum { PINS = 1 << 2 | 1 << 3 };

static int good, bad;

static void check(bool right, const char *what) {
    *(right ? &good : &bad) += 1;
    printf("%s %s\n", right ? "ok    " : "FAILED", what);
    fflush(stdout);
}

static double now(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;       // ms
}

static io_service_t find(const char *class) {
    return IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(class));
}

static kern_return_t open_service(const char *class, uint32_t type, io_connect_t *connection) {
    io_service_t service = find(class);
    if (!service) return kIOReturnNotFound;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), type, connection);
    IOObjectRelease(service);
    return result;
}

static kern_return_t set_up(io_connect_t bus, uint64_t speed, uint64_t limit, uint64_t *real) {
    uint64_t in[2] = { speed, limit }, out = 0;
    uint32_t count = 1;
    kern_return_t result = IOConnectCallMethod(bus, kI2CSetUp, in, 2, NULL, 0, &out, &count, NULL, NULL);
    if (real) *real = out;
    return result;
}

typedef struct { kern_return_t result; uint64_t outcome, message, bytes; double time; } Said;

static Said transfer(io_connect_t bus, uint32_t address, uint32_t count, const I2CMessage *messages, const void *bytes, size_t size, void *in, size_t room) {
    static _Thread_local uint8_t out[kI2CMessages * sizeof(I2CMessage) + kI2CBytes + 64];
    memcpy(out, messages, count * sizeof(*messages));
    if (size) memcpy(out + count * sizeof(*messages), bytes, size);
    uint64_t scalars[2] = { address, count }, said[3] = { 99, 99, 99 };
    uint32_t saids = 3;
    size_t got = room;
    double start = now();
    kern_return_t result = IOConnectCallMethod(bus, kI2CTransfer, scalars, 2, out, count * sizeof(*messages) + size, said, &saids, in, &got);
    return (Said){ result, said[0], said[1], said[2], now() - start };
}

static bool ended(Said said, uint64_t outcome, uint64_t message, uint64_t bytes) {
    bool right = said.result == kIOReturnSuccess && said.outcome == outcome && said.message == message && said.bytes == bytes;
    if (!right) printf("       result %x, outcome %llu in message %llu after %llu bytes, %.0f ms\n", said.result, said.outcome, said.message, said.bytes, said.time);
    return right;
}

static Said write_bytes(io_connect_t bus, uint32_t address, const void *bytes, uint16_t size) {
    return transfer(bus, address, 1, &(I2CMessage){ size, 0 }, bytes, size, NULL, 0);
}

static Said read_at(io_connect_t bus, uint32_t address, uint8_t place, void *in, uint16_t size) {
    return transfer(bus, address, 2, (I2CMessage[]){ { 1, 0 }, { size, kI2CRead } }, &place, 1, in, size);
}

static bool order(io_connect_t bus, uint8_t what, uint8_t number) {
    bool right = ended(write_bytes(bus, ORDERS, (uint8_t[]){ what, number }, 2), kTransferDone, 0, 2);
    usleep(20000);
    return right;
}

static bool look(HeaderPin *pins) {
    io_connect_t gpio;
    size_t size = kHeaderPins * sizeof(HeaderPin);
    if (open_service(kHeaderGPIOService, 0, &gpio)) return false;
    kern_return_t result = IOConnectCallMethod(gpio, kGPIOLook, NULL, 0, NULL, 0, NULL, NULL, pins, &size);
    IOServiceClose(gpio);
    return result == kIOReturnSuccess && size == kHeaderPins * sizeof(HeaderPin);
}

static bool bus_has_pins(void) {
    HeaderPin pins[kHeaderPins];
    return look(pins) && pins[2].holder == kPinBus && pins[3].holder == kPinBus && pins[2].function == 3 && !strcmp(pins[3].name, "I2C1") && pins[2].pull == kGPIOPullUp;
}

static bool bus_gave_back(void) {
    HeaderPin pins[kHeaderPins];
    return look(pins) && pins[2].holder == kPinFree && pins[3].holder == kPinFree && pins[2].function == 31 && pins[3].blind && !pins[2].name[0];
}

static bool soon(bool (*what)(void)) {
    for (int i = 0; i < 100; i++) {
        if (what()) return true;
        usleep(20000);
    }
    return false;
}

// Keeps a processor busy, so that time passes for the model of the hardware
static void *spin(void *stop) {
    while (!atomic_load((atomic_bool *)stop)) { }
    return NULL;
}

typedef struct { io_connect_t bus; uint32_t address; uint16_t size; Said said; pthread_t thread; } Later;

static void *run_later(void *argument) {
    Later *later = argument;
    uint8_t in[256];
    later->said = read_at(later->bus, later->address, 0, in, later->size);
    return NULL;
}

static void begin(Later *later) {
    pthread_create(&later->thread, NULL, run_later, later);
    usleep(150000);
}

// MARK: the parts

static void pins_of_the_flash(const char *driver) {
    HeaderPin pins[kHeaderPins];
    bool flash = look(pins);
    for (int i = 0; i < kHeaderPins && flash; i++) flash = (i >= 8 && i < 12) == (pins[i].holder == kPinDriver && !strcmp(pins[i].name, driver));
    check(flash, "pins 8 to 11 are the flash's, and no others");
}

static void pins_and_calls(void) {
    HeaderPin pins[kHeaderPins];
    check(look(pins), "kGPIOLook");
    pins_of_the_flash("NVRAM flash");
    bool console = pins[14].holder == kPinConsole && pins[15].holder == kPinConsole && !strcmp(pins[14].name, "console");
    check(console, "pins 14 and 15 are the console's");
    check(pins[14].pull == kGPIOPullDown && pins[15].pull == kGPIOPullUp, "its input has a pull-up now, and nothing else has changed there");
    check(pins[2].holder == kPinFree && pins[27].holder == kPinFree && pins[2].blind && pins[2].pull == kGPIOPullUp && pins[20].pull == kGPIOPullDown, "the others are free, as after a start");
    io_connect_t gpio = 0, bus = 0;
    check(open_service(kHeaderGPIOService, 1, &gpio) == kIOReturnUnsupported, "another type is refused");
    check(open_service(kHeaderGPIOService, 0, &gpio) == kIOReturnSuccess, "RP1GPIO opens");
    uint64_t out[4] = { 0 };
    uint32_t count = 2;
    check(!IOConnectCallMethod(gpio, kHeaderInterface, NULL, 0, NULL, 0, out, &count, NULL, NULL) && out[0] == kHeaderVersion, "RP1GPIO's interface");
    count = 1;
    out[0] = ~0ull;
    check(!IOConnectCallMethod(gpio, kGPIORead, NULL, 0, NULL, 0, out, &count, NULL, NULL) && !(out[0] >> kHeaderPins), "kGPIORead");
    size_t size = 27 * sizeof(HeaderPin);
    check(IOConnectCallMethod(gpio, kGPIOLook, NULL, 0, NULL, 0, NULL, NULL, pins, &size) == kIOReturnBadArgument, "kGPIOLook with too little room");
    IOServiceClose(gpio);

    check(open_service(kHeaderI2CService, 1, &bus) == kIOReturnUnsupported, "I2C: another type is refused");
    check(bus_gave_back(), "that took no pins");
    check(open_service(kHeaderI2CService, 0, &bus) == kIOReturnSuccess, "I2C1 opens");
    check(bus_has_pins(), "it has its pins");
    count = 2;
    check(!IOConnectCallMethod(bus, kHeaderInterface, NULL, 0, NULL, 0, out, &count, NULL, NULL) && out[0] == kHeaderVersion && out[1] == kI2CSelectors, "I2C1's interface");
    uint64_t speed = 0;
    check(set_up(bus, 0, 0, NULL) == kIOReturnBadArgument && set_up(bus, 1000001, 0, NULL) == kIOReturnBadArgument && set_up(bus, 1ull << 32 | 100000, 0, NULL) == kIOReturnBadArgument &&
          set_up(bus, 100000, 1001, NULL) == kIOReturnBadArgument && set_up(bus, 100000, 1ull << 32, NULL) == kIOReturnBadArgument, "kI2CSetUp refuses wrong numbers");
    check(set_up(bus, 5000, 0, NULL) == kIOReturnUnsupported, "and a speed that the chip cannot do");
    check(!set_up(bus, 400000, 0, &speed) && speed > 390000 && speed <= 400000, "400 kHz");
    check(!set_up(bus, 1000000, 0, &speed) && speed > 980000 && speed <= 1000000, "1 MHz");
    IOServiceClose(bus);
    check(soon(bus_gave_back), "closed: the pins are what they were");
}

static void transfers(void) {
    io_connect_t bus = 0;
    static uint8_t in[kI2CBytes], out[kI2CBytes];
    check(!open_service(kHeaderI2CService, 0, &bus) && !set_up(bus, 100000, 1000, NULL), "opened again, 100 kHz");
    check(ended(read_at(bus, PLAIN, 0x10, in, 1), kTransferDone, 1, 1) && in[0] == 0x10, "a byte after a repeated start");
    check(ended(read_at(bus, PLAIN, 0x20, in, 3), kTransferDone, 1, 3) && in[0] == 0x20 && in[2] == 0x22, "three bytes");
    check(ended(write_bytes(bus, PLAIN, "\x40\xaa\xbb", 3), kTransferDone, 0, 3) && ended(read_at(bus, PLAIN, 0x3f, in, 4), kTransferDone, 1, 4) && !memcmp(in, "\x3f\xaa\xbb\x42", 4), "written and read back");
    check(ended(transfer(bus, PLAIN, 1, &(I2CMessage){ 1, kI2CRead }, NULL, 0, in, 1), kTransferDone, 0, 1) && in[0] == 0x43, "a plain read goes on where the last one ended");
    check(!set_up(bus, 1000000, 1000, NULL) && ended(read_at(bus, PLAIN, 0x80, in, 128), kTransferDone, 1, 128) && in[0] == 0x80 && in[127] == 0xff, "128 bytes at 1 MHz");
    // The driver's limit for this one is 1.15 s. On a Mac with nothing else to do it takes a quarter of that, at a load of 100 it can be all of it: then once more, and it says so
    Said said = { 0 };
    for (int i = 0; i < 3; i++) {
        memset(in, 0, sizeof(in));
        said = read_at(bus, PLAIN, 0x50, in, kI2CBytes - 1);
        if (said.result || said.outcome != kTransferTimeout || said.time < 1100) break;
        printf("       OUT OF TIME: %llu bytes in %.0f ms\n", said.bytes, said.time);
    }
    bool right = ended(said, kTransferDone, 1, kI2CBytes - 1);
    for (int i = 0; i < kI2CBytes - 1 && right; i++) {
        uint8_t place = (uint8_t)(0x50 + i), want = place == 0x40 ? 0xaa : place == 0x41 ? 0xbb : place;
        right = in[i] == want;
    }
    check(right, "8191 bytes, which come through memory of their own");
    for (int i = 0; i < kI2CBytes; i++) out[i] = (uint8_t)(i * 7 + 3);
    out[0] = 0;
    check(ended(write_bytes(bus, PLAIN, out, 6001), kTransferDone, 0, 6001) && ended(read_at(bus, PLAIN, 0x90, in, 16), kTransferDone, 1, 16), "6001 bytes written");
    // The memory goes round: place p was last written with the byte after the pointer whose number is p, modulo 256
    right = true;
    for (int i = 0; i < 16; i++) {
        int place = 0x90 + i, last = place + (5999 - place) / 256 * 256;
        right = right && in[i] == out[last + 1];
    }
    check(right, "and they are there");
    for (int i = 0; i < 256; i++) out[i + 1] = (uint8_t)i;
    check(ended(write_bytes(bus, PLAIN, out, 257), kTransferDone, 0, 257), "the memory is as before");

    I2CMessage many[kI2CMessages];
    for (int i = 0; i < kI2CMessages; i++) many[i] = i % 2 ? (I2CMessage){ 3, kI2CRead } : (I2CMessage){ 1, 0 };
    for (int i = 0; i < kI2CMessages / 2; i++) out[i] = (uint8_t)(i * 5);
    right = ended(transfer(bus, PLAIN, kI2CMessages, many, out, kI2CMessages / 2, in, 3 * kI2CMessages / 2), kTransferDone, kI2CMessages - 1, 3);
    for (int i = 0; i < 3 * kI2CMessages / 2; i++) right = right && in[i] == i / 3 * 5 + i % 3;
    check(right, "42 messages in one transfer");

    check(!set_up(bus, 10000, 1000, NULL), "10 kHz, so that no byte is in doubt");
    check(ended(write_bytes(bus, NOBODY, "abc", 3), kTransferNoDevice, 0, 0), "nobody at the address");
    check(ended(write_bytes(bus, REFUSES, "abcdef", 6), kTransferNoAnswer, 0, 3), "the fourth byte is refused");
    check(order(bus, 3, 3) && ended(write_bytes(bus, PLAIN, "\x60\x60\x61\x62", 4), kTransferDisturbed, 0, 1), "somebody else drives the line at the second byte");
    check(ended(transfer(bus, COUNTED, 2, (I2CMessage[]){ { 1, 0 }, { 33, kI2CRead | kI2CLengthFromDevice } }, "\x01", 1, in, 33), kTransferDone, 1, 6) && !memcmp(in, "\x05\xa1\xa2\xa3\xa4\xa5\x00", 7),
          "the device says how many bytes follow");
    check(ended(transfer(bus, PLAIN, 1, &(I2CMessage){ 0, 0 }, NULL, 0, NULL, 0), kTransferDone, 0, 0), "the address alone, somebody there");
    check(ended(transfer(bus, NOBODY, 1, &(I2CMessage){ 0, 0 }, NULL, 0, NULL, 0), kTransferNoDevice, 0, 0), "the address alone, nobody there");

    check(!set_up(bus, 100000, 100, NULL), "100 kHz, 100 ms");
    said = read_at(bus, SLOW, 0, in, 4);
    check(said.result == kIOReturnSuccess && (said.outcome == kTransferTimeout || said.outcome == kTransferBusStuck) && said.time > 90, "a device that holds the clock: the time is over");
    usleep(700000);
    check(!set_up(bus, 100000, 1000, NULL) && ended(read_at(bus, PLAIN, 0x10, in, 2), kTransferDone, 1, 2) && in[1] == 0x11, "afterwards the bus works");
    check(order(bus, 1, 5) && ended(read_at(bus, PLAIN, 0x10, in, 2), kTransferDone, 1, 2) && in[1] == 0x11, "a device held the data line, and five clocks freed it");
    check(order(bus, 1, 30) && ended(read_at(bus, PLAIN, 0x10, in, 2), kTransferBusStuck, 0, 0), "one that needs more clocks than a transfer gives");
    for (int i = 0; i < 6; i++) said = read_at(bus, PLAIN, 0x10, in, 2);
    check(ended(said, kTransferDone, 1, 2) && in[1] == 0x11, "the transfers after it free it");
    check(order(bus, 2, 5) && ended(read_at(bus, PLAIN, 0x10, in, 2), kTransferBusStuck, 0, 0), "a device holds the clock line");
    usleep(600000);
    check(ended(read_at(bus, PLAIN, 0x10, in, 2), kTransferDone, 1, 2), "and lets go of it");
    IOServiceClose(bus);
    check(soon(bus_gave_back), "closed: the pins are what they were");
}

static void wrong_lists(void) {
    io_connect_t bus = 0;
    static uint8_t in[kI2CBytes + 64], out[kI2CBytes + 64];
    check(!open_service(kHeaderI2CService, 0, &bus) && !set_up(bus, 1000000, 1000, NULL), "opened for wrong lists");
#define REFUSED(...) (transfer(bus, __VA_ARGS__).result == kIOReturnBadArgument)
    check(REFUSED(0x80, 1, &(I2CMessage){ 1, 0 }, out, 1, NULL, 0), "an address of eight bits");
    check(REFUSED(PLAIN, 0, NULL, NULL, 0, NULL, 0), "no message");
    check(REFUSED(PLAIN, 1, &(I2CMessage){ 2, 0 }, out, 1, NULL, 0) && REFUSED(PLAIN, 1, &(I2CMessage){ 1, 0 }, out, 2, NULL, 0), "sizes that do not match");
    check(REFUSED(PLAIN, 1, &(I2CMessage){ 4, kI2CRead }, NULL, 0, in, 3) && REFUSED(PLAIN, 1, &(I2CMessage){ 4, kI2CRead }, NULL, 0, in, 5), "room that does not match");
    check(REFUSED(PLAIN, 1, &(I2CMessage){ 0, kI2CRead }, NULL, 0, NULL, 0) && REFUSED(PLAIN, 2, ((I2CMessage[]){ { 1, 0 }, { 0, 0 } }), out, 1, NULL, 0), "nothing to read, and an empty message among others");
    check(REFUSED(PLAIN, 1, &(I2CMessage){ 1, 4 }, out, 1, NULL, 0) && REFUSED(PLAIN, 1, &(I2CMessage){ 1, kI2CLengthFromDevice }, out, 1, NULL, 0), "flags that do not exist");
    check(REFUSED(PLAIN, 2, ((I2CMessage[]){ { 8000, 0 }, { 193, kI2CRead } }), out, 8000, in, 193), "one byte more than 8192");
    uint64_t scalars[2] = { PLAIN, 43 }, said[3];
    uint32_t count = 3;
    check(IOConnectCallMethod(bus, kI2CTransfer, scalars, 2, out, 172, said, &count, NULL, NULL) == kIOReturnBadArgument, "43 messages");
    scalars[1] = 1ull << 32 | 1;
    count = 3;
    check(IOConnectCallMethod(bus, kI2CTransfer, scalars, 2, out, 5, said, &count, NULL, NULL) == kIOReturnBadArgument, "a number of messages beyond 32 bits");
    // Whatever comes in: the kernel must live, and the bus work afterwards
    unsigned taken = 0;
    srandom(1);
    for (int i = 0; i < 20000; i++) {
        uint64_t numbers[4] = { (uint64_t)random() % 0x90, (uint64_t)random() % 45, (uint64_t)random(), (uint64_t)random() }, back[4];
        uint32_t backs = (uint32_t)random() % 5;
        size_t size = (size_t)random() % (random() % 4 ? 64 : sizeof(out)), room = (size_t)random() % (random() % 4 ? 32 : sizeof(in));
        for (size_t k = 0; k < size && k < 256; k++) out[k] = random() % 3 ? (uint8_t)(random() % 4) : (uint8_t)random();
        if (numbers[0] == ORDERS || numbers[0] == SLOW) continue;
        taken += IOConnectCallMethod(bus, (uint32_t)random() % 5, numbers, random() % 4 ? 2 : (uint32_t)random() % 5, out, size, back, &backs, in, &room) == kIOReturnSuccess;
    }
    printf("       20000 calls at random, %u of them taken\n", taken);
    check(!set_up(bus, 1000000, 1000, NULL) && ended(write_bytes(bus, PLAIN, "\x10\x10\x11", 3), kTransferDone, 0, 3) && ended(read_at(bus, PLAIN, 0x10, in, 2), kTransferDone, 1, 2) && in[1] == 0x11, "after 20000 calls at random the bus works");
    IOServiceClose(bus);
}

static void closing(void) {
    io_connect_t bus = 0, second = 0, third = 0;
    uint8_t in[8];
    check(!open_service(kHeaderI2CService, 0, &bus) && !set_up(bus, 100000, 1000, NULL) && !open_service(kHeaderI2CService, 0, &second) && !set_up(second, 100000, 1000, NULL), "two connections");
    Later slow = { .bus = bus, .address = SLOW, .size = 8 }, waits = { .bus = second, .address = PLAIN, .size = 1 };
    begin(&slow);
    begin(&waits);
    double start = now();
    check(!open_service(kHeaderI2CService, 0, &third) && !set_up(third, 50000, 0, NULL) && !IOServiceClose(third) && now() - start < 100, "opening, setting up and closing do not wait for a transfer");
    start = now();
    IOServiceClose(second);
    pthread_join(waits.thread, NULL);
    check(waits.said.result == kIOReturnAborted && now() - start < 200, "a close ends the call that waits in line");
    start = now();
    IOServiceClose(bus);
    double closed = now() - start;
    pthread_join(slow.thread, NULL);
    printf("       closed after %.1f ms, the call back after %.1f ms: %x\n", closed, now() - start, slow.said.result);
    check(slow.said.result == kIOReturnAborted && now() - start < 200, "a close ends the transfer that runs");
    check(soon(bus_gave_back), "then the pins go back");
    usleep(400000);
    check(!open_service(kHeaderI2CService, 0, &bus) && !set_up(bus, 100000, 1000, NULL) && ended(read_at(bus, PLAIN, 0x10, in, 2), kTransferDone, 1, 2) && in[0] == 0x10, "the next one finds a bus that works");
    IOServiceClose(bus);
}

static void killed(const char *program) {
    for (int i = 0; i < 5; i++) {
        pid_t child = fork();
        if (child == 0) {
            execl(program, program, "hold", NULL);
            _exit(1);
        }
        bool held = soon(bus_has_pins);
        usleep(200000 + 50000 * i);
        kill(child, SIGKILL);
        int status = 0;
        double start = now();
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) { }
        check(held && WIFSIGNALED(status) && now() - start < 1000 && soon(bus_gave_back), "a program killed in the middle of a transfer: it ends, and the pins go back");
    }
    usleep(400000);
}

static atomic_uint transfers_done, transfers_wrong, opened;
static atomic_bool stress_over;

static void *stress(void *argument) {
    unsigned seed = (unsigned)(uintptr_t)argument;
    while (!atomic_load(&stress_over)) {
        io_connect_t bus = 0;
        if (open_service(kHeaderI2CService, 0, &bus) || set_up(bus, rand_r(&seed) % 2 ? 1000000 : 400000, 1000, NULL)) {
            atomic_fetch_add(&transfers_wrong, 1);
            return NULL;
        }
        atomic_fetch_add(&opened, 1);
        for (int i = rand_r(&seed) % 20; i >= 0; i--) {
            uint8_t in[64], place = (uint8_t)rand_r(&seed);
            uint16_t size = (uint16_t)(1 + rand_r(&seed) % sizeof(in));
            Said said = rand_r(&seed) % 8 ? read_at(bus, PLAIN, place, in, size) : write_bytes(bus, NOBODY, in, size);
            bool right = said.result == kIOReturnSuccess && (said.outcome == kTransferNoDevice || (said.outcome == kTransferDone && said.bytes == size));
            for (int k = 0; k < size && right && said.outcome == kTransferDone; k++) right = in[k] == (uint8_t)(place + k);
            if (!right) {
                atomic_fetch_add(&transfers_wrong, 1);
                printf("       stress: %x, outcome %llu, %llu of %u bytes, %.0f ms\n", said.result, said.outcome, said.bytes, size, said.time);
            }
            atomic_fetch_add(&transfers_done, 1);
        }
        IOServiceClose(bus);
    }
    return NULL;
}

static void many_at_once(void) {
    io_connect_t bus = 0;
    static uint8_t out[257];
    for (int i = 0; i < 256; i++) out[i + 1] = (uint8_t)i;
    check(!open_service(kHeaderI2CService, 0, &bus) && !set_up(bus, 1000000, 1000, NULL) && ended(write_bytes(bus, PLAIN, out, 257), kTransferDone, 0, 257), "the memory is as before");
    IOServiceClose(bus);
    pthread_t threads[8];
    for (uintptr_t i = 0; i < 8; i++) pthread_create(&threads[i], NULL, stress, (void *)(i + 1));
    sleep(60);
    atomic_store(&stress_over, true);
    for (int i = 0; i < 8; i++) pthread_join(threads[i], NULL);
    printf("       eight threads for a minute: %u transfers, %u opened, %u wrong\n", transfers_done, opened, transfers_wrong);
    check(transfers_done > 200 && !transfers_wrong, "eight threads at once, opening and closing");
    check(soon(bus_gave_back), "afterwards the pins are what they were");
}

static void rights(void) {
    pid_t child = fork();
    if (child == 0) {
        io_connect_t bus = 0, gpio = 0;
        HeaderPin pins[kHeaderPins];
        if (setgid((gid_t)-2) || setuid((uid_t)-2)) _exit(9);
        kern_return_t result = open_service(kHeaderI2CService, 0, &bus);
        _exit((result == kIOReturnNotPrivileged ? 0 : 1) + (open_service(kHeaderGPIOService, 0, &gpio) == kIOReturnSuccess ? 0 : 2) + (look(pins) ? 0 : 4));
    }
    int status = 0;
    waitpid(child, &status, 0);
    if (status) printf("       status %x\n", status);
    check(status == 0, "a user who is not at the screen may look at the pins and not open the bus");
    check(bus_gave_back(), "and that took no pins");
}

// How long the longest reads take. Slow and stuck look alike in a single one that ran out of time: slow ones fill the way up to the limit, stuck ones stand apart
static void times(void) {
    io_connect_t bus = 0;
    static uint8_t in[kI2CBytes];
    check(!open_service(kHeaderI2CService, 0, &bus) && !set_up(bus, 1000000, 1000, NULL), "1 MHz, and a second beyond the bus's own time");
    for (uint16_t size = 512; size <= 4096; size *= 2) {
        Said said = read_at(bus, PLAIN, 0, in, size);
        printf("       %u bytes: outcome %llu, %.0f ms\n", size, said.outcome, said.time);
    }
    unsigned whole = 0, late = 0, other = 0, wrong = 0;
    for (int i = 0; i < 100; i++) {
        memset(in, 0, sizeof(in));
        Said said = read_at(bus, PLAIN, 0, in, kI2CBytes - 1);
        whole += !said.result && said.outcome == kTransferDone;
        late += !said.result && said.outcome == kTransferTimeout;
        other += said.result || (said.outcome != kTransferDone && said.outcome != kTransferTimeout);
        for (uint64_t k = 0; k < said.bytes && k < kI2CBytes - 1; k++) wrong += in[k] != (uint8_t)k;
        printf("       %d: outcome %llu, %llu bytes, %.0f ms, %.1f bytes a ms\n", i, said.outcome, said.bytes, said.time, (double)said.bytes / said.time);
    }
    printf("       100 reads of 8191 bytes: %u whole, %u out of time, %u otherwise, %u wrong bytes\n", whole, late, other, wrong);
    check(whole && !other && !wrong, "whole or out of time, and each byte that came is right");
    IOServiceClose(bus);
}

int main(int count, char **arguments) {
    static atomic_bool over;
    pthread_t spinner;
    pthread_create(&spinner, NULL, spin, &over);
    if (count > 2) {
        pins_of_the_flash(arguments[2]);
        printf("header-test: %d ok, %d failed\n", good, bad);
        return bad != 0;
    }
    if (count > 1 && !strcmp(arguments[1], "times")) {
        times();
        printf("header-test: %d ok, %d failed\n", good, bad);
        return bad != 0;
    }
    if (count > 1) {
        io_connect_t bus = 0;
        uint8_t in[200];
        if (open_service(kHeaderI2CService, 0, &bus) || set_up(bus, 100000, 1000, NULL)) return 1;
        while (true) read_at(bus, SLOW, 0, in, sizeof(in));
    }
    pins_and_calls();
    transfers();
    wrong_lists();
    closing();
    killed(arguments[0]);
    rights();
    many_at_once();
    io_connect_t bus = 0;
    check(!open_service(kHeaderI2CService, 0, &bus) && !set_up(bus, 100000, 1000, NULL) && order(bus, 4, 77), "the model reports");
    IOServiceClose(bus);
    atomic_store(&over, true);
    pthread_join(spinner, NULL);
    printf("header-test: %d ok, %d failed\n", good, bad);
    return bad != 0;
}
