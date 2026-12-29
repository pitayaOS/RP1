// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  partner.c: a Pico 2 on the header of a Raspberry Pi 5, as the other end for RP1Header's tests on I2C1 and SPI1.
//
//  Its wires have no resistors, so it drives nothing before "on", after "off" or after a reset. It goes to "off" by itself when the USB connection is
//  closed, and when nobody has asked it anything for 60 s. SPI ends after 10 s without an order from the Pi, and all of it at once when both wires of I2C are low for 3 ms: then the
//  Pi has no power, as they have its pull-ups. The same if the chip select is low for 100 ms without a byte, in case our own output keeps the Pi's supply up a little. A watchdog looks
//  after both processors: within 3 s after one of them hangs the chip starts anew, and that is off. From a reset until the program runs all pins have the chip's weak pull-downs. Data to the Pi is an output only while the chip select is low, which partner.pio sees to alone, and as weak as it can be
//  (2 mA). While it only measures PWM it drives nothing but its answers on I2C. It leaves GPIO 23, 24, 25 and 29 alone: on a Pico 2 W the radio has them.
//
//  Over USB, one word a line: "on" (it answers on I2C from now on), "off", "how", and, only while it is off, "try": the first processor reads what the second one tells, 200,000
//  times, as the I2C interrupt does while SPI is on, and says how long that took at most; no pin is touched. And "levels": GPIO 0 to 22 and 26 to 28 as they are, without a pull of its
//  own. With a weak pull on one of the Pi's pins after the other this shows each wire before anybody drives.
//
//  I2C, address 0x54: a memory of 256 bytes. A write sets the place and goes on from there; a read goes on from the place. As the device in Tools/Header/i2c-plugin.cpp has
//  it, places 11 and 12 take orders, and from 96 on it tells; the rest is only memory:
//    11 c, 12 n   c is 1 chooses a device (only 0 is here); 2 counts anew; 4 nothing; 5 a rest of the clock counts from n times 100 ns on; 6 the mode, 0 to 3; 7 SPI on or off;
//                 8 the meter for PWM on or off, on the chip select's wire. It does not begin while SPI is on, and SPI ends it
//    96           SPI, numbers of 32 bits: bytes, their FNV-1a, how often it was selected, the mode, 0, how often the clock rested while it was selected, for how many us at most
//    124          32 bits: 1 SPI is on, 2 the meter is on
//    128          the meter, 32 bits: whole cycles, the shortest one, the longest, the shortest pulse, the longest, whether some were lost, how many ticks are a second, 0;
//                 then 64 bits: all cycles together, all pulses together. All times in ticks
//
//  SPI: selected by a low level. The first answer is 0xa5, then each byte that came, inverted, one byte later. partner.pio does that alone.
//
//    Pi, header pin (GPIO)    3 (2)   5 (3)   12 (18)       35 (19)       38 (20)       40 (21)   39
//    Pico, pin (GP)           6 (4)   7 (5)   22 (17)       25 (19)       21 (16)       24 (18)   23
//                             data    clock   chip select   data to the Pi  data from it  clock   ground
//
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/i2c.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "pico/i2c_slave.h"
#include "pico/multicore.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"
#include "partner.pio.h"

enum { SDA = 4, SCL = 5, DATA_IN = 16, SELECT = 17, CLOCK = 18, DATA_OUT = 19, ADDRESS = 0x54, KEPT = 1 << 15 };
enum { ECHO = 0, RESTS = 1, GATE = 2, ALL = 1 << ECHO | 1 << RESTS | 1 << GATE };   // the state machines of the first PIO. The second one has the meter
enum { TRY = 1 << 5, METER = 1 << 6, SPI = 1 << 7 };        // in `wanted`
#ifndef READS
#define READS 200000
#endif
#define HUNG 0x68756e67
enum { EDITIONS = 8, TELL_EVERY = 5, TRIES = 4 };           // a reader has 6 times 5 us for one copy, and needs about one

typedef struct { uint32_t bytes, hash, selects, mode, divider, rests, longest; } Heard;
typedef struct { uint32_t cycles, shortest, longest, least, most, lost, second, zero; uint64_t all, high; } Measured;
typedef struct { Heard spi; uint32_t state; Measured pwm; } Told;       // from place 96 on
_Static_assert(sizeof(Heard) == 28 && sizeof(Measured) == 48 && offsetof(Told, pwm) == 32, "as in the table above");

static uint8_t kept[KEPT] __attribute__((aligned(KEPT)));   // what SPI received, round and round
static Told told[EDITIONS];                                 // the second processor writes them one after the other, and then `edition`. No reader ever waits for it
static volatile uint32_t edition;                           // the newest
static volatile uint32_t beats;                             // the second processor lives
static volatile uint8_t cut;                                // SPI is off, whatever `wanted` says. 1: the Pi has no power, 2: it is selected, and no clock comes
static volatile uint32_t wanted = 1 << 8;                   // SPI as it shall be: mode, SPI, METER, from bit 8 on 100 ns
static volatile uint32_t anew;                              // counts up: begin the counting anew
static volatile uint32_t present, begun;                    // what the second processor has done of these two

// MARK: SPI, on the second processor

static uint channel, rests_at;

static void quiet(void) {
    pio_set_sm_mask_enabled(pio0, ALL, false);
    pio_sm_set_enabled(pio1, 0, false);
    dma_channel_abort(channel);
    for (uint pin = DATA_IN; pin <= DATA_OUT; pin++) {
        gpio_init(pin);                                     // an input, and no output
        gpio_disable_pulls(pin);
        gpio_set_inover(pin, GPIO_OVERRIDE_NORMAL);
        gpio_set_input_enabled(pin, false);                 // RP2350's inputs can hold a pin at 2 V (erratum E9): the Pi has to be able to look with its weak pulls
    }
}

// For the next chip select. The gate goes on: the line is let go already
static inline void __not_in_flash_func(rearm)(uint start) {
    pio_set_sm_mask_enabled(pio0, 1 << ECHO | 1 << RESTS, false);
    pio_restart_sm_mask(pio0, 1 << ECHO | 1 << RESTS);
    pio_sm_exec(pio0, ECHO, pio_encode_jmp(start));
    pio_sm_exec(pio0, RESTS, pio_encode_jmp(rests_at));
    pio_sm_put(pio0, ECHO, 0xa5000000);
    pio_set_sm_mask_enabled(pio0, 1 << ECHO | 1 << RESTS, true);
}

static uint start_spi(uint32_t how) {
    const uint mode = how & 3;
    quiet();
    pio_clear_instruction_memory(pio0);
    const uint start = pio_add_program(pio0, mode & 1 ? &second_edge_program : &first_edge_program), gate_at = pio_add_program(pio0, &gate_program);
    rests_at = pio_add_program(pio0, &rests_program);
    pio_sm_config echo = mode & 1 ? second_edge_program_get_default_config(start) : first_edge_program_get_default_config(start);
    sm_config_set_in_pins(&echo, DATA_IN);
    sm_config_set_out_pins(&echo, DATA_OUT, 1);
    sm_config_set_in_shift(&echo, false, false, 32);        // the first bit is the highest, both ways
    sm_config_set_out_shift(&echo, false, false, 32);
    pio_sm_init(pio0, ECHO, start, &echo);
    pio_sm_config rests = rests_program_get_default_config(rests_at);
    sm_config_set_in_pins(&rests, DATA_IN);
    sm_config_set_jmp_pin(&rests, CLOCK);
    pio_sm_init(pio0, RESTS, rests_at, &rests);
    const uint32_t cycles = clock_get_hz(clk_sys) / 10000000 * (how >> 8);
    pio_sm_put(pio0, RESTS, cycles / 2);
    pio_sm_exec(pio0, RESTS, pio_encode_pull(false, true));
    pio_sm_exec(pio0, RESTS, pio_encode_mov(pio_y, pio_osr));
    if (mode & 2) gpio_set_inover(CLOCK, GPIO_OVERRIDE_INVERT);
    for (uint pin = DATA_IN; pin <= CLOCK; pin++) gpio_set_input_enabled(pin, true);
    gpio_pull_up(SELECT);                                   // a Pi that lets go of it has selected nobody
    pio_sm_config gate = gate_program_get_default_config(gate_at);
    sm_config_set_in_pins(&gate, DATA_IN);
    sm_config_set_set_pins(&gate, DATA_OUT, 1);
    pio_sm_init(pio0, GATE, gate_at, &gate);
    pio_sm_set_consecutive_pindirs(pio0, GATE, DATA_OUT, 1, false);
    gpio_set_drive_strength(DATA_OUT, GPIO_DRIVE_STRENGTH_2MA);
    pio_gpio_init(pio0, DATA_OUT);                          // no output yet: the gate says when
    dma_channel_config move = dma_channel_get_default_config(channel);
    channel_config_set_transfer_data_size(&move, DMA_SIZE_8);
    channel_config_set_read_increment(&move, false);
    channel_config_set_write_increment(&move, true);
    channel_config_set_ring(&move, true, 15);
    channel_config_set_dreq(&move, pio_get_dreq(pio0, ECHO, false));
    dma_channel_configure(channel, &move, kept, (const uint8_t *)&pio0->rxf[ECHO] + 3, dma_encode_endless_transfer_count(), true);
    rearm(start);
    pio_sm_set_enabled(pio0, GATE, true);
    return start;
}

// Only listens to the chip select's wire
static void start_meter(void) {
    quiet();
    pio_clear_instruction_memory(pio1);
    const uint start = pio_add_program(pio1, &meter_program);
    pio_sm_config meter = meter_program_get_default_config(start);
    sm_config_set_jmp_pin(&meter, SELECT);
    sm_config_set_fifo_join(&meter, PIO_FIFO_JOIN_RX);
    pio_sm_init(pio1, 0, start, &meter);
    gpio_set_input_enabled(SELECT, true);
    dma_channel_config move = dma_channel_get_default_config(channel);
    channel_config_set_transfer_data_size(&move, DMA_SIZE_32);
    channel_config_set_read_increment(&move, false);
    channel_config_set_write_increment(&move, true);
    channel_config_set_ring(&move, true, 15);
    channel_config_set_dreq(&move, pio_get_dreq(pio1, 0, false));
    dma_channel_configure(channel, &move, kept, &pio1->rxf[0], dma_encode_endless_transfer_count(), true);
    pio1->fdebug = 1u << PIO_FDEBUG_RXSTALL_LSB;
    pio_sm_set_enabled(pio1, 0, true);
}

static void __not_in_flash_func(tell)(const Heard *spi, uint32_t state, const Measured *pwm) {
    const uint32_t next = edition + 1;
    Told *to = &told[next % EDITIONS];
    to->spi = *spi;
    to->state = state;
    to->pwm = *pwm;
    __dmb();
    edition = next;
    __dmb();
}

/// Both wires of I2C low for 3 ms. No byte does that, and the pull-ups are the Pi's
static bool __not_in_flash_func(pi_is_dead)(uint32_t *since) {
    const uint32_t time = time_us_32();
    if (gpio_get(SDA) || gpio_get(SCL)) *since = time;
    return time - *since > 3000;
}

/// Takes what the meter has said since `place`, a high time and a low time at once. Returns the new place
static uint32_t __not_in_flash_func(measure)(uint32_t place, uint32_t *skip, Measured *my) {
    const uint32_t end = (dma_hw->ch[channel].write_addr - (uint32_t)kept) % KEPT;
    if ((end - place) % KEPT > KEPT / 4 * 3 || pio1->fdebug & 1u << PIO_FDEBUG_RXSTALL_LSB) my->lost = 1;
    for (int i = 0; i < 16 && (end - place) % KEPT >= 8; i++, place = (place + 8) % KEPT) {
        const uint32_t *pair = (const uint32_t *)(kept + place);
        const uint32_t high = 2 * pair[0] + 3, cycle = high + 2 * pair[1] + 4;
        if (*skip) {
            --*skip;
            continue;
        }
        if (!my->cycles || cycle < my->shortest) my->shortest = cycle;
        if (!my->cycles || high < my->least) my->least = high;
        if (cycle > my->longest) my->longest = cycle;
        if (high > my->most) my->most = high;
        my->cycles++;
        my->all += cycle;
        my->high += high;
    }
    return place;
}

static void __not_in_flash_func(spi)(void) {
    uint start = 0;
    uint32_t place = 0, now = ~0u, skip = 0, said = 0, alive = 0, stirred = 0;
    bool selected = false, news = false;
    Heard my = { .hash = 2166136261u };
    Measured pwm = { .second = clock_get_hz(clk_sys) };
    channel = (uint)dma_claim_unused_channel(true);
    quiet();
    while (true) {
        beats++;
        if (now & SPI && now != ~0u && !cut && pi_is_dead(&alive)) {
            cut = 1;
            quiet();
        }
        if (now != wanted) {
            now = wanted;
            quiet();
            place = 0;
            selected = false;
            skip = 1;
            alive = stirred = time_us_32();
            if (now & SPI && !cut) start = start_spi(now);
            else if (now & METER) start_meter();
            my.mode = now & 3;
            tell(&my, (now & SPI ? 1 : 0) | (now & METER ? 2 : 0), &pwm);
            present = now;
        }
        if (begun != anew) {
            my = (Heard){ .hash = 2166136261u, .mode = my.mode };
            pwm = (Measured){ .second = clock_get_hz(clk_sys) };
            pio1->fdebug = 1u << PIO_FDEBUG_RXSTALL_LSB;
            tell(&my, (now & SPI ? 1 : 0) | (now & METER ? 2 : 0), &pwm);
            begun = anew;
        }
        if (now & METER) {
            const uint32_t before = place;
            place = measure(place, &skip, &pwm);
            news = news || place != before || pwm.lost;
            if (news && time_us_32() - said >= TELL_EVERY) {
                tell(&my, 2, &pwm);
                said = time_us_32();
                news = false;
            }
            continue;
        }
        if (now & TRY && time_us_32() - said >= TELL_EVERY) {
            my.bytes = my.selects = my.rests = my.longest = my.bytes + 1;   // a copy of two editions would show
            pwm.cycles = pwm.zero = my.bytes;
            tell(&my, 0, &pwm);
            said = time_us_32();
        }
        if (!(now & SPI) || cut) continue;
        const bool is = !gpio_get(SELECT);
        if (is != selected) {                               // the Pi leaves at least 2 us between two transfers
            selected = is;
            if (is) my.selects++;
            else rearm(start);
        }
        while (!pio_sm_is_rx_fifo_empty(pio0, RESTS)) {
            const uint32_t length = (2 * pio_sm_get(pio0, RESTS) + clock_get_hz(clk_sys) / 10000000 * (now >> 8)) / (clock_get_hz(clk_sys) / 1000000);
            my.rests++;
            if (length > my.longest) my.longest = length;
        }
        // A few at a time, so that no edge of the chip select is missed
        const uint32_t end = (dma_hw->ch[channel].write_addr - (uint32_t)kept) % KEPT;
        if (!selected || place != end) stirred = time_us_32();
        else if (time_us_32() - stirred > 100000) {
            cut = 2;
            quiet();
            continue;
        }
        for (int i = 0; i < 16 && place != end; i++, place = (place + 1) % KEPT) {
            my.hash = (my.hash ^ kept[place]) * 16777619u;
            my.bytes++;
        }
        if (time_us_32() - said >= TELL_EVERY) {
            tell(&my, 1, &pwm);
            said = time_us_32();
        }
    }
}

// MARK: I2C, on the first

static uint8_t memory[256];
static uint8_t at;
static bool placed, reading, on;
static volatile uint32_t asked, ordered;                    // when, in us: over USB or by the Pi; by the Pi alone
static volatile uint32_t torn;                              // copies given up

/// The newest edition. It never waits: the one that is being written is another one. If the second processor overtook us four times, the state is one that does not exist
static Told now_told(void) {
    Told now;
    for (int i = 0; i < TRIES; i++) {
        const uint32_t mine = edition;
        __dmb();
        now = told[mine % EDITIONS];
        __dmb();
        if (edition - mine < EDITIONS - 1) return now;      // the writer has not come round to this one again
    }
    torn++;
    memset(&now, 0xff, sizeof(now));
    return now;
}

static void obey(uint8_t what, uint8_t number) {
    switch (what) {
    case 2: anew++; break;
    case 5: wanted = (wanted & 0xff) | (uint32_t)(number ? number : 1) << 8; break;
    case 6: wanted = (wanted & ~3u) | (number & 3); break;
    case 7: wanted = number ? (wanted | SPI) & ~METER : wanted & ~SPI; break;
    case 8: wanted = number && !(wanted & SPI) ? wanted | METER : wanted & ~METER; break;
    }
}

/// An order is obeyed with its second byte: the end of a transfer can be told late, or before its last byte
static void take(i2c_inst_t *i2c) {
    while (i2c_get_read_available(i2c)) {
        const uint8_t byte = i2c_read_byte_raw(i2c);
        if (placed) {
            memory[at] = byte;
            if (at++ == 12 && memory[11]) {
                ordered = time_us_32();                     // before SPI is on, or the first processor thinks that nobody has given an order for long
                obey(memory[11], byte);
                memory[11] = 0;
            }
        } else at = byte;
        placed = true;
    }
}

static void i2c_event(i2c_inst_t *i2c, i2c_slave_event_t event) {
    switch (event) {
    case I2C_SLAVE_RECEIVE:
        take(i2c);
        break;
    case I2C_SLAVE_REQUEST:
        if (!reading && (at == 96 || at == 124)) {          // one moment for the whole read
            reading = true;
            const Told now = now_told();
            memcpy(memory + 96, &now, sizeof(now));
        }
        i2c_write_byte_raw(i2c, memory[at++]);
        break;
    case I2C_SLAVE_FINISH:
        take(i2c);                                          // the SDK tells the end first if both are there
        placed = reading = false;
        asked = ordered = time_us_32();
        break;
    }
}

static void answer(bool yes) {
    if (yes == on) return;
    on = yes;
    if (yes) {
        cut = 0;
        placed = reading = false;
        ordered = time_us_32();
        for (int i = 0; i < 256; i++) memory[i] = i < 16 ? 0 : (uint8_t)i;
        i2c_init(i2c0, 1000000);
        i2c_slave_init(i2c0, ADDRESS, i2c_event);
        gpio_set_function(SDA, GPIO_FUNC_I2C);              // the pull-ups are the Pi's
        gpio_set_function(SCL, GPIO_FUNC_I2C);
        gpio_disable_pulls(SDA);
        gpio_disable_pulls(SCL);
    } else {
        gpio_init(SDA);
        gpio_init(SCL);
        gpio_disable_pulls(SDA);
        gpio_disable_pulls(SCL);
        gpio_set_input_enabled(SDA, false);                 // as in quiet()
        gpio_set_input_enabled(SCL, false);
        i2c_slave_deinit(i2c0);
        i2c_deinit(i2c0);
        wanted &= ~(SPI | METER);                           // after the interrupt that also writes it is gone
        const uint32_t since = time_us_32();
        while (present != wanted) {                         // the second processor has let go too
            if (time_us_32() - since > 100000) {            // it does not answer: from the beginning, which is off
                watchdog_hw->scratch[0] = HUNG;
                watchdog_reboot(0, 0, 0);
            }
        }
    }
}

// What is on the wires. Without a pull of ours, and the input is on only for the moment (E9)
static uint32_t levels(void) {
    uint32_t mask = 0;
    for (uint pin = 0; pin < 29; pin++) {
        if (pin > 22 && pin < 26) continue;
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

// As the I2C interrupt reads while SPI is on, but without a pin
static void trial(void) {
    const uint32_t had = torn;
    uint32_t longest = 0, mixed = 0, news = 0, last = 0;
    anew++;
    while (begun != anew) tight_loop_contents();
    wanted = (wanted & ~(SPI | METER)) | TRY;
    while (present != wanted) tight_loop_contents();
    const uint32_t before = beats;
    for (int i = 0; i < READS; i++) {
        if (i % 1000 == 0) watchdog_update();
        const uint32_t interrupts = save_and_disable_interrupts(), begin = time_us_32();
        const Told all = now_told();
        const uint32_t took = time_us_32() - begin;
        restore_interrupts(interrupts);
        if (took > longest) longest = took;
        if (all.state) continue;
        if (all.spi.bytes != all.spi.longest || all.spi.bytes != all.pwm.zero || all.spi.bytes < last) mixed++;     // of two editions, or older than the one before
        if (all.spi.bytes != last) news++;
        last = all.spi.bytes;
    }
    wanted &= ~TRY;
    while (present != wanted) tight_loop_contents();
    anew++;
    printf("try: %d reads, %lu new ones, %lu mixed, %lu given up, %lu us at most, %lu rounds of the other\n", READS, news, mixed, torn - had, longest, beats - before);
}

int main(void) {
    const bool hung = watchdog_enable_caused_reboot() || watchdog_hw->scratch[0] == HUNG;
    watchdog_hw->scratch[0] = 0;
    for (uint pin = 0; pin < 29; pin++) {                   // the chip begins with a pull-down on each
        if (pin > 22 && pin < 26) continue;
        gpio_init(pin);
        gpio_disable_pulls(pin);
        gpio_set_input_enabled(pin, false);
    }
    stdio_init_all();
    multicore_launch_core1(spi);
    char line[16];
    unsigned length = 0;
    uint32_t beat = 0, lived = time_us_32();
    watchdog_enable(2000, false);                           // also while a debugger halts us
    while (true) {
        if (beats != beat) {
            beat = beats;
            lived = time_us_32();
        }
        if (time_us_32() - lived < 500000) watchdog_update();               // else the second processor hangs, and we start anew
        const int c = getchar_timeout_us(100000);
        if (on && !stdio_usb_connected()) answer(false);
        const uint32_t question = asked, last = ordered;    // before the time: the interrupt may set them to a later one, and the difference would be huge
        if (on && time_us_32() - question > 60000000) {
            answer(false);
            printf("off: nobody has asked for 60 s\n");
        }
        if (on && cut) {
            const bool power = cut == 1;
            answer(false);
            printf(power ? "off: the Pi has no power\n" : "off: it was selected for 100 ms, and no clock came\n");
        }
        if (on && wanted & SPI && time_us_32() - last > 10000000) {
            const uint32_t interrupts = save_and_disable_interrupts();
            wanted &= ~SPI;
            restore_interrupts(interrupts);
            printf("SPI off: no order from the Pi for 10 s\n");
        }
        if (c < 0) continue;
        if (c != '\r' && c != '\n') {
            if (length < sizeof(line) - 1) line[length++] = (char)c;
            continue;
        }
        line[length] = 0;
        if (!length) continue;
        length = 0;
        asked = time_us_32();
        if (!strcmp(line, "on")) answer(true);
        else if (!strcmp(line, "off")) answer(false);
        else if (!strcmp(line, "try") && !on) trial();
        else if (!strcmp(line, "levels") && !on) printf("levels %08lx\n", levels());
        else if (strcmp(line, "how")) printf("on, off, how, or, while it is off, levels and try\n");
        const Told all = now_told();
        const Heard now = all.spi;
        printf("partner 3%s: %s, SPI %s, meter %s, mode %lu; %lu bytes, %08lx, selected %lu times, %lu rests, %lu us at most\n", hung ? " (it hung, and the watchdog started it anew)" : "", on ? "on" : "off", all.state & 1 ? "on" : "off", all.state & 2 ? "on" : "off", present & 3, now.bytes, now.hash, now.selects,
               now.rests, now.longest);
    }
}
