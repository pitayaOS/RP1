// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  pico.h: the Pico of Tools/Pico, as the tests on the Pi speak with it: over I2C1, address 0x54. partner.c tells what the places and the orders mean.
//
//  There are no resistors in its wires. So before a test drives one of them it asks here whether the Pico is off there, and GPIO 19, which the Pico drives, is never made an output.
//
#ifndef pico_h
#define pico_h

#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "../../RP1Header/HeaderCalls.h"

enum { PICO = 0x54, PICO_COUNT = 2, PICO_REST = 5, PICO_MODE = 6, PICO_SPI = 7, PICO_METER = 8 };      // address and orders
enum { PICO_OFF = 0, PICO_SPI_ON = 1, PICO_METER_ON = 2, PICO_SILENT = -1 };                           // its state

typedef struct { uint32_t cycles, shortest, longest, least, most, lost, second, zero; uint64_t all, high; } PicoMeter;

static io_connect_t pico_bus;

static bool pico_open(void) {
    io_service_t i2c = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kHeaderI2CService));
    kern_return_t result = i2c ? IOServiceOpen(i2c, mach_task_self(), 0, &pico_bus) : kIOReturnNotFound;
    if (i2c) IOObjectRelease(i2c);
    return result == kIOReturnSuccess;
}

static bool pico_order(uint8_t what, uint8_t number) {
    struct { I2CMessage message; uint8_t bytes[3]; } out = { { 3, 0 }, { 11, what, number } };
    uint64_t scalars[2] = { PICO, 1 }, said[3] = { 99 };
    uint32_t count = 3;
    kern_return_t result = IOConnectCallMethod(pico_bus, kI2CTransfer, scalars, 2, &out, 7, said, &count, NULL, NULL);
    usleep(20000);
    return result == kIOReturnSuccess && said[0] == kTransferDone;
}

static bool pico_read(uint8_t place, void *in, uint16_t length) {
    struct { I2CMessage messages[2]; uint8_t place; } out = { { { 1, 0 }, { length, kI2CRead } }, place };
    uint64_t scalars[2] = { PICO, 2 }, said[3] = { 99 };
    uint32_t count = 3;
    size_t size = length;
    return IOConnectCallMethod(pico_bus, kI2CTransfer, scalars, 2, &out, 9, said, &count, in, &size) == kIOReturnSuccess && said[0] == kTransferDone && size == length;
}

__attribute__((unused)) static int pico_state(void) {
    uint32_t state = 0;
    return pico_read(124, &state, 4) && state < 4 ? (int)state : PICO_SILENT;
}

/// The meter's numbers of one moment: the Pico takes them together only when a read begins at 96 or 124, so never read from 128 on.
static bool pico_meter(PicoMeter *meter) {
    struct { uint32_t state; uint8_t meter[sizeof(PicoMeter)]; } in;
    if (!pico_read(124, &in, sizeof(in))) return false;
    memcpy(meter, in.meter, sizeof(*meter));
    return true;
}

/// i2c-plugin.cpp in QEMU, where time is rough: its meter counts PWM's own ticks
__attribute__((unused)) static bool pico_is_played(void) {
    PicoMeter meter;
    return pico_meter(&meter) && meter.second == 50000000;
}

#endif
