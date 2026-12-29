// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  gem-plugin.cpp: a QEMU plugin that plays RP1's GEM, its PHY, the way of its interrupt, and a host at the other end of the cable.
//
//  In QEMU plain memory stands where RP1 and the PCIe bridge are. The plugin sees each store of 32 bits there as it happens, does what
//  the hardware would do, and puts into memory what a read shall give. Packets go through the rings in the guest's memory, at the
//  addresses that RP1 would use, so the window must be open. The interrupt is set pending at QEMU's GIC.
//
//  The host is 10.0.0.1 and fd00::1. It answers ARP and neighbour solicitations and echoes ICMP, UDP and one TCP connection. UDP ports with a meaning, with a number as text in the packet:
//    9     takes packets and counts them; 9003 tells how many came, and how many of all packets had a wrong checksum
//    9000  sends that many packets of 1000 bytes at once, or of the size that 9017 has set, 4 to 1000
//    9004  1: sends nothing on until the driver looks at the PHY; 0: at once again
//    9005  no link for that many looks at it
//    9006  a bus error, and one more at each of that many starts after it
//    9007  sends one packet to the multicast group 224.1.2.3
//    9008  1: from the next negotiation on the other end offers only 100 and 1000 Mbit/s, full duplex, as a 10-gigabit port does; 0: everything
//    9010  answers to ARP take that many milliseconds from now on
//    9011  the host has a new hardware address, whose last byte is that number. 9012: the same, and it announces it
//    9013  the host is gone: it hears and says nothing more. 9010 to 9013 also as a broadcast: after 9011 the guest may still write to the old address
//    9014  the wire takes that many microseconds of real time for each packet, in each direction; 0: no time, as at the start
//    9015  says how a stream went: see struct Stream
//    9016  each start of that number is not seen, as by a GEM that is just stopping, and nothing tells of it; 0: all are seen
//    9018  the GEM's registers read as all ones for that many milliseconds, and then as after a reset
//    9019  each message of that number for the interrupt is lost on its way, and RP1 waits for its acknowledge; 0: none is lost
//    9020  sends one packet that many milliseconds later, whether the guest says something meanwhile or not
//    9021  the way to the PHY does not get ready for that many milliseconds; the GEM itself works
//  A TCP connection to port 9014 only sends: the guest writes "<window> <ticks>".
//    9009  says how many packets of any kind have come over the cable, this question included, and how many of them were neither UDP nor TCP over IPv4
//
#include <qemu-plugin.h>
#include <glib.h>
#include <algorithm>
#include <pthread.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include "../../../RP1Ethernet/Checksum.hpp"
#include "../../../RP1Ethernet/RP1Chip.hpp"
#include "../../../Tests/Ethernet/GEMMap.hpp"

extern "C" QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

namespace {

using Packet = std::vector<uint8_t>;
/// RP1 and its parts, and the PCIe bridge, in the guest's memory, where qemu-net.py's node says that they are: below the kernel
/// rp1=, table= and bridge= name other places, for macOS with the USB controllers
uint64_t kBase = 0x4200'0000, kMessageTable = kBase + 0x41'0000, kBridge = kBase + 0x42'0000, kGEM = kBase + 0x10'0000, kConfiguration = kBase + 0x10'8000;
constexpr RP1Chip::Window kWindow = { 0x10'0000'0000, 64ull << 30 };    ///< where RP1 sees memory, once the bridge is set so
constexpr uint64_t kLineSet = 0x0800'0200 + 4 * (166 / 32);     // GICD_ISPENDR of QEMU's `virt`
pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;

uint32_t control, status, mask, configuration, lineSettings;
bool line, waits;                                               // waits: RP1 sends no more until the acknowledge
uint32_t receiveAt, transmitAt, dma;
std::map<uint32_t, uint32_t> gem;
std::map<uint32_t, uint16_t> phy, shadow18, shadow1c, extended;
uint32_t pinControl, levels, outputs;
bool held, slow;
uint32_t loseEach, starts, sizeOfEach = 1000;
uint32_t loseMessage, messages, errors;
bool connected();
bool fewSpeeds;                      ///< The other end is one like a 10-gigabit port
uint8_t mine[6] = { 0x02, 0, 0, 0, 0, 1 };      ///< The host's hardware address
bool gone;                                      ///< The host says nothing any more
uint32_t answersAfter;                          ///< Milliseconds that an answer to ARP takes, as over Wi-Fi
std::vector<std::pair<gint64, Packet>> late;    ///< Those answers, with the time in microseconds when each may go. They go with the next packet from the guest: only a processor of the guest may write to its memory
gint64 silentUntil, notReadyUntil;              ///< Microseconds; 0: it is not so
std::vector<std::pair<gint64, Packet>> unasked; ///< To be sent at that time
gint64 nextEvent;                               ///< The first time of all these; 0: none
uint32_t noLinkFor, taken, frames, others, wrongChecksums, dropped, violations;

void complain(const char *what)
{
    if (violations++ < 20) {
        fprintf(stdout, "GEM model: VIOLATION: %s\n", what);
        fflush(stdout);
    }
}

void put(uint64_t address, const void *data, size_t size)
{
    GByteArray *array = g_byte_array_sized_new(guint(size));
    g_byte_array_append(array, static_cast<const guint8 *>(data), guint(size));
    if (qemu_plugin_write_memory_hwaddr(address, array) != QEMU_PLUGIN_HWADDR_OPERATION_OK) {
        complain("a write to memory failed");
    }
    g_byte_array_free(array, TRUE);
}
void put32(uint64_t address, uint32_t value) { put(address, &value, 4); }

Packet get(uint64_t address, size_t size)
{
    GByteArray *array = g_byte_array_new();
    Packet result(size);
    if (qemu_plugin_read_memory_hwaddr(address, array, size) == QEMU_PLUGIN_HWADDR_OPERATION_OK && array->len >= size) {
        memcpy(result.data(), array->data, size);
    } else {
        complain("a read of memory failed");
    }
    g_byte_array_free(array, TRUE);
    return result;
}
uint32_t get32(uint64_t address)
{
    uint32_t value;
    memcpy(&value, get(address, 4).data(), 4);
    return value;
}

/// Through the window, as RP1 sees memory.
uint64_t toMemory(uint64_t bus)
{
    static bool open = false;
    if (!open) {
        open = get32(kBridge + 0x402c) == 0x15 && get32(kBridge + 0x4030) == 0x10 && get32(kBridge + 0x40ac) == 1 &&
               (get32(kBridge + 0x8004) & 6) == 6;
        if (!open) {
            complain("memory is used before the window is open");
        }
    }
    if (bus < kWindow.base + 0x4000'0000 || bus >= kWindow.base + kWindow.size) {
        complain("an address outside of memory");
        return 0x4000'0000;
    }
    return bus - kWindow.base;
}

// MARK: The interrupt

void send()
{
    const bool on = (lineSettings & 1) && get32(kMessageTable + 16 * 6 + 12) == 0 && get32(kMessageTable + 16 * 6 + 8) == 6;
    if (on && !waits) {
        waits = (lineSettings & 8) != 0;
        if (loseMessage != 0 && ++messages % loseMessage == 0) {
            return;
        }
        put32(kLineSet, 1u << 166 % 32);
    }
}

void update()
{
    put32(kGEM + Chip::kInterruptStatus, status);
    const bool now = (status & mask) != 0;
    if (now && !line) {
        send();
    }
    line = now;
}
void raise(uint32_t causes)
{
    status |= causes;
    update();
}

void setLine(uint32_t offset, uint32_t value)
{
    const uint32_t before = lineSettings;
    lineSettings = offset == 0x820 ? lineSettings | value : offset == 0xc20 ? lineSettings & ~value : value;
    const bool acknowledged = (lineSettings & 4) != 0;
    lineSettings &= ~4u;
    put32(kConfiguration + 0x20, lineSettings);
    if (acknowledged || !(lineSettings & 8)) {
        waits = false;
    }
    if (line && (acknowledged || (!(before & 1) && (lineSettings & 1)))) {
        send();
    }
}

/// The GEM is not there any more, or is there again. It has lost all that was written to it.
void setSilent(bool silent)
{
    const Packet registers(0x1000, silent ? 0xff : 0);
    put(kGEM, registers.data(), registers.size());
    if (!silent) {
        put32(kGEM + Chip::kModule, 0x00070109);
        put32(kGEM + Chip::kStatus, 4);
    }
    control = status = mask = configuration = dma = 0;
    line = false;
    gem.clear();
}

gint64 after(uint32_t milliseconds)
{
    const gint64 when = g_get_monotonic_time() + milliseconds * 1000ll;
    nextEvent = nextEvent == 0 || when < nextEvent ? when : nextEvent;
    return when;
}

// MARK: Packets

uint16_t sum(const uint8_t *data, size_t length, uint64_t total = 0)
{
    for (size_t i = 0; i < length; i++) {
        total += i % 2 ? data[i] : data[i] << 8;
    }
    while (total >> 16) {
        total = (total & 0xffff) + (total >> 16);
    }
    return uint16_t(~total);
}

/// The sum over the transport header and data of an unfragmented packet, with the pseudo header: 0 if the checksum in it is right.
uint16_t transportSum(const Packet &p)
{
    const bool four = p[12] == 8;
    const size_t at = four ? 34 : 54, size = four ? (p[16] << 8 | p[17]) - 20 : p[18] << 8 | p[19];
    uint64_t pseudo = p[four ? 23 : 20] + size;
    for (size_t i = four ? 26 : 22; i < at; i += 2) {
        pseudo += p[i] << 8 | p[i + 1];
    }
    return at + size <= p.size() ? sum(&p[at], size, pseudo) : 1;
}

void makeChecksums(Packet &p)
{
    const Checksum::Fields fields = Checksum::find(p.data(), uint32_t(p.size()));
    if (!fields.found()) {
        return;
    }
    if (p[fields.transport] != 0 || p[fields.transport + 1] != 0) {
        complain("the GEM shall make a checksum, and its field is not zero");
    }
    if (fields.ip != 0) {
        p[24] = p[25] = 0;
        const uint16_t s = sum(&p[14], 20);
        p[24] = uint8_t(s >> 8);
        p[25] = uint8_t(s);
    }
    const uint16_t s = transportSum(p);
    p[fields.transport] = uint8_t(s >> 8);
    p[fields.transport + 1] = uint8_t(s);
}

void receive(const Packet &p)
{
    const bool many = p[0] & 1, all = p[0] == 0xff;
    uint8_t own[6];
    const uint32_t low = gem[Chip::kAddressLow], high = gem[Chip::kAddressHigh];
    memcpy(own, &low, 4);
    memcpy(own + 4, &high, 2);
    const uint32_t index = Chip::hash(p.data());
    const bool wanted = all || (configuration & Chip::kPromiscuous) ||
        (many ? (configuration & Chip::kMulticastHash) && (gem[index < 32 ? Chip::kHashLow : Chip::kHashHigh] >> index % 32 & 1) : memcmp(p.data(), own, 6) == 0);
    if (!(control & Chip::kReceiverOn) || !wanted || !connected()) {
        dropped++;
        return;
    }
    const uint64_t ring = uint64_t(gem[Chip::kReceiveRingHigh]) << 32 | gem[Chip::kReceiveRing], at = toMemory(ring) + 16 * receiveAt;
    uint32_t entry[4];
    memcpy(entry, get(at, 16).data(), 16);
    if (entry[0] & Chip::kReceiveFull) {
        dropped++;
        raise(Chip::kNoReceiveBuffer);
        return;
    }
    put(toMemory(uint64_t(entry[2]) << 32 | (entry[0] & ~3u)), p.data(), p.size());
    uint32_t checked = 0;
    if ((configuration & Chip::kCheckReceived) && Checksum::find(p.data(), uint32_t(p.size())).found()) {
        checked = (p[12] == 8 ? p[23] : p[20]) == 17 ? 3 : 2;
    }
    entry[1] = uint32_t(p.size()) | Chip::kReceiveWhole | checked << 22;
    receiveAt = entry[0] & Chip::kReceiveWrap ? 0 : receiveAt + 1;
    entry[0] |= Chip::kReceiveFull;
    put32(at + 4, entry[1]);
    put32(at, entry[0]);
    raise(Chip::kReceived);
}

Packet datagram(const uint8_t *to, const uint8_t *address, uint16_t from, uint16_t port, const uint8_t *data, size_t size)
{
    Packet p(42 + size);
    memcpy(&p[0], to, 6);
    memcpy(&p[6], mine, 6);
    const size_t length = 28 + size, udp = 8 + size;
    const uint8_t header[] = { 8, 0, 0x45, 0, uint8_t(length >> 8), uint8_t(length), 0, 0, 0, 0, 64, 17, 0, 0, 10, 0, 0, 1 };
    memcpy(&p[12], header, sizeof(header));
    memcpy(&p[30], address, 4);
    const uint8_t ports[] = { uint8_t(from >> 8), uint8_t(from), uint8_t(port >> 8), uint8_t(port), uint8_t(udp >> 8), uint8_t(udp), 0, 0 };
    memcpy(&p[34], ports, 8);
    memcpy(p.data() + 42, data, size);
    const uint16_t ip = sum(&p[14], 20);
    p[24] = uint8_t(ip >> 8);
    p[25] = uint8_t(ip);
    const uint16_t s = transportSum(p);
    p[40] = uint8_t(s >> 8);
    p[41] = uint8_t(s);
    return p;
}

void finish(Packet &p)                                          // its transport checksum, whose place is known
{
    const size_t at = p[12] == 8 ? 34 : 54, field = at + (p[p[12] == 8 ? 23 : 20] == 6 ? 16 : 2);
    p[field] = p[field + 1] = 0;
    const uint16_t s = transportSum(p);
    p[field] = uint8_t(s >> 8);
    p[field + 1] = uint8_t(s);
}

/// Turns a packet round: addresses, and the ports of TCP and UDP.
Packet answerTo(const Packet &p)
{
    const bool four = p[12] == 8;
    const size_t size = four ? 4 : 16, source = four ? 26 : 22, at = source + 2 * size;
    const uint8_t protocol = p[four ? 23 : 20];
    Packet answer = p;
    memcpy(&answer[0], &p[6], 6);
    memcpy(&answer[6], mine, 6);
    memcpy(&answer[source], &p[source + size], size);
    memcpy(&answer[source + size], &p[source], size);
    if (protocol == 6 || protocol == 17) {
        memcpy(&answer[at], &p[at + 2], 2);
        memcpy(&answer[at + 2], &p[at], 2);
    }
    return answer;
}

/// A sender with a fixed window, on a wire with room for one packet each way in a tick. It counts in ticks, so it does not matter how slow QEMU is.
/// A receiver's acknowledgements go out behind whatever waits in the ring, and the wait is what this measures.
struct Stream {
    static constexpr uint32_t kSize = 1440;
    Packet head;                        ///< Ethernet, IP and TCP headers of each segment
    uint32_t window = 0, ticks = 0;     ///< In segments, and how long it still runs
    uint32_t first = 0;                 ///< The sequence number of segment 0
    uint32_t next = 0, acknowledged = 0, quiet = 0;     ///< Segments, and ticks without an acknowledgement
    std::vector<uint32_t> at;           ///< The tick in which a segment arrived
    std::vector<uint32_t> waits;        ///< Of each acknowledgement: ticks since the newest segment that it covers
    uint32_t tick = 0, out = 0, idle = 0, again = 0;    ///< Packets of the guest, ticks in which it had none, and times that the window was sent again
} stream;
uint32_t pace;                          ///< Microseconds of a tick; 0: packets take no time
gint64 nextTick;
bool started;                           ///< The transmitter runs

void streamed(const Packet &p)
{
    const size_t header = p[46] >> 4 << 2, size = (p[16] << 8 | p[17]) - 20 - header;
    const auto word = [&](size_t i) { return uint32_t(p[i]) << 24 | p[i + 1] << 16 | p[i + 2] << 8 | p[i + 3]; };
    const uint8_t flags = p[47];
    if (flags & 4) {
        stream.ticks = 0;
        return;
    }
    const auto answer = [&](uint32_t number, uint32_t expected, uint8_t bits, bool opens) {
        Packet a = answerTo(p);
        const uint8_t options[] = { 2, 4, 5, 0xa0, 1, 3, 3, 0 };                // 1440 bytes, and windows may be scaled
        a.resize(54 + (opens ? sizeof(options) : 0));
        if (opens) {
            memcpy(&a[54], options, sizeof(options));
        }
        const uint32_t numbers[] = { number, expected };
        for (int i = 0; i < 8; i++) {
            a[38 + i] = uint8_t(numbers[i / 4] >> (24 - i % 4 * 8));
        }
        a[46] = uint8_t((a.size() - 34) / 4 << 4);
        a[47] = bits;
        a[48] = a[49] = 0xff;
        a[52] = a[53] = 0;
        a[16] = uint8_t((a.size() - 14) >> 8);
        a[17] = uint8_t(a.size() - 14);
        a[24] = a[25] = 0;
        const uint16_t s = sum(&a[14], 20);
        a[24] = uint8_t(s >> 8);
        a[25] = uint8_t(s);
        finish(a);
        return a;
    };
    if (flags & 2) {
        stream = Stream();
        stream.first = 1001;
        receive(answer(1000, word(38) + 1, 0x12, true));
        return;
    }
    if (size != 0) {
        const std::string text(p.begin() + 34 + header, p.begin() + 34 + header + size);
        char *rest;
        stream.window = uint32_t(strtoul(text.c_str(), &rest, 10));
        stream.ticks = uint32_t(strtoul(rest, nullptr, 10));
        stream.head = answer(stream.first, word(38) + uint32_t(size), 0x10, false);
        receive(stream.head);
        return;
    }
    if (flags & 1) {
        receive(answer(stream.first + stream.next * Stream::kSize, word(38) + 1, 0x11, false));
        return;
    }
    const uint32_t covered = (word(42) - stream.first) / Stream::kSize;
    if (stream.ticks != 0 && covered > stream.acknowledged && covered <= stream.next) {
        stream.acknowledged = covered;
        stream.waits.push_back(stream.tick - stream.at[covered - 1]);
        stream.quiet = 0;
    }
}

/// Is there a segment of the stream for this tick?
void pushStream()
{
    if (stream.ticks == 0) {
        return;
    }
    stream.ticks--;
    stream.tick++;
    if (++stream.quiet > 4000) {        // something was lost
        stream.next = stream.acknowledged;
        stream.again++;
        stream.quiet = 0;
    }
    if (stream.next - stream.acknowledged >= stream.window) {
        return;
    }
    Packet p = stream.head;
    p.resize(54 + Stream::kSize, uint8_t(stream.next));
    const uint32_t number = stream.first + stream.next * Stream::kSize, length = uint32_t(p.size()) - 14;
    for (int i = 0; i < 4; i++) {
        p[38 + i] = uint8_t(number >> (24 - 8 * i));
    }
    p[16] = uint8_t(length >> 8);
    p[17] = uint8_t(length);
    p[24] = p[25] = 0;
    const uint16_t s = sum(&p[14], 20);
    p[24] = uint8_t(s >> 8);
    p[25] = uint8_t(s);
    finish(p);
    stream.at.resize(stream.next + 1);
    stream.at[stream.next++] = stream.tick;
    receive(p);
}

/// Echoes what comes on a TCP connection, one at a time, in order. What comes again, as TCP sends the last segment again if the answer is late, is only acknowledged. Nothing gets lost here as long as the driver's ring is not full.
void connection(const Packet &p)
{
    static uint32_t expected, next;
    const bool four = p[12] == 8;
    const size_t ip = four ? 20 : 40, at = 14 + ip, length = four ? p[16] << 8 | p[17] : 40 + (p[18] << 8 | p[19]);
    const size_t header = p[at + 12] >> 4 << 2, size = length - ip - header;
    const uint8_t flags = p[at + 13];
    const uint32_t sequence = uint32_t(p[at + 4]) << 24 | p[at + 5] << 16 | p[at + 6] << 8 | p[at + 7];
    const bool opens = flags & 2, ends = flags & 1, wanted = opens || sequence == expected;
    if (flags & 4) {
        return;
    }
    if (opens) {
        expected = sequence + 1;
        next = 1000;
    } else if (!wanted) {
        if (size == 0 && !ends) {
            return;
        }
    } else {
        expected += uint32_t(size) + ends;
    }
    if (size == 0 && !opens && !ends) {
        return;
    }
    const size_t back = wanted ? size : 0, options = opens ? 4 : 0;
    Packet answer = answerTo(p);
    answer.resize(at + 20 + options + back);
    if (back != 0) {
        memcpy(&answer[at + 20], &p[at + header], back);
    }
    const uint32_t numbers[] = { next, expected };
    for (int i = 0; i < 8; i++) {
        answer[at + 4 + i] = uint8_t(numbers[i / 4] >> (24 - i % 4 * 8));
    }
    answer[at + 12] = uint8_t((20 + options) / 4 << 4);
    answer[at + 13] = uint8_t(0x10 | (opens ? 2 : 0) | (ends && wanted ? 1 : 0));
    answer[at + 14] = answer[at + 15] = 0xff;                   // the window
    answer[at + 18] = answer[at + 19] = 0;
    if (opens) {
        const uint8_t segment[] = { 2, 4, 5, 0xa0 };            // 1440 bytes
        memcpy(&answer[at + 20], segment, 4);
    }
    next += uint32_t(back) + opens + (ends && wanted);
    const size_t total = answer.size() - 14, payload = answer.size() - 54;
    if (four) {
        answer[16] = uint8_t(total >> 8);
        answer[17] = uint8_t(total);
        answer[24] = answer[25] = 0;
        const uint16_t s = sum(&answer[14], 20);
        answer[24] = uint8_t(s >> 8);
        answer[25] = uint8_t(s);
    } else {
        answer[18] = uint8_t(payload >> 8);
        answer[19] = uint8_t(payload);
    }
    finish(answer);
    receive(answer);
}

/// IPv6: neighbour solicitations for fd00::1, and echoes.
void hostSix(const Packet &p)
{
    static const uint8_t address[16] = { 0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    if (p.size() < 62) {
        return;
    }
    if (p[20] == 58 && p[54] == 135 && p.size() >= 78 && memcmp(&p[62], address, 16) == 0 && p[22] != 0) {
        Packet answer = answerTo(p);
        answer.resize(86);
        memcpy(&answer[22], address, 16);
        answer[18] = 0;
        answer[19] = 32;
        answer[21] = 255;
        const uint8_t start[] = { 136, 0, 0, 0, 0x60, 0, 0, 0 };
        memcpy(&answer[54], start, 8);
        memcpy(&answer[62], address, 16);
        answer[78] = 2;
        answer[79] = 1;
        memcpy(&answer[80], mine, 6);
        finish(answer);
        receive(answer);
        return;
    }
    if (memcmp(&p[38], address, 16) != 0 || (p[20] != 6 && p[20] != 17)) {
        return;
    }
    if (transportSum(p) != 0) {
        wrongChecksums++;
    } else if (p[20] == 6) {
        connection(p);
    } else {
        receive(answerTo(p));
    }
}

/// The host at the other end gets a packet.
void host(const Packet &p)
{
    if (p.size() < 34 || p.size() > 1514) {
        if (p.size() > 1514) {
            complain("a packet that is too long for the cable");
        }
        return;
    }
    const uint8_t myAddress[] = { 10, 0, 0, 1 };
    if (p[12] == 8 && p[13] == 6 && p[21] == 1 && memcmp(&p[38], myAddress, 4) == 0) {
        Packet answer(p.begin(), p.begin() + 42);
        answer.resize(60);
        memcpy(&answer[0], &p[6], 6);
        memcpy(&answer[6], mine, 6);
        answer[21] = 2;
        memcpy(&answer[32], &p[22], 10);
        memcpy(&answer[22], mine, 6);
        memcpy(&answer[28], myAddress, 4);
        if (answersAfter != 0) {
            late.push_back({ g_get_monotonic_time() + answersAfter * 1000, answer });
        } else {
            receive(answer);
        }
        return;
    }
    if (p[12] == 0x86 && p[13] == 0xdd) {
        hostSix(p);
        return;
    }
    const uint8_t everybody[] = { 10, 0, 0, 255 };
    const bool order = p[0] == 0xff && p.size() >= 42 && memcmp(&p[30], everybody, 4) == 0 && p[36] == 9010 >> 8 && p[37] >= (9010 & 0xff) && p[37] <= (9013 & 0xff);
    if (p[12] != 8 || p[13] != 0 || (!order && memcmp(&p[30], myAddress, 4) != 0)) {
        return;
    }
    const bool fragment = (p[20] & 0x3f) != 0 || p[21] != 0, first = (p[20] & 0x1f) == 0 && p[21] == 0;
    const uint8_t protocol = p[23];
    if (sum(&p[14], 20) != 0 || (!fragment && (protocol == 17 || protocol == 6) && transportSum(p) != 0)) {
        wrongChecksums++;
        return;
    }
    if (protocol == 6) {
        (p[36] << 8 | p[37]) == 9014 ? streamed(p) : connection(p);
        return;
    }
    const uint16_t from = uint16_t(p[34] << 8 | p[35]), port = uint16_t(p[36] << 8 | p[37]);
    const uint32_t size = protocol == 17 && first ? (p[38] << 8 | p[39]) - 8 : 0;
    const auto number = [&] { return uint32_t(strtoul(std::string(p.begin() + 42, p.begin() + 42 + size).c_str(), nullptr, 10)); };
    const auto tell = [&](const char *text) { receive(datagram(&p[6], &p[26], port, from, reinterpret_cast<const uint8_t *>(text), strlen(text))); };
    if (protocol == 17 && first && !fragment && port != 7) {
        char text[64];
        switch (port) {
        case 9: taken++; return;
        case 9000: {
            uint8_t data[1000];
            for (uint32_t i = 0, count = number(); i < count; i++) {
                for (uint32_t k = 0; k < sizeof(data); k++) {
                    data[k] = uint8_t(i * 7 + k);
                }
                memcpy(data, &i, 4);
                receive(datagram(&p[6], &p[26], port, from, data, sizeOfEach));
            }
            return;
        }
        case 9003: snprintf(text, sizeof(text), "%u %u", taken, wrongChecksums); taken = 0; tell(text); return;
        case 9009: snprintf(text, sizeof(text), "%u %u", frames, others); tell(text); return;
        case 9014: pace = number(); nextTick = g_get_monotonic_time() + pace; started = pace != 0; return;
        case 9015: {
            std::vector<uint32_t> &w = stream.waits;
            std::sort(w.begin(), w.end());
            snprintf(text, sizeof(text), "%u %u %u %u %u %u %u", stream.tick, stream.acknowledged, stream.out, stream.idle, stream.again,
                     w.empty() ? 0 : w[w.size() / 2], w.empty() ? 0 : w.back());
            tell(text);
            return;
        }
        case 9004: slow = number() != 0; return;
        case 9017: { const uint32_t n = number(); sizeOfEach = n < 4 ? 4 : n > 1000 ? 1000 : n; return; }
        case 9016: loseEach = number(); starts = 0; return;
        case 9005: noLinkFor = number(); return;
        case 9006: errors = number(); raise(Chip::kBusError); return;
        case 9018: setSilent(true); silentUntil = after(number()); return;
        case 9019: loseMessage = number(); messages = 0; return;
        case 9020: unasked.push_back({ after(number()), datagram(&p[6], &p[26], port, from, reinterpret_cast<const uint8_t *>("unasked"), 7) }); return;
        case 9021: put32(kGEM + Chip::kStatus, 0); notReadyUntil = after(number()); return;
        case 9008: fewSpeeds = number() != 0; return;
        case 9010: answersAfter = number(); return;
        case 9011: mine[5] = uint8_t(number()); return;
        case 9012: {
            mine[5] = uint8_t(number());
            Packet all(60);
            memset(&all[0], 0xff, 6);
            memcpy(&all[6], mine, 6);
            const uint8_t question[] = { 8, 6, 0, 1, 8, 0, 6, 4, 0, 1 };
            memcpy(&all[12], question, sizeof(question));
            memcpy(&all[22], mine, 6);
            memcpy(&all[28], myAddress, 4);
            memcpy(&all[38], myAddress, 4);
            receive(all);
            return;
        }
        case 9013: gone = true; return;
        case 9007: {
            const uint8_t group[] = { 0x01, 0x00, 0x5e, 0x01, 0x02, 0x03 }, address[] = { 224, 1, 2, 3 };
            receive(datagram(group, address, port, 7777, reinterpret_cast<const uint8_t *>("group"), 5));
            return;
        }
        default: return;
        }
    }
    Packet echo = answerTo(p);                                  // swapping the ends changes no checksum
    if (fragment && !first) {
        memcpy(&echo[34], &p[34], 4);                           // data there, and no ports
    }
    if (protocol == 1 && first) {
        echo[34] = 0;
        const uint32_t s = (p[36] << 8 | p[37]) + 0x0800;
        echo[36] = uint8_t((s + (s >> 16)) >> 8);
        echo[37] = uint8_t(s + (s >> 16));
    }
    receive(echo);
}

bool transmitOne();
/// Called at each store of the kernel's: only a processor of the guest may write to its memory
void passTime()
{
    for (int most = 64; pace != 0 && most > 0 && g_get_monotonic_time() >= nextTick; most--) {
        nextTick += pace;
        const bool counts = stream.ticks != 0, went = started && transmitOne();
        started = started && went;
        stream.out += counts && went;
        stream.idle += counts && !went;
        pushStream();
    }
}

/// What was ordered for a time that has come
void passEvents()
{
    const gint64 now = g_get_monotonic_time();
    const auto over = [now](gint64 &when) { return when != 0 && now >= when && (when = 0, true); };
    if (over(silentUntil)) {
        setSilent(false);
    }
    if (over(notReadyUntil)) {
        put32(kGEM + Chip::kStatus, 4);
    }
    nextEvent = 0;
    for (gint64 when : { silentUntil, notReadyUntil }) {
        nextEvent = when != 0 && (nextEvent == 0 || when < nextEvent) ? when : nextEvent;
    }
    std::vector<std::pair<gint64, Packet>> later;
    for (const auto &[when, packet] : std::exchange(unasked, {})) {
        if (now >= when) {
            receive(packet);
        } else {
            later.push_back({ when, packet });
            nextEvent = nextEvent == 0 || when < nextEvent ? when : nextEvent;
        }
    }
    unasked = later;
}

void transmit()
{
    while (transmitOne()) { }
}

/// False: there was none
bool transmitOne()
{
    if (control & Chip::kTransmitterOn) {
        const uint64_t ring = uint64_t(gem[Chip::kTransmitRingHigh]) << 32 | gem[Chip::kTransmitRing], at = toMemory(ring) + 16 * transmitAt;
        uint32_t entry[4];
        memcpy(entry, get(at, 16).data(), 16);
        if (entry[1] & Chip::kTransmitDone) {
            raise(Chip::kTransmitterIdle);
            return false;
        }
        Packet p = get(toMemory(uint64_t(entry[2]) << 32 | entry[0]), entry[1] & 0x3fff);
        if (dma & Chip::kMakeChecksums) {
            makeChecksums(p);
        }
        put32(at + 4, entry[1] | Chip::kTransmitDone);
        transmitAt = entry[1] & Chip::kTransmitWrap ? 0 : transmitAt + 1;
        raise(Chip::kTransmitted);
        frames++;
        others += p.size() < 24 || p[12] != 8 || p[13] != 0 || (p[23] != 6 && p[23] != 17);
        while (!late.empty() && late.front().first <= g_get_monotonic_time()) {
            const Packet answer = late.front().second;
            late.erase(late.begin());
            receive(answer);
        }
        if (connected() && !gone && p.size() >= 6 && ((p[0] & 1) || memcmp(p.data(), mine, 6) == 0)) {
            host(p);
        }
        return true;
    }
    return false;
}

// MARK: The PHY

void resetPHY()
{
    phy = { { 0, 0x1140 }, { 1, 0x7949 }, { 2, 0x600d }, { 3, 0x84a2 }, { 4, 0x01e1 }, { 0x19, 0x8703 } };
    shadow18 = { { 7, 0x7067 } };
    shadow1c = { { 3, 0x0040 } };
    extended = { { 60, 6 }, { 61, 6 } };
}

void setPin()
{
    const bool shared = (pinControl & 31) == 5 && (outputs & 16), own = (pinControl & 31) == 31 && pinControl >> 14 == 3;
    const bool low = shared ? !(levels & 16) : own && (pinControl >> 12 & 3) == 2;
    if (held && !low) {
        resetPHY();
    }
    held = low;
}

/// There is a link, and the GEM is set to its speed and duplex: else nothing comes through, in either direction
bool connected()
{
    const int kind = phy[0x19] >> 8 & 7;
    const uint32_t speed = kind == 7 ? Chip::kGigabit : kind == 5 || kind == 3 ? Chip::k100Megabits : 0;
    const uint32_t duplex = kind == 7 || kind == 5 || kind == 2 ? Chip::kFullDuplex : 0;
    const uint32_t set = configuration & (Chip::kGigabit | Chip::k100Megabits | Chip::kFullDuplex);         // with kGigabit the other speed bit says nothing
    return noLinkFor == 0 && kind != 0 && (set & Chip::kGigabit ? set & ~Chip::k100Megabits : set) == (speed | duplex);
}

/// What the PHY makes of our offers and the other end's: register 0x19, and what the other end offers in 5, 6 and 10. No common speed: no link
uint16_t agreed()
{
    phy[5] = fewSpeeds ? 0xcd01 : 0xcde1;
    phy[6] = 0x000f;
    phy[10] = fewSpeeds ? 0x7800 : 0x7c00;
    const uint16_t base = phy[4] & phy[5], pause = base & 0x0400 ? 3 : 0;          // both offer the symmetric pause (802.3, table 28B-3)
    const int kind = phy[9] & 0x200 ? 7 : base & 0x100 ? 5 : base & 0x80 ? 3 : base & 0x40 ? 2 : base & 0x20 ? 1 : 0;
    return uint16_t(0x8000 | kind << 8 | (kind == 7 || kind == 5 || kind == 2 ? pause : 0));
}

void manage(uint32_t value)
{
    const uint32_t which = value >> 18 & 31, operation = value >> 28 & 3;
    const uint16_t data = uint16_t(value);
    static uint16_t extendedAt;
    if (slow) {
        transmit();
    }
    uint16_t answer = phy[which];
    if (held) {
        answer = 0xffff;
    } else if (operation == 1) {
        if (which == 0x18 && (data & 0x8000)) {
            shadow18[data & 7] = data & 0x7ff8;
        } else if (which == 0x1c && (data & 0x8000)) {
            shadow1c[data >> 10 & 31] = data & 0x3ff;
        } else if (which == 0x0e) {
            (phy[0x0d] >> 14 ? extended[extendedAt] : extendedAt) = data;
        }
        phy[which] = data;
        if (which == 0 && (data & 1 << 9)) {        // it negotiates: for a few looks there is no link
            phy[0x19] = agreed();
            noLinkFor = 3;
        }
        return;
    } else if (which == 0x18) {
        answer = shadow18[phy[0x18] >> 12 & 7] | 7;
    } else if (which == 0x1c) {
        answer = uint16_t((phy[0x1c] & 0x7c00) | shadow1c[phy[0x1c] >> 10 & 31]);
    } else if (which == 0x0e) {
        answer = extended[extendedAt];
    } else if (which == 1 || which == 0x19) {
        const bool delays = (shadow18[7] & 0x100) && (shadow1c[3] & 0x200);
        noLinkFor -= noLinkFor != 0;
        answer = uint16_t(phy[which] | (noLinkFor == 0 && delays && (phy[0] & 0x1000) && (phy[0x19] & 0x700) ? 4 : 0));
    }
    put32(kGEM + Chip::kManagement, (value & 0xffff0000) | answer);
}

// MARK: Stores

void stored(uint64_t address, uint32_t value)
{
    const uint32_t offset = uint32_t(address - kBase);
    if (address >= kGEM && address < kGEM + 0x1000) {
        const uint32_t which = uint32_t(address - kGEM);
        if (silentUntil != 0) {
            put32(address, ~0u);
            return;
        }
        switch (which) {
        case Chip::kInterruptStatus: status &= ~value; update(); return;
        case Chip::kTransmitStatus: case Chip::kReceiveStatus: put32(address, 0); return;      // ones clear, and what is sent has gone out by the time that anybody looks
        case Chip::kInterruptEnable: mask |= value; update(); return;
        case Chip::kInterruptDisable: mask &= ~value; update(); return;
        case Chip::kConfiguration: configuration = value; return;
        case Chip::kDMA: dma = value; return;
        case Chip::kManagement: manage(value); return;
        case Chip::kControl: {
            const bool begins = (value & Chip::kReceiverOn) && !(control & Chip::kReceiverOn);
            if (begins) {
                receiveAt = 0;
            }
            if ((value & Chip::kTransmitterOn) && !(control & Chip::kTransmitterOn)) {
                transmitAt = 0;
            }
            control = value & ~(Chip::kStartTransmitter | Chip::kClearCounters | 1u << 10);
            put32(address, control);
            if (begins && errors != 0) {
                errors--;
                raise(Chip::kBusError);
            }
            if ((value & Chip::kStartTransmitter) && loseEach != 0 && ++starts % loseEach == 0) {
                return;
            }
            if ((value & Chip::kStartTransmitter) && pace != 0) {
                started = true;
            } else if ((value & Chip::kStartTransmitter) && !slow) {
                transmit();
            }
            return;
        }
        default: gem[which] = value; return;
        }
    }
    switch (offset) {
    case 0x10'8020: case 0x10'8820: case 0x10'8c20: setLine(offset & 0xfff, value); return;
    case 0xd'4024: pinControl = value; setPin(); return;
    case 0xe'6000: levels |= value; setPin(); return;
    case 0xe'7000: levels &= ~value; setPin(); return;
    case 0xe'6004: outputs |= value; setPin(); return;
    case 0xe'7004: outputs &= ~value; setPin(); return;
    default: return;
    }
}

void onStore(unsigned, qemu_plugin_meminfo_t info, uint64_t vaddr, void *)
{
    struct qemu_plugin_hwaddr *where = qemu_plugin_get_hwaddr(info, vaddr);
    const uint64_t address = where != nullptr ? qemu_plugin_hwaddr_phys_addr(where) : 0;
    if (__atomic_load_n(&pace, __ATOMIC_RELAXED) != 0 && g_get_monotonic_time() >= __atomic_load_n(&nextTick, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&gLock);
        passTime();
        pthread_mutex_unlock(&gLock);
    }
    if (__atomic_load_n(&nextEvent, __ATOMIC_RELAXED) != 0 && g_get_monotonic_time() >= __atomic_load_n(&nextEvent, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&gLock);
        passEvents();
        pthread_mutex_unlock(&gLock);
    }
    if (address >= kBase && address < kBase + 0x40'0000) {
        pthread_mutex_lock(&gLock);
        stored(address, qemu_plugin_mem_get_value(info).data.u32);
        pthread_mutex_unlock(&gLock);
    }
}

void onTranslation(struct qemu_plugin_tb *block, void *)
{
    for (size_t i = 0; i < qemu_plugin_tb_n_insns(block); i++) {
        struct qemu_plugin_insn *instruction = qemu_plugin_tb_get_insn(block, i);
        uint32_t code = 0;
        qemu_plugin_insn_data(instruction, &code, 4);
        const bool store = (code & 0xffc00000) == 0xb9000000 || (code & 0xffe00000) == 0xb8000000 || (code & 0xffe00c00) == 0xb8200800;
        if (store && qemu_plugin_insn_vaddr(instruction) >> 63) {       // str w: at a fixed offset, with an update, at a register's
            qemu_plugin_register_vcpu_mem_cb(instruction, onStore, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_W, nullptr);
        }
    }
}

} // namespace

extern "C" QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *, int count, char **arguments)
{
    for (int i = 0; i < count; i++) {
        const char *value = strchr(arguments[i], '=');
        uint64_t *place = strncmp(arguments[i], "rp1=", 4) == 0 ? &kBase : strncmp(arguments[i], "table=", 6) == 0 ? &kMessageTable : strncmp(arguments[i], "bridge=", 7) == 0 ? &kBridge : nullptr;
        if (value == nullptr || place == nullptr) {
            return 1;
        }
        *place = strtoull(value + 1, nullptr, 0);
    }
    kGEM = kBase + 0x10'0000;
    kConfiguration = kBase + 0x10'8000;
    resetPHY();
    qemu_plugin_register_vcpu_tb_trans_cb(id, onTranslation, nullptr);
    return 0;
}
