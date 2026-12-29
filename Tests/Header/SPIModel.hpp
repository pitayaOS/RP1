// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  SPIModel.hpp: RP1's SPI controller as RP2040's datasheet describes it, with a device at its pins, and time that passes only by what is done.
//
#ifndef SPIModel_hpp
#define SPIModel_hpp

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

struct SPIModel {
    struct Byte { uint8_t out; bool selected; uint32_t mode, divider; uint64_t end; };

    uint32_t places = 64;
    bool words = true, there = true, stuck = false;
    unsigned blind = 0;                                         // so many reads from now one finds all ones
    bool needsSelect = true;                                    // else a byte may also go out without one
    uint64_t now = 0, readCost = 1000, writeCost = 100;
    bool selected = false;
    std::vector<Byte> wire;
    std::vector<std::string> wrong;
    std::vector<std::pair<uint64_t, bool>> selects;
    std::function<uint8_t(uint8_t, size_t)> device = [](uint8_t byte, size_t) { return uint8_t(~byte); };
    std::function<void()> onRead;
    std::deque<uint32_t> sending, received;
    uint32_t control = 7 << 16, enable = 0, slaves = 0, divider = 0, sendLevel = 0, receiveLevel = 0, mask = 0;
    bool shifting = false;
    uint32_t shift = 0;
    uint64_t shiftEnds = 0;

    uint32_t size() const { return ((control >> 16 & 31) + 1) / 8; }
    uint32_t raw() const { return (sending.size() <= sendLevel ? 1u : 0) | (received.size() > receiveLevel ? 16u : 0); }
    bool interrupt() const { return there && (enable & 1) && (raw() & mask) != 0; }
    void complain(const char *what) { if (wrong.size() < 20) { wrong.push_back(what); } }

    void begin()
    {
        if (!shifting && (enable & 1) && slaves != 0 && !sending.empty() && !stuck && divider != 0) {
            shift = sending.front();
            sending.pop_front();
            shifting = true;
            shiftEnds = now + 5ull * divider * 8 * size();
        }
    }
    void run(uint64_t nanoseconds)
    {
        const uint64_t end = now + nanoseconds;
        for (begin(); shifting && shiftEnds <= end; begin()) {
            now = shiftEnds;
            shifting = false;
            uint32_t back = 0;
            for (uint32_t i = size(); i-- != 0;) {
                const uint8_t out = uint8_t(shift >> 8 * i);
                if (control & 1 << 11) { back = back << 8 | out; continue; }
                back = back << 8 | device(out, wire.size());
                wire.push_back({ out, selected, control >> 6 & 3, divider, now });
                if (!selected && needsSelect) { complain("a byte without the chip select"); }
            }
            if ((control >> 8 & 3) != 1) {
                if (received.size() == places) { complain("the receiving queue runs over"); } else { received.push_back(back); }
            }
        }
        now = end;
    }
    void select(bool on)
    {
        if (shifting || !sending.empty()) { complain("the chip select moves in the middle"); }
        if (on != selected) { selects.push_back({ now, on }); }
        selected = on;
    }
    bool busy() const { return shifting || !sending.empty(); }
    uint32_t front() const { return received.empty() ? 0 : received.front(); }
    uint32_t read(uint32_t at)
    {
        run(readCost);
        if (onRead) { onRead(); }
        if (!there || (blind != 0 && --blind == 0)) { return ~0u; }
        switch (at) {
        case 0x00: return control;
        case 0x08: return enable;
        case 0x10: return slaves;
        case 0x14: return divider;
        case 0x20: return uint32_t(sending.size());
        case 0x24: return uint32_t(received.size());
        case 0x28: return (shifting || !sending.empty() ? 1u : 0) | (sending.size() < places ? 2u : 0) | (sending.empty() ? 4u : 0) | (received.empty() ? 0 : 8u);
        case 0x2c: return mask;
        case 0x48: return 0;
        case 0x60: {
            if (received.empty()) { complain("a read from an empty queue"); return 0; }
            const uint32_t value = received.front();
            received.pop_front();
            return value;
        }
        default: complain("a read of another register"); return 0;
        }
    }
    void write(uint32_t at, uint32_t value)
    {
        run(writeCost);
        if (!there) { return; }
        const auto isOff = [&] { if (enable & 1) { complain("a setting changes while it is on"); } };
        switch (at) {
        case 0x00: isOff(); control = words ? value : (value & ~(31u << 16)) | (value & 15u << 16); break;
        case 0x08:
            enable = value;
            if (!(value & 1)) { sending.clear(); received.clear(); shifting = false; }
            break;
        case 0x10: slaves = value; break;
        case 0x14: isOff(); divider = value & 0xfffe; break;
        case 0x18: sendLevel = value; break;
        case 0x1c: receiveLevel = value; break;
        case 0x2c: mask = value; break;
        case 0x60:
            if (!(enable & 1)) { complain("data while it is off"); }
            if (sending.size() == places) { complain("the sending queue runs over"); } else { sending.push_back(value); }
            break;
        default: complain("a write to another register");
        }
        begin();
    }
};

#endif /* SPIModel_hpp */
