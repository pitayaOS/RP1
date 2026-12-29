// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// pause-test.c: how long a program's pauses of 0.5 ms really are in macOS, for programs that watch an HX711's data line (80 values a second: 11 ms from seeing the value to having it).
// It touches no pin and no driver and needs no root. cc -std=gnu23 -O2 -Wall -o pause-test pause-test.c; ./pause-test, under a minute. Three ways to run a thread, each with the machine as it is and with all processors busy.
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { TIMES = 6000 };
static double took[TIMES];
static _Atomic int stop;

static double now(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }       // ms
static int by_size(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static void *busy(void *number)
{
    volatile unsigned long *n = number;
    while (!atomic_load(&stop)) *n += 1;
    return NULL;
}

/// 2: the policy of sound programs: 0.1 ms of work every 0.5 ms, done within 0.5 ms
static const char *become(int way)
{
    if (way == 0) return "as a program starts";
    if (way == 1) return pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) ? NULL : "user interactive";
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    double ms = 1e6 * base.denom / base.numer;
    thread_time_constraint_policy_data_t policy = { (uint32_t)(0.5 * ms), (uint32_t)(0.1 * ms), (uint32_t)(0.5 * ms), 1 };
    return thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT) ? NULL : "time constraint";
}

static void *measure(void *argument)
{
    const char *way = become((int)(intptr_t)argument);
    if (!way) {
        printf("       way %d is refused\n", (int)(intptr_t)argument);
        return NULL;
    }
    int n = 0, over5 = 0, over10 = 0;
    for (double end = now() + 6000, before = now(); n < TIMES && before < end; n++) {
        usleep(500);
        double after = now();
        took[n] = after - before;
        over5 += took[n] > 5;
        over10 += took[n] > 10;
        before = after;
    }
    qsort(took, (size_t)n, sizeof(took[0]), by_size);
    printf("       %-20s %5d pauses: half up to %.2f ms, 99 of 100 up to %.2f, the longest %.2f; %d over 5 ms, %d over 10 ms\n", way, n, took[n / 2], took[n * 99 / 100], took[n - 1], over5, over10);
    return NULL;
}

int main(int count, char **)
{
    int processors = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (processors > 16) processors = 16;
    double load[3] = { 0 };
    getloadavg(load, 3);
    printf("pause-test: %d processors, load %.1f\n", processors, load[0]);
    for (int full = 0; full <= (count == 1); full++) {                  // any argument: not with all processors busy
        pthread_t threads[16], one;
        unsigned long numbers[16] = { 0 };
        printf("       %s\n", full ? "all processors busy" : "the machine as it is");
        atomic_store(&stop, 0);
        for (int i = 0; full && i < processors; i++) pthread_create(&threads[i], NULL, busy, &numbers[i]);
        for (intptr_t way = 0; way < 3; way++) {
            pthread_create(&one, NULL, measure, (void *)way);
            pthread_join(one, NULL);
        }
        atomic_store(&stop, 1);
        for (int i = 0; full && i < processors; i++) pthread_join(threads[i], NULL);
    }
    printf("pause-test: done\n");
    return 0;
}
