// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  sensors.h: talks to a DS18B20 and an HX711 through kGPIOTimed, as a library of an app would. For timed-test.c and the unit tests
//
#ifndef sensors_h
#define sensors_h

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct { uint32_t outcome, done; uint64_t seen, longest; } TimedResult;
/// One call. False: it failed
typedef bool (*TimedCall)(void *context, uint32_t kind, uint32_t count, uint64_t bits, TimedResult *result);
typedef struct { TimedCall call; void *context; uint32_t late, stuck, failed; uint64_t longest; } Sensor;

/// Done, or false. Late ones are counted
static inline bool sensor_call(Sensor *sensor, uint32_t kind, uint32_t count, uint64_t bits, uint64_t *seen) {
    TimedResult result = { 0, 0, 0, 0 };
    if (!sensor->call(sensor->context, kind, count, bits, &result)) { sensor->failed++; return false; }
    if (result.longest > sensor->longest) sensor->longest = result.longest;
    sensor->late += result.outcome == 1;
    sensor->stuck += result.outcome == 2;
    if (seen) *seen = result.seen;
    return result.outcome == 0;
}

static inline uint8_t sensor_crc(const uint8_t *bytes, size_t count) {
    uint8_t sum = 0;
    for (size_t i = 0; i < count; i++) {
        sum ^= bytes[i];
        for (int bit = 0; bit < 8; bit++) sum = (uint8_t)(sum >> 1 ^ (sum & 1 ? 0x8c : 0));
    }
    return sum;
}

/// 1 somebody answered, 0 nobody, -1 it is not known
static inline int wire_reset(Sensor *sensor) {
    uint64_t seen = 0;
    return !sensor_call(sensor, 1, 0, 0, &seen) ? -1 : seen & 1;
}
static inline bool wire_write(Sensor *sensor, uint32_t count, uint64_t bits) { return sensor_call(sensor, 2, count, bits, NULL); }
static inline bool wire_read(Sensor *sensor, uint32_t count, uint64_t *bits) { return sensor_call(sensor, 2, count, count == 64 ? ~0ull : (1ull << count) - 1, bits); }

/// All sensors on the wire: how many were found, or -1 if a call was late and all has to begin anew
static inline int wire_search(Sensor *sensor, uint64_t *found, int most) {
    uint64_t last = 0;
    int split = -1, count = 0;                      // the last place where it took the 0 although there was a 1 as well
    do {
        int answered = wire_reset(sensor);
        if (answered <= 0) return answered < 0 ? -1 : count;
        if (!wire_write(sensor, 8, 0xf0)) return -1;
        uint64_t rom = 0;
        int next = -1;
        for (int i = 0; i < 64; i++) {
            uint64_t two;
            if (!wire_read(sensor, 2, &two)) return -1;
            if (two == 3) return -1;                // nobody is there any more
            bool one = two == 1;
            if (two == 0) {
                one = i == split || (i < split && (last >> i & 1));
                if (!one) next = i;
            }
            rom |= (uint64_t)one << i;
            if (!wire_write(sensor, 1, one)) return -1;
        }
        uint8_t bytes[8];
        memcpy(bytes, &rom, 8);
        if (sensor_crc(bytes, 7) != bytes[7]) return -2;                    // a wrong bit was given out as a right one
        if (count < most) found[count] = rom;
        count++;
        last = rom;
        split = next;
    } while (split >= 0 && count < 100);
    return count;
}

/// 1 good, -1 late, 0 nobody, -2 a wrong checksum
static inline int wire_scratchpad(Sensor *sensor, uint64_t rom, uint8_t *bytes) {
    int answered = wire_reset(sensor);
    if (answered != 1) return answered;
    uint64_t low, high;
    if (!wire_write(sensor, 8, 0x55) || !wire_write(sensor, 64, rom) || !wire_write(sensor, 8, 0xbe) || !wire_read(sensor, 64, &low) || !wire_read(sensor, 8, &high)) return -1;
    memcpy(bytes, &low, 8);
    bytes[8] = (uint8_t)high;
    return sensor_crc(bytes, 8) == bytes[8] && (bytes[4] & 0x9f) == 0x1f ? 1 : -2;       // nothing but zeros has a right checksum too, but no such setting
}

/// Begins to measure, on all of them
static inline int wire_convert(Sensor *sensor) {
    int answered = wire_reset(sensor);
    return answered != 1 ? answered : wire_write(sensor, 8, 0xcc) && wire_write(sensor, 8, 0x44) ? 1 : -1;
}

/// 24 bits, the highest first, and what came after them. `pulses` is 25 to 27
static inline bool scales_read(Sensor *sensor, uint32_t pulses, uint32_t *word, uint32_t *rest) {
    uint64_t seen;
    if (!sensor_call(sensor, 3, pulses, 0, &seen)) return false;
    *word = 0;
    for (int i = 0; i < 24; i++) *word = *word << 1 | (uint32_t)(seen >> i & 1);
    *rest = (uint32_t)(seen >> 24);
    return true;
}

#endif
