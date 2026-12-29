// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// sensors-test.cpp: sensors.cpp on the Mac, with the Pi, the USB port and the chip around it. sensors-test.py builds it. sensors-test <case>: 0 is good.
// The SDK is played here with only what cannot drive a pin high: gpio_put() does not exist, and a program that uses it is not built.
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
typedef unsigned int uint;

static uint32_t the_time;                                   // us
static uint64_t the_cycles;
static bool direction[30], input[30], pi_low[30], pi_high[30], connected = true, launched, hangs, dies;
static std::string said, typed;
static uint32_t fed;
static int bad;
static std::function<void()> meanwhile;                     // what the Pi does

static void check(bool right, const char *what)
{
    if (!right) { fprintf(stderr, "       FAILED: %s\n", what); bad++; }
}
/// The wires as they are: the Pi has pull-ups on GPIO 2 and 3, and drives the clock
static bool level(uint pin) { return pin == 17 ? pi_high[pin] : !pi_low[pin] && !direction[pin] && (pin == 4 || pin == 5); }

struct M33 { uint32_t demcr, dwt_ctrl, dwt_cyccnt; } the_m33;
#define M33_DEMCR_TRCENA_BITS (1u << 24)
#define M33_DWT_CTRL_CYCCNTENA_BITS 1u
static M33 *counted() { the_m33.dwt_cyccnt = (the_m33.demcr >> 24 & the_m33.dwt_ctrl & 1) != 0 ? uint32_t(the_cycles) : 0; return &the_m33; }
#define m33_hw counted()
struct Watchdog { uint32_t scratch[8]; } the_watchdog;
static Watchdog *watchdog_hw = &the_watchdog;
enum { clk_sys };
static uint32_t clock_get_hz(int) { return 150000000; }
static void once_of_the_second();
static void pass(uint32_t us)
{
    for (uint32_t i = 0; i < us; i++) {
        the_time++;
        the_cycles += 150;
        if (meanwhile) { meanwhile(); }
        once_of_the_second();
    }
}
static uint32_t time_us_32() { return the_time; }
static void tight_loop_contents() { pass(1); }
static void busy_wait_us(uint32_t us) { the_time += us; the_cycles += 150 * us; }
static void gpio_init(uint pin) { direction[pin] = false; input[pin] = true; }
static void gpio_disable_pulls(uint) { }
static void gpio_set_input_enabled(uint pin, bool yes) { input[pin] = yes; }
static bool gpio_get(uint pin) { return input[pin] && level(pin); }
static uint32_t gpio_get_all() { uint32_t all = 0; for (uint pin = 0; pin < 30; pin++) { all |= uint32_t(gpio_get(pin)) << pin; } return all; }
static void gpio_set_dir(uint pin, bool out)
{
    check(!out || pin == 4 || pin == 5, "only two pins are ever outputs");
    static uint64_t changed[30];
    if (out != direction[pin]) {
        check(changed[pin] != the_cycles, "a pin changes and changes back: what was prepared was wrong");
        changed[pin] = the_cycles;
    }
    direction[pin] = out;
}
static bool watchdog_enable_caused_reboot() { return false; }
static void watchdog_enable(uint32_t, bool) { fed = the_time; }
static void watchdog_update() { fed = the_time; }
static void watchdog_reboot(uint32_t, uint32_t, uint32_t) { dies = true; for (bool &out : direction) { out = false; } }
static void multicore_launch_core1(void (*)()) { launched = true; }
static void stdio_init_all() { }
static bool stdio_usb_connected() { return connected; }
static int getchar_timeout_us(uint32_t us)
{
    if (typed.empty()) { pass(us); return -1; }
    const int c = typed[0];
    typed.erase(0, 1);
    return c;
}
static void __dmb() { }
static int say(const char *format, ...)
{
    char text[400];
    va_list list;
    va_start(list, format);
    const int n = vsnprintf(text, sizeof(text), format, list);
    va_end(list);
    said += text;
    return n;
}
#define printf say
#define TEST
#include PROGRAM
#undef printf

static bool begun_second;
static void once_of_the_second()
{
    if (!launched || hangs || dies) { return; }
    if (!begun_second) { begun_second = true; player.begin(); }
    player.once();
}
static void word(const char *text)
{
    typed += std::string(text) + "\n";
    while (!typed.empty() && !dies) { once(); }
}
static bool drives() { bool any = false; for (const bool out : direction) { any = any || out; } return any; }
static bool has(const char *text) { return said.find(text) != std::string::npos; }

/// The Pi pulls the wire for so long
static void pull(uint32_t us) { pi_low[4] = true; pass(us); pi_low[4] = false; }
/// Whether somebody is there
static bool reset()
{
    pull(500);
    pass(35);
    const bool answered = !level(4);
    pass(465);
    return answered;
}
static void byte(uint8_t value) { for (int i = 0; i < 8; i++) { pull(value >> i & 1 ? 2 : 65); pass(value >> i & 1 ? 63 : 5); } }
static bool bit() { pi_low[4] = true; pass(2); pi_low[4] = false; pass(8); const bool one = level(4); pass(58); return one; }

int main(int, char **arguments)
{
    begin();
    pass(1000);
    check(!drives(), "nothing before on");
    switch (atoi(arguments[1])) {
    case 0:                                                 // a whole conversation
        word("how");
        check(has("partner 4: sensors off"), "its name and that it is off");
        check(!reset(), "nobody answers while it is off");
        word("on");
        check(has("sensors on"), "it says that it is on");
        check(reset(), "somebody answers");
        byte(0xcc);
        byte(0x44);
        check(!bit(), "it measures");
        pass(110000);
        check(bit(), "it has measured");
        check(reset(), "somebody answers again");
        asked = asked + 1;
        pass(300);
        check(given != asked, "how waits while the lines move");
        pass(2000);
        check(given == asked, "and then it answers");
        byte(0x55);
        for (const uint8_t one : lines.sensors[0].rom) { byte(one); }
        byte(0xbe);
        {
            uint32_t raw = 0;
            for (int i = 0; i < 16; i++) { raw |= uint32_t(bit()) << i; }
            check(raw == 0x0191, "the temperature");
        }
        said.clear();
        word("how");
        check(has("resets 2,") && has("wrong 0;") && has("away for 1000 ns") && has("resets: 2, 500000 to 500000 ns"), "the numbers");
        check(!level(5), "the HX711 has a word");
        for (int i = 0; i < 25; i++) { pi_high[17] = true; pass(2); pi_high[17] = false; pass(2); }
        check(level(5), "and it is taken");
        word("off");
        check(!drives(), "nothing after off");
        break;
    case 1:                                                 // what is against the sheets is told
        word("on");
        pull(1000);
        pass(500);
        pull(200);
        pass(500);
        pass(60000);
        pi_high[17] = true; pass(55); pi_high[17] = false; pass(10);
        said.clear();
        word("how");
        check(has("wrong 3;") && has("a reset that was too long (1000000)") && has("low for too long (200000)") && has("the clock was high for too long (55000)"), "each of them");
        break;
    case 2:                                                 // USB goes, while it pulls
        word("on");
        check(!drives() && the_time - moved < 40000, "not yet");
        pass(moved + 51500 - the_time);
        check(drives(), "the HX711 has a word after 50 ms");
        pass(8500);
        check(drives(), "and keeps it");
        reset();
        for (int i = 0; i < 25; i++) { pi_high[17] = true; pass(2); pi_high[17] = false; pass(2); }
        pass(30000);
        word("how");
        check(has("resets 1,") && has("words 1,"), "it counts");
        check(drives(), "the HX711 has the next word");
        connected = false;
        once();
        check(!drives() && wanted == 0, "off without USB");
        connected = true;
        word("on");
        check(wanted != 0, "and on again");
        said.clear();
        word("how");
        check(has("resets 0,") && has("words 0,") && has("clock high: none"), "and counts anew");
        break;
    case 3:                                                 // nobody is there
        word("on");
        for (int i = 0; i < 2990; i++) { once(); }
        check(wanted != 0, "on for 299 s");
        reset();
        for (int i = 0; i < 2990; i++) { once(); }
        check(wanted != 0, "a movement counts");
        for (int i = 0; i < 20; i++) { once(); }
        check(wanted == 0 && !drives() && has("300 s"), "off after 300 s");
        break;
    case 4:                                                 // the second processor hangs
        word("on");
        hangs = true;
        for (int i = 0; i < 30; i++) { once(); }
        check(the_time - fed > 2000000, "the watchdog is not fed any more");
        word("off");
        check(dies && !drives() && the_watchdog.scratch[0] == kHung, "off begins anew");
        break;
    case 5:                                                 // the lines are not touched, and levels only while it is off
        word("on");
        said.clear();
        word("levels");
        check(!has("levels 0") && wanted != 0, "no levels while it is on");
        word("off");
        pi_low[4] = true;
        word("levels");
        check(has("levels 00000020"), "the levels");
        for (uint pin = 0; pin < 23; pin++) { check(!input[pin], "no input stays on"); }
        word("something longer than a line can be");
        check(has("on, off, how"), "what it knows");
        break;
    case 6:                                                 // the Pi without power: all lines low
        word("on");
        pi_low[4] = pi_low[5] = true;
        pass(100000);
        check(!direction[4], "it does not hold the wire");
        word("off");
        check(!drives(), "off");
        break;
    default: return 2;
    }
    if (bad != 0) { fprintf(stderr, "%s", said.c_str()); }
    return bad != 0;
}
