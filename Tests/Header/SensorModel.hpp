//
//  SensorModel.hpp: a DS18B20 and an HX711 as their sheets have them, for the unit tests, for the test in QEMU, and for the Pico that plays them on a Pi's header
//  (Tools/Pico/sensors.cpp). Times in nanoseconds. It takes no memory after its beginning
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Whoever plays the world calls run() with the time and what the driver does with its wire: before each change of that, and before each look at what the sensor does.
//  DS18B20: sheet 050400. It counts from the edges as it sees them, so `low` has to last until the line has risen. HX711: Avia's sheet, p. 4 and 5; how it goes on after a word is not said
//  there, so: a new conversion begins with the 25th pulse, and if one ends in the middle of a word, the rest of the word is the next one's.
//
#ifndef SensorModel_hpp
#define SensorModel_hpp

#include <stddef.h>
#include <initializer_list>
#include <stdint.h>

/// What the other side did against the sheet: how often, and the first ones.
struct Complaints
{
    static constexpr uint32_t kKept = 8;
    struct { const char *what; uint64_t time; } list[kKept] = {};
    uint32_t count = 0;

    void add(const char *what, uint64_t time = 0)
    {
        if (count < kKept) { list[count] = { what, time }; }
        count++;
    }
    bool empty() const { return count == 0; }
};

struct OneWireSensor
{
    static constexpr uint64_t us = 1000, never = UINT64_MAX;

    uint8_t rom[8];
    int16_t raw = 0x0191;                           ///< In 1/16 degree: 25.0625
    uint8_t limits[3] = { 0x4b, 0x46, 0x7f };
    uint64_t answerAfter = 30 * us, answerFor = 120 * us, listensAt = 30 * us, holds = 30 * us, converts = 750'000 * us;
    Complaints wrong;
    uint32_t resets = 0, slots = 0, conversions = 0;

    explicit OneWireSensor(uint64_t serial)
    {
        rom[0] = 0x28;
        for (int i = 0; i < 6; i++) { rom[1 + i] = uint8_t(serial >> 8 * i); }
        rom[7] = crc(rom, 7);
    }

    static uint8_t crc(const uint8_t *bytes, size_t count)
    {
        static constexpr uint8_t half[16] = { 0x00, 0x9d, 0x23, 0xbe, 0x46, 0xdb, 0x65, 0xf8, 0x8c, 0x11, 0xaf, 0x32, 0xca, 0x57, 0xe9, 0x74 };     // four bits at once, for the Pico
        uint8_t sum = 0;
        for (size_t i = 0; i < count; i++) {
            sum ^= bytes[i];
            sum = uint8_t(sum >> 4 ^ half[sum & 15]);
            sum = uint8_t(sum >> 4 ^ half[sum & 15]);
        }
        return sum;
    }

    bool pulls() const { return _now >= _from && _now < _until; }
    /// When it does something by itself next.
    uint64_t next(uint64_t now) const
    {
        uint64_t first = never;
        for (uint64_t one : { _from, _until, _looks }) { first = one > now && one < first ? one : first; }
        return first;
    }

    /// `low`: whether somebody else pulls the line, from now on.
    void run(uint64_t now, bool low)
    {
        if (_looks <= now) {
            _looks = never;
            take(!_low);                            // as it has been until now
        }
        _now = now;
        if (low && !_low) {
            fall();
        } else if (!low && _low) {
            rise();
        }
        _low = low;
    }

    // For whoever sees whole slots, not edges, and works out the answer before the next one begins (Tools/Pico/lines.hpp):
    /// What it says in the next slot, 0 or 1, or -1 if it listens. `now` is in the unit of `converts`.
    int says(uint64_t now)
    {
        _now = now;
        return bit();
    }
    /// A slot is over; the level when this sensor looked.
    void slotWas(bool level)
    {
        slots++;
        if (bit() < 0) { take(level); } else { spoken(); }
    }
    void resetWas()
    {
        resets++;
        _state = romCommand;
        _count = 0;
    }

private:
    enum State { asleep, romCommand, match, search, command, limitsComing, sending, converting };

    void fall()
    {
        if (_slot && _now - _fell < 60 * us) { wrong.add("a slot that was too short", _now - _fell); }
        if (pulls() && _slot) { wrong.add("a slot begins while the sensor still pulls"); }
        if (_rose != 0 && _now - _rose < 1 * us) { wrong.add("no pause before a slot", _now - _rose); }
        _fell = _now;
        _slot = true;
        slots++;
        const int says = bit();
        if (says < 0) {
            _looks = _now + listensAt;
        } else if (says == 0) {
            _from = _now;
            _until = _now + holds;
        }
        if (says >= 0) { spoken(); }
    }

    void rise()
    {
        const uint64_t length = _now - _fell;
        _rose = _now;
        if (length >= 480 * us) {
            if (length > 960 * us) { wrong.add("a reset that was too long", length); }
            resetWas();
            _slot = false;
            _looks = never;
            _from = _now + answerAfter;
            _until = _from + answerFor;
        } else if (length < 1 * us) {
            wrong.add("low for too short", length);
        } else if (length > 120 * us) {
            wrong.add("low for too long", length);
        }
    }

    /// What it says in this slot, or -1 if it listens.
    int bit() const
    {
        switch (_state) {
        case asleep: return 1;
        case search: {                              // its bit, the bit inverted, and then it listens which one goes on
            const uint32_t turn = _count % 3, place = _count / 3;
            if (turn == 2) { return -1; }
            return ((rom[place / 8] >> place % 8 & 1) != 0) != (turn == 1);
        }
        case converting: return _now >= _ready;
        case sending: return _count >= 8 * _size ? 1 : _out[_count / 8] >> _count % 8 & 1;
        default: return -1;
        }
    }
    /// It has said that bit
    void spoken()
    {
        if (_state == search) {
            _count++;
        } else if (_state == sending && _count < 8 * _size && ++_count == 8 * _size && _isROM) {
            _state = command;
            _count = 0;
        }
    }

    void take(bool one)
    {
        switch (_state) {
        case match:
        case search: {
            const uint32_t place = _state == match ? _count : _count / 3;
            _count++;
            if (one != ((rom[place / 8] >> place % 8 & 1) != 0)) {
                _state = asleep;
            } else if (place == 63) {
                _state = command;
                _count = 0;
            }
            return;
        }
        case limitsComing:
            if (_count % 8 == 0) { limits[_count / 8] = 0; }
            limits[_count / 8] |= uint8_t(one) << _count % 8;
            if (++_count == 24) { _state = asleep; limits[2] = (limits[2] & 0x60) | 0x1f; }
            return;
        case romCommand:
        case command: break;
        default: return;
        }
        _byte = uint8_t(_byte >> 1 | (one ? 0x80 : 0));
        if (++_count < 8) {
            return;
        }
        _count = 0;
        if (_state == romCommand) {
            switch (_byte) {
            case 0xcc: _state = command; return;
            case 0x55: _state = match; return;
            case 0xf0: _state = search; return;
            case 0x33: for (uint32_t i = 0; i < 8; i++) { _out[i] = rom[i]; } _size = 8; _isROM = true; _state = sending; return;
            }
        } else {
            switch (_byte) {
            case 0x44:
                conversions++;
                _temperature = raw;
                _ready = _now + (converts >> (3 - (limits[2] >> 5 & 3)));
                _state = converting;
                return;
            case 0xbe:
            {
                const uint8_t pad[8] = { uint8_t(_temperature), uint8_t(_temperature >> 8), limits[0], limits[1], limits[2], 0xff, 0x0c, 0x10 };
                for (uint32_t i = 0; i < 8; i++) { _out[i] = pad[i]; }
                _out[8] = crc(pad, 8);
                _size = 9;
                _isROM = false;
                _state = sending;
                return;
            }
            case 0x4e: _state = limitsComing; return;
            case 0xb4: _state = asleep; return;     // it has its third wire: ones
            }
        }
        wrong.add("a command that does not exist", _byte);
        _state = asleep;
    }

    State _state = asleep;
    bool _low = false, _slot = false, _isROM = false;
    uint64_t _now = 0, _fell = 0, _rose = 0, _from = never, _until = 0, _looks = never, _ready = 0;
    uint32_t _count = 0;
    uint8_t _byte = 0;
    int16_t _temperature = 0x0550;                  // 85 degrees, until it has measured
    uint8_t _out[9] = {};
    uint32_t _size = 0;
};

struct ScalesModel
{
    static constexpr uint64_t us = 1000;

    uint32_t words[3] = { 0x123456, 0xfedcba, 0x800001 };       ///< Channel A with gain 128, B with 32, A with 64: what 25, 26 and 27 pulses choose for the next word
    uint64_t converts = 12'500 * us, settles = 50'000 * us;
    Complaints wrong;
    uint32_t sleeps = 0, readings = 0;

    /// `high`: the clock, from now on.
    void run(uint64_t now, bool high)
    {
        if (_ready == 0) { _ready = now + settles; }
        if (_pulses >= 25 && now >= _ready) {       // the next word
            _choice = _pulses - 25 < 3 ? _pulses - 25 : 0;
            _pulses = 0;
            _torn = false;
            readings++;
        }
        if (_pulses == 0 && now >= _ready + converts) { _ready += (now - _ready) / converts * converts; }     // nobody took it: there is a newer one
        if (_pulses > 0 && _pulses < 24 && now >= _ready + converts && !_torn) {
            _torn = true;
        }
        if (high && !_high) {
            if (_fell != 0 && now - _fell < 200) { wrong.add("the clock was low for too short", now - _fell); }
            _rose = now;
            if (now >= _ready || _pulses > 0) {
                _pulses++;
                if (_pulses == 25) { _ready = now + converts; }
            }
        } else if (!high && _high) {
            const uint64_t length = now - _rose;
            _fell = now;
            if (_torn && _pulses < 25 && length <= 60 * us) { wrong.add("a word that takes longer than a conversion", now - _ready); }      // only if it goes on, and is not switched off
            if (_pulses > 27 && length <= 60 * us) { wrong.add("too many pulses", _pulses); }
            if (length < 200) { wrong.add("the clock was high for too short", length); }
            if (length > 60 * us) {                 // it was off: it begins anew, with channel A
                sleeps++;
                _pulses = _choice = 0;
                _torn = false;
                _ready = now + settles;
            } else if (length > 50 * us) {
                wrong.add("the clock was high for too long", length);
            }
        }
        _high = high;
        _now = now;
    }
    bool data() const
    {
        const uint32_t shown = _pulses - (_pulses > 0 && _now < _rose + 100 ? 1 : 0);
        return shown == 0 ? _now < _ready : shown > 24 || ((_torn ? ~words[_choice] : words[_choice]) >> (24 - shown) & 1) != 0;
    }

private:
    bool _high = false, _torn = false;
    uint64_t _now = 0, _ready = 0, _rose = 0, _fell = 0;
    uint32_t _pulses = 0, _choice = 0;
};

#endif /* SensorModel_hpp */
