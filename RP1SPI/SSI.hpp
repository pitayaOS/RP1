//
//  SSI.hpp
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  RP1's SPI controller, a Synopsys DW_apb_ssi 4.02a, polled: its registers, the transfer, the chip select as a plain output, and which
//  commands a device may be sent.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac against a model of the registers. A block of registers is
//  any type with `uint32_t read(uint32_t offset) const` and `void write(uint32_t offset, uint32_t value) const`, offsets in bytes;
//  a clock is any type with `uint64_t microseconds() const` and `void delay(uint32_t microseconds) const`.
//
//  Sources: Raspberry Pi's "RP1 Peripherals" (3.1 pins and pads, 3.6 SPI: version, clock, addresses) and "RP2040 Datasheet" (4.10, the
//  registers of the same Synopsys block). The meaning of a device's settings was read in Apple's drivers; see Documents/RP1SPI.md.
//

#ifndef SSI_hpp
#define SSI_hpp

#include <stdint.h>

namespace SPI {

enum class Status : uint32_t {
    ok,
    notThere,           ///< The registers do not behave like the controller's: no link to RP1, or the wrong address
    badSettings,        ///< The controller cannot do what the device's settings ask for
    badCommand,
    refused,            ///< `allowed-commands` or `limited-commands` of the device forbid this command. Nothing was sent
    timedOut,           ///< The controller stopped in the middle
    overrun,            ///< It lost bytes that we did not fetch in time
    noMemory,           ///< The command's data could not be read or written
};

constexpr const char *describe(Status status)
{
    switch (status) {
    case Status::ok: return "ok";
    case Status::notThere: return "no SPI controller there";
    case Status::badSettings: return "it cannot do these settings";
    case Status::badCommand: return "the command makes no sense";
    case Status::refused: return "the command is not allowed";
    case Status::timedOut: return "the controller does not answer";
    case Status::overrun: return "the controller lost data";
    case Status::noMemory: return "the data is out of reach";
    }
    return "unknown";
}

/// A device's `reg`: 32 bytes, the same for every SPI controller under Apple's AppleARMSPIController.
struct Config {
    uint32_t chipSelect;
    uint32_t period;            ///< Of the clock, in ns
    uint8_t polarity;           ///< 1: the clock rests high
    uint8_t phase;              ///< 1: data is taken at the clock's second edge
    uint8_t mostSignificantFirst;
    uint8_t wordBits;
    uint32_t wordPause;         ///< ns
    uint32_t delay;             ///< Between the chip select and the clock, on both sides, in ns. 0: the next two count
    uint32_t delayBefore, delayAfter;
    uint32_t reserved;
};
static_assert(sizeof(Config) == 32);

/// A pin of RP1's bank 0 as a plain output: OEOVER 3, OUTOVER 2 or 3, no function (31), the filter's reset value.
enum : uint32_t { kPinLow = 0xe09f, kPinHigh = 0xf09f, kPinControl = 0x4 };

/// `Pin` is the chip select's two registers, status and control.
template <class Registers, class Pin, class Clock>
class Controller
{
public:
    enum Register : uint32_t {
        kControl = 0x00, kEnable = 0x08, kSlaves = 0x10, kDivider = 0x14, kReceived = 0x24, kStatus = 0x28, kInterruptMask = 0x2c,
        kRawInterrupts = 0x34, kClearInterrupts = 0x48, kVersion = 0x5c, kData = 0x60,
    };
    enum : uint32_t {
        kBusy = 1 << 0, kSendRoom = 1 << 1, kSendEmpty = 1 << 2,        // status
        kOverrun = 1 << 3,                                              // raw interrupts
        kPhase = 1 << 6, kPolarity = 1 << 7, kByteFrames = 7 << 16,     // control; both directions is 0
        kInputMHz = 200, kMaxDivider = 0xfffe, kMaxFIFO = 256, kChunk = 256,
        kFill = 0xff,                   ///< What is sent when a command only receives. Apple's controllers do the same
    };

    /// Finds the controller and leaves it ready, with nothing selected.
    Status start(const Registers &registers, const Pin &pin, const Clock &clock)
    {
        _registers = registers;
        _pin = pin;
        _clock = clock;
        _selected = false;
        if (!select(false)) {
            return Status::notThere;
        }
        _registers.write(kEnable, 0);
        _registers.write(kInterruptMask, 0);
        _registers.write(kSlaves, 0);
        _registers.write(kControl, kByteFrames);
        _registers.write(kDivider, 20);
        _registers.write(kEnable, 1);
        if (!idle() || _registers.read(kDivider) != 20) {
            return Status::notThere;
        }
        // No document gives the size of RP1's FIFO, so count what it takes. Nothing leaves it while no slave is enabled.
        _fifo = 0;
        while (_fifo <= kMaxFIFO && (_registers.read(kStatus) & kSendRoom)) {
            _registers.write(kData, kFill);
            _fifo++;
        }
        if (_fifo < 2 || _fifo > kMaxFIFO) {
            return Status::notThere;
        }
        _registers.write(kEnable, 0);           // empties it
        (void)_registers.read(kClearInterrupts);
        _registers.write(kSlaves, 1);           // the pin that this would drive is not connected: we have our own
        _registers.write(kEnable, 1);
        return idle() ? Status::ok : Status::notThere;
    }

    static Status check(const Config &c)
    {
        const bool good = c.chipSelect == 0 && c.period != 0 && divider(c.period) <= kMaxDivider && c.polarity <= 1 && c.phase <= 1 &&
            c.mostSignificantFirst == 1 && c.wordBits == 8 && c.wordPause == 0;
        return good ? Status::ok : Status::badSettings;
    }

    /// The smallest even divider that is not faster than asked for.
    static constexpr uint64_t divider(uint32_t period)
    {
        const uint64_t cycles = (uint64_t(period) * kInputMHz + 999) / 1000;
        return cycles <= 2 ? 2 : (cycles + 1) & ~1ull;
    }

    Status configure(const Config &c)
    {
        if (const Status status = check(c); status != Status::ok) {
            return status;
        }
        _control = kByteFrames | (c.polarity ? kPolarity : 0) | (c.phase ? kPhase : 0);
        _divider = uint32_t(divider(c.period));
        set();
        _delayBefore = microseconds(c.delay != 0 ? c.delay : c.delayBefore);
        _delayAfter = microseconds(c.delay != 0 ? c.delay : c.delayAfter);
        _patience = 1000 + 4 * 8 * uint32_t(divider(c.period)) / kInputMHz;      // a millisecond and four bytes
        return Status::ok;
    }

    /// What a device may be sent. The lists are not copied. A list that is nullptr does not restrict anything.
    struct Allowed {
        /// This command may only have an address from `first` to before `end`: the three bytes after it, most significant first.
        struct Limit { uint32_t command, first, end; };

        const uint8_t *commands = nullptr;
        uint32_t commandCount = 0;
        const Limit *limits = nullptr;
        uint32_t limitCount = 0;

        /// `bytes` are the first that the device would get. A limited command must come with its whole address.
        bool has(const uint8_t *bytes, uint32_t count) const
        {
            bool listed = commands == nullptr;
            for (uint32_t i = 0; commands != nullptr && i < commandCount; i++) {
                listed = listed || commands[i] == bytes[0];
            }
            bool limited = false, within = false;
            for (uint32_t i = 0; limits != nullptr && i < limitCount; i++) {
                if (limits[i].command == bytes[0]) {
                    const uint32_t address = count < 4 ? ~0u : uint32_t(bytes[1]) << 16 | uint32_t(bytes[2]) << 8 | bytes[3];
                    limited = true;
                    within = within || (address >= limits[i].first && address < limits[i].end);
                }
            }
            return listed && (!limited || within);
        }
    };

    /// One transfer, as long as the longer direction. `data` has `bool send(uint64_t at, uint8_t *to, uint32_t count)`, which gives us
    /// bytes to send, and `bool receive(uint64_t at, const uint8_t *from, uint32_t count)`. They may share one buffer: what is to be
    /// sent is always fetched before anything is stored in its place. With `keepSelected` the next transfer goes on with this command.
    template <class Data>
    Status execute(uint64_t sendLength, uint64_t receiveLength, bool keepSelected, const Allowed &allowed, Data &&data)
    {
        const uint64_t length = sendLength > receiveLength ? sendLength : receiveLength;
        if (_lost && !recover()) {
            return Status::notThere;
        }
        if (length > UINT32_MAX) {
            return finish(Status::badCommand, false);
        }
        uint8_t chunk[kChunk];
        for (uint64_t at = 0; at < length;) {
            const uint32_t count = length - at < kChunk ? uint32_t(length - at) : uint32_t(kChunk);
            const uint32_t send = at >= sendLength ? 0 : sendLength - at < count ? uint32_t(sendLength - at) : count;
            if (send != 0 && !data.send(at, chunk, send)) {
                return finish(Status::noMemory, false);
            }
            for (uint32_t i = send; i < count; i++) {
                chunk[i] = kFill;
            }
            // Only the first byte after the chip is selected is a command.
            if (!_begun && !allowed.has(chunk, count)) {
                return finish(Status::refused, false);
            }
            if (!select(true)) {
                return finish(Status::notThere, false);
            }
            _begun = true;
            if (const Status status = exchange(chunk, count); status != Status::ok) {
                return finish(status, false);
            }
            const uint32_t receive = at >= receiveLength ? 0 : receiveLength - at < count ? uint32_t(receiveLength - at) : count;
            if (receive != 0 && !data.receive(at, chunk, receive)) {
                return finish(Status::noMemory, false);
            }
            at += count;
        }
        return finish(Status::ok, keepSelected);
    }

    uint32_t fifo() const { return _fifo; }
    uint32_t version() const { return _registers.read(kVersion); }
    bool isSelected() const { return _selected; }

private:
    Registers _registers {};
    Pin _pin {};
    Clock _clock {};
    uint32_t _fifo = 0, _delayBefore = 1, _delayAfter = 1, _patience = 2000;
    uint32_t _control = kByteFrames, _divider = 20;     ///< As configure() wants them
    bool _selected = false, _begun = false;     ///< _begun: something was sent since the chip was selected
    bool _lost = false;                         ///< The pin did not take what it was told: the chip may still be selected, and the queue not be empty

    void set()
    {
        _registers.write(kEnable, 0);
        _registers.write(kControl, _control);
        _registers.write(kDivider, _divider);
        _registers.write(kEnable, 1);
    }

    /// RP1 answers again: whatever was under way is forgotten, and the chip let go.
    bool recover()
    {
        _registers.write(kEnable, 0);           // empties the queue and stops the clock, before the chip select moves
        (void)_registers.read(kClearInterrupts);
        if (!select(false)) {
            return false;
        }
        _registers.write(kSlaves, 1);
        set();
        _lost = _registers.read(kDivider) != _divider;
        return !_lost;
    }

    /// In whole microseconds. At least one: the pin's way over PCIe is not the clock's.
    static constexpr uint32_t microseconds(uint32_t ns) { return ns <= 1000 ? 1 : ns / 1000 + (ns % 1000 != 0); }

    /// Enabled, with nothing to send, nothing received and nothing under way.
    bool idle() const
    {
        return (_registers.read(kStatus) & (kBusy | kSendRoom | kSendEmpty)) == (kSendRoom | kSendEmpty) && _registers.read(kReceived) == 0;
    }

    /// False if the pin does not take it, as when the link to RP1 is down.
    bool select(bool on)
    {
        if (on && _selected) {
            return true;
        }
        if (!on && _selected) {
            _clock.delay(_delayAfter);
        }
        const uint32_t value = on ? kPinLow : kPinHigh;
        _pin.write(kPinControl, value);
        const bool taken = (_pin.read(kPinControl) & 0xffff) == value;      // and so the write has arrived
        _selected = on;
        _begun = false;
        _lost = _lost || !taken;
        _clock.delay(on ? _delayBefore : 1);
        return taken;
    }

    /// False when `_patience` is over, counted from the call. The thread may be put to sleep at any point, so a deadline that has passed
    /// says nothing by itself: the controller also gets a number of looks, each of which takes about a microsecond.
    template <class Ready>
    bool wait(Ready ready) const
    {
        const uint64_t start = _clock.microseconds();
        for (uint32_t looks = 1;; looks++) {
            const bool late = looks > 64 && _clock.microseconds() - start > _patience;
            if (ready()) {
                return true;
            }
            if (late) {
                return false;
            }
        }
    }

    /// Sends `count` bytes and puts what comes back in their place.
    Status exchange(uint8_t *bytes, uint32_t count)
    {
        uint32_t sent = 0, received = 0;
        while (received < count) {
            while (sent < count && sent - received < _fifo) {       // so neither FIFO can overflow
                _registers.write(kData, bytes[sent++]);
            }
            uint32_t there = 0;
            if (!wait([&] { return (there = _registers.read(kReceived)) != 0; })) {
                return Status::timedOut;
            }
            if (there > sent - received) {
                return Status::notThere;        // more than we are waiting for: not a controller that works
            }
            while (there-- != 0) {
                bytes[received++] = uint8_t(_registers.read(kData));
            }
        }
        if (_registers.read(kRawInterrupts) & kOverrun) {
            return Status::overrun;
        }
        // The clock's last edge.
        return wait([&] { return !(_registers.read(kStatus) & kBusy); }) ? Status::ok : Status::timedOut;
    }

    Status finish(Status status, bool keepSelected)
    {
        const bool stopped = status != Status::ok && _selected;
        if (stopped) {                          // stop the clock before the chip is let go, and forget what was under way
            _registers.write(kEnable, 0);
            (void)_registers.read(kClearInterrupts);
        }
        if (keepSelected ? !select(true) : _selected && !select(false)) {
            status = status == Status::ok ? Status::notThere : status;
        }
        if (stopped) {
            _registers.write(kEnable, 1);
        }
        return status;
    }
};

} // namespace SPI

#endif /* SSI_hpp */
