//
//  lines.hpp: two DS18B20 on one wire and an HX711, for somebody who looks at the lines again and again and can only pull them low. sensors.cpp gives it a Pico's pins,
//  Tests/Header/TimedTests.mm the driver's own timing.
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The Pi pulls the wire for as little as 1.4 us, and looks at the HX711's data 1.3 us after the clock has risen. So nothing is worked out at an edge: what the sensors say next is ready
//  before it, and an edge costs a comparison and a write. What follows from a bit is worked out 50 us after its beginning, when the next one is 15 us away.
//
//  The first DS18B20 is at the quick end of the sheet, the second one nearer to the slow end: they take a bit 15 and 50 us after its beginning, hold a 0 for 15 and 45 us, and answer a
//  reset after 15 us, for 285 together (15 to 75 the one, 60 to 300 the other). They measure in 0.1 s. Times are in the processor's cycles: `t` is its counter, 32 bits that go round.
//
#ifndef lines_hpp
#define lines_hpp

#include "../../Tests/Header/SensorModel.hpp"

struct Range
{
    uint32_t least = UINT32_MAX, most = 0, count = 0;

    void add(uint32_t one)
    {
        least = one < least ? one : least;
        most = one > most ? one : most;
        count++;
    }
};

struct Lines
{
    uint32_t us;                                    ///< Cycles
    OneWireSensor sensors[2] = { OneWireSensor(0x1234), OneWireSensor(0x9234) };
    bool pullsWire = false, pullsData = false;
    bool pullsNext = false;                         ///< pullsData from the clock's next rise on. Whoever sees that rise may do it at once, and call step() then
    Range ones, zeros, resets, pulses;              ///< For how long the Pi pulled the wire, where nobody of us pulled as well; for how long the clock was high
    Complaints wrong;                               ///< What the Pi did against the sheets, with cycles
    uint32_t answers = 0, readings = 0, sleeps = 0, edges = 0;
    uint32_t words[3] = { 0x123456, 0xfedcba, 0x800001 };       ///< As in ScalesModel

    explicit Lines(uint32_t cyclesAUs = 150) : us(cyclesAUs)
    {
        for (OneWireSensor &sensor : sensors) { sensor.converts = uint64_t(100'000) * us; }
        sensors[1].raw = -0x00a2;
        _ready = uint64_t(50'000) * us;
    }

    /// Its first moment, and the clock's level then
    void begin(uint32_t t, bool clock)
    {
        _counted = _last = _rose = _due = t;
        _clock = clock;
    }

    /// The levels of the wire and of the HX711's clock at the time `t`. Afterwards pullsWire and pullsData are what is to be done.
    void step(uint32_t t, bool wire, bool clock)
    {
        if (clock != _clock) { edge(t, clock); }
        const uint32_t e = t - _begun;
        switch (_state) {
        case high:
            if (!wire) { fall(t); }
            return;
        case slot:
            if (pullsWire && e >= _hold) {
                pullsWire = false;
                _freed = t;
            }
            if (!_risen) {
                // While we pull, and until the line has risen again, it does not say what the Pi does
                if (wire && !pullsWire && (!_held || t - _freed >= us)) {
                    _risen = true;
                    _length = e;
                }
            } else if (!wire) {
                wrong.add("a slot that was too short", e);
                fall(t);
                return;
            }
            if (_looks == 0 && e >= 15 * us) {
                _quick = wire;
                _looks = 1;
            } else if (_looks == 1 && e >= 50 * us) {
                _looks = 2;
                take(t, _quick, wire);
            } else if (_looks == 2 && _risen) {
                rise(t);
            }
            return;
        case answering:
            if (e >= 300 * us) {
                pullsWire = false;
                _freed = t;
                _state = settling;
            } else if (!pullsWire && e >= 15 * us) {
                pullsWire = true;
            }
            return;
        case settling:
            if (t - _freed >= us) {
                _state = high;
                _last = t;
            }
            return;
        }
    }

    /// Between two bits, two pulses or two talks: nothing happens before a line moves, but rest() may be due.
    bool isHigh() const { return _state == high; }
    /// No line has moved for a millisecond.
    bool isCalm(uint32_t t) const { return _state == high && t - _last > 1000 * us; }
    /// rest() is due, and nothing can happen at once. It takes longer than the Pi pulls the wire, so it comes seldom, and only between two calls of the Pi's: bits are 5 to 60 us apart
    bool isDue(uint32_t t) const { return _state == high && t - _last > 100 * us && static_cast<int32_t>(t - _due) >= 0; }

    /// What takes its time
    void rest(uint32_t t)
    {
        const uint64_t now = time(t);
        prepare(now);                                           // a sensor may have measured meanwhile
        if (_shown >= 25 && now >= _ready) {                    // the next value, of the channel that the pulses have chosen
            _choice = _shown - 25 < 3 ? _shown - 25 : 0;
            readings++;
            offer();
        } else if (_shown == 0 && !pullsData && now >= _ready) {
            offer();
        } else if (_shown == 0 && now >= _ready + 12'500 * us) {
            _ready = now;                                       // nobody took it: there is a newer one
        } else if (_shown > 0 && _shown < 24 && now >= _ready + 12'500 * us && !_torn) {
            _torn = true;                                       // the bits that are left are others
            _bits ^= ~0u << (8 + _shown);
        }
        pullsNext = shows() && (_bits & 0x80000000) != 0;
        _due = t + (_shown == 0 && pullsData ? 5000 : 50) * us; // a word may begin at any moment now
    }

private:
    enum State { high, slot, answering, settling };

    bool shows() const { return _shown != 0 || pullsData; }

    uint64_t time(uint32_t t)
    {
        _time += t - _counted;
        _counted = t;
        return _time;
    }

    void fall(uint32_t t)
    {
        pullsWire = _held = _hold != 0;
        edges++;
        _begun = t;
        _risen = false;
        _looks = 0;
        _state = slot;
    }

    /// The bit is over for both. What they say next: 0 for one that says 0, and it holds it as long as it does
    void take(uint32_t t, bool quick, bool slow)
    {
        const uint64_t now = time(t);
        const bool level[2] = { quick, slow };
        for (int i = 0; i < 2; i++) { sensors[i].slotWas(level[i]); }
        prepare(now);
    }
    void prepare(uint64_t now)
    {
        const bool quick = sensors[0].says(now) == 0, slow = sensors[1].says(now) == 0;
        _hold = slow ? 45 * us : quick ? 15 * us : 0;
    }

    void rise(uint32_t t)
    {
        _state = high;
        _last = t;
        if (_length >= 480 * us) {
            if (_length > 960 * us) { wrong.add("a reset that was too long", _length); }
            if (!_held) { resets.add(_length); }
            for (OneWireSensor &sensor : sensors) { sensor.resetWas(); }
            prepare(time(t));
            answers++;
            _begun += _length;
            _state = answering;
        } else if (_length > 120 * us) {
            wrong.add("low for too long", _length);
        } else if (_held) {
            return;
        } else if (_length >= 60 * us) {
            zeros.add(_length);
        } else {
            ones.add(_length);
            if (_length >= 15 * us) { wrong.add("low for too long for a 1, too short for a 0", _length); }
        }
    }

    void edge(uint32_t t, bool clock)
    {
        _clock = clock;
        _last = t;
        edges++;
        if (clock) {
            _rose = t;
            if (shows()) {
                pullsData = (_bits & 0x80000000) != 0;
                _bits <<= 1;
                if (++_shown == 25) { _ready = time(t) + 12'500 * us; }
                if (_shown == 28) { wrong.add("too many pulses"); }
            }
            pullsNext = shows() && (_bits & 0x80000000) != 0;
            return;
        }
        const uint32_t length = t - _rose;
        pulses.add(length);
        if (length > 60 * us) {                                 // it was off: it begins anew, with channel A
            sleeps++;
            _shown = _choice = 0;
            pullsData = pullsNext = _torn = _told = false;
            _ready = time(t) + 50'000 * us;
        } else if (length > 50 * us) {
            wrong.add("the clock was high for too long", length);
        }
        if (_torn && _shown > 0 && _shown < 25 && !_told) {     // it goes on, and is not switched off
            _told = true;
            wrong.add("a word that takes longer than a conversion");
        }
    }

    /// Data goes low: there is a value. Its bits as pulls, the highest first, and nothing after them
    void offer()
    {
        _bits = ~words[_choice] << 8;
        _shown = 0;
        _torn = _told = false;
        pullsData = true;
    }

    State _state = high;
    bool _clock = false, _held = false, _risen = false, _quick = false, _torn = false, _told = false;
    uint32_t _hold = 0, _begun = 0, _freed = 0, _length = 0, _looks = 0, _last = 0, _rose = 0, _counted = 0, _due = 0;
    uint32_t _bits = 0, _shown = 0, _choice = 0;
    uint64_t _time = 0, _ready = 0;
};

#endif /* lines_hpp */
