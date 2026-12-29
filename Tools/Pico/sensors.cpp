// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  sensors.cpp: a Pico 2 on the header of a Raspberry Pi 5 that plays two DS18B20 and an HX711, for RP1Header's signals with exact times (kGPIOTimed). "Partner 4".
//
//  A program of its own beside partner.c, and that is on purpose: here is no I2C, no SPI and no PIO. Its wires have no resistors, so: it can pull two lines low or let go of them, and
//  nothing here can drive any pin high. The clock's wire and the other two of partner.c's are inputs all the time. The Pi's own pull-ups of 1.8 kOhm on GPIO 2 and 3 make the high level.
//
//    Pi, header pin (GPIO)    3 (2)     5 (3)          12 (18)         35 (19), 38 (20), 40 (21)    39
//    Pico, pin (GP)           6 (4)     7 (5)          22 (17)         25 (19), 21 (16), 24 (18)    23
//                             1-Wire    HX711's data   HX711's clock   nothing                      ground
//
//  Nothing before "on", after "off" and after a reset. It goes to "off" by itself when the USB connection is closed, and when the lines have not moved for 300 s. A watchdog looks after
//  both processors. While it is on, GPIO 3 is low most of the time, so the Pi's I2C1 cannot be used.
//
//  Over USB, one word a line: "on", "off", "how" (not during a talk, which it may disturb), and only while it is off "levels", as partner.c has it. "how" tells what the sheets forbid and the Pi did, for how long it held the lines, and
//  how long this program was away from them at most: the Pi's times are right within that.
//
#include <stdio.h>
#include <string.h>
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/structs/m33.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "pico/multicore.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"
#include <initializer_list>
#include "lines.hpp"

namespace {

enum : uint { WIRE = 4, DATA = 5, CLOCK = 17 };
constexpr uint32_t kHung = 0x68756e67;

struct Told { Lines lines; uint32_t longest; };             // in the processor's cycles, as all times of Lines

Lines lines;
Told told;
volatile uint32_t wanted, present;                          // 0 off, else on, with another number each time
volatile uint32_t asked, given;                             // the first processor wants `told`, the second one has written it
volatile uint32_t beats, moved;                             // the second one lives; when a line moved last, in us
uint32_t cycles_a_us = 150;

// The latch stays 0 from gpio_init() on, so a pin that becomes an output pulls low
void quiet()
{
    for (const uint pin : { 4u, 5u, 16u, 17u, 18u, 19u }) {
        gpio_init(pin);                                     // an input, and no output
        gpio_disable_pulls(pin);
        gpio_set_input_enabled(pin, false);                 // RP2350's inputs can hold a pin at 2 V (erratum E9)
    }
}

// MARK: the second processor

#ifdef TEST
constexpr int kWatches = 1;                                 // nothing moves there while this runs
#else
constexpr int kWatches = 50;
#endif

struct Player {
    uint32_t now = 0, last = 0, longest = 0, since = 0, lines_were = 0, before = 0;
    bool waits = false;                                     // for a rest, to write `told`

    void begin()
    {
        m33_hw->demcr = m33_hw->demcr | M33_DEMCR_TRCENA_BITS;
        m33_hw->dwt_ctrl = m33_hw->dwt_ctrl | M33_DWT_CTRL_CYCCNTENA_BITS;
        quiet();
    }

    // The Pi pulls the wire for as little as 1.4 us, and looks at the data 1.4 us after the clock's rise, so there is no division here and no call into the SDK while something can happen
    void once()
    {
        beats = beats + 1;
        if (now != wanted) { change(); }
        if (asked != given) { tell(); }
        if (now == 0) { return; }
        constexpr uint32_t kBoth = 1u << WIRE | 1u << CLOCK;
        uint32_t all = gpio_get_all(), count = m33_hw->dwt_cyccnt;
        const uint32_t took = count - last;
        longest = took > longest ? took : longest;
        if (lines.isHigh()) {                               // nothing happens before a line moves. Not for long: the other processor may want something
            for (int i = 0; i < kWatches && ((all ^ before) & kBoth) == 0; i++) { all = gpio_get_all(); }
            if ((all & ~before & 1u << CLOCK) != 0) { gpio_set_dir(DATA, lines.pullsNext); }
            count = m33_hw->dwt_cyccnt;
            last = count;
            if (((all ^ before) & kBoth) == 0 && (all & 1u << WIRE) != 0 && !lines.isDue(count)) { return; }
        }
        before = all;
        last = count;
        lines.step(count, (all >> WIRE & 1) != 0, (all >> CLOCK & 1) != 0);
        gpio_set_dir(WIRE, lines.pullsWire);
        gpio_set_dir(DATA, lines.pullsData);
        if (lines.isDue(count)) {
            lines.rest(count);
            gpio_set_dir(DATA, lines.pullsData);            // there may be a value
            const uint32_t is = all & kBoth;
            if (is != lines_were || lines.edges != edges) {
                lines_were = is;
                edges = lines.edges;
                moved = time_us_32();
            }
        }
    }

private:
    uint32_t edges = 0;

    void change()
    {
        now = wanted;
        quiet();
        if (now != 0) {
            lines = Lines(cycles_a_us);
            longest = edges = 0;
            moved = time_us_32();
            gpio_set_input_enabled(WIRE, true);
            gpio_set_input_enabled(CLOCK, true);
            busy_wait_us(10);
            before = gpio_get_all();
            last = m33_hw->dwt_cyccnt;
            lines.begin(last, (before >> CLOCK & 1) != 0);
        }
        present = now;
    }

    // Not in the middle of a talk, if there is a rest within 50 ms. The copy takes some microseconds, which do not count as an absence
    void tell()
    {
        const uint32_t time = time_us_32();
        if (!waits) {
            waits = true;
            since = time;
        }
        if (now == 0 || lines.isCalm(m33_hw->dwt_cyccnt) || time - since > 50000) {
            told.lines = lines;
            told.longest = longest;
            __dmb();
            given = asked;
            waits = false;
            last = m33_hw->dwt_cyccnt;
        }
    }
} player;

void second()
{
    player.begin();
    while (true) { player.once(); }
}

// MARK: the first

bool hung;
char line[16];
unsigned length;
uint32_t beat, lived, turn;

void begin_anew()
{
    watchdog_hw->scratch[0] = kHung;
    watchdog_reboot(0, 0, 0);
}

/// Waits until the second processor has done it. If it does not, everything begins anew, and that is off
void until(volatile uint32_t &done, uint32_t value)
{
    const uint32_t since = time_us_32();
    while (done != value) {
        if (time_us_32() - since > 200000) {
            begin_anew();
            return;
        }
        tight_loop_contents();
    }
}

void answer(bool yes)
{
    if (yes == (wanted != 0)) { return; }
    wanted = yes ? ++turn : 0;
    until(present, wanted);
}

unsigned long nanoseconds(uint64_t cycles) { return static_cast<unsigned long>(cycles * 1000 / cycles_a_us); }

void range(const char *what, const Range &range)
{
    if (range.count == 0) {
        printf("  %s: none\n", what);
    } else {
        printf("  %s: %lu, %lu to %lu ns\n", what, static_cast<unsigned long>(range.count), nanoseconds(range.least), nanoseconds(range.most));
    }
}

void complaints(const char *who, const Complaints &wrong, bool times)
{
    for (uint32_t i = 0; i < wrong.count && i < Complaints::kKept; i++) {
        printf("  WRONG for %s: %s (%lu)\n", who, wrong.list[i].what, times ? nanoseconds(wrong.list[i].time) : static_cast<unsigned long>(wrong.list[i].time));
    }
}

void how()
{
    asked = asked + 1;
    until(given, asked);
    __dmb();
    const Lines &all = told.lines;
    const uint32_t wrong = all.wrong.count + all.sensors[0].wrong.count + all.sensors[1].wrong.count;
    printf("partner 4%s: sensors %s; resets %lu, slots %lu, conversions %lu, words %lu, off %lu, wrong %lu; away for %lu ns at most\n",
           hung ? " (it hung, and the watchdog started it anew)" : "", wanted != 0 ? "on" : "off", static_cast<unsigned long>(all.answers), static_cast<unsigned long>(all.sensors[0].slots),
           static_cast<unsigned long>(all.sensors[0].conversions), static_cast<unsigned long>(all.readings), static_cast<unsigned long>(all.sleeps), static_cast<unsigned long>(wrong),
           nanoseconds(told.longest));
    range("low for a 1", all.ones);
    range("low for a 0", all.zeros);
    range("resets", all.resets);
    range("clock high", all.pulses);
    complaints("the lines", all.wrong, true);
    complaints("the quick DS18B20", all.sensors[0].wrong, false);
    complaints("the slow DS18B20", all.sensors[1].wrong, false);
}

// What is on the wires, without a pull of ours, and the input is on only for the moment (E9). As in partner.c
uint32_t levels()
{
    uint32_t mask = 0;
    for (uint pin = 0; pin < 29; pin++) {
        if (pin > 22 && pin < 26) { continue; }             // the radio's
        gpio_init(pin);
        gpio_set_input_enabled(pin, false);
        gpio_disable_pulls(pin);
        busy_wait_us(50);
        gpio_set_input_enabled(pin, true);
        busy_wait_us(1);
        mask |= gpio_get(pin) ? 1u << pin : 0;
        gpio_set_input_enabled(pin, false);
    }
    return mask;
}

void obey()
{
    if (strcmp(line, "on") == 0) {
        answer(true);
    } else if (strcmp(line, "off") == 0) {
        answer(false);
    } else if (strcmp(line, "levels") == 0 && wanted == 0) {
        printf("levels %08lx\n", static_cast<unsigned long>(levels()));
    } else if (strcmp(line, "how") != 0) {
        printf("on, off, how, or, while it is off, levels\n");
    }
    how();
}

void begin()
{
    hung = watchdog_enable_caused_reboot() || watchdog_hw->scratch[0] == kHung;
    watchdog_hw->scratch[0] = 0;
    for (uint pin = 0; pin < 29; pin++) {                   // the chip begins with a pull-down on each
        if (pin > 22 && pin < 26) { continue; }
        gpio_init(pin);
        gpio_disable_pulls(pin);
        gpio_set_input_enabled(pin, false);
    }
    stdio_init_all();
    cycles_a_us = clock_get_hz(clk_sys) / 1000000;
    multicore_launch_core1(second);
    lived = time_us_32();
    watchdog_enable(2000, false);
}

void once()
{
    if (beats != beat) {
        beat = beats;
        lived = time_us_32();
    }
    if (time_us_32() - lived < 500000) { watchdog_update(); }
    const int c = getchar_timeout_us(100000);
    if (wanted != 0 && !stdio_usb_connected()) { answer(false); }
    const uint32_t last = moved;                            // before the time: it may become later than that
    if (wanted != 0 && time_us_32() - last > 300000000) {
        answer(false);
        printf("off: the lines have not moved for 300 s\n");
    }
    if (c < 0) { return; }
    if (c != '\r' && c != '\n') {
        if (length < sizeof(line) - 1) { line[length++] = static_cast<char>(c); }
        return;
    }
    line[length] = 0;
    if (length != 0) { obey(); }
    length = 0;
}

} // namespace

#ifndef TEST
int main()
{
    begin();
    while (true) { once(); }
}
#endif
