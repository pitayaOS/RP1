// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  pwm-test.c: calls RP1Header's PWM as an app does. As root.
//
//  pwm-test            everything, in macOS in QEMU, where i2c-plugin.cpp plays the controller; the times there are rough
//  pwm-test joined     in QEMU, with a wire between GPIO 12 and 13 as on the Pis for these tests: they must never drive at the same time
//  pwm-test pi [18] [19]       on a Pi: GPIO 12 and 13, and those of the other two that are named. The same as without a word, with narrow limits and faster signals. No wire is needed: a pin sees its own edges.
//                      It looks first what is connected (wires.h), and leaves out what something holds; of joined pins only one drives at a time.
//                      What it drives, 12 mA or less: GPIO 12, 13, 18, 19 one after the other (signals); all of them that are not joined (together, many_at_once);
//                      12 (changes, rights); 13 (killed); 13 and 18 (claims), and there SPI1 is asked for and refused.
//                      Where the Pico of Tools/Pico is wired, 19 is never named, as it is the Pico's output: if one answers on I2C1 this is refused, and 18 too if it is not off.
//  pwm-test pico       on a Pi with that Pico, after its "on": only GPIO 18, while the Pico measures the signal with its own clock. It begins only if the Pico says that it is off
//  pwm-test wire <0|1>         in QEMU: that wire is away or there, to try "pi" with it. There 19 is refused, as the device at 0x54 answers like a Pico, and the narrow limits do not hold
//  pwm-test hold <keep>        claims GPIO 13, starts a signal, and waits to be killed; with 1 the pin stays as it is afterwards
//  pwm-test tone <pin> <cycle> <pulse> <seconds>       one signal, in nanoseconds, for something that measures it from outside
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
#include "pico.h"
#include "wires.h"

enum { A = 12, B = 13, C = 18, D = 19, MINE = 1 << A | 1 << B | 1 << C | 1 << D };
static bool pi;
static int good, bad;
static io_connect_t gpio, pwm;
static uint32_t allowed = MINE, usable, apart, joined[kHeaderPins];         // pins that nothing holds; those that may drive at the same time

static bool check(bool right, const char *what) {
    right ? good++ : bad++;
    printf("%s %s\n", right ? "ok    " : "FAILED", what);
    fflush(stdout);
    return right;
}

static double ms(uint64_t ticks) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    return (double)ticks * base.numer / base.denom / 1e6;
}

static kern_return_t open_service(const char *class, uint32_t type, io_connect_t *connection) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(class));
    if (!service) return kIOReturnNotFound;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), type, connection);
    IOObjectRelease(service);
    return result;
}

static kern_return_t call(io_connect_t to, uint32_t selector, uint32_t count, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    uint64_t in[] = { a, b, c, d };
    return IOConnectCallMethod(to, selector, in, count, NULL, 0, NULL, NULL, NULL, NULL);
}
static kern_return_t claim(io_connect_t by, uint64_t pins) { return call(by, kGPIOClaim, 1, pins, 0, 0, 0); }
static kern_return_t release(io_connect_t by, uint64_t pins) { return call(by, kGPIORelease, 1, pins, 0, 0, 0); }
static kern_return_t set_up(uint64_t pins, uint64_t direction, uint64_t pull, uint64_t levels) { return call(gpio, kGPIOSetUp, 4, pins, direction, pull, levels); }
static kern_return_t stop(uint64_t pins) { return call(pwm, kPWMStop, 1, pins, 0, 0, 0); }
static kern_return_t set_all(const PWMSignal *signals, size_t count) { return IOConnectCallMethod(pwm, kPWMSet, NULL, 0, signals, count * sizeof(PWMSignal), NULL, NULL, NULL, NULL); }
static kern_return_t set(uint8_t pin, uint64_t cycle, uint64_t pulse, uint8_t inverted) {
    return set_all(&(PWMSignal){ .cycle = cycle, .pulse = pulse, .pin = pin, .inverted = inverted }, 1);
}

static HeaderPin look(uint32_t pin) {
    HeaderPin pins[kHeaderPins] = { 0 };
    size_t size = sizeof(pins);
    IOConnectCallMethod(gpio, kGPIOLook, NULL, 0, NULL, 0, NULL, NULL, pins, &size);
    return pins[pin];
}

static HeaderPin first[kHeaderPins];
static bool as_before(void) {
    for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
        if (!(MINE & 1u << pin)) continue;
        HeaderPin now = look(pin);
        for (int i = 0; i < 100 && now.holder != first[pin].holder; i++) {
            usleep(20000);
            now = look(pin);
        }
        now.level = first[pin].level;                       // nothing may be connected
        if (memcmp(&now, &first[pin], sizeof(now))) {
            printf("       pin %u is not what it was: function %u, holder %u, output %u, blind %u\n", pin, now.function, now.holder, now.output, now.blind);
            return false;
        }
    }
    return true;
}

// MARK: measuring

typedef struct { uint32_t cycles, odd, events; double cycle, shortest, longest, high, least, most; } Seen;      // ms

/// The queue keeps the edges that nobody has fetched, also of a pin that is no longer watched. Before a pin is watched, so that they do not pass for its own
static void forget_edges(void) {
    static HeaderEvent events[kGPIOEventsAtOnce];
    uint64_t none = 0, said[2] = { 1 };
    while (said[0]) {
        uint32_t count = 2;
        size_t size = sizeof(events);
        if (IOConnectCallMethod(gpio, kGPIOWait, &none, 1, NULL, 0, said, &count, events, &size)) return;
    }
}

/// Listens to a pin's own edges. For whole cycles, from rise to rise; an event that is no clean edge begins anew.
static Seen listen(uint8_t pin, double length) {
    static HeaderEvent events[kGPIOEventsAtOnce];
    Seen seen = { .shortest = 1e9, .least = 1e9 };
    uint64_t in[3] = { 1u << pin, kGPIOEdgesBoth, 0 }, rise = 0, fall = 0, begun = mach_absolute_time();
    uint64_t real;
    uint32_t count = 1;
    double high = 0, whole = 0;
    forget_edges();
    if (IOConnectCallMethod(gpio, kGPIOEdges, in, 3, NULL, 0, &real, &count, NULL, NULL)) return seen;
    while (ms(mach_absolute_time() - begun) < length) {
        uint64_t limit = 50000000, said[2];
        size_t size = sizeof(events);
        count = 2;
        if (IOConnectCallMethod(gpio, kGPIOWait, &limit, 1, NULL, 0, said, &count, events, &size)) break;
        for (uint64_t i = 0; i < said[0]; i++) {
            const HeaderEvent *event = &events[i];
            if (event->pin != pin) {
                continue;
            }
            seen.events++;
            if (event->flags) {
                seen.odd++;
                rise = fall = 0;
            } else if (event->level) {
                if (rise && fall) {
                    double cycle = ms(event->time - rise), up = ms(fall - rise);
                    seen.cycles++;
                    seen.shortest = cycle < seen.shortest ? cycle : seen.shortest;
                    seen.longest = cycle > seen.longest ? cycle : seen.longest;
                    seen.least = up < seen.least ? up : seen.least;
                    seen.most = up > seen.most ? up : seen.most;
                    high += up;
                    whole += cycle;
                }
                rise = event->time;
                fall = 0;
            } else {
                fall = event->time;
            }
        }
    }
    in[1] = kGPIOEdgesNone;
    count = 1;
    IOConnectCallMethod(gpio, kGPIOEdges, in, 3, NULL, 0, &real, &count, NULL, NULL);
    if (seen.cycles) {
        seen.high = high / seen.cycles;
        seen.cycle = whole / seen.cycles;
    }
    return seen;
}

/// The mean of a cycle and of a pulse. Each edge is told when somebody has seen it: late, by a few microseconds on a Pi, and by whatever the Mac does in QEMU.
static double last_cycle;                                   // the mean that sounds() has measured, in ms

static bool sounds(uint8_t pin, uint64_t cycle, uint64_t pulse, double length, const char *what) {
    Seen seen = listen(pin, length);
    double wanted = cycle / 1e6, up = pulse / 1e6;
    last_cycle = seen.cycle;
    bool right = seen.cycles >= length / wanted * 0.8 - 2;
    if (pi) {
        right = right && seen.odd <= 1 + seen.cycles / 500 && seen.cycle > wanted * 0.9997 - 0.02 / seen.cycles && seen.cycle < wanted * 1.0003 + 0.02 / seen.cycles && seen.high > up - 0.004 && seen.high < up + 0.004;
    } else {
        right = right && seen.odd <= 3 && seen.cycle > wanted * 0.9 && seen.cycle < wanted * 1.1 && seen.high > up - 1.5 && seen.high < up + 1.5;
    }
    printf("       pin %u: %u cycles of %.5f ms (%.4f to %.4f), high for %.5f ms (%.4f to %.4f), %u odd events; asked for %.5f and %.5f\n", pin, seen.cycles, seen.cycle, seen.shortest, seen.longest, seen.high, seen.least,
           seen.most, seen.odd, wanted, up);
    return check(right, what);
}

static bool steady(uint8_t pin, bool level) {
    for (int i = 0; i < 2000; i++) {
        uint64_t levels = 0;
        uint32_t count = 1;
        IOConnectCallMethod(gpio, kGPIORead, NULL, 0, NULL, 0, &levels, &count, NULL, NULL);
        if ((levels >> pin & 1) != level) return false;
    }
    return true;
}

// MARK: the parts

static void calls(void) {
    io_connect_t other = 0;
    check(open_service(kHeaderPWMService, 1, &other) == kIOReturnUnsupported, "another type is refused");
    uint64_t out[2] = { 0 };
    uint32_t count = 2;
    check(!IOConnectCallMethod(pwm, kHeaderInterface, NULL, 0, NULL, 0, out, &count, NULL, NULL) && out[0] == kHeaderVersion && out[1] == kPWMSelectors, "the interface");
    check(call(pwm, kPWMSelectors, 0, 0, 0, 0, 0) == kIOReturnUnsupported, "a call that does not exist");
    check(set(A, 1000000, 500000, 0) == kIOReturnNotOpen && stop(1 << A) == kIOReturnNotOpen, "a pin that is not claimed gets no signal");
    check(!claim(gpio, MINE), "four pins are claimed");
    check(set(A, 999, 0, 0) == kIOReturnBadArgument && set(A, kPWMLongest + 1, 0, 0) == kIOReturnBadArgument && set(A, 1000, 1001, 0) == kIOReturnBadArgument && set(A, 1000, 500, 2) == kIOReturnBadArgument &&
          set(17, 1000, 500, 0) == kIOReturnBadArgument && set(255, 1000, 500, 0) == kIOReturnBadArgument, "wrong numbers, and pins that have none");
    PWMSignal many[5] = { { 1000000, 500000, A, 0, { 0 } }, { 1000000, 500000, B, 0, { 0 } }, { 1000000, 500000, C, 0, { 0 } }, { 1000000, 500000, D, 0, { 0 } }, { 1000000, 500000, A, 0, { 0 } } };
    check(set_all(many, 5) == kIOReturnBadArgument && set_all(many, 0) == kIOReturnBadArgument && set_all((PWMSignal[]){ many[0], many[0] }, 2) == kIOReturnBadArgument, "five, none, and one pin twice");
    check(IOConnectCallMethod(pwm, kPWMSet, NULL, 0, many, sizeof(PWMSignal) - 1, NULL, NULL, NULL, NULL) == kIOReturnBadArgument &&
          IOConnectCallMethod(pwm, kPWMSet, NULL, 0, many, sizeof(PWMSignal) + 1, NULL, NULL, NULL, NULL) == kIOReturnBadArgument, "a size that is no whole signal");
    PWMSignal both[2] = { many[0], { 1000000, 500000, 14, 0, { 0 } } };
    check(set_all(both, 2) == kIOReturnNotOpen && look(A).function == first[A].function, "if one is refused, none begins");
    both[0].pin = C;
    check(set_all(both, 2) == kIOReturnBadArgument, "14 and 18 have the same signal");
    check(stop(0) == kIOReturnBadArgument && stop(1u << 28) == kIOReturnBadArgument && stop(1ull << 40) == kIOReturnBadArgument && !stop(1 << A), "stopping no pin, and one without a signal");
    check(!release(gpio, MINE) && as_before(), "nothing has changed on the pins");
}

static void signals(void) {
    check(!claim(gpio, MINE), "claimed");
    static const uint64_t slow[][2] = { { 20000000, 1500000 }, { 20000000, 2000000 }, { 10000000, 5000000 }, { 40000000, 30000000 } };
    static const uint64_t fast[][2] = { { 1000000, 250000 }, { 1000000, 900000 }, { 500000, 100000 }, { 250000, 125000 } };
    static const uint8_t pins[] = { A, B, C, D };
    for (int i = 0; i < 4; i++) {
        uint8_t pin = pins[i];
        if (!(usable & 1u << pin)) {
            printf("       GPIO %u is left out\n", pin);
            continue;
        }
        check(!set(pin, slow[i][0], slow[i][1], 0) && look(pin).output && !look(pin).blind && look(pin).function == (pin < 16 ? 0 : 3), "a signal begins, and its pin can be read");
        sounds(pin, slow[i][0], slow[i][1], pi ? 4000 : 1500, "its cycle and its pulse");
        if (pi) {
            const double slower = last_cycle / (slow[i][0] / 1e6);
            check(!set(pin, fast[i][0], fast[i][1], 0), "a faster one, from the end of the cycle on");
            usleep(50000);
            sounds(pin, fast[i][0], fast[i][1], 4000, "its cycle and its pulse");
            // Whatever the clocks are: a tick too many in each cycle shows in the fast signal and hardly in the slow one
            const double more = slower > 0 ? (last_cycle / (fast[i][0] / 1e6) / slower - 1) * fast[i][0] / 20 : 99;
            printf("       %.3f ticks more in each cycle than asked for\n", more);
            check(more > -0.4 && more < 0.4, "a cycle has the right number of ticks");
        }
        check(!stop(1u << pin) && !look(pin).output && look(pin).function == first[pin].function, "stopped");
    }
    // A long cycle that is given up must not be in the way of the next one
    check(!set(A, 80000000000, 40000000000, 0) && steady(A, true) && !stop(1 << A) && !set(A, 10000000, 3000000, 0), "after a cycle of 80 seconds");
    sounds(A, 10000000, 3000000, 1000, "the next signal is there at once");
    check(!set(A, 10000000, 3000000, 1), "the other way round");
    usleep(30000);
    sounds(A, 10000000, 7000000, 1000, "is high while there is no pulse");
    check(!set(A, 10000000, 0, 0) && usleep(30000) == 0 && steady(A, false) && !set(A, 10000000, 10000000, 0) && usleep(30000) == 0 && steady(A, true), "no pulse and nothing but pulse are steady levels");
    // A gap of one tick, 20 ns, is far too short for whoever looks at the level, but the pin's edge detector may see it: so first whether it does, and then that there is none
    static const uint64_t ends[] = { 999980, 1000000, 20, 0 };
    uint32_t seen[4];
    bool taken = true;
    for (int i = 0; i < 4; i++) {
        taken = !set(A, 1000000, ends[i], 0) && usleep(30000) == 0 && taken;
        seen[i] = listen(A, 300).events;
    }
    printf("       events in 300 cycles: %u with a gap of one tick, %u with a full pulse, %u with a pulse of one tick, %u with none\n", seen[0], seen[1], seen[2], seen[3]);
    check(taken && seen[1] == 0 && seen[3] == 0, "not one edge at either end");
    check(seen[0] > 100 && seen[2] > 100, "and one tick would have been seen");
    check(!set(A, 1000, 1000, 0) && usleep(30000) == 0 && steady(A, true) && !set(A, 1000, 0, 1) && usleep(1000) == 0 && steady(A, true), "also at a microsecond, and inverted");
    check(!release(gpio, MINE) && as_before(), "released: the pins are what they were");
}

/// Four that begin in the same moment
static void together(void) {
    static HeaderEvent events[kGPIOEventsAtOnce];
    check(!claim(gpio, MINE), "claimed");
    PWMSignal all[4];
    int some = 0;
    for (uint8_t pin = 0; pin < kHeaderPins; pin++) {
        if (apart & 1u << pin) all[some] = (PWMSignal){ .cycle = 20000000, .pulse = 4000000 * (uint64_t)(some + 1), .pin = pin }, some++;
    }
    if (!check(some > 1 && !set_all(all, (size_t)some), "signals begin together on all pins that are not joined")) {
        release(gpio, MINE);
        return;
    }
    printf("       pins %07x\n", apart);
    usleep(30000);
    forget_edges();
    uint64_t in[3] = { apart, kGPIOEdgesRising, 0 }, real, rises[4] = { 0 };
    uint32_t count = 1;
    IOConnectCallMethod(gpio, kGPIOEdges, in, 3, NULL, 0, &real, &count, NULL, NULL);
    double begun = ms(mach_absolute_time()), widest = 0;
    int rounds = 0;
    while (ms(mach_absolute_time()) - begun < 1000) {
        uint64_t limit = 50000000, said[2];
        size_t size = sizeof(events);
        count = 2;
        if (IOConnectCallMethod(gpio, kGPIOWait, &limit, 1, NULL, 0, said, &count, events, &size)) break;
        for (uint64_t i = 0; i < said[0]; i++) {
            if (!events[i].level) continue;
            for (int k = 0; k < some; k++) {
                if (all[k].pin == events[i].pin) rises[k] = events[i].time;
            }
            uint64_t low = ~0ull, high = 0;
            for (int k = 0; k < some; k++) {
                low = rises[k] < low ? rises[k] : low;
                high = rises[k] > high ? rises[k] : high;
            }
            if (low && ms(high - low) < 10) {               // all of one cycle
                widest = ms(high - low) > widest ? ms(high - low) : widest;
                rounds++;
                memset(rises, 0, sizeof(rises));
            }
        }
    }
    printf("       %d cycles, all rises within %.4f ms\n", rounds, widest);
    check(rounds > 30 && widest < (pi ? 0.03 : 5), "they rise together");
    check(!stop(1u << all[1].pin) && look(all[0].pin).output && !look(all[1].pin).output && look(all[some - 1].pin).output == (some > 2), "one stops, and the others go on");
    in[1] = kGPIOEdgesNone;
    count = 1;
    IOConnectCallMethod(gpio, kGPIOEdges, in, 3, NULL, 0, &real, &count, NULL, NULL);
    check(!release(gpio, MINE) && as_before(), "released: the pins are what they were");
}

/// Every cycle is an old one or a new one while the pulse changes all the time. An interrupt that comes late looks like two wrong cycles, so a few are allowed;
/// the Pico (measured) sees each one as it is.
static void changes(void) {
    if (!pi) return;
    static HeaderEvent events[kGPIOEventsAtOnce];
    check(!claim(gpio, 1 << A) && !set(A, 1000000, 200000, 0), "a signal of 1 kHz");
    uint64_t in[3] = { 1 << A, kGPIOEdgesBoth, 0 }, real, rise = 0, fall = 0, pulse = 200000, before = pulse;
    uint32_t count = 1, cycles = 0, wrong = 0, sets = 0;
    forget_edges();
    IOConnectCallMethod(gpio, kGPIOEdges, in, 3, NULL, 0, &real, &count, NULL, NULL);
    double begun = ms(mach_absolute_time());
    while (ms(mach_absolute_time()) - begun < 5000) {
        uint64_t limit = 3500000, said[2];
        size_t size = sizeof(events);
        count = 2;
        if (IOConnectCallMethod(gpio, kGPIOWait, &limit, 1, NULL, 0, said, &count, events, &size)) break;
        for (uint64_t i = 0; i < said[0]; i++) {
            if (events[i].flags) {
                rise = 0;
            } else if (!events[i].level) {
                fall = events[i].time;
            } else {
                if (rise && fall > rise) {
                    double cycle = ms(events[i].time - rise), up = ms(fall - rise);
                    bool right = cycle > 0.97 && cycle < 1.03 && ((up > before / 1e6 - 0.03 && up < before / 1e6 + 0.03) || (up > pulse / 1e6 - 0.03 && up < pulse / 1e6 + 0.03));
                    if (!right && wrong++ < 5) printf("       a cycle of %.4f ms with %.4f high, between %.4f and %.4f\n", cycle, up, before / 1e6, pulse / 1e6);
                    cycles++;
                }
                rise = events[i].time;
            }
        }
        if (cycles / 5 > sets) {                            // after some cycles, so that at most one change is under way
            sets++;
            before = pulse;
            pulse = 100000 + (uint64_t)random() % 800000;
            set(A, 1000000, pulse, 0);
        }
    }
    printf("       %u cycles, %u changes, %u wrong\n", cycles, sets, wrong);
    check(cycles > 4500 && sets > 500 && wrong <= 10, "every cycle has the old pulse or the new one");
    check(!release(gpio, 1 << A) && as_before(), "released");
}

static void claims(void) {
    io_connect_t more = 0, second = 0, spi = 0;
    check(!claim(gpio, 1 << B | 1 << C) && !set(B, 1000000, 500000, 0), "a signal");
    check(!open_service(kHeaderPWMService, 0, &second) && !IOServiceClose(pwm) && look(B).function == 0 && look(B).output, "the connection that began it closes: it goes on, as it belongs to the claim");
    pwm = second;
    check(!call(gpio, kGPIOWrite, 2, 1 << B, 1 << B, 0, 0) && look(B).function == 0, "a write goes into the latch, and the signal goes on");
    check(!set_up(1 << B, kGPIOAsIs, kGPIOPullUp, 0) && look(B).function == 0 && look(B).pull == kGPIOPullUp, "a new pull as well");
    check(!set_up(1 << B, kGPIOOutput, kGPIOPullNone, 1 << B) && look(B).function == 5 && steady(B, true), "kGPIOSetUp ends it");
    check(!set(B, 1000000, 500000, 0) && !stop(1 << B) && look(B).function == 5 && steady(B, true), "and kPWMStop goes back to that");
    check(!set(B, 1000000, 500000, 0) && !open_service(kHeaderGPIOService, 0, &more) && !claim(more, 1 << B) && !release(gpio, 1 << B) && look(B).function == 0, "another connection has the claim too: it goes on");
    check(!release(more, 1 << B) && !look(B).output, "the last one lets go: it ends");
    IOServiceClose(more);
    if (!(usable & 1 << C) || joined[C] & 1 << B) {
        printf("       GPIO 18 is left out\n");
        check(!release(gpio, 1 << C) && as_before(), "released");
        return;
    }
    // SPI1's first chip select is GPIO 18
    CFMutableDictionaryRef matching = IOServiceMatching(kHeaderSPIService);
    io_iterator_t all = 0;
    io_service_t bus;
    bool found = false;
    IOServiceGetMatchingServices(kIOMainPortDefault, matching, &all);
    while ((bus = IOIteratorNext(all))) {
        CFTypeRef name = IORegistryEntryCreateCFProperty(bus, CFSTR(kHeaderNameProperty), NULL, 0);
        if (!found && name && CFEqual(name, CFSTR("SPI1"))) found = !IOServiceOpen(bus, mach_task_self(), 0, &spi);
        if (name) CFRelease(name);
        IOObjectRelease(bus);
    }
    IOObjectRelease(all);
    check(found && !set(C, 1000000, 500000, 0) && call(spi, kSPISetUp, 4, 0, 0, 1000000, 0) != kIOReturnSuccess && look(C).function == 3, "SPI1 does not get its chip select while the pin has a signal");
    check(!release(gpio, 1 << C) && as_before(), "released: the pins are what they were");
    IOServiceClose(spi);
}

static bool hold_dies(const char *program, const char *keep) {
    pid_t child = fork();
    if (child == 0) {
        execl(program, program, "hold", keep, NULL);
        _exit(1);
    }
    bool has = false;
    for (int i = 0; i < 200 && !has; i++) {
        usleep(20000);
        has = look(B).output && look(B).function == 0;
    }
    kill(child, SIGKILL);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) { }
    return has && WIFSIGNALED(status);
}

static void killed(const char *program) {
    for (int i = 0; i < 5; i++) check(hold_dies(program, "0") && as_before(), "a program with a signal is killed: it ends, and the pin goes back");
    check(hold_dies(program, "1"), "one is killed that wanted its pin to stay");
    for (int i = 0; i < 100 && look(B).holder != kPinLeft; i++) usleep(20000);
    check(look(B).holder == kPinLeft && look(B).function == 0 && look(B).output, "the signal stays, and the pin is free");
    check(!claim(gpio, 1 << B) && look(B).function == 0, "who claims it finds it running");
    sounds(B, 10000000, 2000000, 1000, "as it was");
    check(!set(B, 20000000, 15000000, 0) && usleep(50000) == 0, "it can be changed");
    sounds(B, 20000000, 15000000, 1000, "to another one");
    check(!release(gpio, 1 << B) && look(B).holder == kPinLeft && look(B).function == 0 && usleep(50000) == 0 && !claim(gpio, 1 << B), "and comes back afterwards");
    sounds(B, 10000000, 2000000, 1000, "as it was left");
    check(!stop(1 << B) && !look(B).output && !release(gpio, 1 << B) && look(B).output && look(B).function == 0, "also after a stop");
    check(!claim(gpio, 1 << B) && !call(gpio, kGPIOPutBack, 1, 1 << B, 0, 0, 0) && !release(gpio, 1 << B) && as_before(), "kGPIOPutBack ends it for good");
}

static void rights(void) {
    pid_t child = fork();
    if (child == 0) {
        io_connect_t none = 0;
        if (setgid((gid_t)-2) || setuid((uid_t)-2)) _exit(9);
        _exit(open_service(kHeaderPWMService, 0, &none) == kIOReturnNotPrivileged ? 0 : 1);
    }
    int status = 0;
    waitpid(child, &status, 0);
    check(status == 0, "a user who is not at the screen may not use PWM");
    check(!claim(gpio, 1 << A) && !set(A, 1000000, 500000, 0), "a signal");
    child = fork();
    if (child == 0) {
        io_connect_t mine = 0;
        if (open_service(kHeaderPWMService, 0, &mine)) _exit(2);
        pwm = mine;
        _exit(set(A, 1000000, 100000, 0) == kIOReturnNotOpen && stop(1 << A) == kIOReturnNotOpen ? 0 : 1);
    }
    waitpid(child, &status, 0);
    check(status == 0 && look(A).function == 0, "another process neither changes nor stops it");
    check(!release(gpio, 1 << A) && as_before(), "released");
}

static atomic_bool over;
static atomic_uint done, wrong;

static void *hammer(void *argument) {
    uint8_t pin = (uint8_t)(uintptr_t)argument;
    unsigned seed = pin;
    while (!atomic_load(&over)) {
        io_connect_t mine = 0;
        if (open_service(kHeaderGPIOService, 0, &mine) || claim(mine, 1u << pin)) atomic_fetch_add(&wrong, 1);
        for (int i = 0; i < 20; i++) {
            uint64_t cycle = 1000 + (uint64_t)rand_r(&seed) % 100000;
            if (set(pin, cycle, (uint64_t)rand_r(&seed) % (cycle + 1), rand_r(&seed) & 1) || (i % 5 == 4 && stop(1u << pin))) atomic_fetch_add(&wrong, 1);
            atomic_fetch_add(&done, 1);
        }
        IOServiceClose(mine);
    }
    return NULL;
}

static void many_at_once(void) {
    pthread_t threads[4];
    int some = 0;
    for (uint8_t pin = 0; pin < kHeaderPins; pin++) {
        if (apart & 1u << pin) pthread_create(&threads[some++], NULL, hammer, (void *)(uintptr_t)pin);
    }
    double begun = ms(mach_absolute_time());
    uint32_t looks = 0;
    while (ms(mach_absolute_time()) - begun < 10000) {
        look(A);
        looks++;
        usleep(500);
    }
    atomic_store(&over, true);
    for (int i = 0; i < some; i++) pthread_join(threads[i], NULL);
    printf("       %u signals set in 10 s, %u wrong, %u looks\n", atomic_load(&done), atomic_load(&wrong), looks);
    check(!atomic_load(&wrong) && atomic_load(&done) > 100 && as_before(), "a thread for each pin sets, stops and closes all the time");
}

/// By another clock than the one that makes it. RP1's crystal and the Pico's may each be some 50 millionths wrong.
static void measured(void) {
    static const uint64_t signals[][2] = { { 20000000, 1500000 }, { 1000000, 250000 }, { 40000, 10000 }, { 10000, 9000 }, { 2000, 500 }, { 1000, 500 } };
    PicoMeter meter = { 0 };
    char line[128];
    check(!claim(gpio, 1 << C) && wires_look(gpio, 1 << C, joined) == 1 << C, "nothing holds GPIO 18");
    if (!bad) check(pico_order(PICO_METER, 1) && pico_state() == PICO_METER_ON && pico_meter(&meter) && meter.second, "the Pico measures");
    const bool rough = pico_is_played();                    // which cannot see each cycle of a fast signal
    for (size_t i = 0; i < (rough ? 2 : 6) && !bad; i++) {
        const double tick = 1e9 / meter.second, cycle = signals[i][0], pulse = signals[i][1];
        bool right = !set(C, signals[i][0], signals[i][1], 0) && usleep(100000) == 0 && pico_order(PICO_COUNT, 0);
        usleep(2000000);
        right = right && pico_meter(&meter) && meter.cycles && !meter.lost;
        const double whole = meter.cycles ? tick * meter.all / meter.cycles : 0, high = meter.cycles ? tick * meter.high / meter.cycles : 0;
        printf("       asked for %.0f and %.0f ns: %u cycles of %.4f ns, %+.1f millionths, %.0f to %.0f; high for %.2f ns, %.0f to %.0f%s\n", cycle, pulse, meter.cycles, whole, (whole / cycle - 1) * 1e6,
               meter.shortest * tick, meter.longest * tick, high, meter.least * tick, meter.most * tick, meter.lost ? "; some were lost" : "");
        right = right && whole > cycle * 0.9998 && whole < cycle * 1.0002 && high > pulse - 30 - pulse / 5000 && high < pulse + 30 + pulse / 5000 && meter.shortest * tick > cycle * 0.9998 - 40 &&
                meter.longest * tick < cycle * 1.0002 + 40;
        snprintf(line, sizeof(line), "a cycle of %llu ns, as the Pico measures it", signals[i][0]);
        check(right, line);
    }
    // While the pulse changes all the time each cycle is whole
    if (!bad) {
        const double tick = 1e9 / meter.second;
        bool right = !set(C, 1000000, 100000, 0) && usleep(100000) == 0 && pico_order(PICO_COUNT, 0);
        for (int i = 0; i < 1000 && right; i++) right = !set(C, 1000000, 100000 + (uint64_t)random() % 800000, 0) && usleep(1500) == 0;
        right = right && pico_meter(&meter) && meter.cycles > 1000 && !meter.lost;
        printf("       1000 changes: %u cycles of %.0f to %.0f ns, high for %.0f to %.0f\n", meter.cycles, meter.shortest * tick, meter.longest * tick, meter.least * tick, meter.most * tick);
        check(right && meter.shortest * tick > 999760 && meter.longest * tick < 1000240 && meter.least * tick > 99900 && meter.most * tick < 900300, "no cycle and no pulse is cut while the pulse changes");
        check(!set(C, 1000000, 1000000, 0) && usleep(20000) == 0 && pico_order(PICO_COUNT, 0) && usleep(200000) == 0 && pico_meter(&meter) && !meter.cycles, "nothing but pulse has no gap");
    }
    check(!release(gpio, 1 << C) && as_before() && pico_order(PICO_METER, 0) && pico_state() == PICO_OFF, "released, and the Pico is off again");
}

/// In QEMU: a wire between GPIO 12 and 13, or away with it. The plugin takes orders at I2C1
static bool wire(bool there) {
    io_connect_t bus = 0;
    struct { I2CMessage message; uint8_t bytes[2]; } out = { { 2, 0 }, { 6, (uint8_t)(A | (there ? 0 : 0x40)) } };
    uint64_t scalars[2] = { 0x54, 1 }, said[3];
    uint32_t number = 3;
    bool done = !open_service(kHeaderI2CService, 0, &bus) && !IOConnectCallMethod(bus, kI2CTransfer, scalars, 2, &out, 6, said, &number, NULL, NULL);
    IOServiceClose(bus);
    usleep(20000);
    return done;
}

/// Before anything drives
static bool look_at_the_wires(void) {
    if (claim(gpio, MINE)) return check(false, "GPIO 12, 13, 18 and 19 are free");
    usable = wires_look(gpio, MINE, joined) & allowed;
    apart = wires_apart(usable, joined);
    return check(!release(gpio, MINE) && as_before() && (usable & (1 << A | 1 << B)) == (1 << A | 1 << B), "what is connected: nothing holds GPIO 12 and 13");
}

int main(int count, char **arguments) {
    const char *what = count > 1 ? arguments[1] : "";
    pi = !strcmp(what, "pi");
    if ((*what && !pi && strcmp(what, "pico") && strcmp(what, "joined") && strcmp(what, "wire") && strcmp(what, "hold") && strcmp(what, "tone")) || (!strcmp(what, "hold") && count < 3) || (!strcmp(what, "tone") && count < 6)) {
        printf("pwm-test [pi [18] [19] | pico | joined | hold <keep> | tone <pin> <cycle> <pulse> <seconds>]\n");
        return 2;
    }
    if (open_service(kHeaderGPIOService, 0, &gpio) || open_service(kHeaderPWMService, 0, &pwm)) {
        printf("FAILED there is no PWM\npwm-test: 0 ok, 1 failed\n");
        return 1;
    }
    if (!strcmp(what, "wire")) return !wire(count > 2 && *arguments[2] == '1');
    if (!strcmp(what, "hold")) {
        if (claim(gpio, 1 << B) || call(gpio, kGPIOKeep, 2, 1 << B, strtoull(arguments[2], NULL, 0), 0, 0) || set(B, 10000000, 2000000, 0)) return 1;
        while (true) pause();
    }
    if (!strcmp(what, "tone")) {
        uint8_t pin = (uint8_t)atoi(arguments[2]);
        kern_return_t result = claim(gpio, 1ull << (pin & 31));
        if (!result) result = set(pin, strtoull(arguments[3], NULL, 0), strtoull(arguments[4], NULL, 0), 0);
        printf("tone: %x\n", result);
        fflush(stdout);
        if (!result) sleep((unsigned)atoi(arguments[5]));
        return result != 0;
    }
    for (uint32_t pin = 0; pin < kHeaderPins; pin++) first[pin] = look(pin);
    if (!strcmp(what, "pico") || pi) {
        const bool answers = pico_open() && pico_state() != PICO_SILENT;
        if (pi) {
            allowed = 1 << A | 1 << B;
            for (int i = 2; i < count; i++) allowed |= !strcmp(arguments[i], "18") ? 1 << C : !strcmp(arguments[i], "19") ? 1 << D : 0;
            check(!answers || (!(allowed & 1 << D) && (!(allowed & 1 << C) || pico_state() == PICO_OFF)), "no Pico is in the way");
        } else {
            check(answers && pico_state() == PICO_OFF, "the Pico answers, and says that it is off");
            if (!bad) measured();
        }
        IOServiceClose(pico_bus);
        if (!pi || bad) {
            printf("pwm-test: %d ok, %d failed\n", good, bad);
            return bad != 0;
        }
    }
    if (!strcmp(what, "joined")) {
        check(wire(true) && look_at_the_wires() && joined[A] == 1 << B && joined[B] == 1 << A && !joined[C] && !joined[D] && apart == (MINE & ~(1u << B)), "the wire is found, and only one of its ends may drive");
        if (!bad) {
            signals();
            together();
            claims();
            many_at_once();
        }
        check(wire(false), "the wire is taken away");
        printf("pwm-test: %d ok, %d failed\n", good, bad);
        return bad != 0;
    }
    if (!look_at_the_wires() || (!*what && !check(apart == MINE, "and no wire is there"))) {
        printf("pwm-test: %d ok, %d failed\n", good, bad);
        return 1;
    }
    calls();
    signals();
    together();
    changes();
    claims();
    killed(arguments[0]);
    rights();
    many_at_once();
    IOServiceClose(pwm);
    IOServiceClose(gpio);
    printf("pwm-test: %d ok, %d failed\n", good, bad);
    return bad != 0;
}
