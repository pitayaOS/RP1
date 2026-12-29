// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// long.c: do long reads from a USB disk arrive whole when the pages of the program's memory lie one after the other in the machine's memory too? Then the kernel gives the USB driver one long piece, and a
// controller's transfer block takes 64 KiB at most. In macOS in QEMU, as root, with Shared's LowPages.kext, which says where a program's own pages lie: so it can put neighbours side by side, which else
// would be luck. long-test.py gives it a disk of a certain size that holds only zeros.
//
//   long <bytes of the disk> <rounds>       finds the disk by its size, reads, and compares. The disk is opened for reading only
//
// Ends with 0: right; 1: WRONG bytes or an error; 3: NO RESULT, no such disk or too few neighbours.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

enum { kPage = 16384, kArea = 256 << 10, kPages = kArea / kPage, kTaken = 1 << 30, kNever = 0xa5 };

static double seconds(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }

static int find(uint64_t wanted)
{
    for (int n = 0; n < 32; n++) {
        char name[32];
        uint64_t blocks = 0;
        uint32_t size = 0;
        snprintf(name, sizeof(name), "/dev/rdisk%d", n);
        const int disk = open(name, O_RDONLY);
        if (disk >= 0 && ioctl(disk, DKIOCGETBLOCKCOUNT, &blocks) == 0 && ioctl(disk, DKIOCGETBLOCKSIZE, &size) == 0 && blocks * size == wanted) {
            printf("long: the disk is %s\n", name);
            return disk;
        }
        if (disk >= 0) close(disk);
    }
    return -1;
}

struct Place { uint32_t number; uint8_t *at; };

static int compare(const void *a, const void *b) { const uint32_t x = ((const struct Place *)a)->number, y = ((const struct Place *)b)->number; return x < y ? -1 : x > y; }

/// Addresses for an area whose pages follow each other in the machine's memory as well, `number` of them
static int areas(uint8_t **found, int number)
{
    enum { kCount = kTaken / kPage, kAtOnce = 1024 };       // the kext takes no more at a time
    static uint32_t lies[kCount];
    static struct Place places[kCount];
    uint8_t *taken = mmap(NULL, kTaken, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (taken == MAP_FAILED) return 0;
    for (int i = 0; i < kCount; i++) taken[(size_t)i * kPage] = 1;
    if (mlock(taken, kTaken) != 0) { perror("long: mlock"); return 0; }
    for (int i = 0; i < kCount; i += kAtOnce) {
        uint64_t question[3] = { (uint64_t)taken + (uint64_t)i * kPage, kAtOnce, (uint64_t)(lies + i) };
        if (sysctlbyname("debug.lowpages", NULL, NULL, question, sizeof(question)) != 0) { perror("long: LowPages.kext"); return 0; }
    }
    for (int i = 0; i < kCount; i++) places[i] = (struct Place) { lies[i], taken + (size_t)i * kPage };
    qsort(places, kCount, sizeof(places[0]), compare);
    int have = 0, longest = 1;
    for (int first = 0, i = 1; i <= kCount && have < number; i++) {
        if (i < kCount && places[i].number == places[i - 1].number + 1 && i - first < kPages) continue;
        longest = i - first > longest ? i - first : longest;
        if (i - first == kPages) {
            mach_vm_address_t to = 0;
            if (mach_vm_allocate(mach_task_self(), &to, kArea, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return have;
            for (int k = 0; k < kPages; k++) {
                mach_vm_address_t at = to + (mach_vm_address_t)k * kPage;
                vm_prot_t now, most;
                if (mach_vm_remap(mach_task_self(), &at, kPage, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), (mach_vm_address_t)places[first + k].at, FALSE, &now, &most, VM_INHERIT_NONE) != KERN_SUCCESS) return have;
            }
            found[have++] = (uint8_t *)to;
        }
        first = i;
    }
    printf("long: the longest piece has %d pages\n", longest);
    return have;
}

int main(int count, char **arguments)
{
    static const uint32_t lengths[] = { 64 << 10, 128 << 10, 192 << 10, 256 << 10 };
    if (count != 3) { fprintf(stderr, "long: see its source\n"); return 64; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    const int disk = find(strtoull(arguments[1], NULL, 0)), rounds = atoi(arguments[2]);
    if (disk < 0) { printf("long: NO RESULT: no disk of that size\n"); return 3; }
    uint8_t *found[64];
    const int have = areas(found, 64);
    printf("long: %d areas of %d KiB in one piece\n", have, kArea >> 10);
    if (have == 0) return 3;
    uint64_t reads = 0, bytes = 0, wrong = 0, failed = 0;
    const double start = seconds();
    for (int round = 0; round < rounds; round++) {
        uint8_t *area = found[round % have];
        for (unsigned k = 0; k < sizeof(lengths) / sizeof(lengths[0]); k++) {
            memset(area, kNever, kArea);
            for (uint64_t at = 0; at + lengths[k] <= kArea; at += lengths[k]) {
                const ssize_t got = pread(disk, area + at, lengths[k], (off_t)at);
                const int error = errno;
                reads++;
                if (got != (ssize_t)lengths[k]) {
                    if (failed++ < 5) printf("long: WRONG: round %d, %u KiB at %llu: %s\n", round, lengths[k] >> 10, at, got < 0 ? strerror(error) : "too short");
                    continue;
                }
                bytes += (uint64_t)got;
                uint64_t bad = 0, first = 0;
                for (uint64_t i = 0; i < lengths[k]; i++) if (area[at + i] != 0 && bad++ == 0) first = i;
                if (bad != 0 && wrong < 5) printf("long: WRONG: round %d, %u KiB at %llu: %llu bytes did not arrive, the first at %llu\n", round, lengths[k] >> 10, at, bad, first);
                wrong += bad != 0;
            }
        }
    }
    printf("long: %llu reads, %llu MiB in %.1f s, %llu failed, %llu with bytes that did not arrive: %s\n", reads, bytes >> 20, seconds() - start, failed, wrong, failed + wrong ? "WRONG" : "right");
    return failed + wrong != 0;
}
