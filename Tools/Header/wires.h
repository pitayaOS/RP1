// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  wires.h: what is connected to pins, found out with their weak pulls before a test drives any. For the tests that run on a Pi.
//
//  The rule: no test drives two pins at once that are joined, and none a pin that something else holds. On the Pis for these tests a wire joins GPIO 12 and 13.
//
#ifndef wires_h
#define wires_h

#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "../../RP1Header/HeaderCalls.h"

static uint32_t wires_read(io_connect_t gpio) {
    uint64_t levels = 0;
    uint32_t count = 1;
    usleep(200);                                            // a pull of some 50 kOhm and a long wire
    return IOConnectCallMethod(gpio, kGPIORead, NULL, 0, NULL, 0, &levels, &count, NULL, NULL) ? 0 : (uint32_t)levels;
}

static bool wires_pull(io_connect_t gpio, uint32_t pins, uint64_t pull) {
    uint64_t in[] = { pins, kGPIOInput, pull, 0 };
    return !pins || !IOConnectCallMethod(gpio, kGPIOSetUp, in, 4, NULL, 0, NULL, NULL, NULL, NULL);
}

/// `pins` are claimed and may be inputs. Returns those that follow their pulls, so nobody else holds them. joined[pin]: which others it is joined to, by a wire outside.
/// In doubt it says that a pin is held or joined.
static uint32_t wires_look(io_connect_t gpio, uint32_t pins, uint32_t joined[kHeaderPins]) {
    bool done = wires_pull(gpio, pins, kGPIOPullDown);
    uint32_t held = wires_read(gpio) & pins;
    done = wires_pull(gpio, pins, kGPIOPullUp) && done;
    held |= ~wires_read(gpio) & pins;
    for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
        joined[pin] = 0;
        if (!(pins & 1u << pin)) continue;
        const uint32_t others = pins & ~(1u << pin);
        // The others get the opposite level and are then let go: whoever still changes with this pin's pull is joined to it
        done = wires_pull(gpio, others, kGPIOPullDown) && wires_pull(gpio, others, kGPIOPullNone) && wires_pull(gpio, 1u << pin, kGPIOPullUp) && done;
        uint32_t with = wires_read(gpio);
        done = wires_pull(gpio, others, kGPIOPullUp) && wires_pull(gpio, others, kGPIOPullNone) && wires_pull(gpio, 1u << pin, kGPIOPullDown) && done;
        with &= ~wires_read(gpio);
        joined[pin] = with & others;
    }
    wires_pull(gpio, pins, kGPIOPullDown);
    for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
        for (uint32_t other = 0; other < pin; other++) {
            if ((joined[pin] >> other | joined[other] >> pin) & 1) {
                joined[pin] |= 1u << other;
                joined[other] |= 1u << pin;
                printf("       GPIO %u and %u are joined by a wire\n", other, pin);
            }
        }
        if (held & 1u << pin) printf("       GPIO %u does not follow its pull: something is connected that holds it\n", pin);
    }
    return done ? pins & ~held : 0;
}

/// Of these pins, as many as may be driven at the same time.
__attribute__((unused)) static uint32_t wires_apart(uint32_t pins, const uint32_t joined[kHeaderPins]) {
    uint32_t apart = 0;
    for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
        if (pins & 1u << pin && !(joined[pin] & apart)) apart |= 1u << pin;
    }
    return apart;
}

#endif
