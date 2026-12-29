// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// arp.c: pid 1 of arp-test.py: a stream both ways for some minutes, with the kernel's ARP counters every ten seconds; then the other end gets a new hardware
// address, once with and once without a word, and in the end it is gone. The rest is init.c's. Boot arguments: arpbase=<seconds> sets
// arp_llreach_base, arphold=<packets> arp_maxhold, arpstream=<seconds> how long the stream is, arpmoves=<number> lets
// the other end get so many new addresses with a word first (by hand, no script uses it), arpearly=1 sends in the kernel's first second.
#define NO_START
#include "init.c"
#include <net/if_arp.h>

static long seconds(void) { return microseconds() / 1000000; }
static struct arpstat arp(void)
{
    static const char name[] = "net.link.ether.inet.stats";
    struct arpstat now;
    size_t size = sizeof(now);
    memset(&now, 0, sizeof(now));
    sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, (long)&now, (long)&size, 0, 0);
    return now;
}
/// The number behind `key` in the boot arguments, or `otherwise`
static long argument(const char *key, long otherwise)
{
    static const char arguments[] = "kern.bootargs";
    static char text[1024];
    size_t size = sizeof(text) - 1;
    memset(text, 0, sizeof(text));
    sys(SYS_sysctlbyname, (long)arguments, sizeof(arguments) - 1, (long)text, (long)&size, 0, 0);
    for (char *p = text; *p; p++) {
        size_t n = 0;
        while (key[n] && p[n] == key[n]) n++;
        if (key[n]) continue;
        long number = 0;
        for (p += n; *p >= '0' && *p <= '9'; p++) number = number * 10 + *p - '0';
        return number;
    }
    return otherwise;
}
/// The kernel's setting net.link.ether.inet.<...>, set first if the boot arguments have `key`
static long setting(const char *name, const char *key)
{
    size_t size, length = 0;
    int now = -1;
    while (name[length]) length++;
    const int wanted = (int)argument(key, -1);
    if (wanted >= 0) {
        const long r = sys(SYS_sysctlbyname, (long)name, (long)length, 0, 0, (long)&wanted, sizeof(wanted));
        check(name, r >= 0, wanted);
    }
    size = sizeof(now);
    sys(SYS_sysctlbyname, (long)name, (long)length, (long)&now, (long)&size, 0, 0);
    return now;
}

static int all;     ///< A socket for broadcasts: they need no ARP, and the model answers late only when a packet comes by
static long sent, back, refused, reason;
/// ask() as a broadcast: the other end hears it also while the kernel still has its old hardware address
static void order(int port, long number)
{
    const struct sockaddr_in everybody = { sizeof(everybody), AF_INET, htons(port), { 0xff00000a }, { 0 } };
    char text[24]; int n = 0, k = 0; char digits[24];
    do digits[k++] = (char)('0' + number % 10); while ((number /= 10) != 0);
    while (k) text[n++] = digits[--k];
    sys(SYS_sendto, all, (long)text, n, 0, (long)&everybody, sizeof(everybody));
}
/// A millisecond or a little more of the stream: 8 packets to the other end, which sends each back
static void go(void)
{
    static const struct sockaddr_in everybody = { sizeof(everybody), AF_INET, 0x0900, { 0xff00000a }, { 0 } };     // 10.0.0.255, port 9
    for (int i = 0; i < 8; i++) {
        const long r = to(7, out, 200);
        if (r == 200) sent++; else { refused++; reason = r; }
    }
    sys(SYS_sendto, all, (long)out, 10, 0, (long)&everybody, sizeof(everybody));
    wait_for(-1, 1);
    while (sys(SYS_recvfrom, s, (long)in, sizeof(in), MSG_DONTWAIT, 0, 0) > 0) back++;
}
static int index;
/// When the kernel's entry for the other end runs out, in seconds since the start; 0: never, so that it takes no other address. -1: there is no entry
static long end(void)
{
    static char list[8192];
    int name[] = { CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_LLINFO };
    size_t size = sizeof(list);
    if (sys(SYS_sysctl, (long)name, 6, (long)list, (long)&size, 0, 0) < 0) return -1;
    for (size_t at = 0; at + sizeof(struct rt_msghdr) < size && ((struct rt_msghdr *)&list[at])->rtm_msglen; at += ((struct rt_msghdr *)&list[at])->rtm_msglen) {
        const struct rt_msghdr *entry = (struct rt_msghdr *)&list[at];
        if (((const struct sockaddr_in *)(entry + 1))->sin_addr.s_addr == 0x0100000a) return entry->rtm_rmx.rmx_expire;
    }
    return -1;
}
/// What the kernel and the driver have counted: says on which way packets stopped, if none come back
static void state(const char *when)
{
    static const char name[] = "net.rp1eth.counts";
    static char text[256];
    size_t size = sizeof(text) - 1;
    const struct arpstat now = arp();
    const struct if_data64 seen = counters(index);
    memset(text, 0, sizeof(text));
    sys(SYS_sysctlbyname, (long)name, sizeof(name) - 1, (long)text, (long)&size, 0, 0);
    say("arp: state %s: sent %d back %d refused %d", when, sent, back, refused);
    say("; asked %d to one %d heard %d", (long)now.txrequests, (long)now.txurequests, (long)now.received);
    say(" dropped %d held %d timeouts %d", (long)now.dropped, (long)now.held, (long)now.timeouts);
    say("; the entry's end %d", end());
    say("; en0 in %d out %d lost %d\n", (long)seen.ifi_ipackets, (long)seen.ifi_opackets, dropped(index));
    say("arp: state %s: %s\n", when, text);
}
/// Until packets come back again: the milliseconds, or -1 if that takes longer
static long again(long most)
{
    const long start = microseconds();
    for (int i = 0; i < 20; i++) go();      // what was under way
    for (const long before = back; back == before;) {
        if (microseconds() - start > most * 1000000) return -1;
        go();
    }
    return (microseconds() - start) / 1000;
}

void start(void) __asm__("_start");
void start(void)
{
    console = (int)sys(SYS_open, (long)"/dev/console", O_RDWR, 0, 0, 0, 0);
    say("\n*** hello from user space: the ARP test ***\n");
    const long aging = setting("net.link.ether.inet.arp_llreach_base", "arpbase="), hold = setting("net.link.ether.inet.maxhold", "arphold=");
    const long length = argument("arpstream=", 420), moves = argument("arpmoves=", 0);
    // In its first half second the kernel's network clock says 0 (net_update_uptime_with_time() rounds), and arp_lookup_ip() then sets that as the entry's end, which means
    // "never": an entry made so early takes no new address and never ages. A fast computer brings this program here in 0.6 s. A Pi needs far longer.
    // arpearly=1 does not wait.
    while (!argument("arpearly=", 0) && microseconds() < 2000000) wait_for(-1, 50);
    if ((index = ready())) {
        int yes = 1;
        all = (int)sys(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0, 0, 0);
        sys(SYS_setsockopt, all, SOL_SOCKET, SO_BROADCAST, (long)&yes, sizeof(yes), 0);
        const long asked = microseconds();
        check("echo", echo(200), 0);
        say("arp: the first question %d ms after the start, the entry's end %d\n", asked / 1000, end());
        order(9010, 20);        // the stream is slow here, some 2000 packets a second: so long that more than 16 of them come in that time, as in a fast one on the Pi
        say("arp: base %d, holds %d\n", aging, hold);
        const struct arpstat first = arp();
        const long begin = seconds();
        for (long t = 10; t <= length; t += 10) {
            const struct arpstat before = arp();
            const long s0 = sent, b0 = back;
            while (seconds() - begin < t) go();
            const struct arpstat now = arp();
            say("arp: %d s: sent %d back %d dropped %d questions %d", t, sent - s0, back - b0, (long)(now.dropped - before.dropped), (long)(now.txrequests - before.txrequests));
            say(" to one %d\n", (long)(now.txurequests - before.txurequests));
        }
        const struct arpstat last = arp();
        say("arp: stream: sent %d back %d refused %d dropped %d questions %d\n", sent, back, refused, (long)(last.dropped - first.dropped), (long)(last.txrequests - first.txrequests));
        long taken = 0, longest = 0;
        for (; taken < moves; taken++) {
            order(9012, 100 + taken % 100);
            const long ms = again(5);
            if (ms < 0) { state("no answer after a move"); wait_for(-1, 1000); state("a second later"); break; }
            longest = ms > longest ? ms : longest;
        }
        if (moves) say("arp: moves: %d of %d taken, the longest %d ms\n", taken, moves, longest);
        state("before");
        order(9012, 2);
        const long told = again(200);
        say("arp: moved with a word: %d ms\n", told);
        if (told < 0) state("without an answer");
        order(9011, 3);
        const long silent = again(200);
        say("arp: moved without a word: %d ms\n", silent);
        if (silent < 0) { order(9012, 4); say("arp: then with a word: %d ms\n", again(200)); }
        order(9013, 0);
        const long start = microseconds();
        refused = 0;
        while (refused == 0 && microseconds() - start < 200000000) go();
        state("at the end");
        say("arp: gone: %d ms, error %d\n", refused ? (microseconds() - start) / 1000 : -1, refused ? reason : 0);
    }
    say("net: done: %d ok, %d failed\n", (long)passed, (long)failed);
    for (;;) wait_for(-1, 1000000);
}
