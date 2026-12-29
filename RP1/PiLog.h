// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

/* PiLog.h: how our drivers print. Four levels, one place that says which of them a build has.
 *
 *   #define PI_LOG_NAME  "BroadcomBCM2712NVMe"     // before the include: what each line begins with
 *   #define PI_LOG_SHORT "nvme"                    // the driver's own boot argument, log-nvme=<level>
 *   #include "PiLog.h"
 *   PI_LOG_LEVEL;                                  // once per kext, in one .cpp file
 *   PiLogStart();                                  // once, before the first line
 *
 *   PiError("the drive's reset failed: %#x", r);   // always built in, always on the serial port
 *   PiBasic("1.0.2: found, 8 queues");             // the same: one or two lines per driver and start
 *   PiDetail("queue %u has %u entries", q, n);     // development builds: system log; the serial port too unless serial= has 0x10
 *   PiTrace("command %u ended", tag);              // development builds, only if asked for
 *
 * PI_LOG_MAX is the highest level that is built in: 3 without a word (development), 1 with -DPI_LOG_MAX=1 (release). Xcode's own Debug and Release
 * have nothing to do with it: a kext built with Release has all levels too, unless PI_LOG_MAX says otherwise. What is above PI_LOG_MAX is not in the kext, and its arguments
 * are not evaluated; the compiler still checks them, so that a release build cannot break by itself. So: no work inside a log line's arguments. */
#ifndef PI_LOG_H
#define PI_LOG_H
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#if !defined(PI_LOG_NAME) || !defined(PI_LOG_SHORT)
#error "PI_LOG_NAME and PI_LOG_SHORT come before PiLog.h"
#endif
#ifndef PI_LOG_MAX
#define PI_LOG_MAX 3
#endif
#if PI_LOG_MAX < 1 || PI_LOG_MAX > 3
#error "PI_LOG_MAX is 1, 2 or 3: errors and basic lines are in every build"
#endif
/* Hidden: two kexts in one collection each have their own. 2: errors, basic lines and detail, unless a boot argument says otherwise. */
extern int gPiLogLevel __attribute__((visibility("hidden")));
#if PI_LOG_MAX > 1
#define PI_LOG_LEVEL int gPiLogLevel = 2
#else
#define PI_LOG_LEVEL extern int gPiLogLevel /* a release build has no such variable; the declaration only keeps the semicolon behind it right */
#endif
static inline void PiLogStart(void) {
#if PI_LOG_MAX > 1
	int level;
	if (PE_parse_boot_argn("pilog", &level, sizeof(level))) gPiLogLevel = level;
	if (PE_parse_boot_argn("log-" PI_LOG_SHORT, &level, sizeof(level))) gPiLogLevel = level; /* the driver's own goes before that for all */
#endif
}
/* printf() reaches the serial port with serial=0x13 as well, IOLog() does not; both reach the system log. */
#define PiError(format, ...) ((void)printf(PI_LOG_NAME ": " format "\n", ##__VA_ARGS__))
#define PiBasic(format, ...) ((void)printf(PI_LOG_NAME ": " format "\n", ##__VA_ARGS__))
#define PI_LOG_AT(level, format, ...) do { if (PI_LOG_MAX >= (level) && gPiLogLevel >= (level)) IOLog(PI_LOG_NAME ": " format "\n", ##__VA_ARGS__); } while (0)
#define PiDetail(format, ...) PI_LOG_AT(2, format, ##__VA_ARGS__)
#define PiTrace(format, ...) PI_LOG_AT(3, format, ##__VA_ARGS__)
/* An error that code can meet again and again: the first time, then only counted. `count` is a variable of the driver's that lives as long as it does. */
#define PiErrorOnce(count, format, ...) do { if (__atomic_fetch_add(&(count), 1, __ATOMIC_RELAXED) == 0) PiError(format, ##__VA_ARGS__); } while (0)
#endif
