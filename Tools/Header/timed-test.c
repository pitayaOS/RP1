// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  timed-test.c: calls kGPIOTimed as an app does. As root, or as whoever is logged in at the screen.
//
//  timed-test              everything, in QEMU, where i2c-plugin.cpp plays two DS18B20 on GPIO 22 and an HX711, its data on 24 and its clock on 23
//  timed-test pi <pin>     on a Pi, a pin with nothing on it, which it finds out first (wires.h): how long a processor is held and how often a piece is late, first quiet, then with
//                          all processors busy. It pulls that pin low, by the rules of 1-Wire, and lets go; it drives no pin high. It takes about a minute
//  timed-test pico         on a Pi whose GPIO 2, 3 and 18 go to a Pico with Tools/Pico/sensors.cpp, which is "on": it plays the sensors on real wires. GPIO 2 and 3 are only pulled low
//                          or let go, by both sides; GPIO 18 is the Pi's alone, and is driven only after somebody has answered on GPIO 2 and nobody holds it
//  timed-test pico played  the same in QEMU, on the plugin's pins
//  timed-test keep <pin> <seconds>
//                          the worst a program can do to others: resets without a pause, 60 s at most, on a pin with nothing on it. pause-test beside it says what other threads notice
//  timed-test hold         claims the wire and sends bits until it is killed
//
//  It claims its pins before all else and stops if it does not get them. At the end, however it ends, they are again what they were
//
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
#include "sensors.h"
#include "wires.h"

enum { WIRE = 22, CLOCK = 23, DATA = 24 };
enum { PICO_WIRE = 2, PICO_DATA = 3, PICO_CLOCK = 18 };
#define BIT(pin) (1ull << (pin))
static uint64_t wire_pin = BIT(WIRE), clock_pin = BIT(CLOCK), data_pin = BIT(DATA);

static int good, bad;

static void check(bool right, const char *what) {
    *(right ? &good : &bad) += 1;
    printf("%s %s\n", right ? "ok    " : "FAILED", what);
    fflush(stdout);
}

static void too_long(int number) {
    static const char text[] = "FAILED a part of the test does not end\ntimed-test: 0 ok, 1 failed\n";
    (void)number;
    write(STDOUT_FILENO, text, sizeof(text) - 1);
    _exit(1);
}

static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e3; }       // us

static kern_return_t open_service(const char *class, io_connect_t *connection) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(class));
    if (!service) return kIOReturnNotFound;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, connection);
    IOObjectRelease(service);
    return result;
}

static kern_return_t call(io_connect_t gpio, uint32_t selector, uint32_t count, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    uint64_t in[4] = { a, b, c, d }, out = 0;
    uint32_t outs = selector == kGPIOEdges || selector == kGPIORead ? 1 : 0;
    return IOConnectCallMethod(gpio, selector, in, count, NULL, 0, outs ? &out : NULL, outs ? &outs : NULL, NULL, NULL);
}
#define claim(gpio, pins) call(gpio, kGPIOClaim, 1, pins, 0, 0, 0)
#define release(gpio, pins) call(gpio, kGPIORelease, 1, pins, 0, 0, 0)
#define set_up(gpio, pins, direction, pull, levels) call(gpio, kGPIOSetUp, 4, pins, direction, pull, levels)
#define write_pins(gpio, pins, levels) call(gpio, kGPIOWrite, 2, pins, levels, 0, 0)

static kern_return_t timed(io_connect_t gpio, uint64_t kind, uint64_t data, uint64_t clock, uint64_t count, uint64_t bits, TimedResult *result) {
    uint64_t in[] = { kind, data, clock, count, bits }, out[4] = { 9, 9, 9, 9 };
    uint32_t outs = 4;
    kern_return_t got = IOConnectCallMethod(gpio, kGPIOTimed, in, 5, NULL, 0, out, &outs, NULL, NULL);
    if (result) *result = (TimedResult){ (uint32_t)out[0], (uint32_t)out[1], out[2], out[3] };
    return got;
}

typedef struct { io_connect_t gpio; uint64_t data, clock; } Wired;

static bool sensor_calls(void *context, uint32_t kind, uint32_t count, uint64_t bits, TimedResult *result) {
    const Wired *wired = context;
    kern_return_t got = timed(wired->gpio, kind, wired->data, kind == kTimedClocked ? wired->clock : 0, count, bits, result);
    if (got) printf("       kGPIOTimed: %x\n", got);
    return !got;
}

static uint64_t levels(io_connect_t gpio) {
    uint64_t out = 0;
    uint32_t count = 1;
    return IOConnectCallMethod(gpio, kGPIORead, NULL, 0, NULL, 0, &out, &count, NULL, NULL) ? 0 : out;
}

static bool look(io_connect_t gpio, HeaderPin *pins) {
    size_t size = kHeaderPins * sizeof(HeaderPin);
    return !IOConnectCallMethod(gpio, kGPIOLook, NULL, 0, NULL, 0, NULL, NULL, pins, &size);
}

static bool same_pin(const HeaderPin *a, const HeaderPin *b) {
    return a->function == b->function && a->output == b->output && a->pull == b->pull && a->holder == b->holder && a->blind == b->blind && a->latch == b->latch;
}


// Orders to the plugin, through I2C1's device 0x54: 1 the sensors are there, 2 with delays, 3 they report, 4 away with them
static void order(uint8_t what, uint8_t number) {
    io_connect_t bus = 0;
    uint8_t bytes[6] = { 2, 0, 0, 0, what, number };                        // an I2CMessage of two bytes, then these
    uint64_t in[2] = { 0x54, 1 }, out[3] = { 9 };
    uint32_t count = 3;
    kern_return_t result = open_service(kHeaderI2CService, &bus);
    if (!result) result = IOConnectCallMethod(bus, kI2CTransfer, in, 2, bytes, sizeof(bytes), out, &count, NULL, NULL);
    if (result || out[0]) check(false, "an order to the model");
    IOServiceClose(bus);
    usleep(20000);
}
#define sensors(what) order(13, what)

static io_connect_t gpio;

static void refused(void) {
    static const struct { uint64_t in[5]; const char *what; } wrong[] = {
        { { 0, BIT(WIRE), 0, 0, 0 }, "no kind" }, { { 4, BIT(WIRE), 0, 1, 0 }, "a kind that does not exist" }, { { 1, 0, 0, 0, 0 }, "no pin" },
        { { 1, BIT(WIRE) | BIT(DATA), 0, 0, 0 }, "two data pins" }, { { 1, BIT(28), 0, 0, 0 }, "a pin that does not exist" }, { { 1, BIT(WIRE), BIT(CLOCK), 0, 0 }, "1-Wire with a clock" },
        { { 1, BIT(WIRE), 0, 1, 0 }, "a reset with bits" }, { { 2, BIT(WIRE), 0, 0, 0 }, "no bits" }, { { 2, BIT(WIRE), 0, 65, 0 }, "65 bits" }, { { 2, BIT(WIRE), 0, 3, 8 }, "a bit too many" },
        { { 3, BIT(DATA), 0, 25, 0 }, "no clock" }, { { 3, BIT(DATA), BIT(DATA), 25, 0 }, "one pin for both" }, { { 3, BIT(DATA), BIT(CLOCK), 33, 0 }, "33 pulses" },
        { { 3, BIT(DATA), BIT(CLOCK), 25, 1 }, "a clock with bits" }, { { 3, BIT(DATA), BIT(CLOCK) | BIT(WIRE), 25, 0 }, "two clocks" }, { { 3, BIT(CLOCK), BIT(DATA), 25, 0 }, "exchanged pins" },
    };
    bool right = true;
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        kern_return_t got = timed(gpio, wrong[i].in[0], wrong[i].in[1], wrong[i].in[2], wrong[i].in[3], wrong[i].in[4], NULL);
        if (got == kIOReturnBadArgument) continue;
        printf("       %s: %x\n", wrong[i].what, got);
        right = false;
    }
    check(right, "what makes no sense is refused");
    write_pins(gpio, BIT(CLOCK), BIT(CLOCK));
    right = timed(gpio, kTimedClocked, BIT(DATA), BIT(CLOCK), 25, 0, NULL) == kIOReturnBadArgument;
    write_pins(gpio, BIT(CLOCK), 0);
    check(right, "a clock that is high at the start is refused");
    right = timed(gpio, kTimedReset, BIT(5), 0, 0, 0, NULL) == kIOReturnNotOpen && timed(gpio, kTimedClocked, BIT(DATA), BIT(5), 25, 0, NULL) == kIOReturnNotOpen;
    check(right, "no signals on a pin that is not claimed");
}

static bool is_ready(void) { return !(levels(gpio) & data_pin); }
static uint32_t all_late;
static bool strict;                                                         // on a Pi: late now and then at most

// The clock is held high: it is off, and begins anew with channel A
static void restart(void) {
    write_pins(gpio, clock_pin, clock_pin);
    usleep(100);
    write_pins(gpio, clock_pin, 0);
}

// Until a value is there that is not older than 5 ms: true, and when the data pin was last seen high. If it had been there for longer, `anew`.
// Time in which this program did not run is not the sensor's: `aside` (us) counts it, and the end moves by it, but never beyond 10 s in all.
// Idle virtual processors may sleep for 100 ms and more instead of 500 us, and then no value would ever be seen coming: after such a sleep this wait goes on without sleeping.
// Not with sched_yield(): that puts a thread aside for up to 10 ms if another one waits
static double aside, longest_aside;
static bool wait_ready(double *high, bool *anew) {
    double begin = now(), end = begin + (strict ? 1e6 : 5e6), last = 0, before = begin;
    bool awake = false;
    int looks = 0, gaps = 0, restarts = 0;
    for (*anew = false; now() < end; awake ? 0 : usleep(500)) {
        double time = now(), gap = time - before;
        before = time;
        looks++;
        if (gap > 5000) {
            gaps++;
            awake = true;
            aside += gap;
            longest_aside = gap > longest_aside ? gap : longest_aside;
            end = end + gap < begin + 10e6 ? end + gap : begin + 10e6;
        }
        if (!is_ready()) {
            last = time;
        } else if (last && now() - last < 5000) {
            *high = last;
            return true;
        } else {
            restart();
            restarts++;
            *anew = true;
            last = 0;
        }
    }
    printf("       no value in %.0f ms: %d looks, %d pauses above 5 ms, %d restarts\n", (now() - begin) / 1000, looks, gaps, restarts);
    return false;
}

// How long usleep(500) takes here, without any call to a driver
static void sleeps(void) {
    double all = 0, longest = 0;
    int long_ones = 0;
    for (int i = 0; i < 400; i++) {
        double begin = now();
        usleep(500);
        double took = now() - begin;
        all += took;
        longest = took > longest ? took : longest;
        long_ones += took > 5000;
    }
    printf("       400 sleeps of 0.5 ms without a driver: %.1f ms on average, at most %.0f ms, %d longer than 5 ms\n", all / 400000, longest / 1000, long_ones);
}

// Reads both sensors `times` times. With delays much may be late, but nothing may be wrong
static void conversation(int times, bool slow) {
    Wired wired = { gpio, wire_pin, 0 };
    Sensor wire = { sensor_calls, &wired, 0, 0, 0, 0 };
    uint64_t found[8] = { 0 };
    int count = -1, tries = 0, nobody = 0, wrong = 0, read = 0;
    while (count == -1 && tries++ < 200) count = wire_search(&wire, found, 8);
    printf("       found %d in %d tries: %016llx %016llx\n", count, tries, found[0], found[1]);
    check(count == 2 && (found[0] >> 8 & 0xffff) + (found[1] >> 8 & 0xffff) == 0x1234 + 0x9234, "both DS18B20 are found");
    if (count != 2) {                                                       // the rest is a test of its own
        found[0] = 0xd000000000123428;
        found[1] = 0x1b00000000923428;
    }
    int begun = -1;
    // It has begun only if a sensor says so: a command that got lost leaves the old temperature, with a right checksum
    uint64_t done = 1;
    for (tries = 0; (begun != 1 || done) && tries < 200; tries++) {
        nobody += (begun = wire_convert(&wire)) == 0;
        if (begun == 1 && !wire_read(&wire, 1, &done)) done = 1;
    }
    check(begun == 1 && !done, "they measure");
    usleep(900000);
    uint32_t before = wire.late;
    for (int i = 0; i < times; i++) {
        uint8_t bytes[9];
        int which = i % 2, got = wire_scratchpad(&wire, found[which], bytes);
        nobody += got == 0;
        wrong += got == -2;
        if (got != 1) continue;
        read++;
        int16_t raw = (int16_t)(bytes[0] | bytes[1] << 8);
        wrong += raw != ((found[which] >> 8 & 0xffff) == 0x1234 ? 0x0191 : -0x00a2);
    }
    printf("       %d of %d readings, %u late, %d wrong, %d times nobody, %u stuck, %u failed, at most %llu ns without interrupts\n", read, times, wire.late - before, wrong, nobody, wire.stuck,
           wire.failed, wire.longest);
    check(!wrong && !nobody && !wire.stuck && !wire.failed && read > (slow ? 0 : strict ? times * 9 / 10 : times / 2), slow ? "with delays: late, but never wrong, and never nobody" : "both temperatures are right");
    all_late += wire.late;
    check(!slow || wire.late > 0, "the delays were noticed, if there were any");
}

static void scales(int times, bool slow) {
    static const uint32_t words[] = { 0x123456, 0xfedcba, 0x800001 };
    Wired wired = { gpio, data_pin, clock_pin };
    Sensor sensor = { sensor_calls, &wired, 0, 0, 0, 0 };
    int read = 0, wrong = 0, waited = 0, old = 0;
    sleeps();
    aside = longest_aside = 0;
    uint32_t next = 0;                                                      // which word comes. After a late one the clock is held high, so that the sensor begins anew
    for (int i = 0; i < times; i++) {
        double high = 0;
        bool anew;
        waited += wait_ready(&high, &anew);
        next = anew ? 0 : next;
        uint32_t pulses = 25 + (uint32_t)i % 3, word, rest;
        bool got = scales_read(&sensor, pulses, &word, &rest);
        if (got && now() - high > 12000) {                                  // the next value may have come in the middle of it
            old++;
            restart();
            next = 0;
        } else if (got) {
            read++;
            if (word != words[next] || rest != (1u << (pulses - 24)) - 1) printf("       word %d: %06x, %x after it\n", i, word, rest);
            wrong += word != words[next] || rest != (1u << (pulses - 24)) - 1;
            next = pulses - 25;
        } else {
            restart();
            next = 0;
        }
    }
    all_late += sensor.late + (uint32_t)old;
    printf("       %d of %d words, %u late, %d too old, %d wrong, %u failed, at most %llu ns without interrupts\n", read, times, sensor.late, old, wrong, sensor.failed, sensor.longest);
    printf("       %d times no value came; while waiting this program was put aside for %.0f ms in all, at most %.0f ms at once\n", times - waited, aside / 1000, longest_aside / 1000);
    check(!wrong && !sensor.failed && waited == times && read > (slow ? 0 : strict ? times * 9 / 10 : times / 2), slow ? "HX711 with delays: late, but never wrong" : "the HX711's words are right, on all its channels");
}

static atomic_int stop, faults, rounds, asked;
static _Atomic double longest_wait;                                         // us

// The driver's own calls on other pins meanwhile, as fast as they go. Two or three threads on each pin: they only pull it low or let go
static void *others(void *argument) {
    int pin = 25 + (int)(intptr_t)argument % 3;
    while (!atomic_load(&stop)) {
        TimedResult result = { 9, 9, 9, 9 };
        bool right = !timed(gpio, kTimedOneWire, BIT(pin), 0, 16, 0xff00, &result) && result.outcome != kTimedStuck && result.seen == (0xff00 & ((1ull << result.done) - 1));
        if (!right) printf("       GPIO %d: outcome %u, %u bits, seen %llx\n", pin, result.outcome, result.done, result.seen);
        atomic_fetch_add(right ? &rounds : &faults, 1);
    }
    return NULL;
}

// Somebody who only wants a pin now and then: how long does he wait?
static void *asks(void *argument) {
    (void)argument;
    io_connect_t mine = 0;
    if (open_service(kHeaderGPIOService, &mine)) { atomic_fetch_add(&faults, 1); return NULL; }
    while (!atomic_load(&stop)) {
        double start = now();
        bool right = !claim(mine, BIT(5)) && !set_up(mine, BIT(5), kGPIOInput, kGPIOPullUp, 0) && !release(mine, BIT(5));
        double took = now() - start;
        atomic_fetch_add(right ? &asked : &faults, 1);
        if (took > atomic_load(&longest_wait)) atomic_store(&longest_wait, took);
        usleep(1000);
    }
    IOServiceClose(mine);
    return NULL;
}

static void together(void) {
    pthread_t threads[8];
    check(!claim(gpio, BIT(25) | BIT(26) | BIT(27)) && !set_up(gpio, BIT(25) | BIT(26) | BIT(27), kGPIOInput, kGPIOPullUp, 0), "three more pins");
    atomic_store(&stop, 0);
    for (intptr_t i = 0; i < 8; i++) pthread_create(&threads[i], NULL, i == 7 ? asks : others, (void *)i);
    conversation(20, true);
    scales(20, true);
    atomic_store(&stop, 1);
    for (int i = 0; i < 8; i++) pthread_join(threads[i], NULL);
    printf("       beside it %d calls of seven threads and %d of another one, %d with a fault; that one waited for %.1f ms at most, for three calls\n", atomic_load(&rounds), atomic_load(&asked),
           atomic_load(&faults), atomic_load(&longest_wait) / 1000);
    check(atomic_load(&rounds) > 0 && atomic_load(&asked) > 20 && !atomic_load(&faults), "eight threads beside it");
    check(atomic_load(&longest_wait) < 500e3, "nobody waits for long");
    release(gpio, BIT(25) | BIT(26) | BIT(27));
}

static atomic_int results[2];                                               // notOpen, and others that are not good
static void *sends(void *argument) {
    (void)argument;
    while (!atomic_load(&stop)) {
        kern_return_t got = timed(gpio, kTimedOneWire, BIT(WIRE), 0, 64, 0, NULL);
        if (got) atomic_fetch_add(&results[got != kIOReturnNotOpen && got != kIOReturnBadArgument], 1);
    }
    return NULL;
}

// The pin goes while bits are sent: the call ends with an error, and the pin is not left low
static void released(void) {
    pthread_t thread;
    HeaderPin before[kHeaderPins], pins[kHeaderPins];
    bool right = !release(gpio, BIT(WIRE)) && look(gpio, before);
    atomic_store(&stop, 0);
    pthread_create(&thread, NULL, sends, NULL);
    for (int i = 0; i < 50 && right; i++) {
        right = !claim(gpio, BIT(WIRE)) && !set_up(gpio, BIT(WIRE), kGPIOInput, kGPIOPullUp, 0);
        usleep(1000 + 137 * (unsigned)i);
        right = !release(gpio, BIT(WIRE)) && look(gpio, pins) && same_pin(&before[WIRE], &pins[WIRE]) && right;
        if (!right) printf("       round %d: function %u, output %u, pull %u, holder %u\n", i, pins[WIRE].function, pins[WIRE].output, pins[WIRE].pull, pins[WIRE].holder);
    }
    atomic_store(&stop, 1);
    pthread_join(thread, NULL);
    printf("       %d calls refused, %d with another error\n", atomic_load(&results[0]), atomic_load(&results[1]));
    check(right && atomic_load(&results[0]) > 0 && !atomic_load(&results[1]), "a pin that is released while bits are sent is what it was");
}

static void killed(const char *program) {
    HeaderPin before[kHeaderPins], pins[kHeaderPins];
    bool right = look(gpio, before);
    for (int i = 0; i < 20; i++) {
        pid_t child = fork();
        if (child == 0) {
            execl(program, program, "hold", NULL);
            _exit(1);
        }
        bool held = false, back = false;
        for (int k = 0; k < 500 && !held; k++) {
            usleep(10000);
            held = look(gpio, pins) && pins[WIRE].process == child;
        }
        usleep(20000 + 3100 * (unsigned)i);
        kill(child, SIGKILL);
        int status = 0;
        waitpid(child, &status, 0);
        for (int k = 0; k < 100 && !back; k++) {
            if (k) usleep(20000);
            back = look(gpio, pins) && same_pin(&before[WIRE], &pins[WIRE]);
        }
        if (!held || !back || !WIFSIGNALED(status)) {
            printf("       program %d: held %d, back %d, status %x\n", i, held, back, status);
            right = false;
        }
    }
    check(right, "20 programs killed while they send: the pin is what it was");
}

static int hold(void) {
    alarm(60);
    gpio = 0;
    if (open_service(kHeaderGPIOService, &gpio) || claim(gpio, BIT(WIRE)) || set_up(gpio, BIT(WIRE), kGPIOInput, kGPIOPullUp, 0)) return 1;
    while (!timed(gpio, kTimedOneWire, BIT(WIRE), 0, 64, 0, NULL)) { }
    return 1;
}

static void nobody(void) {
    TimedResult result = { 0, 0, 0, 0 };
    bool right = false;
    for (int i = 0; i < 100 && !right; i++) right = !timed(gpio, kTimedReset, BIT(WIRE), 0, 0, 0, &result) && result.outcome == kTimedDone && result.seen == 0;
    check(right, "without sensors nobody answers");
    set_up(gpio, BIT(WIRE), kGPIOInput, kGPIOPullDown, 0);
    right = !timed(gpio, kTimedReset, BIT(WIRE), 0, 0, 0, &result) && result.outcome == kTimedStuck;
    right = !timed(gpio, kTimedOneWire, BIT(WIRE), 0, 8, 0xff, &result) && result.outcome == kTimedStuck && result.done == 0 && right;
    set_up(gpio, BIT(WIRE), kGPIOInput, kGPIOPullUp, 0);
    check(right, "without a pull-up it says so");
}

// MARK: on a Pi

static void *busy(void *argument) {
    volatile uint64_t *number = argument;
    while (!atomic_load(&stop)) (*number)++;
    return NULL;
}

static int by_size(const void *a, const void *b) {
    uint64_t one = *(const uint64_t *)a, two = *(const uint64_t *)b;
    return one < two ? -1 : one > two;
}

// `right`: what has to be seen. A reset takes no bits, so there it is only that
static void measure(uint64_t pin, const char *how, uint32_t kind, uint32_t count, uint64_t right) {
    enum { TIMES = 2000 };
    static uint64_t longest[TIMES];
    uint32_t late = 0, stuck = 0, wrong = 0, failed = 0;
    double start = now();
    for (int i = 0; i < TIMES; i++) {
        TimedResult result = { 0, 0, 0, 0 };
        failed += timed(gpio, kind, pin, 0, count, kind == kTimedReset ? 0 : right, &result) != 0;
        late += result.outcome == kTimedLate;
        stuck += result.outcome == kTimedStuck;
        wrong += result.outcome == kTimedDone && result.seen != right;      // with nobody there a one stays a one, and nobody answers a reset
        longest[i] = result.longest;
    }
    double took = now() - start;
    qsort(longest, TIMES, sizeof(longest[0]), by_size);
    printf("       %s: %.0f us a call, %u of %d late, %u stuck, %u wrong; without interrupts: half up to %llu ns, 99 of 100 up to %llu, the longest %llu\n", how, took / TIMES, late, TIMES, stuck, wrong,
           longest[TIMES / 2], longest[TIMES * 99 / 100], longest[TIMES - 1]);
    check(!failed && !stuck && !wrong && late < TIMES / 10, how);          // more, and nobody can use it
}

static int on_a_pi(int number) {
    const uint64_t pin = BIT(number);
    if (number < 0 || number >= kHeaderPins || claim(gpio, pin)) {
        printf("GPIO %d is not to be had\ntimed-test: 0 ok, 1 failed\n", number);
        return 1;
    }
    HeaderPin before[kHeaderPins], pins[kHeaderPins];
    look(gpio, before);
    uint32_t joined[kHeaderPins];
    check(wires_look(gpio, (uint32_t)pin, joined) == pin, "nothing holds the pin");
    if (!bad) {
        set_up(gpio, pin, kGPIOInput, kGPIOPullUp, 0);
        measure(pin, "quiet, 16 ones", kTimedOneWire, 16, 0xffff);
        measure(pin, "quiet, a reset", kTimedReset, 0, 0);
        pthread_t threads[8];
        uint64_t numbers[8] = { 0 };
        int processors = (int)sysconf(_SC_NPROCESSORS_ONLN);
        processors = processors > 8 ? 8 : processors;
        atomic_store(&stop, 0);
        for (int i = 0; i < processors; i++) pthread_create(&threads[i], NULL, busy, &numbers[i]);
        measure(pin, "all processors busy, 16 ones", kTimedOneWire, 16, 0xffff);
        measure(pin, "all processors busy, a reset", kTimedReset, 0, 0);
        atomic_store(&stop, 1);
        for (int i = 0; i < processors; i++) pthread_join(threads[i], NULL);
    }
    check(!release(gpio, pin) && look(gpio, pins) && pins[number].holder != kPinApp && !pins[number].output, "the pin is given back, and nobody drives it");
    return bad != 0;
}

static void keep(int number, int seconds) {
    const uint64_t pin = BIT(number);
    if (number < 0 || number >= kHeaderPins || seconds < 1 || seconds > 60 || claim(gpio, pin)) {
        check(false, "a pin that is free, and 1 to 60 seconds");
        return;
    }
    HeaderPin pins[kHeaderPins];
    look(gpio, pins);
    uint32_t joined[kHeaderPins];
    check(wires_look(gpio, (uint32_t)pin, joined) == pin, "nothing holds the pin");
    if (!bad) {
        set_up(gpio, pin, kGPIOInput, kGPIOPullUp, 0);
        uint32_t resets = 0, late = 0, other = 0;
        double start = now();
        while (now() - start < seconds * 1e6) {
            TimedResult result = { 0, 0, 0, 0 };
            other += timed(gpio, kTimedReset, pin, 0, 0, 0, &result) != 0 || result.outcome == kTimedStuck || (result.outcome == kTimedDone && result.seen);
            late += result.outcome == kTimedLate;
            resets++;
        }
        printf("       %u resets in %d s, %u late, %u stuck, wrong or refused\n", resets, seconds, late, other);
        check(resets > 0 && !other && late < resets / 10, "resets without a pause");
    }
    check(!release(gpio, pin) && look(gpio, pins) && pins[number].holder != kPinApp && !pins[number].output, "the pin is given back, and nobody drives it");
}

static void with_a_pico(bool played) {
    strict = !played;
    if (played) {
        sensors(1);
    } else {
        wire_pin = BIT(PICO_WIRE);
        data_pin = BIT(PICO_DATA);
        clock_pin = BIT(PICO_CLOCK);
    }
    const uint64_t all = wire_pin | data_pin | clock_pin;
    if (claim(gpio, all)) {
        check(false, "GPIO 2, 3 and 18 are free (is I2C1, SPI1 or a program on them?)");
        return;
    }
    HeaderPin before[kHeaderPins], pins[kHeaderPins];
    look(gpio, before);
    set_up(gpio, wire_pin | data_pin, kGPIOInput, kGPIOPullUp, 0);
    uint32_t joined[kHeaderPins];
    bool right = wires_look(gpio, (uint32_t)clock_pin, joined) == clock_pin;
    check(right, "nobody holds GPIO 18");
    TimedResult result = { 0, 0, 0, 0 };
    bool answered = false;
    for (int i = 0; i < 20 && !answered; i++) answered = !timed(gpio, kTimedReset, wire_pin, 0, 0, 0, &result) && result.outcome == kTimedDone && result.seen;
    check(answered, "the Pico's sensors answer on GPIO 2");
    if (right && answered) {
        set_up(gpio, clock_pin, kGPIOOutput, kGPIOPullNone, 0);
        restart();
        printf("       quiet\n");
        conversation(200, false);
        scales(300, false);
        measure(wire_pin, "quiet, a reset", kTimedReset, 0, 1);
        pthread_t threads[8];
        uint64_t numbers[8] = { 0 };
        int processors = (int)sysconf(_SC_NPROCESSORS_ONLN);
        processors = processors > 8 ? 8 : processors;
        atomic_store(&stop, 0);
        for (int i = 0; i < processors; i++) pthread_create(&threads[i], NULL, busy, &numbers[i]);
        printf("       all processors busy\n");
        strict = false;
        conversation(200, false);
        scales(300, false);
        measure(wire_pin, "all processors busy, a reset", kTimedReset, 0, 1);
        atomic_store(&stop, 1);
        for (int i = 0; i < processors; i++) pthread_join(threads[i], NULL);
    }
    printf("       now ask the Pico \"how\": its number of what is wrong belongs to this result\n");
    set_up(gpio, clock_pin, kGPIOInput, kGPIOPullDown, 0);
    right = !release(gpio, all) && look(gpio, pins);
    for (int i = 0; i < kHeaderPins; i++) right = right && (!(all >> i & 1) || (!pins[i].output && pins[i].holder != kPinApp));
    check(right, "the pins are given back, and nobody of us drives them");
}

int main(int count, char **arguments) {
    if (count > 1 && !strcmp(arguments[1], "hold")) return hold();
    if (count > 1 && !strcmp(arguments[1], "sleeps")) {
        for (int i = 0; i < 5; i++) sleeps();
        return 0;
    }
    signal(SIGALRM, too_long);
    alarm(900);
    if (open_service(kHeaderGPIOService, &gpio)) {
        printf("RP1GPIO does not open\ntimed-test: 0 ok, 1 failed\n");
        return 1;
    }
    if (count > 2 && !strcmp(arguments[1], "pi")) {
        alarm(120);
        on_a_pi(atoi(arguments[2]));
    } else if (count == 4 && !strcmp(arguments[1], "keep")) {
        alarm(90);
        keep(atoi(arguments[2]), atoi(arguments[3]));
    } else if ((count == 2 || (count == 3 && !strcmp(arguments[2], "played"))) && !strcmp(arguments[1], "pico")) {
        alarm(count == 2 ? 180 : 600);
        with_a_pico(count == 3);
        if (count == 3) sensors(4);
    } else if (count > 1) {
        printf("timed-test, timed-test pi <pin>, timed-test pico, timed-test keep <pin> <seconds>, timed-test sleeps\n");
        return 2;
    } else {
        HeaderPin before[kHeaderPins], pins[kHeaderPins];
        const uint64_t all = BIT(WIRE) | BIT(CLOCK) | BIT(DATA);
        look(gpio, before);
        check(timed(gpio, kTimedReset, BIT(WIRE), 0, 0, 0, NULL) == kIOReturnNotOpen, "without a claim it is refused");
        if (claim(gpio, all)) {
            printf("a pin is taken\ntimed-test: 0 ok, 1 failed\n");
            return 1;
        }
        bool right = !set_up(gpio, BIT(WIRE) | BIT(DATA), kGPIOInput, kGPIOPullUp, 0) && !set_up(gpio, BIT(CLOCK), kGPIOOutput, kGPIOPullNone, 0);
        check(right, "the pins are claimed and set up");
        refused();
        sensors(5);
        nobody();
        sensors(1);
        conversation(40, false);
        scales(30, false);
        printf("       late %u times until the report\n", all_late);
        sensors(3);
        sensors(2);
        conversation(200, true);
        scales(100, true);
        together();
        printf("       late %u times until the report\n", all_late);
        sensors(3);
        sensors(1);
        usleep(100000);
        released();
        killed(arguments[0]);
        sensors(4);
        right = !release(gpio, BIT(CLOCK) | BIT(DATA)) && look(gpio, pins);
        for (int i = 0; i < kHeaderPins; i++) right = same_pin(&before[i], &pins[i]) && right;
        check(right, "all pins are as before");
    }
    IOServiceClose(gpio);
    printf("timed-test: %d ok, %d failed\n", good, bad);
    return bad != 0;
}
