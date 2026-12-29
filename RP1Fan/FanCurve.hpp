//
//  FanCurve.hpp
//  RP1Fan
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Whose curve is in force: the last one that was set, until its connection ends. Logic only; the driver calls all of it with one lock held.
//

#ifndef FanCurve_hpp
#define FanCurve_hpp

#include "FanCalls.h"
#include "FanControl.hpp"

class CurveHolder
{
public:
    static constexpr uint32_t kMost = 8, kMostOfOne = 2;        ///< Connections, in all and of one task

    /// One connection.
    struct Client {
        const void *task;
        bool open;
    };

    bool hasPlace(const void *task) const
    {
        uint32_t all = 0, own = 0;
        for (const Client *client : _clients) {
            all += client != nullptr;
            own += client != nullptr && client->task == task;
        }
        return all < kMost && own < kMostOfOne;
    }

    bool open(Client &client, const void *task)
    {
        if (!hasPlace(task)) {
            return false;
        }
        for (const Client *&place : _clients) {
            if (place == nullptr) {
                client = { task, true };
                place = &client;
                break;
            }
        }
        return true;
    }

    /// Also twice. No curve comes from this connection any more, even if a call of it is under way.
    void close(Client &client)
    {
        reset(client);
        client.open = false;
        for (const Client *&place : _clients) {
            place = place == &client ? nullptr : place;
        }
    }

    enum class Result { ok, bad, closed };

    Result set(const Client &client, const FanCurve &curve)
    {
        if (!client.open) {
            return Result::closed;
        }
        FanControl::Curve parsed;
        if (!parse(curve, parsed)) {
            reset(client);
            return Result::bad;
        }
        _owner = &client;
        _set = curve;
        _curve = parsed;
        _stalled = false;
        _number++;
        return Result::ok;
    }

    void reset(const Client &client)
    {
        if (_owner == &client) {
            drop();
        }
    }

    /// For the timer: another number means another curve, or none.
    uint64_t number() const { return _number; }
    const FanControl::Curve *curve() const { return _owner != nullptr ? &_curve : nullptr; }

    /// The fan stood still with the curve of this number. If somebody has set another one meanwhile, that one gets its chance.
    void stalled(uint64_t number)
    {
        if (_owner != nullptr && number == _number) {
            drop();
            _stalled = true;
        }
    }

    void look(const Client &client, FanLook &look) const
    {
        look = {};
        look.state = _owner == &client ? kFanMine : _owner != nullptr ? kFanOther : _stalled ? kFanStalled : kFanNobody;
        look.hysteresis = FanControl::kHysteresis;
        write(look.own, FanControl::kSteps);
        write(look.lowest, FanControl::kLowest);
        if (_owner != nullptr) {
            look.set = _set;
        }
    }

private:
    static_assert(kFanSteps == FanControl::kMostSteps);
    static_assert(sizeof(FanCurve) == 72 && sizeof(FanLook) == 224);

    template <unsigned kCount> static void write(FanCurve &curve, const FanControl::Step (&steps)[kCount])
    {
        static_assert(kCount <= kFanSteps);
        curve.count = kCount;
        for (unsigned i = 0; i < kCount; i++) {
            curve.steps[i] = { steps[i].from, steps[i].speed };
        }
    }

    static bool parse(const FanCurve &curve, FanControl::Curve &parsed)
    {
        parsed.count = curve.count;
        for (unsigned i = 0; i < kFanSteps; i++) {
            parsed.steps[i] = { curve.steps[i].from, curve.steps[i].speed };
        }
        return curve.reserved == 0 && FanControl::isValid(parsed);
    }

    void drop()
    {
        _owner = nullptr;
        _number++;
    }

    const Client *_clients[kMost] = {};
    const Client *_owner = nullptr;
    FanCurve _set = {};
    FanControl::Curve _curve = {};
    uint64_t _number = 0;
    bool _stalled = false;
};

#endif /* FanCurve_hpp */
