// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// init.c: pid 1 of the network test in QEMU. No libraries, so it needs nothing but the kernel. gem-plugin.cpp has the other end.
#include <net/if.h>
#include <net/if_mib.h>
#include <net/if_media.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netinet/in_var.h>
#include <netinet6/in6_var.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <sys/syscall.h>
#include <sys/time.h>

static long sys(long number, long a, long b, long c, long d, long e, long f)
{
    register long x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d, x4 __asm__("x4") = e,
                  x5 __asm__("x5") = f, x16 __asm__("x16") = number;
    __asm__ volatile("svc #0x80\n csneg x0, x0, x0, cc" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16) : "memory", "cc", "x17");
    return x0; // an error is negative
}
void *memset(void *p, int c, size_t n) { for (size_t i = 0; i < n; i++) ((volatile char *)p)[i] = (char)c; return p; }
void *memcpy(void *p, const void *q, size_t n) { for (size_t i = 0; i < n; i++) ((volatile char *)p)[i] = ((const char *)q)[i]; return p; }

static int console;
static void say(const char *format, ...) // %d and %s
{
    char text[300];
    size_t n = 0;
    va_list arguments;
    va_start(arguments, format);
    for (; *format && n < 250; format++) {
        if (*format != '%') { text[n++] = *format; continue; }
        if (*++format == 's') {
            for (const char *s = va_arg(arguments, const char *); *s && n < 250; s++) text[n++] = *s;
        } else {
            long v = va_arg(arguments, long); char digits[24]; int k = 0;
            if (v < 0) { text[n++] = '-'; v = -v; }
            do digits[k++] = (char)('0' + v % 10); while ((v /= 10) != 0);
            while (k) text[n++] = digits[--k];
        }
    }
    va_end(arguments);
    sys(SYS_write, console, (long)text, (long)n, 0, 0, 0);
}

static int wait_for(int s, int milliseconds) // is there something to read?
{
    fd_set set;
    struct timeval time = { milliseconds / 1000, milliseconds % 1000 * 1000 };
    memset(&set, 0, sizeof(set));
    if (s >= 0) set.fds_bits[s / 32] |= 1 << s % 32;
    return sys(SYS_select, s + 1, s >= 0 ? (long)&set : 0, 0, 0, (long)&time, 0) > 0;
}

static int failed, passed, s;
static void check(const char *what, int ok, long number)
{
    ok ? passed++ : failed++;
    say("net: %s %s (%d)\n", ok ? "ok    " : "FAILED", what, number);
}

/// net.rp1eth.queue: set it (value > 0) or only read it; an error is negative
static long queue(long value)
{
    int now = -1, wanted = (int)value;
    size_t size = sizeof(now);
    static const char name[] = "net.rp1eth.queue";
    long r = sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, (long)&now, (long)&size, value ? (long)&wanted : 0, value ? sizeof(wanted) : 0);
    return r < 0 ? r : now;
}

static unsigned char out[65536], in[65536];
static long to(int port, const void *data, long size)
{
    struct sockaddr_in host = { sizeof(host), AF_INET, htons(port), { htonl(0x0a000001) }, { 0 } };
    return sys(SYS_sendto, s, (long)data, size, 0, (long)&host, sizeof(host));
}
static long from(int milliseconds) { return wait_for(s, milliseconds) ? sys(SYS_recvfrom, s, (long)in, sizeof(in), 0, 0, 0) : -1; }
static void ask(int port, long number)
{
    char text[24]; int n = 0, k = 0; char digits[24];
    do digits[k++] = (char)('0' + number % 10); while ((number /= 10) != 0);
    while (k) text[n++] = digits[--k];
    to(port, text, n);
}
static int echo(long size)
{
    for (long i = 0; i < size; i++) out[i] = (unsigned char)(i * 13 + size);
    for (int attempt = 0; attempt < 3; attempt++) { // ARP and IPv4 may lose the first
        to(7, out, size);
        for (long n; (n = from(1500)) >= 0;) {
            int same = n == size;
            for (long i = 0; same && i < size; i++) same = in[i] == out[i];
            if (same) return 1;
        }
    }
    return 0;
}
static long microseconds(void);
static int tcp(int family, const void *host, long length) // 400 KB there and back. It says where it stops
{
    long begun = microseconds();
    int t = (int)sys(SYS_socket, family, SOCK_STREAM, 0, 0, 0, 0);
    long r = sys(SYS_connect, t, (long)host, length, 0, 0, 0);
    if (r < 0) { say("net: connect says %d\n", r); sys(SYS_close, t, 0, 0, 0, 0, 0); return 0; }
    long done = 0;
    for (int round = 0; round < 25; round++) {
        long size = 16384 - round * 3, got = 0;
        for (long i = 0; i < size; i++) out[i] = (unsigned char)(i * 11 + round);
        const long start = microseconds();
        long n = sys(SYS_write, t, (long)out, size, 0, 0, 0);
        if (n != size) { say("net: TCP: round %d, write says %d\n", round, n); break; }
        while (got < size && wait_for(t, 5000)) {
            n = sys(SYS_read, t, (long)in, sizeof(in), 0, 0, 0);
            if (n <= 0) break;
            for (long i = 0; i < n; i++) if (in[i] != out[got + i]) { say("net: TCP: round %d, WRONG DATA at %d\n", round, got + i); return 0; }
            got += n;
        }
        if (got != size) {
            say("net: TCP: round %d stops at %d", round, got);
            say(" of %d bytes, the last read says %d", size, n);
            say(", %d ms after its start, %d ms after the first\n", (microseconds() - start) / 1000, (start - begun) / 1000);
            break;
        }
        done++;
    }
    sys(SYS_shutdown, t, SHUT_WR, 0, 0, 0, 0);
    int ended = wait_for(t, 3000) && sys(SYS_read, t, (long)in, sizeof(in), 0, 0, 0) == 0;
    sys(SYS_close, t, 0, 0, 0, 0, 0);
    return done == 25 && ended;
}
#ifndef SIOCPROTOATTACH_IN6
#define SIOCPROTOATTACH_IN6 _IOWR('i', 110, struct in6_aliasreq)
#endif
static void six(void) // IPv6: fd00::2 talks to fd00::1
{
    int u = (int)sys(SYS_socket, AF_INET6, SOCK_DGRAM, 0, 0, 0, 0);
    struct in6_aliasreq address;
    memset(&address, 0, sizeof(address));
    memcpy(address.ifra_name, "en0", 4);
    sys(SYS_ioctl, u, (long)SIOCPROTOATTACH_IN6, (long)&address, 0, 0, 0);
    address.ifra_addr.sin6_len = address.ifra_prefixmask.sin6_len = sizeof(struct sockaddr_in6);
    address.ifra_addr.sin6_family = address.ifra_prefixmask.sin6_family = AF_INET6;
    address.ifra_addr.sin6_addr.s6_addr[0] = 0xfd;
    address.ifra_addr.sin6_addr.s6_addr[15] = 2;
    for (int i = 0; i < 8; i++) address.ifra_prefixmask.sin6_addr.s6_addr[i] = 0xff;
    address.ifra_lifetime.ia6t_vltime = address.ifra_lifetime.ia6t_pltime = 0xffffffff;
    long r = sys(SYS_ioctl, u, (long)SIOCAIFADDR_IN6, (long)&address, 0, 0, 0);
    check("it takes an IPv6 address", r >= 0, r);
    struct sockaddr_in6 host = address.ifra_addr;
    host.sin6_addr.s6_addr[15] = 1;
    host.sin6_port = htons(7);
    int good = 0;
    for (long size = 0; size < 8; size++) {
        long bytes = size < 6 ? size : size == 6 ? 1000 : 1452;
        for (int attempt = 0; attempt < 8; attempt++) { // the address must first prove to be the only one
            for (long i = 0; i < bytes; i++) out[i] = (unsigned char)(i * 5 + bytes);
            if (sys(SYS_sendto, u, (long)out, bytes, 0, (long)&host, sizeof(host)) < 0) { wait_for(-1, 500); continue; }
            if (!wait_for(u, 1000)) continue;
            long n = sys(SYS_recvfrom, u, (long)in, sizeof(in), 0, 0, 0);
            int same = n == bytes;
            for (long i = 0; same && i < n; i++) same = in[i] == out[i];
            if (same) { good++; break; }
        }
        if (!good) break;
    }
    check("echo with IPv6", good == 8, good);
    check("TCP with IPv6, 400 KB there and back", good && tcp(AF_INET6, &host, sizeof(host)), 0);
    sys(SYS_close, u, 0, 0, 0, 0, 0);
}
static int active(void)
{
    struct ifmediareq media;
    memset(&media, 0, sizeof(media));
    memcpy(media.ifm_name, "en0", 4);
    return sys(SYS_ioctl, s, (long)SIOCGIFMEDIA, (long)&media, 0, 0, 0) >= 0 && (media.ifm_status & IFM_ACTIVE) != 0;
}
static int until(int wanted, int seconds)
{
    for (int i = 0; i < seconds * 10; i++) { if (active() == wanted) return 1; wait_for(-1, 100); }
    return 0;
}
static void flags(int up)
{
    struct ifreq request;
    memset(&request, 0, sizeof(request));
    memcpy(request.ifr_name, "en0", 4);
    sys(SYS_ioctl, s, (long)SIOCGIFFLAGS, (long)&request, 0, 0, 0);
    request.ifr_flags = (short)(up ? request.ifr_flags | IFF_UP : request.ifr_flags & ~IFF_UP);
    sys(SYS_ioctl, s, (long)SIOCSIFFLAGS, (long)&request, 0, 0, 0);
}
static long dropped(int index) // by the kernel's own queue in front of the interface
{
    static struct ifmibdata data;
    size_t size = sizeof(data);
    int name[] = { CTL_NET, PF_LINK, NETLINK_GENERIC, IFMIB_IFDATA, index, IFDATA_GENERAL };
    const long r = sys(SYS_sysctl, (long)name, 6, (long)&data, (long)&size, 0, 0);
    return r < 0 ? r : (long)data.ifmd_snd_drops;
}
/// A limit of the interface's speed in bits a second, 0 for none, as `ifconfig en0 tbr` sets it. The structure and the number are not in the SDK, only in XNU.
static long limit(uint64_t rate)
{
    static union { char name[16]; uint64_t words[32]; } request;
    memset(&request, 0, sizeof(request));
    memcpy(request.name, "en0", 4);
    request.words[3] = rate;
    return sys(SYS_ioctl, s, (long)_IOC(IOC_INOUT, 'i', 145, sizeof(request)), (long)&request, 0, 0, 0);
}
static long microseconds(void)
{
    uint64_t now, each;
    __asm__ volatile("isb\n mrs %0, cntvct_el0\n mrs %1, cntfrq_el0" : "=r"(now), "=r"(each));
    return (long)(now * 1000 / (each / 1000));
}
static int children[4];
static void flood(int programs, long size) // each with a socket of its own, until calm()
{
    for (int i = 0; i < programs; i++) {
        children[i] = (int)sys(SYS_fork, 0, 0, 0, 0, 0, 0);
        if (sys(SYS_getpid, 0, 0, 0, 0, 0, 0) == 1) continue;
        s = (int)sys(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0, 0, 0);
        for (;;) to(9, out, size);
    }
}
static void calm(int programs)
{
    for (int i = 0; i < programs; i++) sys(SYS_kill, children[i], 9, 1, 0, 0, 0);
    while (sys(SYS_wait4, -1, 0, 0, 0, 0, 0) > 0) { }
}
static struct if_data64 counters(int index)
{
    static char list[4096];
    int name[] = { CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, index };
    size_t size = sizeof(list);
    struct if_data64 none;
    memset(&none, 0, sizeof(none));
    if (sys(SYS_sysctl, (long)name, 6, (long)list, (long)&size, 0, 0) < 0) return none;
    return ((struct if_msghdr2 *)list)->ifm_data;
}

/// How many packets came to port 9 since the last question; 0 without an answer
static long arrived(long *questions)
{
    ask(9003, 0);
    ++*questions;
    long n = from(2000), value = 0;
    for (long k = 0; k < n && in[k] != ' '; k++) value = value * 10 + in[k] - '0';
    return value;
}
static long arrivals(long wanted, long *questions) // waits until so many are there, or two seconds
{
    long sum = 0;
    for (int i = 0; i < 20 && (sum += arrived(questions)) < wanted; i++) wait_for(-1, 100);
    return sum;
}
/// How many packets have come over the cable since the start, and in `others` those of the kernel's own (ARP, IPv6); -1 without an answer
static long cable(long *others)
{
    long n = -1, k = 0, all = 0;
    for (int i = 0; i < 3 && n < 0; i++) { ask(9009, 0); n = from(3000); }
    if (n < 0) return -1;
    for (; k < n && in[k] != ' '; k++) all = all * 10 + in[k] - '0';
    for (*others = 0, k++; k < n; k++) *others = *others * 10 + in[k] - '0';
    return all;
}
static void burst(long count)
{
    for (long i = 0, tries = 0; i < count && tries < 100000; tries++) {
        if (to(9, out, 1400) == 1400) i++; else wait_for(-1, 5);
    }
}

/// en0 with its address and a link, and the socket `s`. Its number, or 0
static int ready(void)
{
    struct ifreq request;
    int there = 0;
    s = (int)sys(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0, 0, 0);
    for (int i = 0; i < 200 && !there; i++) {
        memset(&request, 0, sizeof(request));
        memcpy(request.ifr_name, "en0", 4);
        there = sys(SYS_ioctl, s, (long)SIOCGIFFLAGS, (long)&request, 0, 0, 0) >= 0;
        if (!there) wait_for(-1, 100);
    }
    check("en0 is there", there, there);
    if (!there) return 0;
    struct in_aliasreq address;
    memset(&address, 0, sizeof(address));
    memcpy(address.ifra_name, "en0", 4);
    address.ifra_addr = (struct sockaddr_in) { sizeof(struct sockaddr_in), AF_INET, 0, { htonl(0x0a000002) }, { 0 } };
    address.ifra_broadaddr = (struct sockaddr_in) { sizeof(struct sockaddr_in), AF_INET, 0, { htonl(0x0a0000ff) }, { 0 } };
    address.ifra_mask = (struct sockaddr_in) { sizeof(struct sockaddr_in), AF_INET, 0, { htonl(0xffffff00) }, { 0 } };
    long r = sys(SYS_ioctl, s, (long)SIOCAIFADDR, (long)&address, 0, 0, 0);
    check("it takes an address", r >= 0, r);
    check("the link comes up", until(1, 15), 0);
    int room = 4 << 20;
    sys(SYS_setsockopt, s, SOL_SOCKET, SO_RCVBUF, (long)&room, sizeof(room), 0);
    memset(&request, 0, sizeof(request));
    memcpy(request.ifr_name, "en0", 4);
    int index = 0; // en0's number: the first whose name fits
    for (int i = 1; i < 30 && !index; i++) {
        struct if_data64 c = counters(i);
        if (c.ifi_type == 6 && c.ifi_baudrate == 1000000000) index = i;
    }
    check("it says 1 Gbit/s", index != 0, index);
    return index;
}

static void test(void)
{
    const int index = ready();
    if (!index) return;

    int good = 0;
    for (long size = 0; size <= 64 && (good || size < 3); size++) good += echo(size);
    check("echo of 0 to 64 bytes", good == 65, good);
    if (good == 0) return; // the rest would only take long
    good = 0;
    for (long size = 1440; size <= 1472; size++) good += echo(size);
    check("echo up to the longest packet", good == 33, good);
    good = echo(1473) + echo(4000) + echo(9000);
    check("echo in fragments", good == 3, good);

    struct sockaddr_in host = { sizeof(host), AF_INET, htons(7), { htonl(0x0a000001) }, { 0 } };
    check("TCP, 400 KB there and back", tcp(AF_INET, &host, sizeof(host)), 0);
    six();

    struct if_data64 before = counters(index);
    int wrong = 0, count = 0;
    for (int burst = 0; burst < 8; burst++) {
        ask(9000, 300);
        for (int i = 0; i < 300; i++) {
            long n = from(3000);
            if (n < 0) break;
            uint32_t number; memcpy(&number, in, 4);
            int same = n == 1000 && number == (uint32_t)i;
            for (long k = 4; same && k < n; k++) same = in[k] == (unsigned char)(number * 7 + k);
            wrong += !same; count++;
        }
    }
    check("8 bursts of 300 packets in, in order", count == 2400 && wrong == 0, count);
    struct if_data64 after = counters(index);
    // Exactly: "at least" would not notice packets that are counted twice. 1000 bytes with UDP's, IP's and Ethernet's headers are 1042
    check("the interface counted them, each once", after.ifi_ipackets - before.ifi_ipackets == 2400 && after.ifi_ierrors == before.ifi_ierrors,
          (long)(after.ifi_ipackets - before.ifi_ipackets));
    const long bytes = (long)(after.ifi_ibytes - before.ifi_ibytes) - 2400 * 1042;       // macOS gives programs only whole KB (rtsock.c)
    check("and their bytes", bytes > -1024 && bytes < 1024, bytes);
    ask(9000, 2000); // more than the ring holds: the rest is lost
    for (count = 0; from(1000) >= 0;) count++;
    check("a burst that is too long", count >= 500 && count <= 2000 && echo(100), count);

    // Never more on the way than the ring (64, by net.rp1eth.queue) and the kernel's queue take: every single one must come out
    check("48 packets may wait in the ring", queue(0) == 48, queue(0));
    long questions = 0, all = 0;
    arrived(&questions);
    long own = 0, ownBefore = 0;
    const long wire = cable(&ownBefore);
    before = counters(index);
    for (int round = 1; round <= 6 && all == 500 * (round - 1); round++) {
        burst(500);
        all += arrivals(500, &questions);
    }
    const long wired = cable(&own) - wire;      // the question itself is in both numbers
    after = counters(index);
    check("3000 packets out, 500 at a time", all == 3000, all);
    say("net: %d packets on the cable, %d of them the kernel's own\n", wired, own - ownBefore);
    check("the interface counted what was on the cable, each once", wire > 0 && wired > 3000 && after.ifi_opackets - before.ifi_opackets == wired && after.ifi_oerrors == before.ifi_oerrors, (long)(after.ifi_opackets - before.ifi_opackets));

    // As fast as it goes. If the computer is busy, the queue may overflow and macOS drops the rest, as with any UDP. But what the driver took comes out.
    before = counters(index);
    questions = 0;
    burst(3000);
    all = arrivals(3000, &questions);
    after = counters(index);
    const long took = (long)(after.ifi_opackets - before.ifi_opackets);
    say("net: 3000 packets at once: the driver took %d, %d came out\n", took, all);
    check("a long burst: what the driver took came out", all >= 1000 && took >= all && took - all <= questions + 5, took - all);

    // The transmitter stands still between the driver's looks at the PHY. The ring takes 511 packets now and the queue 512; more would be lost.
    check("the whole ring", queue(511) >= 0 && queue(0) == 511, queue(0));
    ask(9004, 1);
    long sent = 0;
    for (int tries = 0; sent < 1000 && tries < 4000; tries++) {
        if (to(9, out, 1400) == 1400) sent++; else wait_for(-1, 5);
    }
    ask(9004, 0);
    wait_for(-1, 4000);
    ask(9003, 0);
    long n = from(5000), value = 0;
    for (long k = 0; k < n && in[k] != ' '; k++) value = value * 10 + in[k] - '0';
    check("a full ring makes the queue wait and go on", value == sent && sent == 1000 && echo(200), value);

    // Far more than the ring takes: the kernel keeps the packets, and what it does not keep it counts for the interface, or tells the sender
    wait_for(-1, 1500);
    arrived(&questions);
    say("net: now more than the ring takes\n");
    ask(9004, 1);
    before = counters(index);
    const long lost = dropped(index);
    long tried = 0;
    for (sent = 0; tried < 6000; tried++) sent += to(9, out, 1400) == 1400;      // so many that a slow computer, too, sends more than comes out: 511 each second
    const int meanwhile = tcp(AF_INET, &host, sizeof(host));                    // has its own place in the kernel's queue, so it goes on
    wait_for(-1, 6000);
    ask(9004, 0);
    questions = 0;
    all = arrivals(sent, &questions);
    after = counters(index);
    const long gone = dropped(index) - lost;
    say("net: too many: %d tried, %d taken, %d came out, %d counted as sent, %d as dropped\n", tried, sent, all, (long)(after.ifi_opackets - before.ifi_opackets), gone);
    check("TCP goes on while the ring is full", meanwhile, 0);
    check("every packet comes out or is counted as dropped", all > 900 && sent == all + gone, sent - all - gone);
    check("and 48 again", queue(48) >= 0 && queue(0) == 48, queue(0));

    // Four programs send at once: the family's own way of counting then goes wrong by 2^32
    before = counters(index);
    for (int i = 0; i < 4; i++) {
        sys(SYS_fork, 0, 0, 0, 0, 0, 0);
        if (sys(SYS_getpid, 0, 0, 0, 0, 0, 0) == 1) continue;
        s = (int)sys(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0, 0, 0);          // its own: one socket lets only one sender in at a time
        for (long k = 0; k < 25000; k++) to(9, out, 64);
        sys(SYS_exit, 0, 0, 0, 0, 0, 0);
    }
    int ended = 0;
    while (sys(SYS_wait4, -1, 0, 0, 0, 0, 0) > 0) ended++;
    questions = 0;
    all = arrivals(100000, &questions);
    after = counters(index);
    say("net: 4 programs at once: %d counted, %d came out\n", (long)(after.ifi_opackets - before.ifi_opackets), all);
    check("four programs send at once, and the count is right", ended == 4 && all >= 1000 && (long)(after.ifi_opackets - before.ifi_opackets) >= all
          && (long)(after.ifi_opackets - before.ifi_opackets) - all <= questions + 5, all);

    // The driver's gate must open now and then, whatever is to be sent
    flood(4, 18);
    int heard = 0;
    long longest = 0, together = 0;
    for (int i = 0; i < 300; i++) {
        const long start = microseconds();
        heard += echo(64);
        const long took = microseconds() - start;
        together += took;
        if (took > longest) longest = took;
    }
    calm(4);
    say("net: 300 answers during the flood: %d us each, %d us the longest\n", together / 300, longest);
    check("answers come in while four programs flood it with small packets", heard == 300, heard);
    long r = limit(1000000);
    flood(1, 1400);
    heard = 0;
    for (int i = 0; i < 5; i++) heard += echo(64);
    const long off = limit(0);
    calm(1);
    check("a limit of its speed, with more to send than that", r >= 0 && off >= 0 && heard == 5, r < 0 ? r : heard);
    flood(4, 18);
    for (int i = 0; i < 30; i++) {
        flags(0);
        wait_for(-1, 10 + i);
        flags(1);
        wait_for(-1, 40);
    }
    const int again = until(1, 20);
    calm(4);
    wait_for(-1, 1000);
    check("down and up 30 times while four programs send", again && echo(700) && echo(1472), again);

    ask(9005, 8);
    check("cable out", until(0, 10), 0);
    check("cable in", until(1, 20) && echo(300), 0);
    ask(9006, 0);
    check("after a bus error it goes on", echo(400) && echo(1472), 0);

    ask(9016, 3);                                           // each third start is not seen, and no interrupt tells of it
    long back = 0, slowest = 0;
    for (int i = 0; i < 60; i++) {
        const long before = microseconds();
        to(7, out, 200);
        back += from(1000) == 200;
        const long took = microseconds() - before;
        slowest = took > slowest ? took : slowest;
    }
    ask(9016, 0);
    check("60 answers, though the GEM misses each third start", back == 60, back);
    check("and soon", slowest < 300000, slowest);
    echo(8);

    int g = (int)sys(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0, 0, 0);
    struct sockaddr_in any = { sizeof(any), AF_INET, htons(7777), { 0 }, { 0 } };
    sys(SYS_bind, g, (long)&any, sizeof(any), 0, 0, 0);
    ask(9007, 0);
    int early = wait_for(g, 700);
    struct ip_mreq group = { { htonl(0xe0010203) }, { htonl(0x0a000002) } };
    r = sys(SYS_setsockopt, g, IPPROTO_IP, IP_ADD_MEMBERSHIP, (long)&group, sizeof(group), 0);
    ask(9007, 0);
    check("a multicast group, only after joining it", !early && r >= 0 && wait_for(g, 2000), r);

    flags(0);
    wait_for(-1, 500);
    flags(1);
    check("down and up again", until(1, 15) && echo(500) && echo(1472), 0);

    ask(9003, 0);
    n = from(2000);
    long k = 0;
    while (k < n && in[k] != ' ') k++;
    for (value = 0, k++; k < n; k++) value = value * 10 + in[k] - '0';
    check("no wrong checksum reached the other end", n > 0 && value == 0, value);
}

/// net.rp1eth.options: set it (value >= 0) or only read it; -1 if that failed
static long options(long value)
{
    int now = -1, wanted = (int)value;
    size_t size = sizeof(now);
    static const char name[] = "net.rp1eth.options";
    long r = sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, (long)&now, (long)&size, value >= 0 ? (long)&wanted : 0, value >= 0 ? sizeof(wanted) : 0);
    return r < 0 ? r : now;
}

/// net.rp1eth.gap, the same way
static long gap(long value)
{
    int now = -1, wanted = (int)value;
    size_t size = sizeof(now);
    static const char name[] = "net.rp1eth.gap";
    long r = sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, (long)&now, (long)&size, value >= 0 ? (long)&wanted : 0, value >= 0 ? sizeof(wanted) : 0);
    return r < 0 ? r : now;
}

/// net.rp1eth.sparing, the same way
static long sparing(long value)
{
    int now = -1, wanted = (int)value;
    size_t size = sizeof(now);
    static const char name[] = "net.rp1eth.sparing";
    long r = sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, (long)&now, (long)&size, value >= 0 ? (long)&wanted : 0, value >= 0 ? sizeof(wanted) : 0);
    return r < 0 ? r : now;
}

/// net.rp1eth.counts, and of it how many milliseconds the driver has kept quiet about sent packets; -1 if it does not say
static char counts[256];
static long quiet(void)
{
    static const char name[] = "net.rp1eth.counts", word[] = "busyms ";
    size_t size = sizeof(counts) - 1;
    if (sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, (long)counts, (long)&size, 0, 0) < 0) return -1;
    counts[size < sizeof(counts) ? size : sizeof(counts) - 1] = 0;
    for (const char *c = counts; *c; c++) {
        int same = 0;
        while (word[same] && c[same] == word[same]) same++;
        if (word[same]) continue;
        long value = 0;
        for (c += same; *c >= '0' && *c <= '9'; c++) value = value * 10 + *c - '0';
        return value;
    }
    return -1;
}

/// The options switched while the system runs, each after the interface goes down and up, and traffic again with each
static void switched(void)
{
    static const int sums[] = { 1, 2, 4, 8, 15, 0 };
    for (unsigned i = 0; i < sizeof(sums) / sizeof(sums[0]); i++) {
        long before = options(sums[i]);
        check("the sysctl takes the options", before >= 0 && options(-1) == sums[i], before);
        say("net: options %d\n", (long)sums[i]);
        flags(0);
        wait_for(-1, 500);
        flags(1);
        int good = until(1, 15);
        for (long size = 0; size <= 64 && good; size += 8) good = echo(size);
        good = good && echo(1472) && echo(4000);
        check("with them: link, echo and fragments", good, sums[i]);
        struct sockaddr_in host = { sizeof(host), AF_INET, htons(7), { htonl(0x0a000001) }, { 0 } };
        check("with them: TCP, 400 KB there and back", good && tcp(AF_INET, &host, sizeof(host)), sums[i]);
    }
    static const int gaps[] = { 0, 20, 100, 200, 50 };
    check("the gap between interrupts is 50 us at first", gap(-1) == 50, gap(-1));
    for (unsigned i = 0; i < sizeof(gaps) / sizeof(gaps[0]); i++) {
        const long before = gap(gaps[i]);
        wait_for(-1, 1500);                                     // the timer takes it over within a second
        check("the sysctl takes the gap, and there is still an answer", before >= 0 && gap(-1) == gaps[i] && echo(1472), gaps[i]);
    }
    static const char name[] = "net.rp1eth.streamgap";          // the boot-arg's bit 32 has it at 200
    int now = -1, bad = 201, longest = 200;
    size_t size = sizeof(now);
    const long refused = sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, 0, 0, (long)&bad, sizeof(bad));
    const long was = sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, (long)&now, (long)&size, (long)&longest, sizeof(longest));
    check("a longer gap for streams: taken, and one out of range refused", refused < 0 && was >= 0 && (now == 0 || now == 200) && tcp(AF_INET, &(struct sockaddr_in) { sizeof(struct sockaddr_in), AF_INET, htons(7), { htonl(0x0a000001) }, { 0 } }, sizeof(struct sockaddr_in)), now);
    sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, 0, 0, (long)&now, sizeof(now));
    const long first = sparing(-1);                             // the boot-arg's bit 16
    for (int i = 0; i < 4; i++) {
        const int wanted = i & 1 ? (int)first : !first;
        const long before = sparing(wanted);
        struct sockaddr_in host = { sizeof(host), AF_INET, htons(7), { htonl(0x0a000001) }, { 0 } };
        const int good = tcp(AF_INET, &host, sizeof(host)) && echo(1472);
        check("sparing or not, switched while it runs: TCP and an answer", before >= 0 && sparing(-1) == wanted && good, wanted);
    }
    check("sparing is yes or no", sparing(2) < 0 && sparing(-1) == first, sparing(-1));
    // Many packets without a pause and without an answer: the driver keeps quiet about them if it may, and never if it may not
    for (int i = 0; i < 2; i++) {
        const int wanted = i == 0 ? !first : (int)first;
        sparing(wanted);
        wait_for(-1, 50);
        const long before = quiet(), end = microseconds() + 10000000;
        while (before >= 0 && microseconds() < end && quiet() - before < 20) for (int n = 0; n < 200; n++) to(9, out, 200);
        const long kept = quiet() - before;
        check("quiet about many packets if it may, and only then", before >= 0 && (wanted ? kept >= 20 : kept == 0) && echo(1472), kept);
    }
    say("net: counts %s\n", counts);
    check("a gap out of range is refused", gap(201) < 0 && gap(-1) == 50, gap(-1));
    check("an option out of range is refused", options(16) < 0 && options(-1) == 0, options(-1));
    ask(9003, 0);
    long n = from(2000), k = 0, value = 0;
    while (k < n && in[k] != ' ') k++;
    for (k++; k < n; k++) value = value * 10 + in[k] - '0';
    check("still no wrong checksum reached the other end", n > 0 && value == 0, value);
}

/// A packet that the other end sends by itself, 300 ms after this one has said its last word: milliseconds until it is here, or -1
static long unasked(void)
{
    const long start = microseconds();
    ask(9020, 300);
    for (int i = 0; i < 150; i++) if (from(20) > 0) return (microseconds() - start) / 1000; // often: the plugin acts only while a processor does something
    return -1;
}

/// RP1, its GEM or the way of the interrupt fails, and comes back
static void broken(void)
{
    say("net: now things fail\n");
    for (int round = 0; round < 2; round++) {
        ask(9018, 9000);
        const int off = until(0, 7);
        if (round) { flags(0); wait_for(-1, 100); flags(1); }
        check(round ? "the same, and the interface goes down and up meanwhile" : "RP1 does not answer: there is no link", off && !active(), off);
        check("it answers again: a link, and packets go through", until(1, 20) && echo(400) && echo(1472), round);
    }
    ask(9021, 9000);
    check("only the PHY does not answer: there is no link", until(0, 7), 0);
    check("it answers again", until(1, 20) && echo(400) && echo(1472), 0);
    ask(9006, 20);
    wait_for(-1, 5000);
    check("after a bus error that comes back 20 times it goes on", echo(400) && echo(1472), 0);

    int heard = 0, soon = 0;
    ask(9019, 1);
    for (int i = 0; i < 5; i++) heard += unasked() >= 0;
    check("a silent Pi hears though each interrupt gets lost", heard == 5, heard);
    ask(9019, 0);
    wait_for(-1, 2500);
    for (int i = 0; i < 10; i++) { const long took = unasked(); soon += took >= 0 && took < 500; }
    check("and at once when they arrive again", soon >= 7, soon); // the timer alone would be so quick for two of ten
    ask(9019, 3);
    for (heard = 0; heard < 30 && echo(100 + heard);) heard++;
    ask(9019, 0);
    check("30 answers, though each third interrupt gets lost", heard == 30, heard);
}

/// Every medium selected once, as System Settings or `ifconfig en0 media ...` do it, with traffic at each. The other end follows, as a switch does
static void media(void)
{
    static const struct { int medium, active; const char *name; } kinds[] = {
        { IFM_ETHER | IFM_100_TX | IFM_FDX, IFM_100_TX | IFM_FDX, "100 full" }, { IFM_ETHER | IFM_10_T | IFM_FDX, IFM_10_T | IFM_FDX, "10 full" },
        { IFM_ETHER | IFM_100_TX | IFM_HDX, IFM_100_TX | IFM_HDX, "100 half" }, { IFM_ETHER | IFM_10_T | IFM_HDX, IFM_10_T | IFM_HDX, "10 half" },
        { IFM_ETHER | IFM_AUTO, IFM_1000_T | IFM_FDX, "automatic" }, { IFM_ETHER | IFM_1000_T | IFM_FDX, IFM_1000_T | IFM_FDX, "1000 full" },
        { IFM_ETHER | IFM_AUTO, IFM_1000_T | IFM_FDX, "automatic again" },
    };
    struct sockaddr_in host = { sizeof(host), AF_INET, htons(7), { htonl(0x0a000001) }, { 0 } };
    struct ifreq automatic = { .ifr_name = "en0" };
    automatic.ifr_media = IFM_ETHER | IFM_AUTO;
    say("net: nothing selected yet\n");
    const int taken = sys(SYS_ioctl, s, (long)SIOCSIFMEDIA, (long)&automatic, 0, 0, 0) >= 0;
    check("\"automatic\" when it is that already: the link stays", taken && !until(0, 4) && echo(300), taken);
    for (unsigned long i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        struct ifreq request = { .ifr_name = "en0" };
        struct ifmediareq now = { .ifm_name = "en0" };
        request.ifr_media = kinds[i].medium;
        say("net: medium %s\n", (long)kinds[i].name);
        check("the medium can be selected", sys(SYS_ioctl, s, (long)SIOCSIFMEDIA, (long)&request, 0, 0, 0) >= 0, (long)i);
        until(0, 5);
        const int up = until(1, 15);
        sys(SYS_ioctl, s, (long)SIOCGIFMEDIA, (long)&now, 0, 0, 0);
        check("the link has its speed and duplex", up && (now.ifm_active & (IFM_TMASK | IFM_FDX | IFM_HDX)) == kinds[i].active, now.ifm_active);
        int good = up;
        for (long size = 0; size <= 64 && good; size += 8) good = echo(size);
        check("with it: echo and fragments", good && echo(1472) && echo(4000), (long)i);
        check("with it: TCP, 400 KB there and back", good && tcp(AF_INET, &host, sizeof(host)), (long)i);
    }
    // An other end without 10 Mbit/s, as a 10-gigabit port: no link with that, and all is well again with "automatic"
    static const struct { int medium, link; const char *name; } few[] = {
        { IFM_ETHER | IFM_1000_T | IFM_FDX, 1, "1000 full, few" }, { IFM_ETHER | IFM_AUTO, 1, "automatic, few" }, { IFM_ETHER | IFM_10_T | IFM_FDX, 0, "10 full, few" },
        { IFM_ETHER | IFM_AUTO, 1, "automatic after that" }, { IFM_ETHER | IFM_100_TX | IFM_FDX, 1, "100 full, few" },
    };
    ask(9008, 1);
    check("the other end knows", echo(8), 0);              // a packet leaves a little after its call; the next one takes the link down
    for (unsigned long i = 0; i < sizeof(few) / sizeof(few[0]); i++) {
        struct ifreq request = { .ifr_name = "en0" };
        request.ifr_media = few[i].medium;
        say("net: medium %s\n", (long)few[i].name);
        check("the medium can be selected", sys(SYS_ioctl, s, (long)SIOCSIFMEDIA, (long)&request, 0, 0, 0) >= 0, (long)i);
        until(0, 5);
        const int up = until(1, few[i].link ? 15 : 8);
        check(few[i].link ? "the link comes up, with echo" : "no link, as the other end does not offer it", few[i].link ? up && echo(300) : !up, up);
    }
}

#ifndef NO_START     // arp.c has its own
void start(void) __asm__("_start");
void start(void)
{
    console = (int)sys(SYS_open, (long)"/dev/console", O_RDWR, 0, 0, 0, 0);
    say("\n*** hello from user space: the network test ***\n");
    test();
    if (!failed) switched();
    if (!failed) broken();
    if (!failed) media();
    say("net: done: %d ok, %d failed\n", (long)passed, (long)failed);
    for (;;) wait_for(-1, 1000000);
}
#endif
