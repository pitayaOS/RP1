//
//  Serial.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  One of RP1's serial controllers, an ARM PL011 (r1p5) with 32 places each way: its registers, a queue each way, both kinds of flow control, breaks, and an examination in
//  loopback, where nothing goes to a wire.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac against a model. A block of registers has read(offset) and write(offset, value).
//  Time has nanoseconds(). The caller sees to it that only one of Port's functions runs at a time, and gives `now` in nanoseconds.
//
//  Source: ARM's PrimeCell UART (PL011) Technical Reference Manual, r1p5; RP1 Peripherals, 3.2.
//

#ifndef Serial_hpp
#define Serial_hpp

#include <stdint.h>

namespace Serial {

enum Register : uint32_t {
    kData = 0x00, kErrors = 0x04, kFlags = 0x18, kDivisor = 0x24, kFraction = 0x28, kLine = 0x2c, kControl = 0x30, kLevels = 0x34, kMask = 0x38, kRaw = 0x3c, kMasked = 0x40,
    kClear = 0x44, kDMA = 0x48,
};
enum : uint32_t {
    kFraming = 1 << 8, kParityError = 1 << 9, kBreak = 1 << 10, kOverrun = 1 << 11,                                                         // kData, with each byte
    kCTS = 1 << 0, kBusy = 1 << 3, kReceiveEmpty = 1 << 4, kSendFull = 1 << 5, kReceiveFull = 1 << 6, kSendEmpty = 1 << 7,                  // kFlags
    kSendBreak = 1 << 0, kParityOn = 1 << 1, kEven = 1 << 2, kTwoStops = 1 << 3, kQueues = 1 << 4, kBits = 5,                               // kLine; the length is at kBits
    kOn = 1 << 0, kLoopback = 1 << 7, kSendOn = 1 << 8, kReceiveOn = 1 << 9, kDTR = 1 << 10, kRTS = 1 << 11, kAutoRTS = 1 << 14, kAutoCTS = 1 << 15,        // kControl
    kReceived = 1 << 4, kSent = 1 << 5, kTimeout = 1 << 6, kAllInterrupts = 0x7ff,                                                          // kMask, kRaw, kMasked, kClear
};

constexpr uint32_t kDepth = 32, kSendTrigger = kDepth / 8;          ///< Places each way; so many are left at most when kSent comes

enum class Parity : uint8_t { none, odd, even };

struct Format {
    uint32_t rate = 2 * 9600;                   ///< Half bits per second, as macOS counts: twice the baud rate
    uint8_t bits = 8;
    Parity parity = Parity::none;
    uint8_t stops = 1;

    bool operator==(const Format &) const = default;
    constexpr uint32_t frame() const { return 1u + bits + (parity != Parity::none) + stops; }
    constexpr uint64_t nanoseconds() const { return 2'000'000'000ull * frame() / rate; }        ///< Of one byte on the wire
};

struct Flow {
    bool rts = false, cts = false;              ///< By the controller
    bool stopsUs = false, anyByte = false;      ///< XOFF stops what we send, XON lets it go on, or any byte does
    bool stopsThem = false;                     ///< We send XOFF and XON
    uint8_t on = 0x11, off = 0x13;
};

/// Of the clock, in 64ths, with 16 samples for a bit. 0: it cannot make this rate. What it makes is less than 1 percent off, as it is at least 64 of them.
constexpr uint32_t divisor(uint32_t clock, uint32_t rate)
{
    if (rate == 0) {
        return 0;
    }
    const uint64_t by = (8ull * clock + rate / 2) / rate;
    return by < 64 || by > 0xffffull * 64 ? 0 : static_cast<uint32_t>(by);
}

/// In their order. `Size` is a power of two.
template <uint32_t Size>
class Queue
{
    static_assert((Size & (Size - 1)) == 0);

public:
    uint32_t count() const { return _in - _out; }
    uint32_t room() const { return Size - count(); }
    void put(uint16_t one) { _all[_in++ % Size] = one; }
    uint16_t front() const { return _all[_out % Size]; }
    uint16_t take() { return _all[_out++ % Size]; }
    void clear() { _out = _in; }

private:
    uint16_t _all[Size];
    uint32_t _in = 0, _out = 0;
};

/// What stands between the bytes that came in; the byte itself is in the lower half.
enum : uint16_t { kNoMark = 0, kBreakMark = 0x100, kFramingMark = 0x200, kParityMark = 0x400 };

struct Counters {
    uint64_t received = 0, sent = 0;
    uint32_t overruns = 0;                      ///< Times that the controller lost something, as nobody took it in time
    uint32_t dropped = 0;                       ///< Bytes that found our queue full
    uint32_t framing = 0, parity = 0, breaks = 0;
    uint32_t freed = 0;                         ///< Times that it did not go on by itself after CTS
};

struct Examination {
    bool there = false;                         ///< Bytes come back as they were sent
    bool lines = false;                         ///< CTS follows RTS
    uint32_t clock = 0;                         ///< Hz, from the time that bytes take. 0: not seen
};

template <class Registers>
class Port
{
public:
    static constexpr uint32_t kReceiveSize = 16384, kSendSize = 4096, kSendLow = kSendSize / 4;
    /// Events, for those who sleep: something has come into an empty queue; the queue to send has become empty, or as short as kSendLow, or all has left the wire;
    /// look() is to be called; nothing goes any more.
    enum : uint32_t { kArrived = 1, kMoved = 2, kLook = 4, kFailed = 8 };

    explicit Port(const Registers &registers) : _registers(registers) { }

    // MARK: Before it is used

    /// Looks whether it is there and how fast its clock is. It is quiet afterwards. Some 20 ms, or twice that.
    template <class Time>
    Examination examine(const Time &time)
    {
        Examination seen;
        // Whoever had it before may have left it in the middle of a byte. It still sends that, and nothing may change meanwhile. With more bytes in its queue it stays
        // busy although it is off, and that waits out the limit
        _registers.write(kMask, 0);
        _registers.write(kControl, 0);
        for (const uint64_t end = time.nanoseconds() + 20'000'000; (_registers.read(kFlags) & kBusy) != 0 && time.nanoseconds() < end;) {
        }
        quiet();
        loop(kExamined, 0);
        seen.there = echoes(time);
        if (seen.there) {
            seen.lines = follows();
            loop(kMeasured, 0);
            seen.clock = measure(time);
        }
        quiet();
        return seen;
    }

    void setClock(uint32_t clock) { _clock = clock; }

    // MARK: In use

    /// 9600 8N1 without flow control, both queues empty, RTS and DTR off, and neither direction enabled.
    void open()
    {
        quiet();
        _in.clear();
        _out.clear();
        _format = { };
        _flow = { };
        _counters = { };
        _events = kLook;
        _silent = 0;
        _causeless = _orders = 0;
        _delayUntil = _filled = _clearSince = 0;
        _failed = _paused = _sending = _stopped = _stoppedThem = _hasUrgent = _break = _isClear = _mayReceive = _maySend = _rts = _dtr = _full = false;
        program();
        _registers.write(kClear, kAllInterrupts);
        _isOpen = true;
        control();
        mask();
    }

    /// The first half of a close. The controller still sends the byte that it is in the middle of, for as many ns as this says at most: only then close(), and the pins.
    uint64_t stop()
    {
        _isOpen = _sending = false;
        _registers.write(kMask, 0);
        _registers.write(kControl, 0);
        // Also busy with bytes that only wait in its queue, and will not leave
        return (_registers.read(kFlags) & kBusy) != 0 ? _format.nanoseconds() : 0;
    }

    void close()
    {
        _isOpen = _sending = false;
        quiet();
    }

    bool isOpen() const { return _isOpen; }
    /// Its interrupt did not end, or it does not answer any more. Nothing moves until it is opened again.
    bool failed() const { return _failed; }

    /// At an interrupt: takes what has come, sends on what waits. False: the interrupt does not end by that, or comes again and again without a cause. The controller is
    /// silenced then, and the caller has to switch the interrupt off.
    bool service(uint64_t now)
    {
        const uint64_t start = moved();
        unsigned idle = 0;
        for (bool first = true; !_failed; first = false) {
            const uint32_t cause = _registers.read(kMasked);
            if (cause == 0) {
                if (!first || ++_causeless < kMostCauseless) {
                    return true;
                }
                break;
            }
            _causeless = 0;
            const uint64_t before = moved();
            _registers.write(kClear, cause & kSent);        // before it is filled: the next time is noted when it runs empty again
            // Only at the beginning the interrupt tells for sure how many there are at least
            pull(first && (cause & kReceived) != 0 ? trigger() : 0);
            push(now, first && (cause & kSent) != 0 ? kDepth - kSendTrigger : 0);
            if (moved() == before) {
                _registers.write(kClear, cause);
                if (++idle > kPatience) {
                    break;
                }
            } else if (moved() - start >= kMostAtOnce) {
                return !_failed;                            // the interrupt comes again; others need this processor too
            } else {
                idle = 0;
            }
        }
        fail();
        return false;
    }

    /// While something is to be sent: the controller has no interrupt for the end of the last byte, and this also sees to it that nothing stands still. Otherwise once a
    /// second, as one that does not answer any more has no interrupt either. Returns after how many nanoseconds it wants to be called again if no kLook comes before,
    /// 0: not any more, it has failed.
    uint64_t look(uint64_t now)
    {
        if (!_isOpen) {
            return 0;
        }
        if (!_sending && !_failed) {
            return idle();
        }
        push(now, 0);
        const uint32_t flags = readFlags();
        if (_failed) {
            return 0;
        }
        if (_sending && isIdle(flags) && _out.count() == 0 && !_hasUrgent) {
            _sending = false;
            _events |= kMoved;
        }
        if (!_sending) {
            return kSeldom;
        }
        const uint64_t frame = _format.nanoseconds();
        if ((flags & kCTS) == 0 || isIdle(flags) || !_flow.cts) {
            _isClear = false;
        } else if (!_isClear) {
            _isClear = true;
            _clearSince = now;                              // it may have come some time ago, but not more than one look
        }
        const uint64_t since = _clearSince > _filled ? _clearSince : _filled;
        if (_isClear && now - since > 3 * (kDepth + 1) * frame + 5'000'000) {
            // The other side has said for long enough that it can take bytes, and nothing has gone: see `cts-event-workaround` in the firmware's device tree
            _registers.write(kControl, _controlled & ~kAutoCTS);
            _registers.write(kControl, _controlled);
            _counters.freed++;
            _clearSince = now;
        }
        constexpr uint64_t longest = 50'000'000, shortest = 100'000;
        const uint64_t next = _delayUntil > now ? _delayUntil - now
            : _stopped || !_maySend || (_flow.cts && (flags & kCTS) == 0) ? longest
            : _out.count() > kDepth ? 2 * kDepth * frame + 1'000'000             // the interrupt does the work
            : (flags & kSendEmpty) != 0 ? frame : 2 * frame;
        return next > longest ? longest : next < shortest ? shortest : next;
    }

    /// Returns how many of the bytes it took.
    uint32_t send(const uint8_t *bytes, uint32_t length, uint64_t now)
    {
        const uint32_t taken = _failed ? 0 : length < _out.room() ? length : _out.room();
        for (uint32_t i = 0; i < taken; i++) {
            _out.put(bytes[i]);
        }
        if (taken != 0) {
            begin();
            push(now, 0);
        }
        return taken;
    }

    /// A break begins or ends when all that was given before has left. False: no room.
    bool sendBreak(bool on, uint64_t now) { return order(on ? kBreakOn : kBreakOff, now); }
    /// Whether one is on, or will be.
    bool hasBreak() const { return _break || _orders != 0; }
    /// Nothing is sent for so long, after all that was given before.
    bool sendPause(uint32_t milliseconds, uint64_t now) { return order(static_cast<uint16_t>(kPause | (milliseconds < 0x7fff ? milliseconds : 0x7fff)), now); }

    enum class Next { nothing, bytes, mark };
    Next next() const { return _in.count() == 0 ? Next::nothing : _in.front() < 0x100 ? Next::bytes : Next::mark; }

    /// Bytes up to the next mark. Returns how many it gave.
    uint32_t receive(uint8_t *out, uint32_t room, uint64_t now)
    {
        uint32_t given = 0;
        while (given < room && next() == Next::bytes) {
            out[given++] = static_cast<uint8_t>(_in.take());
        }
        relieve(now);
        return given;
    }

    uint16_t takeMark(uint64_t now)
    {
        const uint16_t mark = next() == Next::mark ? _in.take() : static_cast<uint16_t>(kNoMark);
        relieve(now);
        return mark;
    }

    void flushReceived(uint64_t now)
    {
        if (!_failed) {
            pull(0);
        }
        _in.clear();
        relieve(now);
    }

    /// What is in the controller already still leaves, 32 bytes at most.
    void flushSend(uint64_t now)
    {
        _out.clear();
        _delayUntil = _orders = 0;
        if (_break) {
            setBreak(false);
        }
        push(now, 0);
    }

    static bool isPossible(uint32_t clock, const Format &format) { return format.bits >= 5 && format.bits <= 8 && (format.stops == 1 || format.stops == 2) && divisor(clock, format.rate) != 0; }
    const Format &format() const { return _format; }
    const Flow &flow() const { return _flow; }

    /// Nothing more goes into the controller until pause(false), so that isIdle() comes true.
    void pause(bool on, uint64_t now)
    {
        _paused = on;
        push(now, 0);
    }
    bool isIdle() const { return isIdle(_registers.read(kFlags)); }

    /// For a possible one, and while the controller is idle: what is on the wire else is spoilt.
    void setFormat(const Format &format)
    {
        if (!_failed) {
            pull(0);                                        // it came in the old format
        }
        _registers.write(kControl, 0);                      // the divisors and the line may only change while it is off. What is in its queues stays there
        _format = format;
        program();
        _registers.write(kControl, _controlled);
    }

    void setFlow(const Flow &flow, uint64_t now)
    {
        const bool frees = _stoppedThem && !flow.stopsThem;
        if (frees) {
            urge(flow.on);
        }
        _stoppedThem = _stoppedThem && !frees;
        _stopped = _stopped && flow.stopsUs;
        _flow = flow;
        _isClear = false;
        control();
        levels();
        relieve(now);
        push(now, 0);
    }

    void setLines(bool rts, bool dtr)
    {
        _rts = rts;
        _dtr = dtr;
        control();
    }

    void enableReceive(bool on) { _mayReceive = on; }
    void enableSend(bool on, uint64_t now)
    {
        _maySend = on;
        push(now, 0);
    }

    bool clearToSend() const { return (_registers.read(kFlags) & kCTS) != 0; }
    bool isSending() const { return _sending; }
    uint32_t received() const { return _in.count(); }
    uint32_t waiting() const { return _out.count(); }
    uint32_t room() const { return _out.room(); }
    /// A few places less: a break or a pause has to find one while nothing leaves, and must not take one that was already promised to bytes.
    uint32_t roomForBytes() const { return room() > kForOrders ? room() - kForOrders : 0; }
    const Counters &counters() const { return _counters; }
    uint32_t events() const { return _events; }
    uint32_t takeEvents()
    {
        const uint32_t events = _events;
        _events = 0;
        return events;
    }

private:
    /// Orders in the queue to send
    enum : uint16_t { kBreakOn = 0x100, kBreakOff = 0x200, kPause = 0x8000 };
    static constexpr unsigned kPatience = 32, kMostCauseless = 1000;
    static constexpr uint32_t kMostAtOnce = 256;            // bytes in one call
    static constexpr uint32_t kForOrders = 8;
    static constexpr uint64_t kSeldom = 1'000'000'000, kSoon = 50'000'000;     // ns between two looks while nothing is sent
    static constexpr uint32_t kMostSilent = 10;
    static constexpr Format kExamined { 2 * 460800, 8, Parity::none, 1 };
    static constexpr Format kMeasured { 2 * 115200, 8, Parity::none, 1 };      // slower: a look at the flags is then short against a byte
    static constexpr uint32_t kUsual = 48'000'000;          // before it is measured; RP1 Peripherals, 2.5.5

    static bool isIdle(uint32_t flags) { return (flags & (kSendEmpty | kBusy)) == kSendEmpty; }
    uint64_t moved() const { return _counters.received + _counters.sent; }
    /// With RTS by the controller it is also where RTS goes off: half of the places are left for an other side that takes its time.
    uint32_t trigger() const { return _flow.rts ? kDepth / 2 : kDepth / 4; }

    void fail()
    {
        _registers.write(kMask, 0);
        _failed = true;
        _events |= kFailed;
    }

    /// The look while nothing is sent. A silence of a moment harms nobody then; one that lasts does, and one after which the controller is off, as RP1 was reset.
    uint64_t idle()
    {
        const uint32_t control = _registers.read(kControl);
        _silent = control == ~0u ? _silent + 1 : 0;
        if (_silent == kMostSilent || (control & kOn) == 0) {
            fail();
            return 0;
        }
        return _silent != 0 ? kSoon : kSeldom;
    }

    /// All ones, which they never are, if it does not answer any more.
    uint32_t readFlags()
    {
        const uint32_t flags = _registers.read(kFlags);
        if (flags == ~0u) {
            fail();
        }
        return flags;
    }

    /// No interrupts, no loopback, nothing in the queues, TXD high.
    void quiet()
    {
        _registers.write(kMask, 0);
        _registers.write(kControl, 0);
        _registers.write(kLine, 0);                         // empties its queues
        _registers.write(kDMA, 0);
        _registers.write(kErrors, 0);
        _registers.write(kClear, kAllInterrupts);
    }

    void program()
    {
        const uint32_t by = divisor(_clock, _format.rate);
        _registers.write(kDivisor, by >> 6);
        _registers.write(kFraction, by & 63);
        writeLine();                                        // takes the divisors over
        levels();
    }

    void writeLine() const
    {
        _registers.write(kLine, kQueues | (_format.bits - 5u) << kBits | (_format.stops == 2 ? kTwoStops : 0u) | (_format.parity == Parity::none ? 0u : kParityOn)
            | (_format.parity == Parity::even ? kEven : 0u) | (_break ? kSendBreak : 0u));
    }

    void levels() const { _registers.write(kLevels, (_flow.rts ? 2u : 1u) << 3 | 0u); }

    void control()
    {
        _controlled = kOn | kSendOn | kReceiveOn | (_dtr ? kDTR : 0u) | (_rts ? kRTS | (_flow.rts ? kAutoRTS : 0u) : 0u) | (_flow.cts ? kAutoCTS : 0u);
        _registers.write(kControl, _controlled);
    }

    void mask()
    {
        if (!_failed) {
            _registers.write(kMask, kSent | (_full ? 0u : kReceived | kTimeout));
        }
    }

    void setBreak(bool on)
    {
        _break = on;
        writeLine();                                        // this bit may change while it is on
    }

    void begin()
    {
        if (!_sending) {
            _sending = true;
            _events |= kLook;
        }
    }

    bool order(uint16_t what, uint64_t now)
    {
        if (_failed || _out.room() == 0) {
            return false;
        }
        _orders += what < kPause;
        _out.put(what);
        begin();
        push(now, 0);
        return true;
    }

    void urge(uint8_t byte)
    {
        _urgent = byte;
        _hasUrgent = true;
        begin();
    }

    /// After something was taken out of the queue: the other side may go on.
    void relieve(uint64_t now)
    {
        if (_failed) {
            return;
        }
        if (_full && _in.count() <= kReceiveSize / 2) {
            _full = false;
            pull(0);
            mask();
        }
        if (_stoppedThem && _in.count() <= kReceiveSize / 4) {
            _stoppedThem = false;
            urge(_flow.on);
            push(now, 0);
        }
    }

    /// From the controller into our queue. `known`: so many are there for sure.
    void pull(uint32_t known)
    {
        if (_full) {
            return;
        }
        for (uint32_t n = 0; n < kMostAtOnce; n++) {
            if (_flow.rts && _in.room() == 0) {             // the rest stays in the controller, which switches RTS off
                _full = true;
                mask();
                return;
            }
            if (known > 0) {
                known--;
            } else if ((readFlags() & kReceiveEmpty) != 0) {
                return;
            }
            const uint32_t one = _registers.read(kData);
            if (one == ~0u) {
                fail();
                return;
            }
            take(one);
        }
    }

    void take(uint32_t one)
    {
        const auto byte = static_cast<uint8_t>(one);
        uint16_t what = byte;
        _counters.received++;
        if ((one & (kFraming | kParityError | kBreak | kOverrun)) != 0) {
            _registers.write(kErrors, 0);
            _counters.overruns += (one & kOverrun) != 0;
            if ((one & kBreak) != 0) {
                _counters.breaks++;
                what = kBreakMark;
            } else if ((one & kFraming) != 0) {
                _counters.framing++;
                what |= kFramingMark;
            } else if ((one & kParityError) != 0) {
                _counters.parity++;
                what |= kParityMark;
            }
        }
        if (_flow.stopsUs && what < 0x100) {
            if (byte == _flow.off || byte == _flow.on) {
                _stopped = byte == _flow.off && !(_flow.on == _flow.off && _stopped);
                return;
            }
            _stopped = _stopped && !_flow.anyByte;
        }
        if (!_mayReceive) {
            return;
        }
        if (_in.room() == 0) {
            _counters.dropped++;
            return;
        }
        _in.put(what);
        _events |= _in.count() == 1 ? kArrived : 0u;
        if (_flow.stopsThem && !_stoppedThem && _in.count() >= kReceiveSize / 4 * 3) {
            _stoppedThem = true;
            urge(_flow.off);
        }
    }

    /// From our queue into the controller. `known`: so many places are free for sure.
    void push(uint64_t now, uint32_t known)
    {
        if (!_sending || _failed || _paused) {
            return;
        }
        const uint32_t before = _out.count();
        const auto write = [&](uint8_t byte) {
            if (known == 0) {
                const uint32_t flags = readFlags();
                known = _failed ? 0 : (flags & kSendEmpty) != 0 ? kDepth : (flags & kSendFull) == 0 ? 1 : 0;
            }
            if (known == 0) {
                return false;
            }
            known--;
            _registers.write(kData, byte);
            _counters.sent++;
            _filled = now;
            return true;
        };
        if (_hasUrgent) {
            _hasUrgent = !write(_urgent);
        }
        for (uint32_t n = 0; n < kMostAtOnce && _out.count() != 0 && _maySend && !_stopped && !_hasUrgent; n++) {
            const uint16_t one = _out.front();
            if (one < 0x100) {
                // What is sent during a break would reach nobody, and must not hold up its end
                if (!_break && !write(static_cast<uint8_t>(one))) {
                    break;
                }
            } else if (!isIdle()) {
                break;                                      // look() comes again
            } else if (one >= kPause) {
                if (_delayUntil == 0) {
                    _delayUntil = now + (one & 0x7fff) * 1'000'000ull;
                }
                if (now < _delayUntil) {
                    break;
                }
                _delayUntil = 0;
            } else {
                _orders--;
                setBreak(one == kBreakOn);
            }
            _out.take();
        }
        const uint32_t after = _out.count();
        if (after != before && (after == 0 || (before > kSendLow && after <= kSendLow))) {
            _events |= kMoved;
        }
    }

    // MARK: The examination, in loopback

    void loop(const Format &format, uint32_t lines)
    {
        _registers.write(kControl, 0);
        _registers.write(kLine, 0);
        const uint32_t by = divisor(kUsual, format.rate);
        _registers.write(kDivisor, by >> 6);
        _registers.write(kFraction, by & 63);
        _registers.write(kLine, kQueues | 3u << kBits);
        _registers.write(kControl, kLoopback | kOn | kSendOn | kReceiveOn | lines);
        _registers.write(kErrors, 0);
    }

    struct Came {
        uint32_t byte = ~0u;                                // ~0: none came
        uint64_t at = 0;
        bool seen = false;                                  // it came while we looked, so `at` is right. Else it was there before
    };

    /// Waits for one byte, for eight times as long as it needs.
    template <class Time>
    Came await(const Time &time, const Format &format) const
    {
        const uint64_t end = time.nanoseconds() + 8 * format.nanoseconds() + 100'000;
        for (Came came;; came.seen = true) {
            came.at = time.nanoseconds();
            if ((_registers.read(kFlags) & kReceiveEmpty) == 0) {
                came.byte = _registers.read(kData);
                return came;
            }
            if (came.at >= end) {
                return came;
            }
        }
    }

    template <class Time>
    bool echoes(const Time &time) const
    {
        constexpr uint8_t bytes[] = { 0x00, 0xff, 0x55, 0xaa, 0x1b };
        for (uint32_t byte : bytes) {
            _registers.write(kData, byte);
            if (await(time, kExamined).byte != byte) {
                return false;
            }
        }
        return true;
    }

    bool follows()
    {
        const auto isOn = [&](uint32_t lines) {
            loop(kExamined, lines);
            return clearToSend();
        };
        return isOn(kRTS) && !isOn(0) && isOn(kRTS);
    }

    /// From when one of many bytes comes to when a later one does. Only those count that came while we looked: on a slow processor some are there before it has sent all.
    /// A processor that is called away measures wrong now and then, so two turns have to agree:
    /// on the same whole number of MHz, or else within half a percent.
    template <class Time>
    uint32_t measure(const Time &time) const
    {
        constexpr uint32_t bytes = kDepth - 2, by = divisor(kUsual, kMeasured.rate);
        uint32_t seen[40];
        for (uint32_t turn = 0; turn < 40; turn++) {
            seen[turn] = 0;
            for (uint32_t i = 0; i < bytes; i++) {
                _registers.write(kData, 0x55);
            }
            Came first, last;
            uint32_t from = 0, to = 0;
            for (uint32_t i = 0; i < bytes; i++) {
                const Came came = await(time, kMeasured);
                if (came.byte != 0x55) {
                    return 0;
                }
                if (came.seen) {
                    from = first.seen ? from : i;
                    first = first.seen ? first : came;
                    to = i;
                    last = came;
                }
            }
            const uint64_t took = last.at - first.at;
            if (to - from < bytes / 2 || took < 1000) {
                continue;
            }
            // Each bit is 16 times by/64 of the clock
            const uint64_t clock = (to - from) * 10ull * by * 250'000'000 / took;
            const uint64_t whole = (clock + 500'000) / 1'000'000 * 1'000'000, off = whole > clock ? whole - clock : clock - whole;
            if (clock > 200'000'000 || clock < 1'000'000) {
                continue;
            }
            seen[turn] = static_cast<uint32_t>(off * 400 < clock ? whole : clock);
            for (uint32_t i = 0; i < turn; i++) {
                const uint32_t a = seen[i], b = seen[turn], apart = a > b ? a - b : b - a;
                if (a != 0 && (a == b || (turn >= 10 && apart * 200ull < b))) {
                    return a / 2 + b / 2;
                }
            }
        }
        return 0;
    }

    const Registers _registers;
    uint32_t _clock = kUsual;
    Format _format;
    Flow _flow;
    Counters _counters;
    uint32_t _controlled = 0;                               // what kControl is
    uint32_t _silent = 0;                                   // looks without an answer, one after the other
    uint32_t _events = 0, _causeless = 0;
    uint32_t _orders = 0;                                   // breaks in the queue, their beginnings and ends
    uint64_t _delayUntil = 0;                               // of the pause at the front of the queue
    uint64_t _filled = 0, _clearSince = 0;                  // when something went into the controller last; since when CTS is on, as far as look() has seen
    bool _isClear = false;
    uint8_t _urgent = 0;                                    // XON or XOFF, before all else
    bool _hasUrgent = false;
    bool _isOpen = false, _failed = false;
    bool _full = false;                                     // our queue was, and what comes stays in the controller
    bool _sending = false;                                  // something has not left the wire yet, as far as anybody has looked
    bool _paused = false, _stopped = false, _stoppedThem = false;
    bool _break = false;
    bool _mayReceive = false, _maySend = false, _rts = false, _dtr = false;
    Queue<kReceiveSize> _in;
    Queue<kSendSize> _out;
};

} // namespace Serial

#endif /* Serial_hpp */
