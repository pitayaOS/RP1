// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  gpio-test.c: calls RP1Header's pins as an app does. As root, or as whoever is logged in at the screen.
//
//  gpio-test               everything, in QEMU, where i2c-plugin.cpp plays the world outside: it takes its orders through I2C1
//  gpio-test pi            only what needs nothing on the pins: 22 to 27 have to be free and without a wire, which it finds out first (wires.h). No part takes longer than two minutes
//  gpio-test noise         in QEMU, only the noisy pin: the quiet one beside it as fast as it goes, then twice slower than any limit
//  gpio-test noedges       only whether edges are refused, on a device tree without the pins' interrupt
//  gpio-test hold <n>      takes pins, waits for edges, and waits to be killed; with an odd n pin 25 stays as it is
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
#include "wires.h"

enum { A = 22, B = 23, C = 24, D = 25, E = 26, F = 27 };
enum { FREE = 1 << A | 1 << B | 1 << C | 1 << D | 1 << E | 1 << F };
#define BIT(pin) (1ull << (pin))

static int good, bad;
static double soon = 5000;                                      // ms: at once, on a machine that may stand still in between. On a Pi less

static void check(bool right, const char *what) {
    *(right ? &good : &bad) += 1;
    printf("%s %s\n", right ? "ok    " : "FAILED", what);
    fflush(stdout);
}

// Nothing here may wait for ever: the end of the program puts its pins back
static void too_long(int number) {
    static const char text[] = "FAILED a part of the test does not end\ngpio-test: 0 ok, 1 failed\n";
    (void)number;
    write(STDOUT_FILENO, text, sizeof(text) - 1);
    _exit(1);
}

static double now(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;       // ms
}

static kern_return_t open_service(const char *class, io_connect_t *connection) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(class));
    if (!service) return kIOReturnNotFound;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, connection);
    IOObjectRelease(service);
    return result;
}

static io_connect_t open_gpio(void) {
    io_connect_t gpio = 0;
    kern_return_t result = open_service(kHeaderGPIOService, &gpio);
    if (result) printf("       RP1GPIO does not open: %x\n", result);
    return gpio;
}

// A call with up to four numbers in, and nothing or one out
static kern_return_t call(io_connect_t gpio, uint32_t selector, uint32_t count, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    uint64_t in[4] = { a, b, c, d }, out = 0;
    uint32_t outs = selector == kGPIOEdges || selector == kGPIORead ? 1 : 0;
    return IOConnectCallMethod(gpio, selector, in, count, NULL, 0, outs ? &out : NULL, outs ? &outs : NULL, NULL, NULL);
}
#define claim(gpio, pins) call(gpio, kGPIOClaim, 1, pins, 0, 0, 0)
#define release(gpio, pins) call(gpio, kGPIORelease, 1, pins, 0, 0, 0)
#define set_up(gpio, pins, direction, pull, levels) call(gpio, kGPIOSetUp, 4, pins, direction, pull, levels)
#define write_pins(gpio, pins, levels) call(gpio, kGPIOWrite, 2, pins, levels, 0, 0)
#define edges(gpio, pins, kind) call(gpio, kGPIOEdges, 3, pins, kind, 0, 0)
#define keep(gpio, pins, value) call(gpio, kGPIOKeep, 2, pins, value, 0, 0)
#define put_back(gpio, pins) call(gpio, kGPIOPutBack, 1, pins, 0, 0, 0)
#define stop(gpio) call(gpio, kGPIOStop, 0, 0, 0, 0, 0)

static uint64_t read_pins(io_connect_t gpio) {
    uint64_t out = ~0ull;
    uint32_t count = 1;
    return IOConnectCallMethod(gpio, kGPIORead, NULL, 0, NULL, 0, &out, &count, NULL, NULL) ? ~0ull : out;
}

static bool look(io_connect_t gpio, HeaderPin *pins) {
    size_t size = kHeaderPins * sizeof(HeaderPin);
    return !IOConnectCallMethod(gpio, kGPIOLook, NULL, 0, NULL, 0, NULL, NULL, pins, &size) && size == kHeaderPins * sizeof(HeaderPin);
}

typedef struct { kern_return_t result; uint64_t count, lost; HeaderEvent events[kGPIOEventsAtOnce]; double time; } Got;

static void wait_for(io_connect_t gpio, uint64_t limit, Got *got) {
    uint64_t in = limit, out[2] = { 0 };
    uint32_t count = 2;
    size_t size = sizeof(got->events);
    double start = now();
    got->result = IOConnectCallMethod(gpio, kGPIOWait, &in, 1, NULL, 0, out, &count, got->events, &size);
    got->time = now() - start;
    got->count = got->result ? 0 : out[0];
    got->lost = got->result ? 0 : out[1];
    if (!got->result && size != out[0] * sizeof(HeaderEvent)) got->result = kIOReturnInternalError;
}

static void show(const Got *got) {
    printf("       result %x, %llu events, %llu lost, %.1f ms:", got->result, got->count, got->lost, got->time);
    for (uint64_t i = 0; i < got->count && i < 12; i++) printf(" %u=%u/%u", got->events[i].pin, got->events[i].level, got->events[i].flags);
    printf("\n");
}

// The settings of the free pins, without their levels: nobody drives those
static bool same_settings(const HeaderPin *one, const HeaderPin *two) {
    bool same = true;
    for (int i = 0; i < kHeaderPins; i++) {
        HeaderPin a = one[i], b = two[i];
        a.level = b.level = 0;
        if (!memcmp(&a, &b, sizeof(a))) continue;
        printf("       pin %d: function %u %u, output %u %u, pull %u %u, holder %u %u, blind %u %u, latch %u %u, process %d %d\n", i, a.function, b.function, a.output, b.output, a.pull, b.pull,
               a.holder, b.holder, a.blind, b.blind, a.latch, b.latch, a.process, b.process);
        same = false;
    }
    return same;
}

static HeaderPin at_first[kHeaderPins];

static bool all_as_at_first(void) {
    HeaderPin pins[kHeaderPins];
    io_connect_t gpio = open_gpio();
    bool same = false;
    for (int i = 0; i < 50 && !same; i++) {
        if (i) usleep(20000);
        look(gpio, pins);
        same = true;
        for (int k = 0; k < kHeaderPins; k++) {
            HeaderPin a = pins[k], b = at_first[k];
            a.level = b.level = 0;
            same = same && !memcmp(&a, &b, sizeof(a));
        }
    }
    if (!same) same_settings(pins, at_first);
    IOServiceClose(gpio);
    return same;
}

// MARK: the world outside, in QEMU

static io_connect_t bus;

static void order(uint8_t what, uint8_t number) {
    uint8_t bytes[6] = { 2, 0, 0, 0, what, number };        // an I2CMessage of two bytes, then these
    uint64_t in[2] = { 0x54, 1 }, out[3] = { 9 };
    uint32_t count = 3;
    kern_return_t result = IOConnectCallMethod(bus, kI2CTransfer, in, 2, bytes, sizeof(bytes), out, &count, NULL, NULL);
    if (result || out[0]) check(false, "an order to the model");
    usleep(20000);
}
enum { LOW = 0, HIGH = 1, NOTHING = 2 };
static void outside(int pin, int level) { order(5, (uint8_t)(0x80 | level << 5 | pin)); }

// MARK: the parts

static void calls(void) {
    static const uint32_t takes[kGPIOSelectors] = { 0, 0, 1, 1, 4, 0, 2, 3, 1, 0, 2, 1, 5 }, gives[kGPIOSelectors] = { 2, 0, 0, 0, 0, 1, 0, 1, 2, 0, 0, 0, 4 };
    io_connect_t gpio = open_gpio();
    uint64_t in[16] = { 1ull << A }, out[16] = { 0 };
    uint32_t count = 2;
    check(!IOConnectCallMethod(gpio, kHeaderInterface, NULL, 0, NULL, 0, out, &count, NULL, NULL) && out[0] == kHeaderVersion && out[1] == kGPIOSelectors, "the interface: 13 calls");
    bool right = true;
    static uint8_t bytes[8192];
    for (uint32_t selector = 0; selector < kGPIOSelectors; selector++) {
        bool gives_bytes = selector == kGPIOLook || selector == kGPIOWait;
        for (int wrong = 0; wrong < 5; wrong++) {
            uint32_t ins = takes[selector] + (wrong == 0), outs = gives[selector] + (wrong == 1);
            size_t size = wrong == 2 && selector == kGPIOLook ? 783 : wrong == 2 && selector == kGPIOWait ? 15 : wrong == 3 ? 8192 : gives_bytes ? 784 : wrong == 2 ? 16 : 0;
            kern_return_t result = IOConnectCallMethod(gpio, selector, in, ins, wrong == 4 ? bytes : NULL, wrong == 4 ? 4 : 0, out, &outs, size ? bytes : NULL, size ? &size : NULL);
            if (result != kIOReturnBadArgument) {
                printf("       selector %u, mistake %d: %x\n", selector, wrong, result);
                right = false;
            }
        }
    }
    check(right, "wrong counts and sizes are refused, for each call");
    check(call(gpio, kGPIOSelectors, 0, 0, 0, 0, 0) == kIOReturnUnsupported && call(gpio, 1000, 0, 0, 0, 0, 0) == kIOReturnUnsupported, "a call that does not exist");
    right = true;
    for (uint32_t selector = kGPIOClaim; selector <= kGPIOPutBack; selector++) {
        if (selector == kGPIORead || selector == kGPIOWait || selector == kGPIOStop) continue;
        for (int i = 0; i < 3; i++) right = right && call(gpio, selector, takes[selector], (uint64_t[]){ 0, 1ull << 28, 1ull << 40 | 1 << A }[i], 0, 0, 0) == kIOReturnBadArgument;
        if (selector != kGPIOClaim) right = right && call(gpio, selector, takes[selector], 1 << A, 0, 0, 0) == kIOReturnNotOpen;
    }
    check(right, "no pins, pins that do not exist, and a pin that is not claimed");
    IOServiceClose(gpio);
    check(all_as_at_first(), "that changed nothing");
}

static void claims(void) {
    HeaderPin pins[kHeaderPins];
    io_connect_t gpio = open_gpio(), second = open_gpio();
    check(claim(gpio, 1 << 8) == kIOReturnExclusiveAccess && claim(gpio, 1 << 14) == kIOReturnExclusiveAccess && claim(gpio, 1 << A | 1 << 15) == kIOReturnExclusiveAccess, "the flash's and the console's pins are refused");
    look(gpio, pins);
    check(pins[A].holder == kPinFree, "all or none");
    check(!claim(gpio, 1 << A | 1 << B) && !claim(gpio, 1 << A), "claimed, and once more");
    look(gpio, pins);
    check(pins[A].holder == kPinApp && pins[A].process == getpid() && !strcmp(pins[A].name, "gpio-test") && pins[A].blind && pins[A].function == at_first[A].function, "it has our name and number, and is unchanged");
    check(set_up(gpio, 1 << A, 3, 0, 0) == kIOReturnBadArgument && set_up(gpio, 1 << A, 0, 4, 0) == kIOReturnBadArgument && set_up(gpio, 1 << A, 0, 0, 1 << B) == kIOReturnBadArgument &&
          set_up(gpio, 1 << A, kGPIOAsIs, 0, 1 << A) == kIOReturnBadArgument && write_pins(gpio, 1 << A, 1 << B) == kIOReturnBadArgument && keep(gpio, 1 << A, 2) == kIOReturnBadArgument &&
          edges(gpio, 1 << A, 4) == kIOReturnBadArgument, "wrong numbers");
    check(call(gpio, kGPIOEdges, 3, 1 << A, kGPIOEdgesBoth, 1000, 0) == kIOReturnUnsupported, "a filter is not there yet, and says so");
    check(!set_up(gpio, 1 << A | 1 << B, kGPIOOutput, kGPIOPullNone, 1 << A) && (read_pins(gpio) & FREE) == 1 << A, "two outputs, one high");
    check(!write_pins(second, 1 << A | 1 << B, 1 << B) && (read_pins(second) & FREE) == 1 << B, "another connection of this process may write");
    look(gpio, pins);
    check(pins[A].output && pins[A].function == 5 && !pins[A].latch && pins[B].latch && pins[B].level && !pins[B].blind, "kGPIOLook tells all of it");
    // A pull takes its time, the longer the more hangs on the pin
    check(!set_up(gpio, 1 << A, kGPIOInput, kGPIOPullUp, 0) && !usleep(1000) && (read_pins(gpio) & FREE) == (1 << A | 1 << B), "an input with a pull-up");
    check(!set_up(gpio, 1 << A, kGPIOAsIs, kGPIOPullDown, 0) && !usleep(1000) && (read_pins(gpio) & FREE) == 1 << B, "only the pull");
    check(!claim(second, 1 << A) && !release(second, 1 << B) && !release(gpio, 1 << A | 1 << B), "claims of two connections");
    look(gpio, pins);
    check(pins[A].holder == kPinApp && pins[B].holder == kPinFree, "a pin goes back when nobody of the process has it any more");
    check(write_pins(gpio, 1 << B, 0) == kIOReturnNotOpen, "and cannot be written then");
    IOServiceClose(second);
    check(all_as_at_first(), "closed: all as before");
    check(!claim(gpio, 1 << A) && !set_up(gpio, 1 << A, kGPIOOutput, kGPIOPullNone, 1 << A) && !keep(gpio, 1 << A, 1) && !release(gpio, 1 << A), "a pin that stays");
    look(gpio, pins);
    check(pins[A].holder == kPinLeft && pins[A].process == getpid() && pins[A].output && pins[A].level, "it is left as it was");
    check(!claim(gpio, 1 << A) && !put_back(gpio, 1 << A) && !release(gpio, 1 << A), "and put back");
    IOServiceClose(gpio);
    check(all_as_at_first(), "all as before");
}

// The events' levels and flags in order. Two edges that nobody could tell apart are one event with a mark, and right as well
static bool are(const Got *got, uint64_t count, const uint8_t *pins, const uint8_t *levels, uint64_t from, uint64_t to) {
    bool right = !got->result && got->count == count && !got->lost;
    for (uint64_t i = 0; i < count && right; i++) {
        const HeaderEvent *event = &got->events[i];
        right = event->pin == pins[i] && event->level == levels[i] && !event->flags && event->time >= from && event->time <= to;
    }
    if (!right) show(got);
    return right;
}

// Says whether edges arrive at all
static bool own_edges(void) {
    Got got;
    io_connect_t gpio = open_gpio();
    check(!claim(gpio, 1 << A | 1 << B | 1 << C) && !edges(gpio, 1 << C, kGPIOEdgesBoth), "edges on a pin that nobody has set up");
    HeaderPin pins[kHeaderPins];
    look(gpio, pins);
    check(!pins[C].blind && pins[C].function == at_first[C].function, "its input is on, and nothing else has changed");
    check(!set_up(gpio, 1 << A | 1 << B, kGPIOOutput, kGPIOPullNone, 0) && !edges(gpio, 1 << A, kGPIOEdgesBoth) && !edges(gpio, 1 << B, kGPIOEdgesRising), "edges on two outputs");
    wait_for(gpio, 0, &got);
    check(!got.result && !got.count && got.time < soon, "none yet, and a limit of 0 does not wait");
    // One after the other. The fall of B, which nobody asked for, would come before the next edge of A
    static const struct { uint8_t pin, level; bool told; } steps[] = { { A, 1, true }, { B, 1, true }, { A, 0, true }, { B, 0, false }, { A, 1, true }, { B, 1, true }, { A, 0, true }, { B, 0, false }, { A, 1, true }, { A, 0, true } };
    bool right = true;
    for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]) && right; i++) {
        uint64_t from = mach_absolute_time();
        write_pins(gpio, BIT(steps[i].pin), steps[i].level ? BIT(steps[i].pin) : 0);
        if (!steps[i].told) continue;
        wait_for(gpio, 5000000000, &got);
        if (i == 0 && !got.result && !got.count) {
            check(false, "NO EDGE ARRIVES: all parts that need edges are left out");
            IOServiceClose(gpio);
            return false;
        }
        right = are(&got, 1, &steps[i].pin, &steps[i].level, from, mach_absolute_time());
    }
    check(right, "each edge that was asked for, in order, with a time between before and after");
    // C has only been claimed: whether RP1 notes edges without a function is not written anywhere. Its own pull makes them
    right = !edges(gpio, 1 << C, kGPIOEdgesNone) && !set_up(gpio, 1 << C, kGPIOAsIs, kGPIOPullDown, 0) && !usleep(1000) && !(read_pins(gpio) & 1 << C) && !edges(gpio, 1 << C, kGPIOEdgesBoth);
    for (int level = 1; level >= 0; level--) {
        uint64_t from = mach_absolute_time();
        right = right && !set_up(gpio, 1 << C, kGPIOAsIs, level ? kGPIOPullUp : kGPIOPullDown, 0) && !usleep(1000);
        bool follows = (read_pins(gpio) >> C & 1) == (uint64_t)level;
        if (!follows) printf("       pin %d does not follow its pull\n", C);
        wait_for(gpio, 1000000000, &got);
        right = right && follows && are(&got, 1, (uint8_t[]){ C }, (uint8_t[]){ (uint8_t)level }, from, mach_absolute_time());
    }
    look(gpio, pins);
    check(right && pins[C].function == at_first[C].function, "a pin without a function gives edges too");
    edges(gpio, 1 << C, kGPIOEdgesNone);
    set_up(gpio, 1 << A, kGPIOInput, kGPIOPullUp, 0);
    usleep(2000);
    set_up(gpio, 1 << A, kGPIOAsIs, kGPIOPullDown, 0);
    usleep(20000);
    wait_for(gpio, 1000000000, &got);
    check(!got.result && got.count && got.events[got.count - 1].pin == A && !got.events[got.count - 1].level, "they stay on when the direction and the pull change");
    check(!edges(gpio, 1 << A, kGPIOEdgesNone) && !set_up(gpio, 1 << A, kGPIOOutput, kGPIOPullNone, 1 << A), "switched off");
    wait_for(gpio, 50000000, &got);
    check(!got.result && !got.count && got.time >= 49 && got.time < soon, "nothing comes any more, and the time limit holds");
    // As fast as calls go: whatever is merged says so, and the last level is right
    edges(gpio, 1 << A, kGPIOEdgesBoth);
    unsigned events = 0, merged = 0, wrong = 0, others = 0;
    int level = 1;
    for (int i = 0; i < 1000; i++) {
        write_pins(gpio, 1 << A, i % 2 ? 1 << A : 0);
        if (i % 100 < 99) continue;
        usleep(50000);                                          // the test's own limit in QEMU is 2,000 a second
        do {
            wait_for(gpio, 20000000, &got);
            for (uint64_t k = 0; k < got.count; k++) {
                bool is_merged = got.events[k].flags & kEventMerged;
                merged += is_merged;
                others += (got.events[k].flags & ~kEventMerged) != 0;
                wrong += !is_merged && got.events[k].level == level;
                level = got.events[k].level;
                events++;
            }
        } while (got.count);
    }
    printf("       1000 edges at full speed: %u events, %u of them merged\n", events, merged);
    check(!wrong && !others && level == 1 && events <= 1000 && (events == 1000 || merged), "a thousand edges at full speed");
    IOServiceClose(gpio);
    check(all_as_at_first(), "closed: all as before");
    return true;
}

typedef struct { io_connect_t gpio; uint64_t limit; Got got; pthread_t thread; atomic_bool done; } Later;

static void *wait_later(void *argument) {
    Later *later = argument;
    double start = now();
    do {
        wait_for(later->gpio, later->limit, &later->got);
    } while (later->got.result == kIOReturnBusy && now() - start < 5000);       // begin() was just asking
    atomic_store(&later->done, true);
    return NULL;
}

// Comes back when the thread waits: from then on a second wait is refused
static bool begin(Later *later) {
    static Got got;
    atomic_store(&later->done, false);
    pthread_create(&later->thread, NULL, wait_later, later);
    double start = now();
    do {
        usleep(20000);
        wait_for(later->gpio, 0, &got);
    } while (got.result != kIOReturnBusy && now() - start < 5000);
    return got.result == kIOReturnBusy;
}

// Whether the thread ended by itself, soon enough
static bool ended(Later *later) {
    double start = now();
    while (!atomic_load(&later->done) && now() - start < soon) usleep(500);
    bool right = atomic_load(&later->done);
    if (!right) stop(later->gpio);
    pthread_join(later->thread, NULL);
    return right;
}

static void on_signal(int number) { (void)number; }

static void waiting(void) {
    static Later later;
    Got got;
    io_connect_t gpio = open_gpio();
    check(!claim(gpio, 1 << A) && !set_up(gpio, 1 << A, kGPIOOutput, kGPIOPullNone, 0) && !edges(gpio, 1 << A, kGPIOEdgesBoth), "a pin to wait for");
    later.gpio = gpio;
    later.limit = UINT64_MAX;
    check(begin(&later), "a second thread that waits is refused");
    write_pins(gpio, 1 << A, 1 << A);
    check(ended(&later) && !later.got.result && later.got.count == 1 && later.got.events[0].level == 1, "an edge wakes who waits without a limit");
    begin(&later);
    stop(gpio);
    check(ended(&later) && !later.got.result && !later.got.count, "kGPIOStop ends the wait");
    stop(gpio);
    write_pins(gpio, 1 << A, 0);
    usleep(20000);
    wait_for(gpio, 10000000000, &got);
    check(!got.result && !got.count && got.time < soon, "or the next one");
    wait_for(gpio, 5000000000, &got);
    check(!got.result && got.count == 1 && !got.events[0].level, "and the event is still there");
    // Signals that the app handles do not end it
    signal(SIGUSR1, on_signal);
    later.limit = 600000000;
    begin(&later);
    for (int i = 0; i < 200; i++) {
        pthread_kill(later.thread, SIGUSR1);
        usleep(1000);
    }
    pthread_join(later.thread, NULL);
    printf("       200 signals: result %x after %.0f ms\n", later.got.result, later.got.time);
    check(!later.got.result && !later.got.count && later.got.time >= 599, "signals that the app handles do not end the wait");
    later.limit = UINT64_MAX;
    begin(&later);
    IOServiceClose(gpio);
    check(ended(&later) && later.got.result == kIOReturnAborted, "a close ends the wait");
    check(all_as_at_first(), "all as before");
}

// Two connections of this process: one has the pin, the other only watches it. When the pin goes back, that is no edge for anybody, and the edges are off
static void two_connections(void) {
    Got got;
    const char *names[] = { "kGPIOPutBack", "kGPIORelease", "a close" };
    io_connect_t watcher = open_gpio();
    for (int way = 0; way < 3; way++) {
        io_connect_t owner = open_gpio();
        bool right = !claim(owner, 1 << A) && !set_up(owner, 1 << A, kGPIOOutput, kGPIOPullDown, 0) && !edges(watcher, 1 << A, kGPIOEdgesBoth) && !write_pins(owner, 1 << A, 1 << A);
        wait_for(watcher, 1000000000, &got);
        right = right && got.count == 1 && got.events[0].level == 1;
        if (way == 0) right = right && !put_back(owner, 1 << A);
        if (way == 1) right = right && !release(owner, 1 << A);
        if (way == 2) {
            IOServiceClose(owner);
            owner = open_gpio();
        }
        right = right && !claim(owner, 1 << A) && !set_up(owner, 1 << A, kGPIOOutput, kGPIOPullDown, 1 << A) && !write_pins(owner, 1 << A, 0);
        wait_for(watcher, 50000000, &got);
        if (got.count || got.lost) show(&got);
        char what[100];
        snprintf(what, sizeof(what), "%s switches the edges off for all connections, and makes none", names[way]);
        check(right && !got.result && !got.count && !got.lost, what);
        IOServiceClose(owner);
    }
    IOServiceClose(watcher);
    check(all_as_at_first(), "all as before");
}

static void too_many_connections(void) {
    io_connect_t all[40] = { 0 };
    int opened = 0;
    kern_return_t result = 0;
    double start = now();
    while (opened < 40 && !(result = open_service(kHeaderGPIOService, &all[opened]))) opened++;
    printf("       %d connections, then %x, %.0f ms\n", opened, result, now() - start);
    check(opened == 32 && result == kIOReturnNoResources, "a program gets 32 connections, and is told at once that there are no more");
    for (int i = 0; i < opened; i++) IOServiceClose(all[i]);
    io_connect_t gpio = 0;
    for (int i = 0; i < 50 && !gpio; i++) {
        if (open_service(kHeaderGPIOService, &gpio)) usleep(20000);
    }
    check(gpio, "and again after they are closed");
    IOServiceClose(gpio);
}

static atomic_int let_in, turned_away;
static atomic_bool go;

static void *open_one(void *argument) {
    while (!atomic_load(&go)) { }
    kern_return_t result = open_service(kHeaderGPIOService, argument);
    if (!result) atomic_fetch_add(&let_in, 1);
    if (result == kIOReturnNoResources) atomic_fetch_add(&turned_away, 1);
    return NULL;
}

// All at the same time: whoever only counts first and takes the place later lets in too many
static void too_many_at_once(void) {
    enum { THREADS = 60 };
    bool right = true;
    for (int round = 0; round < 10; round++) {
        pthread_t threads[THREADS];
        io_connect_t all[THREADS] = { 0 };
        atomic_store(&let_in, 0);
        atomic_store(&turned_away, 0);
        atomic_store(&go, false);
        for (int i = 0; i < THREADS; i++) pthread_create(&threads[i], NULL, open_one, &all[i]);
        atomic_store(&go, true);
        for (int i = 0; i < THREADS; i++) pthread_join(threads[i], NULL);
        if (let_in != 32 || turned_away != THREADS - 32) {
            printf("       round %d: %d let in, %d turned away\n", round, let_in, turned_away);
            right = false;
        }
        for (int i = 0; i < THREADS; i++) if (all[i]) IOServiceClose(all[i]);
        // A closed connection gives its place back a little later
        io_connect_t again[32] = { 0 };
        int opened = 0;
        for (double start = now(); opened < 32 && now() - start < 5000;) {
            if (!open_service(kHeaderGPIOService, &again[opened])) opened++;
            else usleep(5000);
        }
        right = right && opened == 32;
        for (int i = 0; i < opened; i++) IOServiceClose(again[i]);
        usleep(100000);
    }
    check(right, "60 threads that open at once: 32 get in, each time");
    check(all_as_at_first(), "all as before");
}

static void other_side(void) {
    Got got;
    io_connect_t gpio = open_gpio();
    outside(C, HIGH);
    check(!claim(gpio, 1 << C) && !edges(gpio, 1 << C, kGPIOEdgesBoth) && read_pins(gpio) & 1 << C, "a blind pin that is high outside: its input goes on");
    wait_for(gpio, 50000000, &got);
    check(!got.result && !got.count, "and that is no edge");
    outside(C, LOW);
    wait_for(gpio, 5000000000, &got);
    check(!got.result && got.count == 1 && got.events[0].pin == C && !got.events[0].level && !got.events[0].flags, "but its fall is one, without any function");
    check(!release(gpio, 1 << C), "released");
    outside(C, NOTHING);
    outside(A, LOW);
    check(!claim(gpio, 1 << A | 1 << B | 1 << C) && !set_up(gpio, 1 << A, kGPIOInput, kGPIOPullUp, 0) && !(read_pins(gpio) & 1 << A), "an input that is low outside");
    edges(gpio, 1 << A, kGPIOEdgesBoth);
    outside(A, HIGH);
    outside(A, LOW);
    wait_for(gpio, 1000000000, &got);
    if (got.count == 1) {
        Got more;
        wait_for(gpio, 1000000000, &more);
        if (more.count) got.events[got.count++] = more.events[0];
    }
    check(!got.result && got.count == 2 && got.events[0].level == 1 && got.events[1].level == 0, "edges from outside");
    order(6, 0x80 | B);                                         // a wire from B to C
    check(!set_up(gpio, 1 << B, kGPIOOutput, kGPIOPullNone, 1 << B) && !set_up(gpio, 1 << C, kGPIOInput, kGPIOPullDown, 0) && read_pins(gpio) & 1 << C, "a wire between two pins");
    edges(gpio, 1 << C, kGPIOEdgesFalling);
    write_pins(gpio, 1 << B, 0);
    wait_for(gpio, 1000000000, &got);
    check(!got.result && got.count == 1 && got.events[0].pin == C && !got.events[0].level, "and an edge that comes over it");
    order(6, 0x80 | 0x40 | B);
    outside(A, NOTHING);
    IOServiceClose(gpio);
    check(all_as_at_first(), "all as before");
}

// `rest`: microseconds between two edges of the quiet pin. Without a rest it can itself be too fast for the test's own limit, while the noisy one pauses
static void noise(unsigned rest) {
    static Got got;
    io_connect_t gpio = open_gpio(), other = open_gpio();
    claim(gpio, 1 << A | 1 << B);
    claim(other, 1 << A);
    set_up(gpio, 1 << A, kGPIOInput, kGPIOPullNone, 0);
    set_up(gpio, 1 << B, kGPIOOutput, kGPIOPullNone, 0);
    edges(gpio, 1 << A | 1 << B, kGPIOEdgesBoth);
    edges(other, 1 << A, kGPIOEdgesRising);                     // it does not fetch before the end
    order(8, 50);                                               // five seconds
    order(7, 0x80 | A);
    unsigned events = 0, too_many = 0, resumed = 0, of_b = 0, wrong_b = 0, too_fast = 0, written = 0;
    uint64_t lost = 0, wanted = 0;                              // wanted: what the other connection has to get, or to lose
    bool paused = false, right = true;
    double start = now(), slowest = 0;
    int level = 0;
    while (now() - start < 6500 && right) {
        const int to = !(written % 2);
        double before = now();
        write_pins(gpio, 1 << B, to ? 1 << B : 0);
        slowest = now() - before > slowest ? now() - before : slowest;
        written++;
        // In step with B: only then each of its edges has to be told, and without a mark
        const unsigned old = of_b;
        do {
            wait_for(gpio, 100000000, &got);
            lost += got.lost;
            right = right && !got.result;
            for (uint64_t i = 0; i < got.count; i++) {
                const HeaderEvent *event = &got.events[i];
                events++;
                if (event->pin == B) {
                    of_b++;
                    if (event->flags || event->level != to) {
                        if (wrong_b++ < 6) printf("       edge %u of the quiet pin, to %d: level %u, flags %u, %.1f ms after the write\n", written, to, event->level, event->flags, now() - before);
                    }
                    if (event->flags & kEventTooMany) too_fast++;
                    continue;
                }
                resumed += paused;
                paused = event->flags & kEventTooMany;
                too_many += paused;
                wanted += !(event->flags & kEventFound) && (event->level || event->flags & (kEventMerged | kEventTooMany));
                level = event->level;
            }
        } while (right && of_b == old && now() - before < 10000);
        right = right && of_b == written;
        if (rest) usleep(rest);
    }
    do {                                                        // what is left of A
        wait_for(gpio, 50000000, &got);
        lost += got.lost;
        for (uint64_t i = 0; i < got.count; i++) {
            const HeaderEvent *event = &got.events[i];
            if (event->pin != A) continue;
            wanted += !(event->flags & kEventFound) && (event->level || event->flags & (kEventMerged | kEventTooMany));
            level = event->level;
        }
    } while (got.count);
    printf("       noise for 5 s: %u events, %u pauses, %u ended, %llu lost; %u edges of the other pin, %u told, %u of them with a mark or wrong, %u pauses of its own; the slowest write %.1f ms\n", events, too_many, resumed, lost,
           written, of_b, wrong_b, too_fast, slowest);
    check(events > 1000 && !lost, "a pin that never rests");
    check(too_many >= 2 && resumed >= 1, "it pauses, and goes on when the second is over");
    if (rest) check(right && !wrong_b, "the other pin loses nothing by it");
    check(level == (int)(read_pins(gpio) >> A & 1), "in the end the last level is right");
    uint64_t total = 0;
    lost = 0;
    do {
        wait_for(other, 0, &got);
        for (uint64_t i = 0; i < got.count; i++) total += !(got.events[i].flags & kEventFound);
        lost += got.lost;
    } while (got.count);
    printf("       the connection that did not fetch: %llu events, %llu lost, of %llu\n", total, lost, wanted);
    check(total + lost == wanted && total <= kGPIOEventsKept && (!lost || total == kGPIOEventsKept), "a connection that does not fetch keeps 4096, and knows how many it lost");
    IOServiceClose(other);
    IOServiceClose(gpio);
    check(all_as_at_first(), "all as before");
}

static void killed(const char *program) {
    bool right = true;
    HeaderPin pins[kHeaderPins];
    io_connect_t gpio = open_gpio();
    for (int i = 0; i < 20; i++) {
        pid_t child = fork();
        if (child == 0) {
            execl(program, program, "hold", i % 2 ? "1" : "0", NULL);
            _exit(1);
        }
        bool held = false;
        for (int k = 0; k < 250 && !held; k++) {
            usleep(20000);
            look(gpio, pins);
            held = pins[D].process == child && pins[D].output && pins[D].level;
        }
        usleep(5000 * (unsigned)i);
        kill(child, SIGKILL);
        int status = 0;
        double start = now();
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) { }
        double end = now() - start;
        bool back = false;
        for (int k = 0; k < 50 && !back; k++) {
            if (k) usleep(20000);
            look(gpio, pins);
            back = pins[C].holder == kPinFree && pins[C].blind && pins[D].holder == (i % 2 ? kPinLeft : kPinFree) && pins[D].output == i % 2;
        }
        if (i % 2) {
            back = back && pins[D].process == child && pins[D].level;
            back = !claim(gpio, 1 << D) && !put_back(gpio, 1 << D) && !release(gpio, 1 << D) && back;
        }
        if (!held || !back || !WIFSIGNALED(status) || end > 2 * soon) {
            printf("       program %d: held %d, back %d, status %x, ended after %.0f ms\n", i, held, back, status, end);
            right = false;
        }
    }
    IOServiceClose(gpio);
    check(right, "20 programs killed while they wait: their pins go back, or stay as they are if they wanted that");
    check(all_as_at_first(), "all as before");
}

static atomic_uint rounds, faults;
static atomic_bool over;

static void *stress(void *argument) {
    unsigned seed = (unsigned)(uintptr_t)argument;
    int pin = A + (int)(uintptr_t)argument % 6;
    static _Thread_local Got got;
    while (!atomic_load(&over)) {
        io_connect_t gpio = open_gpio();
        const bool alone = pin >= C, drives = rand_r(&seed) % 2;
        bool right = gpio && !claim(gpio, BIT(pin)) && !set_up(gpio, BIT(pin), drives, rand_r(&seed) % 4, 0) && !edges(gpio, BIT(pin), 1 + rand_r(&seed) % 3);
        for (int i = rand_r(&seed) % 10; i >= 0 && right; i--) {
            uint64_t level = rand_r(&seed) % 2 ? BIT(pin) : 0;
            right = !write_pins(gpio, BIT(pin), level);
            // Four of the threads have their pin to themselves: whatever the others do, its level is what was written
            if (alone && drives) right = right && (read_pins(gpio) & BIT(pin)) == level;
            wait_for(gpio, rand_r(&seed) % 2000000, &got);
            right = right && !got.result;
        }
        right = right && (rand_r(&seed) % 2 || !release(gpio, BIT(pin)));
        IOServiceClose(gpio);
        atomic_fetch_add(&rounds, 1);
        if (!right) atomic_fetch_add(&faults, 1);
    }
    return NULL;
}

static void many_at_once(void) {
    pthread_t threads[8];
    for (uintptr_t i = 0; i < 8; i++) pthread_create(&threads[i], NULL, stress, (void *)i);
    HeaderPin pins[kHeaderPins];
    io_connect_t gpio = open_gpio();
    bool right = true;
    for (double start = now(); now() - start < 60000;) {
        right = look(gpio, pins) && right;
        for (int i = 0; i < A; i++) right = right && pins[i].holder == at_first[i].holder && pins[i].function == at_first[i].function;
        usleep(1000);
    }
    atomic_store(&over, true);
    for (int i = 0; i < 8; i++) pthread_join(threads[i], NULL);
    IOServiceClose(gpio);
    printf("       eight threads for a minute: %u connections, %u faults\n", rounds, faults);
    check(right && rounds > 100 && !faults, "eight threads that open, claim, wait and close");
    check(all_as_at_first(), "all as before");
}

static void anything(void) {
    io_connect_t gpio[2] = { open_gpio(), open_gpio() };
    static uint8_t bytes[4096];
    unsigned taken = 0;
    srandom(3);
    for (int i = 0; i < 20000; i++) {
        uint32_t selector = (uint32_t)random() % (kGPIOSelectors + 1);
        uint64_t mask = FREE & (uint64_t)random(), in[4] = { random() % 8 ? mask : (uint64_t)random() & ~0xffull, (uint64_t)random() % 5, (uint64_t)random() % 5, random() % 2 ? 0 : mask & (uint64_t)random() }, out[4];
        static const uint32_t takes[] = { 0, 0, 1, 1, 4, 0, 2, 3, 1, 0, 2, 1, 0 }, gives[] = { 2, 0, 0, 0, 0, 1, 0, 1, 2, 0, 0, 0, 0 };
        if (selector == kGPIOWait) in[0] = (uint64_t)random() % 100000;
        if (selector == kGPIOWrite) in[1] = mask & (uint64_t)random();
        if (selector == kGPIOEdges) in[2] = 0;
        uint32_t ins = random() % 20 ? takes[selector] : (uint32_t)random() % 5, outs = random() % 20 ? gives[selector] : (uint32_t)random() % 5;
        size_t size = selector == kGPIOLook ? 784 : selector == kGPIOWait ? (size_t)random() % 4097 : random() % 20 ? 0 : 100;
        taken += !IOConnectCallMethod(gpio[random() % 2], selector, in, ins, NULL, 0, out, &outs, size ? bytes : NULL, size ? &size : NULL);
    }
    printf("       20000 calls at random, %u of them taken\n", taken);
    put_back(gpio[0], 0);
    for (int pin = A; pin <= F; pin++) {                        // what was asked to stay goes back too
        claim(gpio[0], BIT(pin));
        put_back(gpio[0], BIT(pin));
        keep(gpio[0], BIT(pin), 0);
    }
    IOServiceClose(gpio[1]);
    IOServiceClose(gpio[0]);
    check(taken > 2000, "calls at random");
    check(all_as_at_first(), "all as before");
}

static void with_the_bus(void) {
    io_connect_t gpio = open_gpio(), i2c = 0;
    check(!claim(gpio, 1 << 2) && open_service(kHeaderI2CService, &i2c) == kIOReturnExclusiveAccess, "I2C1 is refused while pin 2 is claimed, also by this process");
    check(!release(gpio, 1 << 2) && !open_service(kHeaderI2CService, &i2c) && claim(gpio, 1 << 2 | 1 << A) == kIOReturnExclusiveAccess, "and the pin while I2C1 is open");
    IOServiceClose(i2c);
    IOServiceClose(gpio);
    check(all_as_at_first(), "all as before");
}

static void rights(void) {
    pid_t child = fork();
    if (child == 0) {
        HeaderPin pins[kHeaderPins];
        if (setgid((gid_t)-2) || setuid((uid_t)-2)) _exit(99);   // nobody: surely not at the screen
        io_connect_t gpio = open_gpio();
        _exit((look(gpio, pins) ? 0 : 1) + (read_pins(gpio) != ~0ull ? 0 : 2) + (claim(gpio, 1 << A) == kIOReturnNotPrivileged ? 0 : 4));
    }
    int status = 0;
    waitpid(child, &status, 0);
    if (status) printf("       status %x\n", status);
    check(!status, "a user who is not at the screen may look and read, and not claim");
}

// How long the calls take. In QEMU this says nothing
static void speeds(void) {
    static Got got;
    HeaderPin pins[kHeaderPins];
    io_connect_t gpio = open_gpio();
    claim(gpio, 1 << A);
    set_up(gpio, 1 << A, kGPIOOutput, kGPIOPullNone, 0);
    enum { TIMES = 2000 };
    double start = now();
    for (int i = 0; i < TIMES; i++) write_pins(gpio, 1 << A, i % 2 ? 0 : 1 << A);
    double writes = now() - start;
    start = now();
    for (int i = 0; i < TIMES; i++) read_pins(gpio);
    double reads = now() - start;
    start = now();
    for (int i = 0; i < TIMES; i++) set_up(gpio, 1 << A, i % 2, kGPIOPullUp, 0);
    double set_ups = now() - start;
    start = now();
    for (int i = 0; i < TIMES / 10; i++) look(gpio, pins);
    double looks = now() - start;
    printf("       microseconds: write %.2f, read %.2f, set up %.2f, look %.1f\n", writes * 1000 / TIMES, reads * 1000 / TIMES, set_ups * 1000 / TIMES, looks * 10000 / TIMES);
    set_up(gpio, 1 << A, kGPIOOutput, kGPIOPullNone, 0);
    edges(gpio, 1 << A, kGPIOEdgesBoth);
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    double delay = 0, longest = 0, woken = 0;
    unsigned seen = 0;
    for (int i = 0; i < 500; i++) {
        uint64_t before = mach_absolute_time();
        write_pins(gpio, 1 << A, i % 2 ? 0 : 1 << A);
        wait_for(gpio, 100000000, &got);
        uint64_t after = mach_absolute_time();
        if (got.count != 1) continue;
        double one = (double)(got.events[0].time - before) * base.numer / base.denom / 1000;
        delay += one;
        longest = one > longest ? one : longest;
        woken += (double)(after - got.events[0].time) * base.numer / base.denom / 1000;
        seen++;
    }
    if (seen) printf("       from the write to the event's time: %.1f us, at most %.1f; from there to the app: %.1f us (%u of 500)\n", delay / seen, longest, woken / seen, seen);
    check(seen == 500, "an edge for each of 500 writes");
    // Short pulses: how short may one be, to be told as two edges?
    for (int length = 1; length <= 64; length *= 2) {
        usleep(300000);                                         // for the test's own limit in QEMU
        unsigned two = 0, one = 0, other = 0;
        for (int i = 0; i < 200; i++) {
            write_pins(gpio, 1 << A, 1 << A);
            for (uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from < (uint64_t)length * 1000;) { }
            write_pins(gpio, 1 << A, 0);
            usleep(300);
            wait_for(gpio, 50000000, &got);
            while (!got.result && got.count == 1 && got.events[0].level) {      // the second interrupt is late
                static Got more;
                wait_for(gpio, 100000000, &more);
                if (!more.count) break;
                got.events[got.count++] = more.events[0];
            }
            if (got.count == 2 && !got.events[0].flags && !got.events[1].flags) two++;
            else if (got.count == 1 && got.events[0].flags == kEventMerged && !got.events[0].level) one++;
            else other++;
        }
        printf("       200 pulses of %d us and the call: %u as two edges, %u merged, %u otherwise\n", length, two, one, other);
        check(!other, "short pulses");
    }
    IOServiceClose(gpio);
    check(all_as_at_first(), "all as before");
}

int main(int count, char **arguments) {
    if (count > 2 && !strcmp(arguments[1], "hold")) {
        static Got got;
        alarm(60);                                              // if nobody is there any more to kill it
        io_connect_t gpio = open_gpio();
        if (claim(gpio, 1 << C | 1 << D) || edges(gpio, 1 << C, kGPIOEdgesBoth)) return 1;
        if (arguments[2][0] == '1' && keep(gpio, 1 << D, 1)) return 1;
        if (set_up(gpio, 1 << D, kGPIOOutput, kGPIOPullNone, 1 << D)) return 1;
        while (true) wait_for(gpio, UINT64_MAX, &got);
    }
    io_connect_t gpio = open_gpio();
    if (!gpio || !look(gpio, at_first)) return 1;
    for (int i = A; i <= F; i++) {
        if (at_first[i].holder != kPinLeft) continue;
        printf("pin %d was left by %s, %d: it goes back\n", i, at_first[i].name, at_first[i].process);
        claim(gpio, 1 << i);
        put_back(gpio, 1 << i);
        release(gpio, 1 << i);
    }
    look(gpio, at_first);
    for (int i = A; i <= F; i++) if (at_first[i].holder != kPinFree) { printf("pin %d is not free\n", i); return 1; }
    IOServiceClose(gpio);
    if (count > 1 && !strcmp(arguments[1], "noedges")) {
        gpio = open_gpio();
        check(!claim(gpio, 1 << A) && edges(gpio, 1 << A, kGPIOEdgesBoth) == kIOReturnUnsupported && !edges(gpio, 1 << A, kGPIOEdgesNone), "without the pins' interrupt there are no edges");
        check(!set_up(gpio, 1 << A, kGPIOOutput, kGPIOPullNone, 1 << A) && read_pins(gpio) & 1 << A, "all else works");
        IOServiceClose(gpio);
        check(all_as_at_first(), "all as before");
    } else if (count > 1 && !strcmp(arguments[1], "noise")) {
        signal(SIGALRM, too_long);
        alarm(900);
        uint64_t speed = 0;
        uint32_t speeds_out = 1;
        check(!open_service(kHeaderI2CService, &bus) && !IOConnectCallMethod(bus, kI2CSetUp, (uint64_t[]){ 100000, 1000 }, 2, NULL, 0, &speed, &speeds_out, NULL, NULL), "the model takes orders");
        look(gpio = open_gpio(), at_first);
        IOServiceClose(gpio);
        noise(0);
        noise(2000);
        noise(2000);
        order(4, 78);
        IOServiceClose(bus);
    } else {
        const bool on_a_pi = count > 1 && !strcmp(arguments[1], "pi");
        const unsigned longest = on_a_pi ? 120 : 900;           // seconds for one part
        if (on_a_pi) soon = 500;
        signal(SIGALRM, too_long);
        alarm(longest);
        if (on_a_pi) {
            uint32_t joined[kHeaderPins], any = 0;
            gpio = open_gpio();
            const bool claimed = !claim(gpio, FREE);
            const uint32_t usable = claimed ? wires_look(gpio, FREE, joined) : 0;
            for (int pin = A; pin <= F && claimed; pin++) any |= joined[pin];
            IOServiceClose(gpio);
            check(usable == FREE && !any, "nothing is connected at GPIO 22 to 27");
            if (bad) {
                printf("gpio-test: %d ok, %d failed\n", good, bad);
                return 1;
            }
        }
        calls();
        claims();
        const bool arrive = own_edges();
        alarm(longest);
        if (arrive) {
            waiting();
            two_connections();
        }
        alarm(longest);
        too_many_connections();
        too_many_at_once();
        with_the_bus();
        if (getuid() == 0) rights();
        if (!on_a_pi) {
            uint64_t speed = 0;
            uint32_t speeds_out = 1;
            check(!open_service(kHeaderI2CService, &bus) && !IOConnectCallMethod(bus, kI2CSetUp, (uint64_t[]){ 100000, 1000 }, 2, NULL, 0, &speed, &speeds_out, NULL, NULL), "the model takes orders");
            look(gpio = open_gpio(), at_first);                 // with the bus's pins
            IOServiceClose(gpio);
            alarm(longest);
            if (arrive) {
                other_side();
                noise(2000);
            }
            order(4, 78);
            IOServiceClose(bus);
            usleep(100000);
            look(gpio = open_gpio(), at_first);
            IOServiceClose(gpio);
        }
        alarm(longest);
        killed(arguments[0]);
        alarm(longest);
        anything();
        alarm(longest);
        many_at_once();
        alarm(longest);
        if (arrive) speeds();
        alarm(0);
    }
    printf("gpio-test: %d ok, %d failed\n", good, bad);
    return bad != 0;
}
