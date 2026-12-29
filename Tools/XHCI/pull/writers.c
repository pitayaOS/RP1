// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// writers.c, for ../pull-test.py: writes to USB disks until they are pulled.
//   writers <round> <disks>    waits for so many disks of 256 MiB, writes 1 MiB blocks to each with four threads until each thread has its error, and until the disks' files are gone
// It says "PULL-<round> writing" once every thread has written, and "PULL-<round> ended ..." with the longest time that a thread waited for its error. Nothing else has this size, and no disk of
// another size is opened for writing.
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

enum { BLOCK = 1 << 20, BLOCKS = 256, THREADS = 4, MOST = 4 };
typedef struct { int file, number; _Atomic int written, over; int error; double waited, ended; } Writer;

static double now(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

static void *write_on(void *argument)
{
    Writer *w = argument;
    char *data = NULL;
    if (posix_memalign((void **)&data, 16384, BLOCK)) abort();
    memset(data, 0x5a + w->number, BLOCK);
    for (int i = w->number;; i += THREADS) {
        const double before = now();
        const ssize_t n = pwrite(w->file, data, BLOCK, (off_t)(i % BLOCKS) * BLOCK);
        if (n != BLOCK) {
            w->error = n < 0 ? errno : -1;
            w->ended = now();
            w->waited = w->ended - before;
            atomic_store(&w->over, 1);
            break;
        }
        atomic_fetch_add(&w->written, 1);
    }
    free(data);
    return NULL;
}

/// Whole disks of our size, opened for writing
static int look(char names[MOST][32], int files[MOST])
{
    glob_t all;
    int found = 0;
    if (glob("/dev/rdisk*", 0, NULL, &all)) return 0;
    for (size_t i = 0; i < all.gl_pathc && found < MOST; i++) {
        const char *name = all.gl_pathv[i];
        if (strchr(name + strlen("/dev/rdisk"), 's')) continue;
        const int file = open(name, O_RDONLY);
        uint64_t blocks = 0;
        uint32_t size = 0;
        const int right = file >= 0 && !ioctl(file, DKIOCGETBLOCKCOUNT, &blocks) && !ioctl(file, DKIOCGETBLOCKSIZE, &size) && blocks * size == (uint64_t)BLOCK * BLOCKS;
        if (file >= 0) close(file);
        if (right && (files[found] = open(name, O_RDWR)) >= 0) snprintf(names[found++], 32, "%s", name);
    }
    globfree(&all);
    return found;
}

int main(int count, char **arguments)
{
    if (count != 3) return 2;
    const char *round = arguments[1];
    const int disks = atoi(arguments[2]);
    char names[MOST][32];
    int files[MOST], found = 0;
    for (double end = now() + 120; now() < end; usleep(200000)) {
        found = look(names, files);
        if (found == disks) break;
        for (int i = 0; i < found; i++) close(files[i]);
    }
    if (found != disks) {
        printf("\nPULL-%s ended FAILED: %d of %d disks came\n", round, found, disks);
        return 1;
    }
    static Writer writers[MOST * THREADS];
    pthread_t threads[MOST * THREADS];
    for (int i = 0; i < disks * THREADS; i++) {
        writers[i].file = files[i / THREADS];
        writers[i].number = i % THREADS;
        pthread_create(&threads[i], NULL, write_on, &writers[i]);
    }
    for (int all = 0; !all; usleep(20000)) {
        all = 1;
        for (int i = 0; i < disks * THREADS; i++) all &= atomic_load(&writers[i].written) > 0 || writers[i].error;
    }
    for (int i = 0; i < 2; i++) {               // the kernel's messages can come into the middle of a line
        printf("\nPULL-%s writing\n", round);
        fflush(stdout);
        usleep(50000);
    }
    int errors[2] = { 0, 0 }, written = 0, other = 0;
    double longest = 0, last = 0, since = now();
    for (int before = -1, looked = 0;; usleep(100000)) {        // nothing moves for 40 s: stuck.sh says where the calls are; for 100 s: they do not come back
        int over = 0, sum = 0;
        for (int i = 0; i < disks * THREADS; i++) {
            over += atomic_load(&writers[i].over);
            sum += atomic_load(&writers[i].written) + atomic_load(&writers[i].over);
        }
        if (over == disks * THREADS) break;
        if (sum != before) since = now();
        before = sum;
        if (now() - since > 40 && !looked++) {
            char command[64];
            snprintf(command, sizeof(command), "sh stuck.sh %d", getpid());
            system(command);
        }
        if (now() - since > 100) {
            for (int i = 0; i < 4; i++, sleep(1)) {
                printf("\nPULL-%s ended FAILED: %d of %d writes did not come back\n", round, disks * THREADS - over, disks * THREADS);
                fflush(stdout);
            }
            _exit(1);
        }
    }
    for (int i = 0; i < disks * THREADS; i++) {
        pthread_join(threads[i], NULL);
        written += atomic_load(&writers[i].written);
        errors[0] += writers[i].error == ENXIO;
        errors[1] += writers[i].error == EIO;
        if (writers[i].error != ENXIO && writers[i].error != EIO) other = writers[i].error;
        if (writers[i].waited > longest) longest = writers[i].waited;
        if (writers[i].ended > last) last = writers[i].ended;
    }
    for (int i = 0; i < disks; i++) close(files[i]);
    double gone = 0;
    for (double end = now() + 60; now() < end; usleep(50000)) {
        int there = 0;
        for (int i = 0; i < disks; i++) there += !access(names[i], F_OK);
        if (!there) { gone = now() - last; break; }
    }
    for (int i = 0; i < 4; i++, sleep(1)) {
        printf("\nPULL-%s ended: %d MiB written, %d x ENXIO, %d x EIO, other %d, the last call took %.2f s, %s after %.2f s\n", round, written, errors[0], errors[1], other, longest,
               gone > 0 ? "the disks were gone" : "FAILED: a disk is still there", gone);
        fflush(stdout);
    }
    return 0;
}
