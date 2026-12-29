//
//  PinsModel.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  RP1's 28 pins of the header, for the unit tests and for the test in QEMU: control, status, levels and pads with their aliases, noted edges and the interrupt, and the
//  wires outside. After RP1 Peripherals, 2.4 and 3.1 to 3.3. What it does not say has a switch here.
//

#ifndef PinsModel_hpp
#define PinsModel_hpp

#include <stdint.h>
#include <functional>
#include <vector>

struct PinsModel
{
    static constexpr uint32_t kPins = 28, kIO = 0xd0000, kRIO = 0xe0000, kPads = 0xf0000;
    enum Outside : int8_t { nothing = -1, low = 0, high = 1 };
    struct Write { uint32_t at, value; };
    /// What a wire was: driven by the pin itself, and its level.
    struct Seen { bool driven, level; bool operator==(const Seen &) const = default; };

    // Switches for what the documents leave open
    bool notesWhileMasked = true;                   ///< Edges are noted although their mask is off

    uint32_t control[kPins], pad[kPins];
    bool rose[kPins] = {}, fell[kPins] = {}, seen[kPins] = {};
    Outside outside[kPins];
    int wire[kPins];                                ///< Another pin, or -1
    bool peripheralDrives[kPins] = {}, peripheralLevel[kPins] = {};     ///< With any function but 5
    uint32_t out = 0, enable = 0, interrupts = 0;
    std::vector<Write> writes;
    std::vector<Seen> history[kPins];
    uint32_t edges[kPins] = {};                     ///< How often the input has changed
    std::vector<const char *> complaints;
    std::function<void()> before;                   ///< Before each access: the world goes on
    std::function<void(uint32_t)> watch;            ///< Each write, with its offset

    /// As a Pi 5 has them after a start: free pins have no function, the pad off and the input off.
    PinsModel()
    {
        for (uint32_t pin = 0; pin < kPins; pin++) {
            control[pin] = 0x9f;
            pad[pin] = pin < 9 ? 0x9a : 0x96;
            outside[pin] = nothing;
            wire[pin] = -1;
        }
        settle();
    }

    bool drives(uint32_t pin) const
    {
        const uint32_t over = control[pin] >> 14 & 3;
        const bool wants = (control[pin] & 0x1f) == 5 ? enable >> pin & 1 : (control[pin] & 0x1f) == 31 ? false : peripheralDrives[pin];
        return over == 0 ? wants : over == 1 ? !wants : over == 3;
    }
    bool drivesWire(uint32_t pin) const { return drives(pin) && (pad[pin] & 0x80) == 0; }
    bool drivenLevel(uint32_t pin) const
    {
        const uint32_t over = control[pin] >> 12 & 3;
        const bool level = (control[pin] & 0x1f) == 5 ? out >> pin & 1 : (control[pin] & 0x1f) == 31 ? false : peripheralLevel[pin];
        return over == 0 ? level : over == 1 ? !level : over == 3;
    }
    bool levelOf(uint32_t pin) const
    {
        if (drivesWire(pin)) {
            return drivenLevel(pin);
        }
        if (outside[pin] != nothing) {
            return outside[pin] == high;
        }
        if (wire[pin] >= 0 && drivesWire(static_cast<uint32_t>(wire[pin]))) {
            return drivenLevel(static_cast<uint32_t>(wire[pin]));
        }
        if ((pad[pin] & 0xc) == 0 && wire[pin] >= 0) {
            return (pad[wire[pin]] & 8) != 0;       // hangs on the other one's pull
        }
        return (pad[pin] & 8) != 0;
    }
    /// Two outputs on one wire, one high and one low: what no test and no driver may ever do.
    bool fights(uint32_t pin) const
    {
        return wire[pin] >= 0 && drivesWire(pin) && drivesWire(static_cast<uint32_t>(wire[pin])) && drivenLevel(pin) != drivenLevel(static_cast<uint32_t>(wire[pin]));
    }

    /// After every change: levels, notes, history.
    void settle()
    {
        settle(0, kPins);
    }
    /// Only these pins, for whoever has no time
    void settle(uint32_t from, uint32_t to)
    {
        for (uint32_t pin = from; pin < to; pin++) {
            const bool level = levelOf(pin), input = (pad[pin] & 0x40) != 0 && level;
            const Seen now = { drivesWire(pin), level };
            if (history[pin].empty() || !(history[pin].back() == now)) {
                history[pin].push_back(now);
            }
            if (input != seen[pin]) {
                seen[pin] = input;
                edges[pin]++;
                if (notesWhileMasked || (control[pin] >> 20 & 3) != 0) {
                    (input ? rose : fell)[pin] = true;
                }
            }
        }
    }
    void setOutside(uint32_t pin, Outside level)
    {
        outside[pin] = level;
        settle();
    }

    uint32_t raw() const
    {
        uint32_t mask = 0;
        for (uint32_t pin = 0; pin < kPins; pin++) {
            const uint32_t events = (fell[pin] ? 1 : 0) | (rose[pin] ? 2 : 0) | (seen[pin] ? 8 : 4);
            mask |= (control[pin] >> 20 & events) != 0 ? 1u << pin : 0;
        }
        return mask;
    }
    uint32_t flagged() const { return raw() & interrupts; }

    uint32_t read(uint32_t at)
    {
        if (before) {
            before();
        }
        at &= ~0x3000u;
        if (at >= kIO && at < kIO + 8 * kPins) {
            const uint32_t pin = (at - kIO) / 8;
            if (at % 8 == 4) {
                return control[pin];
            }
            return (drives(pin) ? 1u << 13 : 0) | (drivenLevel(pin) ? 1u << 9 : 0) | (seen[pin] ? 1u << 17 | 1u << 23 : 1u << 22) | (fell[pin] ? 1u << 20 : 0) |
                (rose[pin] ? 1u << 21 : 0);
        }
        if (at > kPads && at <= kPads + 4 * kPins) {
            return pad[(at - kPads) / 4 - 1];
        }
        switch (at) {
        case kIO + 0x100: return raw();
        case kIO + 0x11c: return interrupts;
        case kIO + 0x124: return flagged();
        case kRIO: return out;
        case kRIO + 4: return enable;
        case kRIO + 8: case kRIO + 0xc: {
            uint32_t mask = 0;
            for (uint32_t pin = 0; pin < kPins; pin++) {
                mask |= seen[pin] ? 1u << pin : 0;
            }
            return mask;
        }
        case kPads: return 0;
        }
        complaints.push_back("a read of a register that is not known");
        return 0;
    }

    void write(uint32_t at, uint32_t value)
    {
        if (before) {
            before();
        }
        writes.push_back({ at, value });
        if (watch) {
            watch(at);
        }
        const uint32_t how = at >> 12 & 3;
        at &= ~0x3000u;
        const auto change = [&](uint32_t &word) { word = how == 0 ? value : how == 1 ? word ^ value : how == 2 ? word | value : word & ~value; };
        if (at >= kIO && at < kIO + 8 * kPins && at % 8 == 4) {
            const uint32_t pin = (at - kIO) / 8;
            const bool reset = how != 3 && (value & 1u << 28) != 0;
            if (reset && how != 2) {
                complaints.push_back("a reset of the edges that also writes other bits");
            }
            change(control[pin]);
            control[pin] &= ~(1u << 28);
            settle();
            if (reset) {
                rose[pin] = fell[pin] = false;      // also an edge that came just before
            }
        } else if (at > kPads && at <= kPads + 4 * kPins) {
            change(pad[(at - kPads) / 4 - 1]);
            settle();
        } else if (at == kIO + 0x11c) {
            change(interrupts);
        } else if (at == kRIO) {
            change(out);
            settle();
        } else if (at == kRIO + 4) {
            change(enable);
            settle();
        } else {
            complaints.push_back("a write to a register that is not ours");
        }
    }

    /// One of the three blocks, as the driver's code sees it.
    struct Registers {
        PinsModel *model;
        uint32_t base;
        uint32_t read(uint32_t at) const { return model->read(base + at); }
        void write(uint32_t at, uint32_t value) const { model->write(base + at, value); }
    };
    Registers io() { return { this, kIO }; }
    Registers rio() { return { this, kRIO }; }
    Registers pads() { return { this, kPads }; }
};

#endif /* PinsModel_hpp */
