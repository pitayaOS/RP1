// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
/* signalclock.c: a clock for QEMU, loaded into it instead of ../Shared/steadyclock.c (PI_STEADY, see qemu.steady_clock). It is the hardware counter too, but stands still during a signal with
 * exact times: then it goes on only when the thread that plays the driver's processor reads it or touches a pin, a little each time. So 15 us of a signal are 15 us for the guest, however long
 * this computer lets QEMU wait. A signal is from a write to a sensor's pin until no access has come for 100 ms of real time, or no write for 3 ms of the guest's: no signal has a longer
 * pause, and a program that only looks at a pin again and again must not hold the clock. The clock then goes on from where it is.
 *
 * i2c-plugin.cpp finds signal_clock() and takes the sensors' time from it. */
#include <os/lock.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

enum { A_LOOK = 100, REST = 100000000, PAUSE = 3000000 };                    /* ns: what a look at the clock takes; the end of a signal, real and the guest's */

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static uint64_t said, behind, touched, written;                             /* the last time given out; how far it is behind the counter; the last access, by the counter; the last write, as given out */
static bool signal_runs;
static pthread_t driver;

static uint64_t real(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static uint64_t go_on(uint64_t by)
{
	const uint64_t now = real();
	if (signal_runs && (now - touched > REST || said - written > PAUSE)) {
		signal_runs = false;
		behind = now - said;
	}
	if (signal_runs)
		said += pthread_equal(pthread_self(), driver) ? by : 0;
	else if (now - behind > said)
		said = now - behind;
	return said;
}

/* takes: 0 only asks; else an access to the pins, which takes so many ns. begins: it may be a signal's first */
__attribute__((visibility("default"))) uint64_t signal_clock(uint64_t takes, int begins)
{
	os_unfair_lock_lock(&lock);
	uint64_t time = go_on(0);
	if (takes != 0 && (begins || signal_runs)) {
		signal_runs = true;
		driver = pthread_self();
		touched = real();
		time = said += takes;
		if (begins)
			written = said;
	}
	os_unfair_lock_unlock(&lock);
	return time;
}

static int get(clockid_t id, struct timespec *t)
{
	if (id != CLOCK_MONOTONIC)
		return clock_gettime(id, t);
	os_unfair_lock_lock(&lock);
	const uint64_t n = go_on(A_LOOK);
	os_unfair_lock_unlock(&lock);
	t->tv_sec = (time_t)(n / 1000000000ull);
	t->tv_nsec = (long)(n % 1000000000ull);
	return 0;
}

__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *with, *what; } table = { get, clock_gettime };

__attribute__((constructor)) static void loaded(void)
{
	static const char words[] = "steadyclock: QEMU's clock is the hardware counter, and stands still during signals with exact times\n";
	write(2, words, sizeof words - 1);
}
