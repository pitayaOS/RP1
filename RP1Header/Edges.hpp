//
//  Edges.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Edges of the header's pins: from RP1's interrupt to a queue for each connection.
//
//  RP1 notes for each pin that it rose or fell, until we reset the note; it does not count, and has no times. Both edges are always noted: with one kind alone an old
//  note of the other could not be told from a new one. What a connection has not asked for it does not get.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac against a model. All of it runs with one lock that also keeps interrupts away. `now` is
//  the clock's time, taken after the lock: so times never go back, and an event that comes after a call has a later time than the call.
//
//  Source: RP1 Peripherals, 3.1.2, tables 6 to 8.
//

#ifndef Edges_hpp
#define Edges_hpp

#include <stdint.h>
#include "HeaderCalls.h"
#include "Pins.hpp"

namespace Edges {

/// The pins' status: what was noted, and in the control register what may interrupt, and the reset of the notes.
constexpr uint32_t kFell = 1 << 20, kRose = 1 << 21, kBoth = kFell | kRose;
constexpr uint32_t kMasks = 0xff << 20, kReset = 1 << 28;
/// Which pins interrupt the host, and which ones do so now.
constexpr uint32_t kInterrupts = 0x11c, kFlagged = 0x124;

/// So many looks at a pin in a second, for as long as it lasts. A fifth of that at once, and twice as much of both for all pins together.
constexpr uint32_t kEachSecond = 10000;

/// One connection's. `queue` has room for kGPIOEventsKept.
struct Listener {
    HeaderEvent *queue = nullptr;
    uint32_t first = 0, count = 0;
    uint64_t lost = 0;                              ///< Since the last fetch()
    bool loss = false;                              ///< The next event has to say so
    uint32_t rising = 0, falling = 0;               ///< What it has asked for
    uint32_t known = 0;                             ///< The level of each pin as it knows it
    uint32_t missed = 0;                            ///< Pins with an event that it did not get
    bool sleeping = false;                          ///< It wants to be woken
    Listener *next = nullptr;

    uint32_t watched() const { return rising | falling; }
};

/// Each look costs one, and they grow again with time. A look that is refused costs nothing: so there is never more to make up for than all of it.
struct Allowance {
    uint64_t full = 0;                              ///< When all of it is there again
    uint64_t began = 0;                             ///< When all of it was there last

    /// Some of it is there again at once. Only after a refusal: then more than this is spent.
    void giveBack(uint64_t step, uint32_t some) { full -= step * some; }

    bool spend(uint64_t now, uint64_t step, uint32_t most)
    {
        if (full <= now) {
            full = began = now;
        }
        if (full + step - now > most * step) {
            return false;
        }
        full += step;
        return true;
    }
};

template <class Registers>
class Edges
{
public:
    /// `eachSecond`: less than usual only for a test, on a machine that does not come up to it.
    Edges(const Registers &io, uint64_t ticksEachSecond, uint32_t eachSecond = kEachSecond) :
        _io(io), _second(ticksEachSecond), _step(ticksEachSecond / eachSecond), _atOnce(eachSecond / 5) { }

    /// Before the interrupt is there, and at the end.
    void allOff()
    {
        _io.write(kInterrupts, 0);
        (void)_io.read(kInterrupts);
    }

    void add(Listener &listener)
    {
        listener.next = _listeners;
        _listeners = &listener;
    }

    void remove(Listener &listener)
    {
        off(listener, Pins::kAll);
        for (Listener **link = &_listeners; *link != nullptr; link = &(*link)->next) {
            if (*link == &listener) {
                *link = listener.next;
                break;
            }
        }
    }

    /// `edges`: kGPIOEdges..., not none. The pins' inputs are on.
    void watch(Listener &listener, uint32_t pins, uint32_t edges, uint64_t now)
    {
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            const uint32_t bit = 1u << pin;
            if ((pins & bit) == 0) {
                continue;
            }
            Pin &one = _pins[pin];
            const bool wasWatched = (listener.watched() & bit) != 0;
            if (!one.on) {
                _io.write(Pins::control(pin) + Pins::kClear, kMasks);
                _io.write(Pins::control(pin) + Pins::kSet, kBoth);
                _io.write(Pins::control(pin) + Pins::kSet, kReset);
                one.level = levelBefore(_io.read(Pins::status(pin)));       // an edge that is noted already is still to be told
                one.on = true;
                one.paused = one.paused && one.ends > now;                  // a pause outlasts switching off
                if (one.paused) {
                    _news = true;                                           // for the clock
                } else {
                    _io.write(kInterrupts + Pins::kSet, bit);               // last: what came before, as the input was switched on, is no edge
                }
            } else if (!one.paused) {
                serve(pin, now, false);                                     // for those who watch it already
            }
            set(listener.rising, bit, (edges & kGPIOEdgesRising) != 0);
            set(listener.falling, bit, (edges & kGPIOEdgesFalling) != 0);
            if (wasWatched) {
                if (!one.paused) {
                    find(listener, pin, now);                               // an edge that it had not asked for until now
                }
                continue;
            }
            if (one.paused) {
                one.level = (_io.read(Pins::status(pin)) & Pins::kStatusLevel) != 0;
            }
            set(listener.known, bit, one.level);
            listener.missed &= ~bit;
            if (one.paused) {
                store(listener, pin, kEventTooMany, now);                   // the others have heard it already
            }
        }
    }

    void off(Listener &listener, uint32_t pins)
    {
        pins &= listener.watched();
        forget(listener, pins);
        for (const Listener *one = _listeners; one != nullptr && pins != 0; one = one->next) {
            pins &= ~one->watched();
        }
        silence(pins);
    }

    void offForAll(uint32_t pins)
    {
        if (pins != 0) {
            for (Listener *one = _listeners; one != nullptr; one = one->next) {
                forget(*one, pins);
            }
            silence(pins);
        }
    }

    /// At interrupt level. Looks once at each pin: if one has another edge meanwhile, RP1 interrupts again.
    void interrupt(uint64_t now)
    {
        const uint32_t flagged = _io.read(kFlagged);
        if (flagged == ~0u) {
            return;                                                         // RP1 does not answer any more
        }
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            if ((flagged & 1u << pin) == 0) {
                continue;
            }
            if (_pins[pin].on && !_pins[pin].paused) {
                serve(pin, now, true);
            } else {
                _io.write(kInterrupts + Pins::kClear, 1u << pin);
            }
        }
    }

    /// When the next pause ends, 0 if there is none.
    uint64_t nextEnd() const
    {
        uint64_t next = 0;
        for (const Pin &one : _pins) {
            if (one.on && one.paused && (next == 0 || one.ends < next)) {
                next = one.ends;
            }
        }
        return next;
    }

    /// Ends the pauses that are over.
    void resume(uint64_t now)
    {
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            Pin &one = _pins[pin];
            if (!one.on || !one.paused || one.ends > now) {
                continue;
            }
            _io.write(Pins::control(pin) + Pins::kSet, kReset);
            one.level = levelBefore(_io.read(Pins::status(pin)));
            one.paused = false;
            _io.write(kInterrupts + Pins::kSet, 1u << pin);
            for (Listener *listener = _listeners; listener != nullptr; listener = listener->next) {
                if ((listener->watched() & 1u << pin) != 0) {
                    find(*listener, pin, now);
                }
            }
        }
    }

    /// The oldest events, `room` at most. Then there is room again for pins with lost events: their level is the one after the last edge that was told to anybody. An
    /// edge that is only noted yet comes afterwards, as an edge. No access to registers.
    uint32_t fetch(Listener &listener, HeaderEvent *events, uint32_t room, uint64_t &lost, uint64_t now)
    {
        const uint32_t count = listener.count < room ? listener.count : room;
        for (uint32_t i = 0; i < count; i++) {
            events[i] = listener.queue[(listener.first + i) % kGPIOEventsKept];
        }
        listener.first = (listener.first + count) % kGPIOEventsKept;
        listener.count -= count;
        lost = listener.lost;
        listener.lost = 0;
        for (uint32_t pin = 0; pin < kHeaderPins && listener.missed != 0 && listener.count < kGPIOEventsKept; pin++) {
            if ((listener.missed & 1u << pin) != 0 && !_pins[pin].paused) { // after a pause it is looked at anyway
                find(listener, pin, now);
            }
        }
        return count;
    }

    /// Whether somebody has to be woken or a pause has begun since the last call.
    bool takeNews()
    {
        const bool news = _news;
        _news = false;
        return news;
    }

private:
    struct Pin {
        bool on = false;
        bool paused = false;
        bool level = false;                         ///< After the last edge that was told
        uint64_t ends = 0;                          ///< The pause. It stays with the pin when nobody watches it any more
        Allowance allowance;
        uint32_t looks = 0;                         ///< Lately: halved ten times a second
    };

    static void forget(Listener &listener, uint32_t pins)
    {
        listener.rising &= ~pins;
        listener.falling &= ~pins;
        listener.missed &= ~pins;
    }

    /// Pins that nobody watches any more.
    void silence(uint32_t pins)
    {
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            if ((pins & 1u << pin) != 0 && _pins[pin].on) {
                _io.write(kInterrupts + Pins::kClear, 1u << pin);
                _io.write(Pins::control(pin) + Pins::kClear, kMasks);
                _io.write(Pins::control(pin) + Pins::kSet, kReset);
                _pins[pin].on = false;
            }
        }
    }

    static void set(uint32_t &mask, uint32_t bit, bool value) { mask = value ? mask | bit : mask & ~bit; }

    /// The level before the edges that are noted: they are told later. If both are, it is the same as now, or there were more than two.
    static bool levelBefore(uint32_t status)
    {
        const uint32_t noted = status & kBoth;
        return noted == kRose ? false : noted == kFell ? true : (status & Pins::kStatusLevel) != 0;
    }

    void serve(uint32_t pin, uint64_t now, bool interrupted)
    {
        Pin &one = _pins[pin];
        const uint32_t noted = _io.read(Pins::status(pin)) & kBoth;
        _io.write(Pins::control(pin) + Pins::kSet, kReset);
        const uint32_t after = _io.read(Pins::status(pin));                 // an edge between the two is no more in the notes, but in the level
        // If both are noted again, the level says nothing about the time before them: then the edge that was noted first does, or what was told last
        const bool level = (after & kBoth) != kBoth ? levelBefore(after) : noted == kBoth ? levelBefore(after) : noted == 0 ? one.level : noted == kRose;
        uint32_t flags = 0;
        bool isEvent = true;
        if (noted == 0) {
            isEvent = level != one.level;
            flags = kEventFound;
        } else if (noted == kBoth || level == one.level || level != (noted == kRose)) {
            flags = kEventMerged;
        }
        one.level = level;
        if (interrupted || noted != 0) {
            count(one, now);
            const bool enough = one.allowance.spend(now, _step, _atOnce);
            const bool enoughForAll = !enough || _all.spend(now, _step / 2, 2 * _atOnce);
            const uint32_t busiest = enough && !enoughForAll ? findBusiest() : pin;
            if (!enough || !enoughForAll) {
                pause(busiest, now);
                if (!enoughForAll) {
                    _all.giveBack(_step / 2, _atOnce / 20);       // its share: so the next edge of another pin is not too much again
                }
                if (busiest == pin) {
                    isEvent = true;
                    flags = (flags & ~static_cast<uint32_t>(kEventFound)) | kEventTooMany;
                } else {
                    tell(busiest, kEventTooMany, now);
                }
            }
        }
        if (isEvent) {
            tell(pin, flags, now);
        }
    }

    void count(Pin &one, uint64_t now)
    {
        if (now - _halved >= _second / 10) {
            for (Pin &each : _pins) {
                each.looks = now - _halved < _second ? each.looks / 2 : 0;
            }
            _halved = now;
        }
        one.looks++;
    }

    /// Who was looked at most, lately, also if nobody watches it at this moment: it pauses when somebody does again. Not whose allowance is used up most: below its own limit that is only who came last.
    uint32_t findBusiest() const
    {
        uint32_t busiest = kHeaderPins;
        for (uint32_t pin = 0; pin < kHeaderPins; pin++) {
            if (!_pins[pin].paused && (busiest == kHeaderPins || _pins[pin].looks > _pins[busiest].looks)) {
                busiest = pin;
            }
        }
        return busiest;                                                     // there is one: the pin that was served
    }

    /// Until the second is over that began when its allowance was full; it has to be full again then.
    void pause(uint32_t pin, uint64_t now)
    {
        Pin &one = _pins[pin];
        _io.write(kInterrupts + Pins::kClear, 1u << pin);
        one.paused = true;
        const uint64_t full = now + _step * _atOnce;                         // at the latest
        one.ends = one.allowance.began + (full - one.allowance.began + _second - 1) / _second * _second;
        _news = true;
    }

    /// Everybody who watches the pin and has asked for this. Merged edges and a pause are for all of them: an edge that somebody waits for may be in there.
    void tell(uint32_t pin, uint32_t flags, uint64_t now)
    {
        const uint32_t bit = 1u << pin;
        for (Listener *one = _listeners; one != nullptr; one = one->next) {
            if (((flags & (kEventMerged | kEventTooMany)) != 0 ? one->watched() : _pins[pin].level ? one->rising : one->falling) & bit) {
                store(*one, pin, flags, now);
            }
        }
    }

    /// The level at which a pin was found, if the connection does not know it.
    void find(Listener &listener, uint32_t pin, uint64_t now)
    {
        const uint32_t bit = 1u << pin;
        const bool level = _pins[pin].level;
        listener.missed &= ~bit;
        if (level != ((listener.known & bit) != 0) && ((level ? listener.rising : listener.falling) & bit) != 0) {
            store(listener, pin, kEventFound, now);
        }
    }

    void store(Listener &listener, uint32_t pin, uint32_t flags, uint64_t now)
    {
        const uint32_t bit = 1u << pin;
        if (listener.count == kGPIOEventsKept) {
            listener.lost += (flags & kEventFound) == 0;
            listener.loss = true;
            listener.missed |= bit;
            return;
        }
        HeaderEvent &event = listener.queue[(listener.first + listener.count) % kGPIOEventsKept];
        event = { };
        event.time = now;
        event.pin = static_cast<uint8_t>(pin);
        event.level = _pins[pin].level;
        event.flags = static_cast<uint8_t>(flags | (listener.loss ? kEventAfterLoss : 0));
        listener.count++;
        listener.loss = false;
        listener.missed &= ~bit;
        set(listener.known, bit, _pins[pin].level);
        _news = _news || listener.sleeping;
    }

    const Registers _io;
    const uint64_t _second, _step;                  ///< _step: the time in which one look comes back
    const uint32_t _atOnce;
    Listener *_listeners = nullptr;
    Pin _pins[kHeaderPins];
    Allowance _all;
    uint64_t _halved = 0;
    bool _news = false;
};

} // namespace Edges

#endif /* Edges_hpp */
