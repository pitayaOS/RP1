//
//  SPI.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  One transfer at a time on one of RP1's SPI controllers, a Synopsys DW_apb_ssi 4.02a at 200 MHz.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac against a model. What the kernel gives:
//    Registers   read(offset), write(offset, value): the controller's
//    Host        nanoseconds(); pause(ns): short, may spin; sleep(until): until wake() or then; wake(): at interrupt level too; ending(): the caller or the
//                driver goes away; select(on): the chip select, an ordinary pin; whole(function): runs it without a break, and never beside service()
//
//  Who feeds the queues: the interrupt, if the clock is slow enough for it to keep up, so that the clock rarely stands still; else the caller's thread, as an interrupt
//  that never ends would stop the processor. The controller's own chip select is not used: it goes up whenever the queue is empty.
//
//  Sources: RP2040 Datasheet, 4.10 (the same controller, 4.01a), RP1 Peripherals, 3.6.
//

#ifndef SPI_hpp
#define SPI_hpp

#include <stddef.h>
#include <stdint.h>
#include "HeaderCalls.h"
#include "Pins.hpp"

namespace SPIBus {

constexpr uint32_t kClock = 200'000'000, kFastest = 50'000'000, kSlowest = kClock / 65534;
constexpr uint32_t kMostPlaces = 256;
constexpr uint64_t kInterruptFrame = 4000;          // ns: a frame that is shorter is the thread's, as a read from RP1 takes about 1000
constexpr uint64_t kInterruptRun = 100'000;         // and so is a run that is shorter than this
constexpr uint64_t kPatience = 100'000'000;         // ns without any progress
constexpr uint64_t kLastChance = 5'000'000;         // ns more for an interrupt

enum Register : uint32_t {
    kControl = 0x00, kEnable = 0x08, kSlaves = 0x10, kDivider = 0x14, kSendLevel = 0x18, kReceiveLevel = 0x1c, kSending = 0x20, kReceived = 0x24, kStatus = 0x28,
    kMask = 0x2c, kClearInterrupts = 0x48, kData = 0x60,
};
constexpr uint32_t kBusy = 1 << 0, kSendRoom = 1 << 1, kSendEmpty = 1 << 2;             // status
constexpr uint32_t kEventSend = 1 << 0, kEventReceived = 1 << 4;                        // mask
constexpr uint32_t kPhase = 1 << 6, kPolarity = 1 << 7, kOnlySend = 1 << 8, kLoopback = 1 << 11, kBytes = 7 << 16, kWords = 31 << 16;   // control

struct Settings {
    uint32_t divider = 0, mode = 0, flags = 0;

    /// The smallest even one that is not faster than asked for, in whole Hz as speedOf() tells it, so that a speed that was told gives the same again: 33333333 is 200 MHz / 6. And not faster than kFastest. 0: it cannot be that slow.
    static constexpr uint32_t dividerOf(uint64_t speed)
    {
        if (speed < kSlowest) {
            return 0;
        }
        const uint64_t by = speed >= kFastest ? kClock / kFastest : kClock / (speed + 1) + 1;
        return static_cast<uint32_t>((by + 1) & ~1ull);
    }
    static constexpr uint32_t speedOf(uint32_t divider) { return kClock / divider; }
    static constexpr uint64_t nanoseconds(uint32_t divider, uint64_t bits) { return bits * divider * (1'000'000'000 / kClock); }

    bool set(uint64_t newMode, uint64_t speed, uint64_t newFlags)
    {
        const uint32_t by = dividerOf(speed);
        if (newMode > 3 || by == 0 || (newFlags & ~static_cast<uint64_t>(kSPIOnlyWrites | kSPISelectHigh | kSPINoClock)) != 0) {
            return false;
        }
        divider = by;
        mode = static_cast<uint32_t>(newMode);
        flags = static_cast<uint32_t>(newFlags);
        return true;
    }
};

/// One of the buses.
struct Wiring {
    uint32_t registers;
    const char *name;
    uint32_t function, clock, out, in, selects[3], count;

    bool hasSelect(uint64_t number) const { return number < count || number == kSPINoChipSelect; }
    uint32_t selectPin(uint64_t number) const { return number < count ? 1u << selects[number] : 0; }
};

/// Which pins the bus has: those that its connections need, and those of the transfer that runs. The caller has the pins' table locked, but for begin().
template <class Table>
class Wires
{
public:
    /// One connection.
    struct User {
        uint32_t pins = 0, select = 0;              // masks; the first has the second in it. 0: not set up
        bool high = false;                          // its chip select, when it is active
        User *next = nullptr;
    };

    explicit Wires(const Wiring &wiring) : _wiring(wiring) { }

    void add(User &user)
    {
        user.next = _users;
        _users = &user;
    }

    /// Its pins go back, but for those that others need, or a transfer that still runs.
    void remove(Table &table, User &user)
    {
        for (User **link = &_users; *link != nullptr; link = &(*link)->next) {
            if (*link == &user) {
                *link = user.next;
                break;
            }
        }
        giveBack(table);
    }

    bool hasClock() const { return (_held & 1u << _wiring.clock) != 0; }

    /// Nobody else has the bus set up, so nobody else minds where the clock rests.
    bool isAlone(const User &user) const
    {
        for (const User *one = _users; one != nullptr; one = one->next) {
            if (one != &user && one->pins != 0) {
                return false;
            }
        }
        return true;
    }

    /// Not while the user's own transfer runs. False: somebody else has one of the pins, and all is as it was.
    bool setUp(Table &table, User &user, uint64_t select, const Settings &settings)
    {
        User wanted;
        wanted.select = _wiring.selectPin(select);
        wanted.high = (settings.flags & kSPISelectHigh) != 0;
        wanted.pins = wanted.select | 1u << _wiring.out | ((settings.flags & kSPIOnlyWrites) != 0 ? 0 : 1u << _wiring.in) | ((settings.flags & kSPINoClock) != 0 ? 0 : 1u << _wiring.clock);
        for (const User *one = _users; one != nullptr; one = one->next) {
            if (one != &user && (one->select & wanted.select) != 0) {
                return false;                       // one connection is one device
            }
        }
        // Of a connection that has been closed, and is about to end
        if ((_running.select & wanted.select) != 0 && _running.high != wanted.high) {
            return false;
        }
        const uint32_t fresh = wanted.pins & ~_held;
        if (!table.areFree(fresh)) {
            return false;
        }
        // The chip select first: nothing of what the other pins do may reach its device
        if ((fresh & wanted.select) != 0) {
            table.takeOutput(wanted.select, !wanted.high, Pins::kSPISelectPad, _wiring.name);
        } else if (wanted.select != 0 && (_running.select & wanted.select) == 0) {
            table.level(wanted.select, !wanted.high);
        }
        const uint32_t in = fresh & 1u << _wiring.in, out = fresh & ~wanted.select & ~in;
        if (in != 0) {
            table.take(in, _wiring.function, Pins::kSPIInPad, _wiring.name);
        }
        if (out != 0) {
            table.take(out, _wiring.function, Pins::kSPIOutPad, _wiring.name);
        }
        _held |= fresh;
        user.pins = wanted.pins;
        user.select = wanted.select;
        user.high = wanted.high;
        giveBack(table);
        return true;
    }

    /// A transfer of this user, until end(). Its pins stay for so long, whatever becomes of the user.
    void begin(const User &user) { _running = user; }
    void end(Table &table)
    {
        _running = User();
        giveBack(table);
    }
    /// The chip select of the transfer that runs. Without the table's lock.
    void select(Table &table, bool on) const
    {
        if (_running.select != 0) {
            table.level(_running.select, on == _running.high);
        }
    }

private:
    void giveBack(Table &table)
    {
        uint32_t needed = _running.pins, selects = 0;
        for (const User *one = _users; one != nullptr; one = one->next) {
            needed |= one->pins;
        }
        for (uint32_t i = 0; i < _wiring.count; i++) {
            selects |= 1u << _wiring.selects[i];
        }
        const uint32_t gone = _held & ~needed;
        if ((gone & ~selects) != 0) {
            table.giveBack(gone & ~selects);
        }
        if ((gone & selects) != 0) {
            table.giveBack(gone & selects);         // last, for the same reason
        }
        _held = needed & _held;
    }

    const Wiring &_wiring;
    User *_users = nullptr;
    User _running;
    uint32_t _held = 0;
};

struct Result {
    uint32_t outcome = kTransferDone;
    uint32_t bytes = 0;                             // done, of all parts together
    uint32_t gaps = 0;                              // how often the clock stood still in the middle of a part
    bool aborted = false;                           // the caller or the driver went away meanwhile: nothing else counts then
};

/// A list of parts as an app sent it, or what is wrong with it.
struct List {
    const SPIPart *parts = nullptr;
    uint32_t count = 0, writes = 0, reads = 0;

    bool check(const SPIPart *list, uint64_t number, size_t writeSize, size_t readSize, const Settings &settings)
    {
        if (list == nullptr || number == 0 || number > kSPIParts || settings.divider == 0) {
            return false;
        }
        parts = list;
        count = static_cast<uint32_t>(number);
        writes = reads = 0;
        uint64_t all = 0, time = 0;
        for (uint32_t i = 0; i < count; i++) {
            const SPIPart &part = list[i];
            const uint32_t by = part.speed == 0 ? settings.divider : Settings::dividerOf(part.speed);
            if ((part.flags & ~static_cast<uint32_t>(kSPIRead | kSPIWrite | kSPIDeselectAfter)) != 0 || by == 0 || part.length > kSPIBytes ||
                ((part.flags & kSPIRead) != 0 && (settings.flags & kSPIOnlyWrites) != 0)) {
                return false;
            }
            all += part.length;
            writes += (part.flags & kSPIWrite) != 0 ? part.length : 0;
            reads += (part.flags & kSPIRead) != 0 ? part.length : 0;
            time += Settings::nanoseconds(by, 8ull * part.length) + 1000ull * part.pause;
        }
        return all <= kSPIBytes && time <= kSPILongest * 1'000'000'000ull && writeSize == writes && readSize == reads;
    }
};

template <class Registers, class Host>
class Controller
{
public:
    Controller(const Registers &registers, Host &host) : _registers(registers), _host(host) { }

    /// Once, before anything else, and before it has any pin. Quiet afterwards. False: it does not behave like this controller.
    bool begin()
    {
        off();
        _registers.write(kSlaves, 0);
        _registers.write(kControl, kBytes);
        _registers.write(kDivider, 20);
        _registers.write(kEnable, 1);
        if ((_registers.read(kStatus) & (kBusy | kSendRoom | kSendEmpty)) != (kSendRoom | kSendEmpty) || _registers.read(kDivider) != 20 || _registers.read(kReceived) != 0) {
            off();
            return false;
        }
        // No document gives the size of its queues, so count what it takes. Nothing leaves while no slave is chosen
        for (_places = 0; _places <= kMostPlaces && (_registers.read(kStatus) & kSendRoom) != 0; _places++) {
            _registers.write(kData, 0);
        }
        off();                                      // empties them
        if (_places < 8 || _places > kMostPlaces) {
            return false;
        }
        _registers.write(kControl, kWords);
        _words = _registers.read(kControl) == kWords && comesBack(kWords, 0x01020384);
        return comesBack(kBytes, 0xa5);
    }

    uint32_t places() const { return _places; }
    /// Whether one place takes four bytes.
    bool hasWords() const { return _words; }

    /// Not while a transfer runs: the clock rests where this mode wants it.
    void prepare(const Settings &settings)
    {
        off();
        _registers.write(kControl, modeBits(settings) | kBytes);
        _registers.write(kDivider, settings.divider);
    }

    /// `in`: the bytes of all parts that write, `out`: room for those that read.
    Result transfer(const List &list, const uint8_t *in, uint8_t *out, const Settings &settings)
    {
        Result result;
        prepare(settings);
        bool selected = false;
        for (uint32_t i = 0; i < list.count && result.outcome == kTransferDone && !result.aborted; i++) {
            const SPIPart &part = list.parts[i];
            const uint32_t by = part.speed == 0 ? settings.divider : Settings::dividerOf(part.speed);
            const uint64_t half = Settings::nanoseconds(by, 1) / 2;
            if (!selected) {
                _host.select(true);
                _host.pause(half < 1000 ? 1000 : half);
                selected = true;
            }
            const bool reads = (part.flags & kSPIRead) != 0, writes = (part.flags & kSPIWrite) != 0;
            const uint32_t words = _words && part.length > _places ? part.length / 4 : 0;
            if (words != 0) {
                run({ writes ? in : nullptr, reads ? out : nullptr, words, 4 }, by, settings, result);
            }
            if (part.length != 4 * words && result.outcome == kTransferDone && !result.aborted) {
                run({ writes ? in + 4 * words : nullptr, reads ? out + 4 * words : nullptr, part.length - 4 * words, 1 }, by, settings, result);
            }
            in += writes ? part.length : 0;
            out += reads ? part.length : 0;
            if (part.pause != 0 && result.outcome == kTransferDone && !result.aborted) {
                rest(1000ull * part.pause, result);
            }
            if ((part.flags & kSPIDeselectAfter) != 0 || i + 1 == list.count) {
                _host.pause(half < 1000 ? 1000 : half);
                _host.select(false);
                _host.pause(half < 1000 ? 1000 : half);
                selected = false;
            }
        }
        if (selected) {                             // it ended early: run() has stopped the clock
            _host.select(false);
        }
        off();
        return result;
    }

    /// At an interrupt.
    void service()
    {
        if (!_armed) {
            _registers.write(kMask, 0);
            return;
        }
        if (move(_places) != 0) {
            _progress = _host.nanoseconds();
        }
        arm();
    }

private:
    struct Run {
        const uint8_t *in = nullptr;                // null: zeros
        uint8_t *out = nullptr;                     // null: nobody wants what comes back
        uint32_t frames = 0, size = 1;              // bytes of a frame
        uint32_t sent = 0, received = 0;
    };

    static uint32_t modeBits(const Settings &settings) { return ((settings.mode & 1) != 0 ? kPhase : 0u) | ((settings.mode & 2) != 0 ? kPolarity : 0u); }

    void off() const
    {
        _registers.write(kMask, 0);
        _registers.write(kEnable, 0);
        (void)_registers.read(kClearInterrupts);
    }

    /// Inside the chip, without a pin.
    bool comesBack(uint32_t frame, uint32_t value) const
    {
        _registers.write(kControl, frame | kLoopback);
        _registers.write(kDivider, 20);
        _registers.write(kSlaves, 1);
        _registers.write(kEnable, 1);
        _registers.write(kData, value);
        bool there = false;
        for (uint64_t start = _host.nanoseconds(), now = start; !there && now - start < 1'000'000;) {
            now = _host.nanoseconds();
            there = _registers.read(kReceived) == 1;
        }
        const bool right = there && _registers.read(kData) == value;
        off();
        return right;
    }

    bool isMoved() const { return _run.sent == _run.frames && (_run.out == nullptr || _run.received == _run.frames); }

    /// Takes what has come and fills up, at most so many each way. How many frames it was.
    uint32_t move(uint32_t most)
    {
        uint32_t moved = 0;
        if (_run.out != nullptr && _run.received != _run.sent) {
            uint32_t there = _registers.read(kReceived);
            there = there < _run.sent - _run.received ? there : _run.sent - _run.received;
            for (; there != 0 && moved < most; there--, moved++) {
                const uint32_t value = _registers.read(kData);
                uint8_t *to = _run.out + _run.size * _run.received++;
                if (_run.size == 1) {
                    to[0] = static_cast<uint8_t>(value);
                } else {                            // the first byte is the first on the wire
                    for (uint32_t i = 0; i < 4; i++) {
                        to[i] = static_cast<uint8_t>(value >> (24 - 8 * i));
                    }
                }
            }
        }
        if (_run.sent == _run.frames) {
            return moved;
        }
        if (_run.sent != 0 && (_registers.read(kStatus) & (kSendEmpty | kBusy)) == kSendEmpty) {
            _gaps++;
        }
        // With a reader never more under way than the receiving queue holds
        const uint32_t level = _run.out != nullptr ? _run.sent - _run.received : _registers.read(kSending);
        uint32_t room = level < _places ? _places - level : 0;
        for (; room != 0 && _run.sent != _run.frames; room--, moved++) {
            uint32_t value = 0;
            if (_run.in != nullptr) {
                const uint8_t *from = _run.in + _run.size * _run.sent;
                value = _run.size == 1 ? from[0] : static_cast<uint32_t>(from[0]) << 24 | static_cast<uint32_t>(from[1]) << 16 | static_cast<uint32_t>(from[2]) << 8 | from[3];
            }
            _registers.write(kData, value);
            _run.sent++;
        }
        return moved;
    }

    /// The next interrupt, or the thread's turn when all has been moved.
    void arm()
    {
        if (isMoved()) {
            _armed = false;
            _registers.write(kMask, 0);
            _host.wake();
            return;
        }
        if (_run.out != nullptr) {
            const uint32_t left = _run.frames - _run.received, half = _places / 2;
            _registers.write(kReceiveLevel, (left < half ? left : half) - 1);           // more than this
            _registers.write(kMask, kEventReceived);
        } else {
            _registers.write(kSendLevel, _places / 2);                                  // this or less
            _registers.write(kMask, kEventSend);
        }
    }

    void run(const Run &what, uint32_t divider, const Settings &settings, Result &result)
    {
        _run = what;
        _gaps = 0;
        off();
        _registers.write(kControl, modeBits(settings) | (what.size == 4 ? kWords : kBytes) | (what.out == nullptr ? kOnlySend : 0u));
        _registers.write(kDivider, divider);
        _registers.write(kSlaves, 1);               // the pin that this would drive is not connected
        _registers.write(kEnable, 1);
        const uint64_t frame = Settings::nanoseconds(divider, 8ull * what.size);
        _progress = _host.nanoseconds();
        bool good = true;
        if (frame >= kInterruptFrame && frame * what.frames >= kInterruptRun) {
            _host.whole([&] {
                (void)move(_places);
                _armed = true;
                arm();
            });
            for (uint64_t late = 0; good && !result.aborted;) {
                const uint64_t now = _host.nanoseconds();       // before the look, here and below: who is called away in between must not take it for the controller's delay
                bool armed = false;
                uint64_t progress = 0;
                _host.whole([&] { armed = _armed, progress = _progress; });
                if (!armed) {
                    break;
                }
                result.aborted = _host.ending();
                const uint64_t until = progress + frame * _places + kPatience;
                if (now < until) {
                    late = 0;
                    _host.sleep(until);
                } else if (late == 0 || now - late < kLastChance) {
                    late = late == 0 ? now : late;              // the processor itself may have stood still, and the interrupt is about to come
                    _host.sleep(now + kLastChance);
                } else {
                    good = false;
                }
            }
            _host.whole([&] {
                _armed = false;
                _registers.write(kMask, 0);
            });
        } else {
            for (uint32_t turn = 1; !isMoved() && good && !result.aborted; turn++) {
                const uint64_t now = _host.nanoseconds();
                if (move(_places) != 0) {
                    _progress = _host.nanoseconds();
                } else {
                    good = now - _progress < frame * _places + kPatience;
                }
                result.aborted = turn % 64 == 0 && _host.ending();
            }
        }
        // What is in the queue still has to leave
        for (const uint64_t start = _host.nanoseconds(); good && !result.aborted;) {
            const uint64_t now = _host.nanoseconds();
            if ((_registers.read(kStatus) & (kSendEmpty | kBusy)) == kSendEmpty) {
                break;
            }
            good = now - start < frame * (_places + 1) + kPatience;
            const uint32_t level = _registers.read(kSending);               // all ones if it does not answer any more
            if (const uint64_t left = frame * (level < _places ? level : _places); good && left > 200'000) {
                result.aborted = _host.ending();
                _host.sleep(now + left);
            }
        }
        if (good && !result.aborted) {
            result.bytes += what.frames * what.size;
        } else {
            const uint32_t left = _registers.read(kSending), gone = _run.sent - (left < _run.sent ? left : _run.sent);
            result.bytes += (what.out != nullptr ? _run.received : gone) * what.size;
            result.outcome = good ? result.outcome : static_cast<uint32_t>(kTransferTimeout);
        }
        result.gaps += _gaps;
        off();
    }

    void rest(uint64_t length, Result &result)
    {
        const uint64_t end = _host.nanoseconds() + length;
        for (uint64_t now; !result.aborted && (now = _host.nanoseconds()) < end;) {
            if (end - now > 200'000) {
                _host.sleep(end - 100'000);
                result.aborted = _host.ending();
            } else {
                _host.pause(end - now);
            }
        }
    }

    const Registers _registers;
    Host &_host;
    uint32_t _places = 0;
    bool _words = false;
    // Of the run: the interrupt's while it is armed, else the thread's
    Run _run;
    uint32_t _gaps = 0;
    uint64_t _progress = 0;
    bool _armed = false;
};

} // namespace SPIBus

#endif /* SPI_hpp */
