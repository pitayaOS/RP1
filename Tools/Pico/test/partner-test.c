// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// partner-test.c: both processors of partner.c against each other, step by step, and the Pi and the USB port around them. partner-test.py builds it. partner-test <case>: 0 is good.
// A step of the first processor is a barrier, a look at the time or a wait; then the second one goes on for `pace` steps of its own; -3: for one, but only at each third. So how fast they are to each other is ours to say.
#include <pthread.h>
#include <stdlib.h>
#include "sdk.h"
#define READS 4000
#define printf(...) said(__VA_ARGS__)
#include <stdarg.h>
static char words[4096];
static int said(const char *format, ...) {
    va_list list;
    va_start(list, format);
    size_t at = strlen(words);
    if (at > 3000) words[at = 0] = 0;
    int n = vsnprintf(words + at, sizeof(words) - at, format, list);
    va_end(list);
    return n;
}
#define main partner_main
#include PARTNER
#undef main
#undef printf

static i2c_inst_t the_i2c; static pio_hw_t pios[2]; static dma_hw_t the_dma;
i2c_inst_t *i2c0 = &the_i2c; PIO pio0 = &pios[0], pio1 = &pios[1]; dma_hw_t *dma_hw = &the_dma;
const pio_program_t first_edge_program, second_edge_program, gate_program, rests_program, meter_program;
static __typeof__(*watchdog_hw) the_watchdog; __typeof__(watchdog_hw) watchdog_hw = &the_watchdog;
bool pulled[30];
bool direction[30], input[30], level[30], running[2][4];
uint32_t the_time;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t turned = PTHREAD_COND_INITIALIZER;
static int turn, pace = 1, left;                            // whose turn it is
static bool started, hangs, barriers = true;                // the second one: runs, stands still, may be stopped in the middle of its writing
static _Thread_local int me;
static void (*second)(void);
static uint32_t fed, limit;
static void (*interrupt)(i2c_inst_t *, i2c_slave_event_t);

static void pass(int to) {
    pthread_mutex_lock(&lock);
    turn = to;
    pthread_cond_broadcast(&turned);
    while (turn != me) pthread_cond_wait(&turned, &lock);
    pthread_mutex_unlock(&lock);
}
static void finish(int code, const char *why) { fprintf(stderr, "       %s\n", why); _Exit(code); }
static uint64_t steps;
static int which, at_word, failed;
void step(void) {
    if (me == 1) {
        if (--left <= 0) pass(0);
        return;
    }
    if (++steps > 200000) finish(3, "HANGS: the first processor waits without end");
    if (!started || hangs || (pace < 0 && steps % (uint64_t)-pace)) return;
    left = pace;
    pass(1);
}
void step_at_barrier(void) { if (me == 0 || barriers) step(); }
static bool sneaks;                                         // the Pi's interrupt comes right after each look at the time
static bool order(uint8_t what, uint8_t n);
uint32_t time_us_32(void) {
    if (me == 0 || which == 6) the_time++;
    step();
    const uint32_t time = the_time;
    if (me == 0 && sneaks) { sneaks = false; the_time++; order(4, 0); sneaks = true; }
    return time;
}
void tight_loop_contents(void) { the_time++; step(); }
void busy_wait_us(uint32_t n) { the_time += n; step(); }
static void *run_second(void *none) {
    (void)none;
    me = 1;
    pthread_mutex_lock(&lock);
    while (turn != 1) pthread_cond_wait(&turned, &lock);
    pthread_mutex_unlock(&lock);
    second();
    return NULL;
}
void multicore_launch_core1(void (*what)(void)) { pthread_t thread; second = what; started = true; pthread_create(&thread, NULL, run_second, NULL); }
void watchdog_enable(uint32_t ms, bool pause) { (void)pause; limit = 1000 * ms; fed = the_time; }
void watchdog_update(void) { fed = the_time; }
bool watchdog_enable_caused_reboot(void) { return false; }
static int expected_end = -1;
void watchdog_reboot(uint32_t a, uint32_t b, uint32_t c) { (void)a; (void)b; (void)c; finish(expected_end == 9 ? 0 : 4, "started anew"); }
void stdio_init_all(void) { }
static bool connected = true;
bool stdio_usb_connected(void) { return connected; }
bool gpio_get(uint pin) { if (pin == SELECT && me == 1) step(); return input[pin] && level[pin]; }
void dma_channel_configure(uint c, const dma_channel_config *a, volatile void *to, const volatile void *b, uint32_t n, bool s) { (void)a; (void)b; (void)n; (void)s; dma_hw->ch[c].write_addr = (uint32_t)(uintptr_t)to; }

// The Pi's I2C, between two words of the first processor
static uint8_t queue[4]; static size_t in_queue; static uint8_t answered;
size_t i2c_get_read_available(i2c_inst_t *i) { (void)i; return in_queue; }
uint8_t i2c_read_byte_raw(i2c_inst_t *i) { (void)i; uint8_t byte = queue[0]; memmove(queue, queue + 1, 3); in_queue--; return byte; }
void i2c_write_byte_raw(i2c_inst_t *i, uint8_t byte) { (void)i; answered = byte; }
void i2c_slave_init(i2c_inst_t *i, uint8_t a, void (*f)(i2c_inst_t *, i2c_slave_event_t)) { (void)i; (void)a; interrupt = f; }
void i2c_slave_deinit(i2c_inst_t *i) { (void)i; interrupt = NULL; }
static bool send(const uint8_t *bytes, size_t n) {
    if (!interrupt) return false;
    memcpy(queue, bytes, in_queue = n);
    interrupt(i2c0, I2C_SLAVE_RECEIVE);
    return true;
}
static bool order(uint8_t what, uint8_t n) { if (!send((uint8_t[]){ 11, what, n }, 3)) return false; interrupt(i2c0, I2C_SLAVE_FINISH); return true; }
static bool read_told(Told *to) {
    if (!send((uint8_t[]){ 96 }, 1)) return false;
    for (size_t i = 0; i < sizeof(*to); i++) { interrupt(i2c0, I2C_SLAVE_REQUEST); ((uint8_t *)to)[i] = answered; }
    interrupt(i2c0, I2C_SLAVE_FINISH);
    return true;
}

// The case: what happens before each wait of the first processor for a word
static const char *typing = "";
static void check(bool right, const char *what) { fprintf(stderr, "%s %s\n", right ? "ok    " : "FAILED", what); failed += !right; }
static void type(const char *what) { typing = what; }
static bool spi_drives(void) { return running[0][GATE]; }
static bool no_pulls(void) { for (int i = 0; i < 29; i++) if ((i < 23 || i > 25) && (pulled[i] || direction[i])) return false; return true; }
static bool all_quiet(void) { return !running[0][0] && !running[0][1] && !running[0][2] && !running[1][0] && !direction[DATA_OUT] && !input[SDA] && !input[SCL] && !input[SELECT] && no_pulls(); }
static uint32_t mark __attribute__((unused));

static void next(void) {
    Told all;
    switch (which) {
    case 0:                                                 // as spi-test pico begins
        if (at_word == 0) type("on\n");
        if (at_word == 1) {
            check(strstr(words, ": on") != NULL, "on");
            read_told(&all); check(all.state == 0, "the first question, with SPI off");
            order(5, 50); order(7, 0); order(6, 0); order(7, 1);
        }
        if (at_word == 2) {
            order(2, 0);
            int right = 0;
            for (int i = 0; i < 300; i++) right += read_told(&all) && all.state == 1;
            check(right == 300 && spi_drives(), "300 questions with SPI on, each answered");
            order(7, 0);
        }
        if (at_word == 3) { read_told(&all); check(all.state == 0 && !spi_drives(), "SPI off"); order(8, 1); }
        if (at_word == 4) { read_told(&all); check(all.state == 2 && running[1][0], "the meter"); order(8, 0); type("off\n"); }
        if (at_word == 6) { check(all_quiet(), "off: nothing drives, no input is on"); _Exit(failed != 0); }
        break;
#ifndef OLD
    case 1:                                                 // the Pi loses its power
        if (at_word == 0) type("on\n");
        if (at_word == 1) { order(7, 1); }
        if (at_word == 2) { check(spi_drives(), "SPI is on"); level[SDA] = false; for (int i = 0; i < 20000; i++) time_us_32(); check(spi_drives(), "one wire low is a byte, and no fault"); level[SDA] = true; time_us_32(); time_us_32();
                            level[SDA] = level[SCL] = false; mark = the_time; while (spi_drives() && the_time - mark < 100000) time_us_32(); check(the_time - mark < 5000, "both low: it lets go within 5 ms");
                            order(6, 1); for (int i = 0; i < 100; i++) time_us_32(); check(!spi_drives(), "and an order does not turn it on again"); }
        if (at_word == 5) { check(all_quiet() && strstr(words, "the Pi has no power"), "off, and it says why"); level[SDA] = level[SCL] = true; type("on\n"); }
        if (at_word == 6) order(7, 1);
        if (at_word == 7) { check(spi_drives(), "with power again: on works"); _Exit(failed != 0); }
        break;
    case 2:                                                 // no orders any more
        if (at_word == 0) type("on\n");
        if (at_word == 1) { order(7, 1); mark = the_time; }
        if (at_word > 1 && at_word < 1000 && the_time - mark > 9000000) { check(spi_drives(), "9 s later SPI is still on"); at_word = 1000; }
        if (at_word > 1000 && at_word < 2000 && the_time - mark > 10500000) { check(!spi_drives() && strstr(words, "no order from the Pi for 10 s"), "after 10 s it is off, although somebody asks over USB"); connected = false; at_word = 2000; }
        if (at_word > 1 && at_word < 2000 && at_word % 5 == 0) type("how\n");
        if (at_word == 2003) { check(all_quiet(), "the port closes: off"); _Exit(failed != 0); }
        break;
    case 3:                                                 // the second processor hangs while SPI is on
        if (at_word == 0) type("on\n");
        if (at_word == 1) order(7, 1);
        if (at_word == 5) { check(limit == 2000000 && the_time - fed < 200000, "the watchdog runs, and is fed"); hangs = true; mark = the_time; }
        if (at_word > 5 && the_time - fed > limit) { check(the_time - mark < 3000000, "the second one hangs: the watchdog ends it within 3 s"); _Exit(failed != 0); }
        if (at_word > 60) { check(false, "the watchdog is fed although the second one hangs"); _Exit(1); }
        break;
    case 4:                                                 // "off" while the second one hangs
        if (at_word == 0) type("on\n");
        if (at_word == 1) order(7, 1);
        if (at_word == 3) { hangs = true; expected_end = 9; type("off\n"); }
        if (at_word > 5) { check(false, "off did nothing"); _Exit(1); }
        break;
    case 5:
        if (at_word == 0) type("try\n");
        if (at_word == 1) {
            unsigned long news, mixed, torn_, most;
            char *at = strstr(words, "try: ");
            check(at && sscanf(at, "try: 4000 reads, %lu new ones, %lu mixed, %lu given up, %lu", &news, &mixed, &torn_, &most) == 4 && news > 100 && !mixed, "try: new numbers, and never a mixed copy");
            fprintf(stderr, "       %s", at ? at : "nothing\n");
            check(all_quiet(), "no pin was touched");
            _Exit(failed != 0);
        }
        break;
    case 6:                                                 // the second one is so fast that it overtakes each copy
        if (at_word == 0) type("on\n");
        if (at_word == 1) order(7, 1);
        if (at_word == 2) {
            int whole = 0, none = 0;
            for (int i = 0; i < 300; i++) { read_told(&all); whole += all.state == 1; none += all.state == ~0u && all.spi.bytes == ~0u; }
            fprintf(stderr, "       %d answered, %d with \"no such state\"\n", whole, none);
            check(none > 0 && whole + none == 300, "each question ends, and says when it has no answer");
            _Exit(failed != 0);
        }
        break;
    case 7:                                                 // an order between the look at the time and the look at when the last one came
        if (at_word == 0) type("on\n");
        if (at_word == 1) { order(7, 1); sneaks = true; }
        if (at_word == 20) { sneaks = false; check(on && spi_drives(), "an interrupt at the wrong moment turns nothing off"); _Exit(failed != 0); }
        break;
    case 10:                                                // the first order after a long time, and its end is not told yet
        if (at_word == 0) type("on\n");
        if (at_word > 1 && at_word % 50 == 0 && at_word < 250) type("how\n");
        if (at_word == 250) { check(on && the_time - ordered > 15000000, "15 s without the Pi"); send((uint8_t[]){ 11, 7, 1 }, 3); }
        if (at_word == 252) { check(on && spi_drives(), "SPI is on, and stays on"); _Exit(failed != 0); }
        break;
    case 8:                                                 // the SDK tells the end of a transfer first, or late
        if (at_word == 0) type("on\n");
        if (at_word == 1) {
            order(7, 0);
            send((uint8_t[]){ 11, 7 }, 2); queue[0] = 1; in_queue = 1;
            interrupt(i2c0, I2C_SLAVE_FINISH); interrupt(i2c0, I2C_SLAVE_RECEIVE);
            for (int i = 0; i < 100; i++) time_us_32();
            check(spi_drives(), "the end before the last byte: the order counts, with its own number");
            order(7, 0); for (int i = 0; i < 100; i++) time_us_32();
            send((uint8_t[]){ 11, 7, 1 }, 3); for (int i = 0; i < 100; i++) time_us_32();
            check(spi_drives(), "no end told: the order counts");
            interrupt(i2c0, I2C_SLAVE_FINISH);
            order(7, 0); for (int i = 0; i < 100; i++) time_us_32();
            send((uint8_t[]){ 96 }, 1);                     // and off comes in the middle of a transfer
            type("off\n");
        }
        if (at_word == 2) type("on\n");
        if (at_word == 4) { read_told(&all); check(all.state == 0 && all.spi.hash == 2166136261u, "off in the middle of a transfer: after the next on all is right"); _Exit(failed != 0); }
        break;
    case 9:                                                 // selected without a clock
        if (at_word == 0) { check(all_quiet(), "after the start: no pull, no output, no input"); type("on\n"); }
        if (at_word == 1) {
            order(7, 1); for (int i = 0; i < 100; i++) time_us_32();
            level[SELECT] = false;
            for (int i = 0; i < 20; i++) { the_time += 40000; for (int k = 0; k < 20; k++) time_us_32(); dma_hw->ch[channel].write_addr++; for (int k = 0; k < 20; k++) time_us_32(); }
            check(spi_drives(), "a byte each 40 ms: it stays on");
            mark = the_time;
            while (spi_drives() && the_time - mark < 1000000) { the_time += 100; time_us_32(); }
            check(the_time - mark < 110000, "no clock, and the wires of I2C high: it lets go after 100 ms");
        }
        if (at_word == 4) { check(all_quiet() && strstr(words, "no clock came"), "off, and it says why"); _Exit(failed != 0); }
        break;
#endif
    default: finish(5, "no such case");
    }
    at_word++;
}

int getchar_timeout_us(uint32_t us) {
    if (*typing) return *typing++;
    next();
    if (*typing) return *typing++;
    for (int i = 0; i < 100; i++) { the_time += us / 100; step(); }
    steps = 0;
    return -1;
}

int main(int count, char **arguments) {
    for (int i = 0; i < 30; i++) pulled[i] = true;          // as the chip starts
    which = atoi(arguments[1]);
    pace = count > 2 ? atoi(arguments[2]) : 1;
    barriers = count <= 3;
    level[SDA] = level[SCL] = level[SELECT] = true;
    return partner_main();
}
