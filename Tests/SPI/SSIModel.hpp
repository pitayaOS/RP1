//
//  SSIModel.hpp
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Models of RP1's SPI controller, of its chip select pin, and of a Winbond W25Q128 behind them. The unit tests use them on the Mac and
//  the test kext uses them in QEMU, so nothing here needs a library. Strict: what the documents forbid is written down in `violation`.
//

#ifndef SSIModel_hpp
#define SSIModel_hpp

#include <stdint.h>

namespace Model {

/// The chip, byte by byte. Writes and erases happen when the chip is let go, as in the real one, and keep it busy for a few looks.
struct Flash {
    uint8_t *memory = nullptr;                  ///< The first `size` bytes; the rest reads as erased
    uint32_t size = 0;
    uint8_t status = 0;
    uint32_t busyLooks = 3, busy = 0;
    uint32_t commands = 0, erases = 0, programs = 0, statusWrites = 0, refused = 0;
    uint32_t first = ~0u, last = 0;             ///< What was written or erased

    /// The power goes during write number `cutAt` of those counted since `writes` was 0, and nothing after it arrives.
    enum class Cut { lost, half, scrambled } cut = Cut::lost;   ///< None of it, its first half, or some bits everywhere
    uint32_t cutAt = 0, writes = 0, firstErase = ~0u;

    void select()
    {
        count = 0;
        command = 0;
        address = 0;
    }

    bool dead = false;              ///< Not there: the line stays high

    uint8_t exchange(uint8_t in)
    {
        if (dead) {
            return 0xff;
        }
        const uint32_t at = count++;
        if (at == 0) {
            command = in;
            commands++;
            return 0xff;
        }
        if ((status & 1) && command != 0x05) {
            return 0xff;
        }
        switch (command) {
        case 0x9f: {
            const uint8_t id[] = { 0xef, 0x40, 0x18 };
            return at <= 3 ? id[at - 1] : 0xff;
        }
        case 0x05: {
            const uint8_t now = status;
            if ((status & 1) && --busy == 0) {
                status &= ~3;
            }
            return now;
        }
        case 0x01:
            page[0] = in;
            return 0xff;
        case 0x02: case 0x03: case 0x20: case 0xd8:
            if (at <= 3) {
                address = address << 8 | in;
                return 0xff;
            }
            if (command == 0x03) {
                const uint32_t from = (address + at - 4) & 0xffffff;
                return from < size ? memory[from] : 0xff;
            }
            page[(at - 4) & 0xff] = in;
            return 0xff;
        }
        return 0xff;
    }

    void deselect()
    {
        if (count == 0 || (status & 1)) {
            return;
        }
        switch (command) {
        case 0x06: status |= 2; return;
        case 0x04: status &= ~2; return;
        case 0x01: case 0x02: case 0x20: case 0xd8: break;
        default: return;
        }
        if (!(status & 2)) {
            refused++;
            return;
        }
        if (command == 0x01) {
            statusWrites++;
            status = page[0] & 0xfc;
            return;
        }
        writes++;
        const bool erase = command != 0x02, now = cutAt != 0 && writes == cutAt;
        uint32_t bytes = command == 0x20 ? 0x1000 : command == 0xd8 ? 0x10000 : count - 4 < 256 ? count - 4 : 256;
        if (erase) {
            address &= ~(bytes - 1);
            firstErase = firstErase == ~0u ? address : firstErase;
        }
        if ((cutAt != 0 && writes > cutAt) || (now && cut == Cut::lost)) {
            bytes = 0;
        } else if (now && cut == Cut::half) {
            bytes /= 2;
        }
        for (uint32_t i = 0; i < bytes; i++) {                  // a program wraps in its page
            const uint32_t to = erase ? address + i : (address & ~0xffu) | ((address + i) & 0xff);
            const uint8_t before = to < size ? memory[to] : 0xff;
            uint8_t after = erase ? 0xff : before & page[i];
            if (now && cut == Cut::scrambled) {
                noise = noise * 1103515245 + 12345;
                after = uint8_t(before ^ ((before ^ after) & (noise >> 16)));
            }
            touch(to, after);
        }
        (erase ? erases : programs)++;
        busy = busyLooks;
        status = busy != 0 ? status | 1 : status & ~3;
    }

private:
    uint32_t count = 0, address = 0, noise = 1;
    uint8_t command = 0, page[256] {};

    void touch(uint32_t at, uint8_t value)
    {
        if (at < size) {
            memory[at] = value;
        }
        first = at < first ? at : first;
        last = at > last ? at : last;
    }
};

/// DW_apb_ssi with one chip on it. Every look at the status or at a level lets `speed` bytes pass.
struct Board {
    Flash flash;
    uint32_t depth = 64, speed = 2;
    uint32_t looksPerByte = 1;                  ///< With `speed` 0: that many looks for one byte
    uint64_t now = 0;                           ///< A look costs a microsecond
    bool linkDown = false, stuck = false, losesBytes = false;
    uint32_t stopsAfter = ~0u, losesAfter = ~0u;        ///< Gets stuck, or begins to lose bytes, when that many bytes have passed
    uint32_t passed = 0, selections = 0;
    uint32_t accesses = 0, diesAt = ~0u;        ///< The link goes down with that access to a register
    uint8_t wire[16] {};                        ///< The first bytes sent since the chip was selected
    uint32_t wireCount = 0;
    const char *violation = nullptr;

    uint32_t control = 0, divider = 0, slaves = 0, pin = 0x1f, interrupts = 0;
    bool enabled = false;

    bool selected() const { return (pin >> 12 & 0xf) == 0xe; }

    uint32_t read(uint32_t offset)
    {
        now++;
        linkDown = linkDown || ++accesses >= diesAt;
        if (linkDown) {
            return ~0u;
        }
        switch (offset) {
        case 0x00: return control;
        case 0x08: return enabled;
        case 0x10: return slaves;
        case 0x14: return divider;
        case 0x20: run(); return sending;
        case 0x24: run(); return receiving;
        case 0x28:
            run();
            lastEdge -= lastEdge != 0;
            return ((sending != 0 && slaves != 0) || lastEdge != 0 ? 1 : 0) | (sending < depth ? 2 : 0) | (sending == 0 ? 4 : 0) | (receiving != 0 ? 8 : 0) |
                (receiving == depth ? 16 : 0);
        case 0x34: return interrupts;
        case 0x48: { const uint32_t was = interrupts; interrupts = 0; return was != 0; }
        case 0x5c: return 0x3430322a;
        case 0x60: {
            if (receiving == 0) {
                forbid("read from an empty FIFO");
                return 0;
            }
            const uint8_t byte = received[0];
            shift(received, receiving);
            return byte;
        }
        }
        forbid("read a register the driver should not know");
        return 0;
    }

    void write(uint32_t offset, uint32_t value)
    {
        linkDown = linkDown || ++accesses >= diesAt;
        if (linkDown) {
            return;
        }
        if (enabled && (offset == 0x00 || offset == 0x14)) {
            forbid("changed the settings while enabled");
        }
        switch (offset) {
        case 0x00:
            control = value;
            if (value & 0x300) {
                forbid("not both directions");
            }
            return;
        case 0x08:
            enabled = value & 1;
            if (!enabled) {
                sending = receiving = lastEdge = 0;
            }
            return;
        case 0x10: slaves = value; return;
        case 0x14:
            divider = value;
            if (value == 0 || (value & 1) || value > 0xfffe) {
                forbid("a divider the controller cannot do");
            }
            return;
        case 0x2c: return;
        case 0x60:
            if (!enabled) {
                forbid("sent while disabled");
            } else if (sending == depth) {
                forbid("sent to a full FIFO");
            } else {
                sent[sending++] = uint8_t(value);
            }
            return;
        }
        forbid("wrote a register the driver should not know");
    }

    /// The driver's thread does not run, but the controller does.
    void sleep(uint32_t microseconds)
    {
        now += microseconds;
        for (uint32_t i = 0; i < microseconds && sending != 0; i++) {
            pass();
        }
        lastEdge = 0;
    }

    uint32_t readPin(uint32_t offset) { now++; return linkDown ? ~0u : offset == 4 ? pin : 0; }
    void writePin(uint32_t offset, uint32_t value)
    {
        if (linkDown) {
            return;
        }
        if (offset != 4) {
            forbid("wrote the pin's status");
        }
        const bool was = selected();
        if (sending != 0 || receiving != 0 || lastEdge != 0) {
            forbid("moved the chip select during a transfer");
        }
        pin = value;
        if (selected() && !was) {
            selections++;
            wireCount = 0;
            flash.select();
        } else if (!selected() && was) {
            flash.deselect();
        }
    }

private:
    uint32_t sending = 0, receiving = 0;
    uint32_t looks = 0;
    uint32_t lastEdge = 0;                      ///< After the last byte the clock has half a period to go: still busy for a few looks
    uint8_t sent[256] {}, received[256] {};

    void forbid(const char *what) { violation = violation != nullptr ? violation : what; }
    static void shift(uint8_t *fifo, uint32_t &count)
    {
        count--;
        for (uint32_t i = 0; i < count; i++) {
            fifo[i] = fifo[i + 1];
        }
    }
    void run()
    {
        if (speed == 0 && ++looks % looksPerByte == 0) {
            pass();
        }
        for (uint32_t i = 0; i < speed; i++) {
            pass();
        }
    }
    void pass()
    {
        if (enabled && slaves != 0 && sending != 0 && !stuck) {
            const uint8_t out = sent[0];
            shift(sent, sending);
            if (!selected()) {
                forbid("sent with no chip selected");
            }
            if (wireCount < sizeof(wire)) {
                wire[wireCount++] = out;
            }
            const uint8_t in = flash.exchange(out);
            if (receiving == depth || losesBytes || passed >= losesAfter) {
                interrupts |= 8;
            }
            if (receiving < depth) {
                received[receiving++] = in;
            }
            stuck = ++passed >= stopsAfter;
            lastEdge = 3;
        }
    }
};

struct Registers {
    Board *board;
    uint32_t read(uint32_t offset) const { return board->read(offset); }
    void write(uint32_t offset, uint32_t value) const { board->write(offset, value); }
};
struct Pin {
    Board *board;
    uint32_t read(uint32_t offset) const { return board->readPin(offset); }
    void write(uint32_t offset, uint32_t value) const { board->writePin(offset, value); }
};

} // namespace Model

#endif /* SSIModel_hpp */
