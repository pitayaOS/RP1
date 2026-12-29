// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// queue.c: pid 1 of queue-test.py: a TCP stream comes in while programs send as much as they can, with different lengths of the driver's queue (net.rp1eth.queue).
// How long do the stream's acknowledgements wait, and what is left of its speed? The other end counts, in packets on the wire. The rest is init.c's.
#define NO_START
#include "init.c"

/// One stream of so many ticks, beside so many programs that send
static void measure(long length, int programs, int window)
{
    struct sockaddr_in host = { sizeof(host), AF_INET, htons(9014), { htonl(0x0a000001) }, { 0 } };
    if (programs) flood(programs, 1472);
    wait_for(-1, 1000);
    int t = (int)sys(SYS_socket, AF_INET, SOCK_STREAM, 0, 0, 0, 0);
    long got = 0, n, r = sys(SYS_connect, t, (long)&host, sizeof(host), 0, 0, 0);
    char text[] = "000 20000";
    text[0] = (char)('0' + window / 100); text[1] = (char)('0' + window / 10 % 10); text[2] = (char)('0' + window % 10);
    if (r >= 0) sys(SYS_write, t, (long)text, sizeof(text) - 1, 0, 0, 0);
    while (r >= 0 && wait_for(t, 3000) && (n = sys(SYS_read, t, (long)in, sizeof(in), 0, 0, 0)) > 0) got += n;    // it ends with silence
    if (programs) calm(programs);
    sys(SYS_close, t, 0, 0, 0, 0, 0);
    wait_for(-1, 1000);
    while (from(0) >= 0) { }
    ask(9015, 0);
    memset(in, 0, 100);
    n = from(5000);
    say("queue: %d programs %d window %d:", length, (long)programs, (long)window);
    say(" %s, read %d\n", n > 0 ? (const char *)in : "NO ANSWER", got);
    check("the stream came in", r >= 0 && got > 0 && n > 0, r);
}

void start(void) __asm__("_start");
void start(void)
{
    static const int lengths[] = { 511, 256, 128, 64, 48, 32, 16, 8 };
    console = (int)sys(SYS_open, (long)"/dev/console", O_RDWR, 0, 0, 0, 0);
    say("\n*** hello from user space: the queue test ***\n");
    if (ready()) {
        check("echo", echo(200), 0);
        check("48 packets may wait in the ring", queue(0) == 48, queue(0));
        check("a wrong length is refused", queue(7) < 0 && queue(512) < 0 && queue(-1) < 0 && queue(0) == 48, queue(0));
        ask(9014, 400);
        queue(511);
        measure(511, 0, 64);
        for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
            check("another length", queue(lengths[i]) >= 0 && queue(0) == lengths[i], lengths[i]);
            measure(lengths[i], 3, 64);
            measure(lengths[i], 3, 256);
        }
        queue(48);
        ask(9014, 0);
        wait_for(-1, 500);
        check("echo afterwards", echo(1472) && echo(4000), 0);
    }
    say("net: done: %d ok, %d failed\n", (long)passed, (long)failed);
    for (;;) wait_for(-1, 1000000);
}
