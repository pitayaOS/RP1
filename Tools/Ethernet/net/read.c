// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// read.c: pid 1 of read-test.py: what does it cost a program to read a packet that came through the driver, beside one of the same size over loopback, in the same guest? Packets come while nobody
// reads, and then the reading alone is timed: nothing comes in meanwhile. The rest is init.c's.
#define NO_START
#include "init.c"
enum { kAtOnce = 300, kTimes = 12 };

static int loop(void)                                       // a socket on our own address: what is sent to that goes over lo0 and never to the driver
{
    struct ifreq q;
    memset(&q, 0, sizeof(q));
    memcpy(q.ifr_name, "lo0", 4);
    q.ifr_flags = IFF_UP | IFF_RUNNING;
    const long r = sys(SYS_ioctl, s, (long)SIOCSIFFLAGS, (long)&q, 0, 0, 0);
    const struct sockaddr_in own = { sizeof(own), AF_INET, htons(7001), { htonl(0x0a000002) }, { 0 } };
    int t = (int)sys(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0, 0, 0), room = 4 << 20;
    sys(SYS_setsockopt, t, SOL_SOCKET, SO_RCVBUF, (long)&room, sizeof(room), 0);
    const long b = sys(SYS_bind, t, (long)&own, sizeof(own), 0, 0, 0);
    check("lo0 is up, and a socket on our own address", r >= 0 && b >= 0, r < 0 ? r : b);
    return t;
}

static long drain(int t, long *took)                        // all that waits; how many, and the microseconds
{
    long count = 0;
    const long start = microseconds();
    while (sys(SYS_recvfrom, t, (long)in, sizeof(in), 0x80, 0, 0) >= 0) count++;     // MSG_DONTWAIT
    *took += microseconds() - start;
    return count;
}

void start(void) __asm__("_start");
void start(void)
{
    static const int sizes[] = { 16, 200, 1000 };
    console = (int)sys(SYS_open, (long)"/dev/console", O_RDWR, 0, 0, 0, 0);
    say("\n*** hello from user space: the reading test ***\n");
    if (ready()) {
        const int t = loop();
        const struct sockaddr_in own = { sizeof(own), AF_INET, htons(7001), { htonl(0x0a000002) }, { 0 } };
        long before = 0, sent = sys(SYS_sendto, t, (long)out, 16, 0, (long)&own, sizeof(own));
        check("a packet to ourselves can be sent", sent == 16, sent);
        wait_for(-1, 300);
        check("and comes", drain(t, &before) == 1, 0);
        for (int round = 0; round < 3; round++) for (int k = 0; k < 3; k++) {
            long wire = 0, wired = 0, loops = 0, looped = 0;
            ask(9017, sizes[k]);
            for (int i = 0; i < kTimes; i++) {              // in turns, so that a slow moment of the host's meets both
                ask(9000, kAtOnce);
                wait_for(-1, 300);
                wired += drain(s, &wire);
                for (int n = 0; n < kAtOnce; n++) sys(SYS_sendto, t, (long)out, sizes[k], 0, (long)&own, sizeof(own));
                wait_for(-1, 300);
                looped += drain(t, &loops);
            }
            say("read: %d bytes: wire %d packets %d us,", (long)sizes[k], wired, wire);
            say(" loopback %d packets %d us\n", looped, loops);
            check("all were there", wired == kAtOnce * kTimes && looped == kAtOnce * kTimes, wired);
        }
        ask(9017, 1000);
    }
    say("net: done: %d ok, %d failed\n", (long)passed, (long)failed);
    for (;;) wait_for(-1, 1000000);
}
