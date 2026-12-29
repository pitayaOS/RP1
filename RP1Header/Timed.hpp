//
//  Timed.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  kGPIOTimed: signals whose times are the driver's, for 1-Wire (DS18B20) and for parts with a clock that must not stop (HX711). An app says which bits, never a time.
//
//  A call is a row of pieces: a reset, or one bit. Interrupts are off only from an edge that starts a sensor's clock until its last moment that counts, 15 us at most by the sheet, and
//  while the line rises after a reset; never while 1-Wire is low for a 0 or a reset: that may be late by 60 us and more. But the thread keeps its processor then, and until a reset is
//  answered, 0.6 ms at most: put aside for some milliseconds, it would leave the line low, and a sensor takes that for a reset (seen on a Pi with all processors busy). Each piece is measured, from before its first access until the last one has arrived. Whatever
//  took longer than the sheet allows ends the call as kTimedLate, and what was seen in it is not given out.
//
//  Nothing here depends on the kernel. A host has now(), nanoseconds, never before all accesses until then have arrived nor after those that follow; rest(), a moment of waiting; and
//  held(function), which runs the function without interrupts; and steady(function), which runs it with them, but on this processor until it is over. held() may be inside. A table is Pins::Table; whoever calls step() holds its lock, so that the pins stay whose they are for one piece.
//
//  Sources: DS18B20's sheet (050400), p. 10, 14, 19 and 25; HX711's sheet, p. 4 and 5. Documents/RP1Header.md.
//

#ifndef Timed_hpp
#define Timed_hpp

#include <stdint.h>
#include "HeaderCalls.h"
#include "Pins.hpp"

namespace Timed {

constexpr uint64_t us = 1000;
// 1-Wire, from the sheet. A slot is 60 to 120 us; what the sensor says is right until 15 us after the line fell, and by then the line has to be high for a 1
constexpr uint64_t kSlot = 60 * us, kSlotMost = 120 * us, kValid = 15 * us;
constexpr uint64_t kResetMost = 960 * us;           ///< Longer, and a sensor that lives on its data line loses its power
constexpr uint64_t kAnswerFirst = 15 * us, kAnswerLast = 60 * us, kAnswerLength = 60 * us;      ///< Begins so long after the reset, and lasts this at least
// What we do
constexpr uint64_t kFall = 1 * us, kRise = 6 * us;       ///< Low for a 1; what the pull-up has before we look, and a reset proves that it is enough
constexpr uint64_t kWhole = 65 * us, kAfterZero = 5 * us, kReset = 500 * us, kPause = 3 * us;
// HX711: high for longer than 50 us is not allowed, and after 60 it is off
constexpr uint64_t kHighMost = 50 * us, kHigh = 500;
// All pulses within one conversion, says the sheet: 12.5 ms at 80 a second. We take 0.4; an app that begins soon after the data pin fell has the rest
constexpr uint64_t kWordMost = 2000 * us;

class Call
{
public:
    /// False: there is no such call.
    bool set(uint64_t kind, uint64_t data, uint64_t clock, uint64_t count, uint64_t bits)
    {
        const auto isOne = [](uint64_t pins) { return pins != 0 && (pins & (pins - 1)) == 0 && (pins & ~static_cast<uint64_t>(Pins::kAll)) == 0; };
        bool good = false;
        switch (kind) {
        case kTimedReset: good = clock == 0 && count == 0 && bits == 0; break;
        case kTimedOneWire: good = clock == 0 && count >= 1 && count <= 64 && (count == 64 || bits >> count == 0); break;
        case kTimedClocked: good = isOne(clock) && clock != data && count >= 1 && count <= 32 && bits == 0; break;
        }
        if (!good || !isOne(data)) {
            return false;
        }
        _kind = static_cast<uint32_t>(kind);
        _data = static_cast<uint32_t>(data);
        _clock = static_cast<uint32_t>(clock);
        _count = static_cast<uint32_t>(count);
        _bits = bits;
        return true;
    }

    /// The next piece, if the pins are the claimer's and are as they have to be. Afterwards the line is let go and the clock low, whatever happened.
    template <class Table, class Host> Pins::Result step(Table &table, const Pins::Claimer &claimer, const Host &host)
    {
        if (const Pins::Result result = table.ready(claimer, _data, _clock); result != Pins::Result::ok) {
            return result;
        }
        bool more = false;
        if (_kind == kTimedClocked) {
            more = pulse(table, host);
        } else if (!isHigh(table, host)) {
            outcome = kTimedStuck;
        } else if (_kind == kTimedReset) {
            reset(table, host);
        } else {
            more = (_bits >> done & 1) != 0 ? one(table, host) : zero(table, host);
        }
        done += more;
        over = !more || done == _count;
        return Pins::Result::ok;
    }

    /// Whether the sensor waits between two pieces for as long as one likes.
    bool mayRest() const { return _kind != kTimedClocked; }

    bool over = false;
    uint32_t outcome = kTimedDone, done = 0;
    uint64_t seen = 0;
    uint64_t longest = 0;                           ///< Without interrupts, in ns

private:
    template <class Host> static void until(const Host &host, uint64_t time)
    {
        while (host.now() < time) {
            host.rest();
        }
    }
    template <class Table> bool look(const Table &table) const { return (table.levels() & _data) != 0; }
    void held(uint64_t time) { longest = time > longest ? time : longest; }
    bool late()
    {
        outcome = kTimedLate;
        return false;
    }
    /// 1-Wire: the low may have been long enough for a reset, and then the sensor answers. Whoever begins anew at once would pull into that answer and hear nobody.
    template <class Host> bool lateOnWire(const Host &host, uint64_t letGo)
    {
        until(host, letGo + kReset);
        return late();
    }

    /// Somebody may still end a slot. The look that says no began when that time was over.
    template <class Table, class Host> bool isHigh(const Table &table, const Host &host) const
    {
        const uint64_t start = host.now();
        for (;;) {
            const uint64_t now = host.now();
            if (look(table)) {
                return true;
            }
            if (now - start >= kSlot) {
                return false;
            }
            host.rest();
        }
    }

    /// Writes a 1, which is also how one reads.
    template <class Table, class Host> bool one(Table &table, const Host &host)
    {
        uint64_t before = 0, fallen = 0, after = 0;
        bool inTime = false, level = false;
        host.held([&] {
            before = host.now();
            table.pull(_data);
            table.arrive();
            fallen = host.now();
            until(host, fallen + kFall);
            table.letGo(_data);
            table.arrive();
            const uint64_t risen = host.now() + kRise;
            inTime = risen < before + kValid;       // else it is late already, and nobody waits for that
            if (inTime) {
                until(host, risen);
                level = look(table);
            }
            after = host.now();
        });
        held(after - before);
        if (!inTime || after - before > kValid) {
            return lateOnWire(host, after);
        }
        seen |= static_cast<uint64_t>(level) << done;
        until(host, fallen + kWhole);
        return true;
    }

    template <class Table, class Host> bool zero(Table &table, const Host &host)
    {
        uint64_t before = 0, after = 0;
        host.steady([&] {
            before = host.now();
            table.pull(_data);
            table.arrive();
            until(host, host.now() + kWhole);
            table.letGo(_data);
            table.arrive();
            after = host.now();
        });
        if (after - before > kSlotMost) {
            return lateOnWire(host, after);
        }
        until(host, after + kAfterZero);
        return true;
    }

    /// Bit 0 of `seen`: somebody answered. "Nobody" is said only if no answer can have been missed: it is low for 60 us at least, so a look has to have fallen into each stretch of that length
    /// in which it may have come. The reset is also the proof that the line rises as fast as one() reckons with: a slower one would make zeros of ones.
    template <class Table, class Host> void reset(Table &table, const Host &host)
    {
        uint64_t before = 0;
        uint64_t earliest = 0, latest = 0, start = 0, end = 0, low = 0;     // it was let go between the first two; the last look, and the last one that saw it low
        uint64_t last = 0;
        bool level = false, inTime = false, risen = false, slow = false, answered = false, missed = false;
        const auto lookAgain = [&] {
            until(host, end + kPause);
            start = host.now();
            level = look(table);
            end = host.now();
            if (start >= earliest + kAnswerFirst) {
                missed = missed || (last < latest + kRise + kAnswerLast && end - last > kAnswerLength);
                last = start;
            }
            answered = answered || !level;
        };
        host.steady([&] {
            before = host.now();
            table.pull(_data);
            table.arrive();
            until(host, host.now() + kReset);
            host.held([&] {
                earliest = host.now();
                table.letGo(_data);
                do {
                    start = host.now();
                    level = look(table);
                    end = host.now();
                    latest = latest == 0 ? end : latest;
                    low = level ? low : start;
                } while (!level && start < latest + kRise);
            });
            held(end - earliest);
            inTime = latest - before <= kResetMost;
            risen = level && end - earliest <= kRise;
            // Too slow if we have looked all the time; if we were away it is not known
            slow = level ? low >= earliest + kRise / 2 : end <= earliest + kAnswerFirst;
            // The sensor counts from when the line is high, so an answer begins at latest + kRise + kAnswerLast at the latest
            last = earliest + kAnswerFirst;
            while (inTime && risen && !answered && start < latest + kRise + kAnswerLast) {
                lookAgain();
            }
        });
        if (!inTime || !risen) {
            (void)lateOnWire(host, latest);
            outcome = inTime && slow ? kTimedStuck : kTimedLate;
            return;
        }
        while (start < latest + kReset) {
            lookAgain();
        }
        if (!level) {
            outcome = kTimedStuck;
        } else if (!answered && missed) {
            (void)late();
        } else {
            seen = answered;
        }
    }

    template <class Table, class Host> bool pulse(Table &table, const Host &host)
    {
        uint64_t before = 0, after = 0;
        host.held([&] {
            before = host.now();
            _begun = done == 0 ? before : _begun;
            table.raise(_clock, true);
            table.arrive();
            until(host, host.now() + kHigh);
            table.raise(_clock, false);
            table.arrive();
            after = host.now();
        });
        held(after - before);
        if (after - before > kHighMost) {
            return late();
        }
        // The bit stands until the clock rises again
        const bool level = look(table);
        if (host.now() - _begun > kWordMost) {
            return late();
        }
        seen |= static_cast<uint64_t>(level) << done;
        until(host, after + (after - before) + us); // interrupts are on for longer than they were off
        return true;
    }

    uint32_t _kind = 0, _data = 0, _clock = 0, _count = 0;
    uint64_t _bits = 0, _begun = 0;
};

} // namespace Timed

#endif /* Timed_hpp */
