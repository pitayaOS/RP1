//
//  I2C.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  One transfer at a time on one of RP1's I2C controllers, a Synopsys DW_apb_i2c 2.02 at 200 MHz with 32 places in each queue.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac against a model. All of it runs on the caller's thread; the interrupt
//  only ends its sleep. What the kernel gives:
//    Registers   read(offset), write(offset, value): the controller's
//    Lines       data(), clock(): the level on the wire; hold(data, clock): pull these low by hand, and let go of the others; release(): the pins are
//                the controller's again
//    Host        nanoseconds(); pause(ns): short, may spin; sleep(until): until wake() or then; ending(): the caller or the driver goes away;
//                whole(function): runs it without a break
//
//  Sources: RP2040 Datasheet, 4.3 (the same controller, 2.01), RP1 Peripherals, 3.5; the I2C specification, UM10204.
//

#ifndef I2C_hpp
#define I2C_hpp

#include <stddef.h>
#include <stdint.h>
#include "HeaderCalls.h"

namespace I2C {

constexpr uint32_t kClock = 200'000'000;
constexpr uint32_t kSlowest = 10'000, kFastest = 1'000'000;     // the first is SMBus' too
constexpr uint32_t kUsualSpeed = 100'000, kUsualLimit = 25, kLongestLimit = 1000;       // ms

enum Register : uint32_t {
    kControl = 0x00, kTarget = 0x04, kData = 0x10, kHighCount = 0x1c, kLowCount = 0x20, kMask = 0x30, kEvents = 0x34, kReceiveLevel = 0x38,
    kSendLevel = 0x3c, kClearAll = 0x40, kEnable = 0x6c, kStatus = 0x70, kSending = 0x74, kReceived = 0x78,
    kHold = 0x7c, kAbortSource = 0x80, kSetup = 0x94, kEnabled = 0x9c, kSpike = 0xa0, kParameters = 0xf4, kType = 0xfc,
};
constexpr uint32_t kTypeValue = 0x44570140;                     // "DW" and the kind

/// Master, fast mode (which has the counts for all speeds), repeated starts, no slave; a full receive queue holds the bus.
constexpr uint32_t kControlValue = 1 << 0 | 2 << 1 | 1 << 5 | 1 << 6 | 1 << 9;
constexpr uint32_t kDataRead = 1 << 8, kDataStop = 1 << 9, kDataRestart = 1 << 10;
constexpr uint32_t kTargetSpecial = 1 << 11, kTargetQuick = 1 << 16;
constexpr uint32_t kEventReceived = 1 << 2, kEventSendOver = 1 << 3, kEventSend = 1 << 4, kEventAbort = 1 << 6, kEventStop = 1 << 9;
constexpr uint32_t kEnableOn = 1 << 0, kEnableAbort = 1 << 1;
constexpr uint32_t kStatusMaster = 1 << 5;
constexpr uint32_t kSourceNoAddress = 1 << 0, kSourceNoData = 1 << 3;

/// The counts for a speed: never faster than asked for, and no part shorter than the specification's least.
struct Timing {
    uint32_t high, low, spike, hold, setup;

    static constexpr bool possible(uint64_t speed) { return speed >= kSlowest && speed <= kFastest; }
    static constexpr uint32_t ticks(uint32_t nanoseconds) { return (nanoseconds * (kClock / 1'000'000) + 999) / 1000; }

    static constexpr Timing of(uint32_t speed)
    {
        const uint32_t leastLow = speed <= 100'000 ? ticks(4700) : speed <= 400'000 ? ticks(1300) : ticks(500);
        // Up to 100 kHz the clock's high part needs 4000 ns, but before a repeated start 4700, and the controller has one count for both
        const uint32_t leastHigh = speed <= 100'000 ? ticks(4700) : speed <= 400'000 ? ticks(600) : ticks(260);
        const uint32_t cycle = (kClock + speed - 1) / speed;
        // Each speed leaves more than the two least times, and what is left is shared out in their proportion
        const uint32_t low = static_cast<uint32_t>(uint64_t(cycle) * leastLow / (leastLow + leastHigh)), high = cycle - low;
        const uint32_t spike = ticks(50);
        // The controller adds spike + 7 to the high count, 1 to the low one. The data line changes a while after the clock has fallen
        return { high - spike - 7, low - 1, spike, speed <= 400'000 ? ticks(300) : ticks(120), ticks(speed <= 100'000 ? 250 : speed <= 400'000 ? 100 : 50) + 1 };
    }

    constexpr uint32_t cycle() const { return high + spike + 7 + low + 1; }
    constexpr uint32_t speed() const { return kClock / cycle(); }
    constexpr uint64_t nanoseconds(uint64_t bits) const { return bits * cycle() * (1'000'000'000 / kClock); }
};

struct Result {
    uint32_t outcome;           // kTransfer...
    uint32_t message;           // in which it ended
    uint32_t bytes;             // done in that message
    bool aborted;               // the caller or the driver went away meanwhile: nothing else counts then
};

/// A list of messages as an app sent it, or what is wrong with it.
struct List {
    const I2CMessage *messages;
    uint32_t count;
    uint32_t writes, reads, bits;       // bytes of all writes and all reads; bits on the wire

    /// `writeSize` and `readSize`: what the app sent, and the room it has.
    bool check(const I2CMessage *list, uint64_t number, size_t writeSize, size_t readSize)
    {
        if (list == nullptr || number == 0 || number > kI2CMessages) {
            return false;
        }
        messages = list;
        count = static_cast<uint32_t>(number);
        writes = reads = bits = 0;
        for (uint32_t i = 0; i < count; i++) {
            const I2CMessage &message = list[i];
            if ((message.flags & ~(kI2CRead | kI2CLengthFromDevice)) != 0 || (message.length == 0 && (count != 1 || message.flags != 0)) ||
                ((message.flags & kI2CLengthFromDevice) != 0 && (i + 1 != count || (message.flags & kI2CRead) == 0))) {
                return false;
            }
            (isRead(i) ? reads : writes) += message.length;
            bits += 2 + 9 * (message.length + 1u);
        }
        return writes + reads <= kI2CBytes && writeSize == writes && readSize == reads;
    }

    bool isRead(uint32_t i) const { return (messages[i].flags & kI2CRead) != 0; }
    bool addressOnly() const { return messages[0].length == 0; }
};

template <class Registers, class Lines, class Host>
class Controller
{
public:
    Controller(const Registers &registers, Lines &lines, Host &host) : _registers(registers), _lines(lines), _host(host) { }

    /// Once, before anything else. Quiet afterwards: off, and no interrupt.
    bool begin()
    {
        if (_registers.read(kType) != kTypeValue) {
            return false;
        }
        _registers.write(kMask, 0);
        if (!switchOff()) {
            return false;
        }
        const uint32_t parameters = _registers.read(kParameters);       // 0 where they were left out of the chip
        const uint32_t send = (parameters >> 16 & 0xff) + 1, receive = (parameters >> 8 & 0xff) + 1;
        _depth = parameters == 0 ? 32 : send < receive ? send : receive;
        // Only a controller that knows the address alone keeps its bit
        _registers.write(kTarget, kTargetSpecial | kTargetQuick);
        _quick = (_registers.read(kTarget) & (kTargetSpecial | kTargetQuick)) == (kTargetSpecial | kTargetQuick);
        _registers.write(kTarget, 0);
        return true;
    }

    /// Off, whatever it does. Before the pins go back.
    void end()
    {
        _registers.write(kMask, 0);
        abandon();
    }

    bool knowsAddressOnly() const { return _quick; }
    uint32_t depth() const { return _depth; }

    /// One whole transfer: `in` has the bytes of all writes, `out` gets those of all reads and is all zeros before. `limit` in milliseconds.
    Result transfer(uint32_t address, const List &list, const uint8_t *in, uint8_t *out, const Timing &timing, uint32_t limit)
    {
        if (_host.ending()) {
            return { kTransferTimeout, 0, 0, true };
        }
        if (!switchOff() || !freeBus()) {
            return { kTransferBusStuck, 0, 0, false };
        }
        _list = &list;
        _in = in;
        _out = out;
        _next = _issued = _consumed = _got = 0;
        _sendMessage = _sendByte = _readMessage = _readByte = 0;
        _doubtful = false;
        _length = list.messages[list.count - 1].length;
        _lengthKnown = (list.messages[list.count - 1].flags & kI2CLengthFromDevice) == 0 || _length == 1;
        skipWrites();

        _registers.write(kControl, kControlValue);
        _registers.write(kTarget, address | (list.addressOnly() ? kTargetSpecial | kTargetQuick : 0));
        _registers.write(kHighCount, timing.high);
        _registers.write(kLowCount, timing.low);
        _registers.write(kSpike, timing.spike);
        _registers.write(kHold, timing.hold);
        _registers.write(kSetup, timing.setup);
        _registers.write(kSendLevel, _depth / 4);
        _registers.write(kMask, 0);
        _registers.write(kEnable, kEnableOn);
        (void)_registers.read(kClearAll);

        const uint64_t until = _host.nanoseconds() + 2 * timing.nanoseconds(list.bits) + uint64_t(limit) * 1'000'000;
        const Result result = run(until, timing);
        _registers.write(kMask, 0);
        return result;
    }

private:
    Result run(uint64_t until, const Timing &timing)
    {
        for (;;) {
            // The time first: if this thread was held up, what the controller has done meanwhile still counts
            const bool late = _host.nanoseconds() >= until, ending = _host.ending();
            uint32_t events = _registers.read(kEvents);
            if ((events & kEventAbort) == 0) {
                receive();
                if (!finished()) {
                    events = send();
                }
            }
            if ((events & kEventAbort) != 0) {
                return aborted(timing);
            }
            if (finished() && (events & kEventStop) != 0) {
                receive();
                const Result result = done();
                settle(timing);
                return switchOff() ? result : failed(kTransferTimeout);
            }
            if (late || ending || (events & kEventSendOver) != 0) {
                Result result = failed(kTransferTimeout);
                result.aborted = ending;
                // Whoever holds the data line is found here: the time was over because of it
                if (abandon() && !freeBus()) {
                    result.outcome = kTransferBusStuck;
                }
                return result;
            }
            const uint32_t waiting = _reads - _got;
            if (waiting != 0) {
                const uint32_t half = _depth / 2;
                _registers.write(kReceiveLevel, (waiting < half ? waiting : half) - 1);
            }
            _registers.write(kMask, kEventAbort | kEventStop | (waiting != 0 ? kEventReceived : 0) | (maySend() ? kEventSend : 0));
            _host.sleep(until);
            _registers.write(kMask, 0);
        }
    }

    // MARK: what goes out

    uint32_t lengthOf(uint32_t message) const { return message + 1 == _list->count ? _length : _list->messages[message].length; }

    /// Whether everything is in the queue. An address alone is one command.
    bool allSent() const { return _sendMessage == _list->count; }
    bool finished() const { return allSent() && _got == _reads; }

    /// Whether the next command can go now. A message begins only when the reads before it have been fetched: if it fails, the controller empties its
    /// receive queue too, and what was read before would be lost.
    bool maySend() const
    {
        if (allSent() || _reads - _got >= _depth) {
            return false;
        }
        if (_sendByte == 0) {
            return _reads == _got;
        }
        return _lengthKnown || _sendMessage + 1 != _list->count;            // else the device's first byte has to come before
    }

    /// Fills the send queue. Gives the events as they were afterwards.
    ///
    /// A command that is written after an abort is lost and not counted by the controller. So this runs without a break: it takes a few microseconds, less than
    /// one byte on the wire. If an abort comes in the middle of it, the byte that was refused had left the queue before. An abort from before empties the queue, and
    /// then its level says nothing: so the events are read after the level.
    uint32_t send()
    {
        uint32_t events = 0;
        _host.whole([&] {
            const uint32_t level = _registers.read(kSending);
            events = _registers.read(kEvents);
            if ((events & kEventAbort) != 0) {
                return;
            }
            _consumed = _issued - (level < _issued ? level : _issued);
            const uint32_t before = _issued;
            for (uint32_t room = level < _depth ? _depth - level : 0; room != 0 && maySend(); room--) {
                command();
            }
            if (_issued != before) {
                events = _registers.read(kEvents);
                _doubtful = (events & kEventAbort) != 0;
            }
        });
        return events;
    }

    void command()
    {
        const bool reads = _list->isRead(_sendMessage);
        uint32_t word = reads ? kDataRead : _list->addressOnly() ? 0 : _in[_next++];
        if (_sendByte == 0 && _sendMessage != 0) {
            word |= kDataRestart;
        }
        _reads += reads;
        _sendByte++;
        _issued++;
        if (_sendByte >= lengthOf(_sendMessage)) {
            _sendMessage++;
            _sendByte = 0;
            if (allSent()) {
                word |= kDataStop;
            }
        }
        _registers.write(kData, word);
    }

    // MARK: what comes in

    void skipWrites()
    {
        _reads = 0;
        while (_readMessage < _list->count && !_list->isRead(_readMessage)) {
            _readMessage++;
        }
    }

    void receive()
    {
        for (uint32_t level = _registers.read(kReceived); level != 0 && _got < _reads; level--) {
            const uint8_t byte = static_cast<uint8_t>(_registers.read(kData));
            _got++;
            if (_readMessage == _list->count) {
                continue;                                       // the one byte after a length of 0
            }
            *_out++ = byte;
            _readByte++;
            if (!_lengthKnown && _readMessage + 1 == _list->count) {
                // The controller holds the bus until it has a command. After 0 it still gets one, to say no to the device and to stop: that byte is thrown away
                _length = byte + 1u < _length ? byte + 1u : _length;
                _lengthKnown = true;
            }
            if (_readByte == lengthOf(_readMessage)) {
                _readByte = 0;
                _readMessage++;
                while (_readMessage < _list->count && !_list->isRead(_readMessage)) {
                    _readMessage++;
                }
            }
        }
    }

    // MARK: how it ends

    Result done() const { return { kTransferDone, _list->count - 1, _length, false }; }

    /// Where the byte is that came after `commands` others.
    Result at(uint32_t outcome, uint32_t commands) const
    {
        uint32_t message = 0;
        while (message + 1 < _list->count && commands >= _list->messages[message].length) {
            commands -= _list->messages[message++].length;
        }
        if (_list->isRead(message)) {                           // only what has been fetched counts
            commands = message == _readMessage ? _readByte : message < _readMessage ? lengthOf(message) : 0;
        }
        const uint32_t length = lengthOf(message);
        return { outcome, message, commands < length ? commands : length, false };
    }

    Result failed(uint32_t outcome)
    {
        const uint32_t level = _registers.read(kSending);
        const uint32_t taken = _issued - (level < _issued ? level : _issued);
        // The one that left the queue last is not over
        return at(outcome, taken > 0 ? taken - 1 : 0);
    }

    Result aborted(const Timing &timing)
    {
        const uint32_t source = _registers.read(kAbortSource), flushed = source >> 23;
        uint32_t taken = _consumed;
        if (!_doubtful && flushed <= _issued && _issued - flushed >= _consumed) {
            taken = _issued - flushed;
        }
        // What is left is that somebody else drove the line
        const uint32_t outcome = (source & kSourceNoAddress) != 0 ? kTransferNoDevice : (source & kSourceNoData) != 0 ? kTransferNoAnswer : kTransferDisturbed;
        Result result = at(outcome, taken > 0 ? taken - 1 : 0);
        if (outcome == kTransferNoDevice) {
            result.bytes = 0;
        }
        settle(timing);                                         // switching off clears the abort
        if (!abandon() || (outcome == kTransferDisturbed && !freeBus())) {
            result.outcome = kTransferBusStuck;
        }
        return result;
    }

    /// Until the stop is over. The controller makes it by itself.
    void settle(const Timing &timing)
    {
        const uint64_t until = _host.nanoseconds() + timing.nanoseconds(20) + 100'000;
        while ((_registers.read(kStatus) & kStatusMaster) != 0 && _host.nanoseconds() < until) {
            _host.pause(5'000);
        }
    }

    /// Ends what is running, with a stop, and switches off. False if a device holds the clock line: then the controller goes on waiting for it, and the
    /// next transfer looks again.
    bool abandon()
    {
        if ((_registers.read(kEnable) & kEnableOn) != 0 && (_registers.read(kStatus) & kStatusMaster) != 0) {
            _registers.write(kEnable, kEnableOn | kEnableAbort);
            const uint64_t until = _host.nanoseconds() + kPatience;
            while ((_registers.read(kEnable) & kEnableAbort) != 0 && _host.nanoseconds() < until) {
                _host.pause(10'000);
            }
        }
        return switchOff();
    }

    bool switchOff()
    {
        _registers.write(kEnable, 0);
        const uint64_t until = _host.nanoseconds() + kPatience;
        while ((_registers.read(kEnabled) & kEnableOn) != 0) {
            if (_host.nanoseconds() >= until) {
                return false;
            }
            _host.pause(10'000);
        }
        return true;
    }

    /// The controller is off. If a device holds the data line, it is in the middle of a byte that nobody fetches any more: nine clocks, and a stop. Always nine: the
    /// line is also high while the device sends a 1, and only at the ninth, where nobody answers, does it let go.
    bool freeBus()
    {
        if (_lines.data() && _lines.clock()) {
            return true;
        }
        if (!clockRises()) {
            return false;
        }
        bool rises = true;
        for (unsigned i = 0; i < 9 && rises; i++) {
            _lines.hold(false, true);
            _host.pause(kHalf);
            _lines.hold(false, false);
            rises = clockRises();
            _host.pause(kHalf);
        }
        bool free = rises && _lines.data();
        if (free) {
            _lines.hold(false, true);
            _host.pause(kHalf);
            _lines.hold(true, true);
            _host.pause(kHalf);
            _lines.hold(true, false);
            clockRises();
            _host.pause(kHalf);
            _lines.hold(false, false);
            _host.pause(kHalf);
            free = _lines.data() && _lines.clock();
        }
        _lines.release();
        return free;
    }

    /// Nobody pulls the clock line, or not for long.
    bool clockRises()
    {
        const uint64_t until = _host.nanoseconds() + kPatience;
        while (!_lines.clock()) {
            if (_host.nanoseconds() >= until) {
                return false;
            }
            _host.pause(kHalf);
        }
        return true;
    }

    static constexpr uint64_t kPatience = 2'000'000, kHalf = 5'000;     // ns; the second is half a clock at 100 kHz

    const Registers _registers;
    Lines &_lines;
    Host &_host;
    uint32_t _depth = 32;
    bool _quick = false;

    // The running transfer
    const List *_list = nullptr;
    const uint8_t *_in = nullptr;
    uint8_t *_out = nullptr;
    uint32_t _next = 0;                                 // byte of `in`
    uint32_t _issued = 0, _consumed = 0;                // commands: written, and gone from the queue when send() last looked
    uint32_t _reads = 0, _got = 0;                      // bytes asked for, and fetched
    uint32_t _sendMessage = 0, _sendByte = 0;           // the next command
    uint32_t _readMessage = 0, _readByte = 0;           // where the next byte goes
    uint32_t _length = 0;                               // of the last message, once the device has told it
    bool _lengthKnown = true, _doubtful = false;
};

} // namespace I2C

#endif /* I2C_hpp */
