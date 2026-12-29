//
//  FanCalls.h
//  RP1Fan
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  For apps, and for the driver: plain C. IOServiceOpen() with type 0 on the driver's service. Its class is RP1Fan.
//  Open to root and to the user at the screen; anybody else gets kIOReturnNotPrivileged. At most 8 connections, 2 of one process: then kIOReturnNoResources.
//
//  A fan curve of the user's own. The driver's own rules stay above it: a fault, a halt, a panic and the driver's end mean full speed, and the fan is never slower
//  than the curve `lowest` asks for, whatever an app sets. While the driver's property FanQuiet is true, somebody listens with a microphone, and `lowest` counts in
//  place of `own` and of any curve that is set; that one stays set and comes back by itself. A curve belongs to the connection that set it and ends with it, also when the app is killed.
//

#ifndef FanCalls_h
#define FanCalls_h

#include <stdint.h>

enum { kFanVersion = 1, kFanSteps = 8 };

enum {
    kFanInterface = 0,      ///< Out: 2 numbers: kFanVersion, how many calls there are
    kFanLook = 1,           ///< Out: FanLook
    kFanSet = 2,            ///< In: FanCurve. In force within 2 seconds. The last one that is set counts, whoever sets it. kIOReturnNotReady: the machine halts or the driver ends
    kFanReset = 3,          ///< This connection's curve ends
    kFanSelectors
};

/// From this temperature on, in thousandths of a degree, this speed, in parts of 255. A step ends `hysteresis` below its start.
typedef struct {
    int32_t from;
    uint32_t speed;
} FanStep;

/// `count` 1 to 8, `reserved` and all steps after `count` 0. The first step is from 0. Each further one is from more than 5,000 above the one before, 85,000 at most, and not
/// slower than it. Speeds are 64 to 255. Anything else is kIOReturnBadArgument.
/// A curve that is refused so also ends the caller's earlier one. Another connection's curve stays.
typedef struct {
    uint32_t count;
    uint32_t reserved;
    FanStep steps[kFanSteps];
} FanCurve;

enum {
    kFanNobody = 0,         ///< No app's curve is in force: the fan follows `own`
    kFanMine = 1,
    kFanOther = 2,
    kFanStalled = 3,        ///< As kFanNobody: the fan stood still at a speed that only the app's curve brought about, slower or faster than `own`, so that curve was given up. Set it again only when a person wants it
};

typedef struct {
    uint32_t state;         ///< One of the four above
    int32_t hysteresis;     ///< 5,000
    FanCurve own;           ///< What the driver does by itself
    FanCurve lowest;        ///< The fan is never slower than this. Nowhere faster than `own`, and slower at some temperatures. It may change with a later driver, so take the limit from here
    FanCurve set;           ///< The app's curve in force, as it was set; all 0 if there is none
} FanLook;

#endif /* FanCalls_h */
