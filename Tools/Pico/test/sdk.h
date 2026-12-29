// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// sdk.h: what partner.c uses of the Pico's SDK, played on the Mac for partner-test.c. The registers are memory; time passes by what is called.
#ifndef sdk_h
#define sdk_h
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef unsigned int uint;
#define __not_in_flash_func(name) name
enum { I2C_SLAVE_RECEIVE, I2C_SLAVE_REQUEST, I2C_SLAVE_FINISH }; typedef int i2c_slave_event_t;
typedef struct { int none; } i2c_inst_t;
typedef struct { uint32_t rxf[4], fdebug; } pio_hw_t; typedef pio_hw_t *PIO;
typedef struct { struct { uint32_t write_addr; } ch[16]; } dma_hw_t;
typedef struct { int none; } pio_sm_config, dma_channel_config, pio_program_t;
extern i2c_inst_t *i2c0; extern PIO pio0, pio1; extern dma_hw_t *dma_hw;
extern const pio_program_t first_edge_program, second_edge_program, gate_program, rests_program, meter_program;
extern bool direction[30], input[30], level[30], running[2][4]; extern uint32_t the_time;

void step(void);                                            // the other processor goes on
void step_at_barrier(void);
#define __dmb() step_at_barrier()
uint32_t time_us_32(void);
void tight_loop_contents(void);
void watchdog_reboot(uint32_t, uint32_t, uint32_t); void watchdog_enable(uint32_t, bool); void watchdog_update(void); bool watchdog_enable_caused_reboot(void);
extern struct { uint32_t scratch[8]; } *watchdog_hw;
void multicore_launch_core1(void (*)(void));
int getchar_timeout_us(uint32_t); bool stdio_usb_connected(void); void stdio_init_all(void); void busy_wait_us(uint32_t);
bool gpio_get(uint);
size_t i2c_get_read_available(i2c_inst_t *); uint8_t i2c_read_byte_raw(i2c_inst_t *); void i2c_write_byte_raw(i2c_inst_t *, uint8_t);
void i2c_slave_init(i2c_inst_t *, uint8_t, void (*)(i2c_inst_t *, i2c_slave_event_t)); void i2c_slave_deinit(i2c_inst_t *);
int partner_main(void);

static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t n) { (void)n; }
static inline void gpio_init(uint pin) { direction[pin] = false; input[pin] = true; }
extern bool pulled[30];
static inline void gpio_disable_pulls(uint pin) { pulled[pin] = false; }
static inline void gpio_pull_up(uint pin) { pulled[pin] = true; }
static inline void gpio_set_input_enabled(uint pin, bool yes) { input[pin] = yes; }
enum { GPIO_OVERRIDE_NORMAL, GPIO_OVERRIDE_INVERT, GPIO_FUNC_I2C, GPIO_DRIVE_STRENGTH_2MA, DMA_SIZE_8, DMA_SIZE_32, PIO_FIFO_JOIN_RX, PIO_FDEBUG_RXSTALL_LSB = 0, clk_sys = 0, pio_osr = 0, pio_y = 0 };
#define NOTHING(name) static inline void name(int first, ...) { (void)first; }
static inline void gpio_set_inover(uint a, int b) { (void)a; (void)b; }
static inline void gpio_set_function(uint a, int b) { (void)b; input[a] = true; }
static inline void gpio_set_drive_strength(uint a, int b) { (void)a; (void)b; }
static inline uint32_t clock_get_hz(int c) { (void)c; return 150000000; }
static inline void i2c_init(i2c_inst_t *i, uint n) { (void)i; (void)n; }
static inline void i2c_deinit(i2c_inst_t *i) { (void)i; }
static inline int number(PIO p) { return p == pio1; }
static inline void pio_sm_set_enabled(PIO p, uint sm, bool yes) { running[number(p)][sm] = yes; }
static inline void pio_set_sm_mask_enabled(PIO p, uint32_t mask, bool yes) { for (int i = 0; i < 4; i++) if (mask >> i & 1) running[number(p)][i] = yes; }
static inline void pio_restart_sm_mask(PIO p, uint32_t m) { (void)p; (void)m; }
static inline uint32_t pio_encode_jmp(uint a) { return a; }
static inline uint32_t pio_encode_pull(bool a, bool b) { return a + b; }
static inline uint32_t pio_encode_mov(int a, int b) { return (uint32_t)(a + b); }
static inline void pio_sm_exec(PIO p, uint s, uint32_t i) { (void)p; (void)s; (void)i; }
static inline void pio_sm_put(PIO p, uint s, uint32_t i) { (void)p; (void)s; (void)i; }
static inline uint32_t pio_sm_get(PIO p, uint s) { (void)p; (void)s; return 0; }
static inline bool pio_sm_is_rx_fifo_empty(PIO p, uint s) { (void)p; (void)s; return true; }
static inline void pio_clear_instruction_memory(PIO p) { (void)p; }
static inline uint pio_add_program(PIO p, const pio_program_t *q) { (void)p; (void)q; return 0; }
static inline pio_sm_config config(uint a) { (void)a; return (pio_sm_config){ 0 }; }
#define second_edge_program_get_default_config config
#define first_edge_program_get_default_config config
#define rests_program_get_default_config config
#define gate_program_get_default_config config
#define meter_program_get_default_config config
static inline void sm_config_set_in_pins(pio_sm_config *c, uint a) { (void)c; (void)a; }
static inline void sm_config_set_jmp_pin(pio_sm_config *c, uint a) { (void)c; (void)a; }
static inline void sm_config_set_out_pins(pio_sm_config *c, uint a, uint b) { (void)c; (void)a; (void)b; }
static inline void sm_config_set_set_pins(pio_sm_config *c, uint a, uint b) { (void)c; (void)a; (void)b; }
static inline void sm_config_set_in_shift(pio_sm_config *c, bool a, bool b, uint n) { (void)c; (void)a; (void)b; (void)n; }
static inline void sm_config_set_out_shift(pio_sm_config *c, bool a, bool b, uint n) { (void)c; (void)a; (void)b; (void)n; }
static inline void sm_config_set_fifo_join(pio_sm_config *c, int a) { (void)c; (void)a; }
static inline void pio_sm_init(PIO p, uint s, uint a, const pio_sm_config *c) { (void)p; (void)s; (void)a; (void)c; }
static inline void pio_sm_set_consecutive_pindirs(PIO p, uint s, uint a, uint n, bool o) { (void)p; (void)s; (void)n; direction[a] = o; }
static inline void pio_gpio_init(PIO p, uint a) { (void)p; (void)a; }
static inline uint pio_get_dreq(PIO p, uint s, bool t) { (void)p; (void)s; (void)t; return 0; }
static inline int dma_claim_unused_channel(bool r) { (void)r; return 0; }
static inline void dma_channel_abort(uint c) { (void)c; }
static inline dma_channel_config dma_channel_get_default_config(uint c) { (void)c; return (dma_channel_config){ 0 }; }
static inline void channel_config_set_transfer_data_size(dma_channel_config *c, int a) { (void)c; (void)a; }
static inline void channel_config_set_read_increment(dma_channel_config *c, bool a) { (void)c; (void)a; }
static inline void channel_config_set_write_increment(dma_channel_config *c, bool a) { (void)c; (void)a; }
static inline void channel_config_set_ring(dma_channel_config *c, bool a, uint n) { (void)c; (void)a; (void)n; }
static inline void channel_config_set_dreq(dma_channel_config *c, uint a) { (void)c; (void)a; }
static inline uint32_t dma_encode_endless_transfer_count(void) { return 0; }
void dma_channel_configure(uint, const dma_channel_config *, volatile void *, const volatile void *, uint32_t, bool);
#endif
