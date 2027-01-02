// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

// The Cadence GEM in RP1: its registers, its two rings, its management port.
// Documents/RP1Ethernet.md, "Sources", says where each number and each order comes from.

#ifndef RP1ETHERNET_GEM_HPP
#define RP1ETHERNET_GEM_HPP

#include "PHY.hpp"
#include <stddef.h>
#include <stdint.h>

namespace GEM {

constexpr bool isStationAddress(const uint8_t (&address)[6])
{
    return !(address[0] & 1) && (address[0] | address[1] | address[2] | address[3] | address[4] | address[5]);
}

enum : uint32_t { kModule = 0x0fc, kDesign6 = 0x294 };

enum class Checked : uint32_t { nothing, ip, tcp, udp };        // in the order of the descriptor's two bits

struct Options { bool checkReceived = false, makeChecksums = false, cachedBuffers = false; };

struct Area { uint8_t *bytes = nullptr; uint64_t bus = 0; };

struct Report {
    uint32_t received = 0, receivedBytes = 0, receiveErrors = 0, noMemory = 0, noBuffer = 0, overruns = 0, sent = 0, sendErrors = 0;
    uint32_t fatal = 0;
    bool gone = false;
};

// Does a stream come in? Asked after each pass, with what that one found. Only a nearly full wire counts: whoever asks for one block after the other, or for many
// short answers, would wait longer for each with a longer gap. And not too many packets, as the smallest ones at full speed fill the receive ring in a third of a
// millisecond. That is a mean, and no help against a single burst; but once the ring was full there is no stream for a second.
class Stream {
public:
    static constexpr uint32_t kWindow = 10'000;                 // microseconds
    static constexpr uint32_t kBegins = 1'100'000, kEnds = 900'000, kMostPackets = 4'000;   // bytes and packets in that time; 1000 Mbit/s bring 1,230,000 and 810
    static constexpr uint32_t kRest = 1'000'000;                // microseconds without a stream after the ring was full

    // The time in microseconds since the last answer that counted, if this one does; 0: too early to tell. `lost`: packets for which the ring had no room
    uint32_t look(uint64_t now, uint32_t packets, uint32_t bytes, uint32_t lost = 0)
    {
        m_packets += packets;
        m_bytes += bytes;
        const uint64_t passed = now - m_since;
        if (lost)
            m_restsUntil = now + kRest;
        if (passed < kWindow && !(lost && m_runs))
            return 0;
        m_runs = now >= m_restsUntil && m_bytes * kWindow / passed >= (m_runs ? kEnds : kBegins) && m_packets * kWindow / passed <= kMostPackets;
        m_since = now;
        m_packets = m_bytes = 0;
        return passed < 1'000'000 ? uint32_t(passed) : 1'000'000;
    }
    bool runs() const { return m_runs; }

private:
    uint64_t m_since = 0, m_packets = 0, m_bytes = 0, m_restsUntil = 0;
    bool m_runs = false;
};

namespace Detail {

enum : uint32_t {
    kControl = 0x000, kConfiguration = 0x004, kStatus = 0x008, kMemory = 0x010, kSendStatus = 0x014, kReceiveRing = 0x018, kSendRing = 0x01c,
    kReceiveStatus = 0x020, kEvents = 0x024, kEnable = 0x028, kDisable = 0x02c, kManagement = 0x034, kPipeline = 0x054, kModeration = 0x05c,
    kHashLow = 0x080, kHashHigh = 0x084, kAddressLow = 0x088, kAddressHigh = 0x08c, kTypeMatch = 0x0a8,
    kNoBuffer = 0x1a0, kOverruns = 0x1a4, kBadIP = 0x1a8, kBadTCP = 0x1ac, kBadUDP = 0x1b0, kDesign1 = 0x280,
    kQueueEvents = 0x400, kQueueSendRing = 0x440, kQueueReceiveRing = 0x480, kSendRingHigh = 0x4c8, kReceiveRingHigh = 0x4d4,
    kQueueReceiveRing8 = 0x5c0, kQueueDisable = 0x620
};
enum : uint32_t { kReceiveOn = 1u << 2, kSendOn = 1u << 3, kManagementOn = 1u << 4, kClearCounters = 1u << 5, kSendStart = 1u << 9, kSendHalt = 1u << 10 };
enum : uint32_t {
    kFast = 1u << 0, kFullDuplex = 1u << 1, kEverything = 1u << 4, kGroupsByHash = 1u << 6, kLong = 1u << 8, kGigabit = 1u << 10,
    kObeyPause = 1u << 13, kWithoutCRC = 1u << 17, kManagementClock = 6u << 18, kWidth64 = 1u << 21, kWidth128 = 2u << 21,
    kCheckReceived = 1u << 24, kIgnoreIdleErrors = 1u << 30
};
enum : uint32_t { kManagementIdle = 1u << 2, kBusPending = 1u << 8 };           // of kStatus
enum : uint32_t { kBurst16 = 16, kWholeReceiveMemory = 3u << 8, kWholeSendMemory = 1u << 10, kMakeChecksums = 1u << 11, kDropWithoutBuffer = 1u << 24, kLongAddresses = 1u << 30 };
enum : uint32_t { kSending = 1u << 3 };                                         // of kSendStatus
enum : uint32_t {
    kReceived = 1u << 1, kUnderrun = 1u << 4, kCollided = 1u << 5, kSendBroken = 1u << 6, kSent = 1u << 7,
    kOverrun = 1u << 10, kBusError = 1u << 11,
    kFatal = kUnderrun | kSendBroken | kBusError, kOrdinary = kReceived | kSent | kCollided, kWanted = kOrdinary | kOverrun | kFatal
};
enum : uint32_t { kClause22 = 1u << 30, kReadPHY = 2u << 28, kWritePHY = 1u << 28, kPHY = 1u << 23, kTurnaround = 2u << 16 };

// Descriptors have four words with long addresses: address, control, upper half of the address, nothing.
enum : uint32_t { kReceiveUsed = 1u << 0, kReceiveWrap = 1u << 1 };             // word 0 of a receive descriptor
enum : uint32_t { kLengthMask = 0x1fff, kWhole = 3u << 14 };                    // word 1 of it
enum : uint32_t { kSendLast = 1u << 15, kSendWrap = 1u << 30, kSendUsed = 1u << 31, kSendFailed = 1u << 26 | 1u << 27 | 1u << 29 };

constexpr uint32_t kDead = ~0u;                                                 // what a dead PCIe link reads
constexpr uint32_t kSlots = 512, kBufferSize = 2048, kDescriptorSize = 16, kLongestPacket = 1518;
constexpr uint32_t kBatch = 16;                                                 // receive descriptors that share their barriers
constexpr uint32_t kSendGap = 50, kBusySendGap = 125;                           // in units of 800 ns: 40 and 100 us

} // namespace Detail

template <class Registers, class Platform> class Device {
public:
    // The receive ring, the send ring, and one empty ring of one descriptor each way for queues that we do not use.
    static constexpr size_t kRingsSize = size_t(2 * Detail::kSlots + 2) * Detail::kDescriptorSize;
    static constexpr size_t kBuffersSize = size_t(Detail::kSlots) * Detail::kBufferSize;
    static constexpr uint32_t kFewest = 8, kUsual = 64, kMost = Detail::kSlots - 1;
    static constexpr uint32_t kUsualGap = 50, kLongestGap = 200;
    static constexpr uint32_t kMostRestarts = 8;                // after errors, between two calls of stillRuns()

    Device() = default;
    Device(const Registers &registers, const Platform &platform) : m_registers(registers), m_platform(platform) {}

    bool takeOver()
    {
        using namespace Detail;
        const uint32_t module = read(kModule);
        if (module == kDead || (module >> 16 & 0xfff) != 7)
            return false;
        m_otherQueues = read(kDesign6) & 0xfffe;
        switch (read(kDesign1) >> 25 & 7) {
        case 1: m_width = 0; break;
        case 2: m_width = kWidth64; break;
        default: m_width = kWidth128; break;
        }
        m_running = false;
        quiet();
        write(kConfiguration, configuration());
        write(kControl, kManagementOn | kClearCounters);
        return read(kModule) == module;
    }

    // None of the three may cross a multiple of 4 GiB on the bus: the GEM has one upper half for all of a ring.
    void setMemory(const Area &rings, const Area &receiveBuffers, const Area &transmitBuffers)
    {
        m_rings = rings;
        m_receiveBuffers = receiveBuffers;
        m_sendBuffers = transmitBuffers;
    }

    void setAddress(const uint8_t (&address)[6])
    {
        for (uint32_t i = 0; i < 6; ++i)
            m_address[i] = address[i];
        if (m_running)
            writeAddress();
    }

    void setOptions(const Options &options) { m_options = options; }            // from the next start() on
    const Options &options() const { return m_options; }

    void setGap(uint32_t microseconds)
    {
        m_gap = microseconds < kLongestGap ? microseconds : kLongestGap;
        if (m_running)
            writeGap();
    }
    uint32_t gap() const { return m_gap; }

    // False: it stands still, as it does not answer or has no memory yet.
    bool start()
    {
        using namespace Detail;
        m_running = false;
        if (!quiet() || !m_rings.bytes || !m_receiveBuffers.bytes || !m_sendBuffers.bytes)
            return false;
        m_used = m_options;
        m_busy = false;
        m_tellsSent = true;
        layRings();

        write(kConfiguration, configuration());
        write(kMemory, kLongAddresses | kDropWithoutBuffer | kBufferSize / 64 << 16 | kWholeSendMemory | kWholeReceiveMemory | kBurst16
            | (m_used.makeChecksums ? uint32_t(kMakeChecksums) : 0));
        write(kPipeline, 1u << 16 | 8u << 8 | 8u);
        writeGap();
        writeAddress();
        for (uint32_t i = 1; i < 4; ++i)
            write(kAddressLow + 8 * i, 0);                      // writing the lower half alone switches an address off
        for (uint32_t i = 0; i < 4; ++i)
            write(kTypeMatch + 4 * i, 0);
        writeHash();

        write(kReceiveRingHigh, uint32_t(m_rings.bus >> 32));
        write(kSendRingHigh, uint32_t(m_rings.bus >> 32));
        write(kReceiveRing, ringAddress(0));
        write(kSendRing, ringAddress(kSlots));
        for (uint32_t queue = 1; queue < 16; ++queue) {
            if (!(m_otherQueues >> queue & 1))
                continue;
            write(queue < 8 ? kQueueReceiveRing + 4 * (queue - 1) : kQueueReceiveRing8 + 4 * (queue - 8), ringAddress(2 * kSlots) | 1);
            write(kQueueSendRing + 4 * (queue - 1), ringAddress(2 * kSlots + 1) | 1);
        }

        m_platform.barrier();                                   // it reads the rings from here on
        write(kEnable, kWanted);
        write(kControl, kRun);
        return m_running = true;
    }

    void stop()
    {
        m_running = m_busy = false;
        quiet();
    }

    bool running() const { return m_running; }

    // While many packets go out, an interrupt for them says nothing that is needed: whoever calls service() now and then takes them back as well. So a busy GEM
    // tells of them only to somebody who waits for room, and less often. Whoever sets it has to call service() each millisecond, also for a start that was lost.
    void setBusy(bool busy)
    {
        if (!m_running || busy == m_busy)
            return;
        m_busy = busy;
        writeGap();
        tellSent(!busy || !halfEmpty());                        // whoever found it full still waits then; service() ends that and this together
    }
    bool busy() const { return m_busy; }

    // For somebody who found the ring full and will wait. True: there is room after all. False: an interrupt comes when packets have gone out.
    bool roomAfterAll(Report &report)
    {
        if (!m_running || m_tellsSent)
            return !full();
        tellSent(true);
        (void)read(Detail::kEvents);                            // it has arrived, so what goes out from here on is told; what went out before is in the ring
        m_platform.barrier();                                   // which is looked at only now
        reap(report);
        return !full();                                         // if none went out, the last start was seen or one is still on its way, and will be told
    }

    // To be asked now and then. False: it wants a start(), as it did not answer, had too many errors, or was reset and has lost all that start() wrote.
    bool stillRuns()
    {
        using namespace Detail;
        m_restarts = 0;
        if (!m_running)
            return false;
        const uint32_t control = read(kControl);
        return control != kDead && (control & kRun) == kRun;
    }

    template <class Deliver> Report service(Deliver deliver)
    {
        using namespace Detail;
        Report report;
        if (!m_running) {
            write(kDisable, ~0u);                               // it may have fallen silent and answer again, with a line that nobody would take back
            return report;
        }

        // The usual events say only that the memory is worth a look, so they are cleared unseen. The read makes sure that this has arrived, and shows
        // the rest: one read over PCIe for an interrupt. What was cleared is in the memory by then, and what comes later raises the line again.
        write(kEvents, kOrdinary);
        uint32_t events = 0;
        for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t now = read(kEvents);
            if (now == kDead) {
                giveUp(report);
                return report;
            }
            const uint32_t rare = now & ~uint32_t(kOrdinary);
            if (!rare)
                break;
            if (rare & kOverrun)
                write(kReceiveStatus, 0xf);
            write(kEvents, rare);
            events |= rare;
        }
        m_platform.barrier();                                   // the rings only after that read: else a packet that comes in between is not seen, and its event is gone

        const uint32_t found = receive(report, deliver);
        if (events & kOverrun || found >= kSlots - 1)
            countLost(report, events & kOverrun);
        reap(report);
        if (report.gone) {
            giveUp(report);
        } else if (events & kFatal) {
            report.fatal = events & kFatal;
            report.sendErrors += waiting();
            if (++m_restarts > kMostRestarts)                   // the error does not go away, and would be back with the next interrupt
                stop();
            else
                start();
        } else if (waiting()) {
            // A start is lost if the GEM has already read the descriptor, still empty, and has not stopped yet. It stops then with a packet waiting.
            // On a Pi neither its status nor its event "used bit read" is a sure sign of that. But each packet that went out brings us here, the
            // last one too, so the start is repeated while any wait. It does nothing where the GEM still sends, and costs no read.
            write(kControl, kRun | kSendStart);
        }
        if (m_running && m_busy && halfEmpty())
            tellSent(false);
        return report;
    }

    uint32_t checksumErrors()                                   // the counters are cleared as they are read
    {
        using namespace Detail;
        const uint32_t ip = read(kBadIP), tcp = read(kBadTCP), udp = read(kBadUDP);
        return ip == kDead || tcp == kDead || udp == kDead ? 0 : ip + tcp + udp;
    }

    bool full() const { return waiting() >= m_most; }
    bool halfEmpty() const { return waiting() <= m_most / 2; }
    bool empty() const { return !waiting(); }                  // nothing waits, or has gone out and was not taken back yet
    void setMost(uint32_t most) { m_most = most < kFewest ? kFewest : most > kMost ? kMost : most; }
    uint32_t most() const { return m_most; }

    // For the time in which the machine sleeps: only packets to our own address and to everybody come in, and nothing goes out. What waited is lost.
    // The next start() takes this back. False: it does not run.
    bool listen()
    {
        using namespace Detail;
        if (!m_running)
            return false;
        write(kDisable, ~0u);                                   // look() asks the memory, not the line
        if (waiting()) {                                        // the packet on the wire may end, as in quiet()
            write(kControl, kRun | kSendHalt);
            waitWhile(kSendStatus, kSending, 2000);
        }
        write(kConfiguration, configuration() & ~(kEverything | kGroupsByHash));
        write(kHashLow, 0);
        write(kHashHigh, 0);
        write(kControl, kManagementOn | kReceiveOn);
        m_head = m_tail = 0;
        return read(kControl) != kDead;
    }

    // What has come in since the last look. Neither waits nor starts anything anew, so it may be called with interrupts off.
    template <class Deliver> void look(Deliver deliver)
    {
        using namespace Detail;
        if (!m_running)
            return;
        Report report;
        write(kEvents, kOrdinary);
        const uint32_t now = read(kEvents);
        if (now == kDead)
            return;
        if (now & ~uint32_t(kOrdinary)) {
            if (now & kOverrun)
                write(kReceiveStatus, 0xf);
            write(kEvents, now);
        }
        receive(report, deliver);
        if (!(read(kControl) & kReceiveOn))                     // an error has stopped it
            write(kControl, kManagementOn | kReceiveOn);
    }

    void reap(Report &report)
    {
        using namespace Detail;
        while (waiting()) {
            const uint32_t control = descriptor(kSlots + m_tail % kSlots)[1];
            if (!(control & kSendUsed))
                break;
            // Bits 22:20 say why it made no checksums. The packet went out nonetheless.
            if (control & kSendFailed)
                ++report.sendErrors;
            else
                ++report.sent;
            ++m_tail;
        }
    }

    template <class Fill> bool send(uint32_t length, Fill fill)
    {
        using namespace Detail;
        if (!m_running || !length || length > kLongestPacket || full())
            return false;
        const uint32_t slot = m_head % kSlots;
        if (!fill(m_sendBuffers.bytes + size_t(slot) * kBufferSize))
            return false;
        m_platform.barrier();                                   // the packet before the word that gives it away
        descriptor(kSlots + slot)[1] = length | kSendLast | (slot == kSlots - 1 ? uint32_t(kSendWrap) : 0);
        ++m_head;
        m_platform.barrier();                                   // and that before the start
        write(kControl, kRun | kSendStart);
        return true;
    }

    void setLink(const PHY::Link &link)
    {
        if (!link.megabits)                                     // nothing to set until there is one again
            return;
        m_link = link;
        writeConfiguration();
    }

    void setPromiscuous(bool on)
    {
        m_promiscuous = on;
        writeConfiguration();
    }

    void setAllMulticast(bool on)
    {
        m_allGroups = on;
        if (m_running)
            writeHash();
    }

    void setMulticast(const uint8_t *addresses, uint32_t count)
    {
        m_hash = 0;
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t address = 0;
            for (uint32_t byte = 0; byte < 6; ++byte)
                address |= uint64_t(addresses[6 * i + byte]) << 8 * byte;
            uint64_t bit = 0;
            for (; address; address >>= 6)
                bit ^= address & 63;
            m_hash |= uint64_t(1) << bit;
        }
        if (m_running)
            writeHash();
    }

    bool phyRead(uint32_t which, uint16_t &value)
    {
        uint32_t answer = 0;
        if (!manage(Detail::kReadPHY, which, answer))
            return false;
        value = uint16_t(answer);
        return true;
    }

    bool phyWrite(uint32_t which, uint16_t value)
    {
        uint32_t answer = 0;
        return manage(Detail::kWritePHY | value, which, answer);
    }

private:
    static constexpr uint32_t kRun = Detail::kManagementOn | Detail::kReceiveOn | Detail::kSendOn;

    uint32_t read(uint32_t offset) const { return m_registers.read(offset); }
    void write(uint32_t offset, uint32_t value) const { m_registers.write(offset, value); }

    volatile uint32_t *descriptor(uint32_t index) const
    {
        return reinterpret_cast<volatile uint32_t *>(m_rings.bytes + size_t(index) * Detail::kDescriptorSize);
    }
    uint32_t ringAddress(uint32_t index) const { return uint32_t(m_rings.bus) + index * Detail::kDescriptorSize; }
    uint32_t waiting() const { return m_head - m_tail; }

    void refresh(const uint8_t *bytes, size_t size) const
    {
        if constexpr (requires(const Platform &platform) { platform.refresh(bytes, size); }) {
            if (m_used.cachedBuffers)
                m_platform.refresh(bytes, size);
        }
    }

    uint32_t configuration() const
    {
        using namespace Detail;
        uint32_t value = kLong | kWithoutCRC | kManagementClock | kGroupsByHash | m_width;
        if (m_link.megabits == 1000)
            value |= kGigabit | kFast;
        else if (m_link.megabits == 100)
            value |= kFast;
        value |= m_link.fullDuplex ? kFullDuplex : kIgnoreIdleErrors;
        if (m_link.pause)
            value |= kObeyPause;
        if (m_promiscuous)
            value |= kEverything;
        if (m_used.checkReceived)
            value |= kCheckReceived;
        return value;
    }
    void writeConfiguration() const
    {
        if (m_running)
            write(Detail::kConfiguration, configuration());
    }
    void writeHash() const
    {
        const uint64_t hash = m_allGroups ? ~uint64_t(0) : m_hash;
        write(Detail::kHashLow, uint32_t(hash));
        write(Detail::kHashHigh, uint32_t(hash >> 32));
    }
    void writeAddress() const                                   // the upper half switches it on, so it comes second
    {
        const uint8_t *a = m_address;
        write(Detail::kAddressLow, uint32_t(a[0]) | uint32_t(a[1]) << 8 | uint32_t(a[2]) << 16 | uint32_t(a[3]) << 24);
        write(Detail::kAddressHigh, uint32_t(a[4]) | uint32_t(a[5]) << 8);
    }
    void writeGap() const                                       // units of 800 ns, rounded down
    {
        write(Detail::kModeration, (m_busy ? Detail::kBusySendGap : Detail::kSendGap) << 16 | m_gap * 10 / 8);
    }
    void tellSent(bool on)
    {
        if (on != m_tellsSent)
            write(on ? Detail::kEnable : Detail::kDisable, Detail::kSent);
        m_tellsSent = on;
    }

    // It does not answer: it stands still until the next start(), and what waits will not go out.
    void giveUp(Report &report)
    {
        report.gone = true;
        reap(report);
        report.sendErrors += waiting();
        m_tail = m_head;
        m_running = m_busy = false;
    }

    // Afterwards the GEM uses no memory and holds no line. Its management port is on. False: it does not answer.
    bool quiet()
    {
        using namespace Detail;
        m_head = m_tail = 0;
        write(kDisable, ~0u);
        for (uint32_t queue = 1; queue < 8; ++queue) {
            if (m_otherQueues >> queue & 1)
                write(kQueueDisable + 4 * (queue - 1), ~0u);
        }
        const uint32_t control = read(kControl);
        if (control == kDead)
            return false;
        if (control & (kReceiveOn | kSendOn)) {
            // The packet on the wire may end. At 10 Mbit/s it takes 1.3 ms at most.
            write(kControl, kManagementOn | (control & kSendOn) | kSendHalt);
            waitWhile(kSendStatus, kSending, 2000);
            write(kControl, kManagementOn);
            waitWhile(kStatus, kBusPending, 1000);
            m_platform.delay(100);
        } else {
            write(kControl, kManagementOn);
        }
        write(kSendStatus, ~0u);
        write(kReceiveStatus, ~0u);
        for (uint32_t queue = 0; queue < 16; ++queue) {
            if (queue && !(m_otherQueues >> queue & 1))
                continue;
            const uint32_t offset = queue ? kQueueEvents + 4 * (queue - 1) : uint32_t(kEvents);
            for (uint32_t i = 0; i < 4; ++i) {                  // the last read also makes sure that the writes have arrived
                const uint32_t events = read(offset);
                if (!events || events == kDead)
                    break;
                write(offset, events);
            }
        }
        return true;
    }

    void waitWhile(uint32_t offset, uint32_t bit, uint32_t longest) const
    {
        for (uint32_t waited = 0; waited < longest; waited += 10) {
            const uint32_t value = read(offset);
            if (value == Detail::kDead || !(value & bit))
                return;
            m_platform.delay(10);
        }
    }

    // One descriptor of the receive ring is always ours, the one before m_next: the GEM reads ahead, and must find an end.
    void layRings()
    {
        using namespace Detail;
        refresh(m_receiveBuffers.bytes, kBuffersSize);
        for (uint32_t i = 0; i < kSlots; ++i) {
            const bool last = i == kSlots - 1;
            const uint64_t in = m_receiveBuffers.bus + uint64_t(i) * kBufferSize, out = m_sendBuffers.bus + uint64_t(i) * kBufferSize;
            lay(i, uint32_t(in) | (last ? kReceiveWrap | kReceiveUsed : 0u), 0, uint32_t(in >> 32));
            lay(kSlots + i, uint32_t(out), kSendUsed | (last ? uint32_t(kSendWrap) : 0u), uint32_t(out >> 32));
        }
        lay(2 * kSlots, kReceiveWrap | kReceiveUsed, 0, 0);
        lay(2 * kSlots + 1, 0, kSendUsed | kSendWrap, 0);
        m_next = 0;
    }
    void lay(uint32_t index, uint32_t address, uint32_t control, uint32_t upper) const
    {
        volatile uint32_t *words = descriptor(index);
        words[0] = address;
        words[1] = control;
        words[2] = upper;
        words[3] = 0;
    }

    // About one time round at most: what comes meanwhile raises the line again. In batches, for the sake of the barriers.
    template <class Deliver> uint32_t receive(Report &report, Deliver &deliver)
    {
        using namespace Detail;
        uint32_t found = 0;
        while (found < kSlots) {
            uint32_t controls[kBatch], count = 0;
            while (count < kBatch) {
                // The GEM writes the used bit and the control word at once, so one load of both is enough. The memory is not cached.
                const uint64_t words = *reinterpret_cast<volatile uint64_t *>(descriptor((m_next + count) % kSlots));
                if (!(words & kReceiveUsed))
                    break;
                controls[count++] = uint32_t(words >> 32);
            }
            if (!count)
                break;
            m_platform.barrier();                               // the packets only after those bits
            for (uint32_t i = 0; i < count; ++i)
                hand((m_next + i) % kSlots, controls[i], report, deliver);
            m_platform.barrier();                               // nobody reads them any more
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t before = (m_next + i + kSlots - 1) % kSlots;
                descriptor(before)[0] = uint32_t(m_receiveBuffers.bus + uint64_t(before) * kBufferSize) | (before == kSlots - 1 ? uint32_t(kReceiveWrap) : 0);
            }
            m_next = (m_next + count) % kSlots;
            found += count;
        }
        return found;
    }

    template <class Deliver> void hand(uint32_t slot, uint32_t control, Report &report, Deliver &deliver) const
    {
        using namespace Detail;
        const uint32_t length = control & kLengthMask;
        const uint8_t *packet = m_receiveBuffers.bytes + size_t(slot) * kBufferSize;
        if ((control & kWhole) != kWhole || !length || length > kBufferSize) {
            ++report.receiveErrors;
            return;
        }
        refresh(packet, length);
        if (deliver(packet, length, m_used.checkReceived ? Checked(control >> 22 & 3) : Checked::nothing)) {
            ++report.received;
            report.receivedBytes += length;
        } else {
            ++report.noMemory;
        }
    }

    void countLost(Report &report, bool said) const
    {
        using namespace Detail;
        const uint32_t noBuffer = read(kNoBuffer), overruns = read(kOverruns);
        if (noBuffer == kDead || overruns == kDead) {
            report.gone = true;
            return;
        }
        report.noBuffer += noBuffer;
        report.overruns += said && !overruns ? 1 : overruns;
    }

    bool manage(uint32_t operation, uint32_t which, uint32_t &answer) const
    {
        using namespace Detail;
        if (which > 31 || !managementEnds())
            return false;
        write(kManagement, kClause22 | kPHY | kTurnaround | which << 18 | operation);
        m_platform.delay(20);
        if (!managementEnds())
            return false;
        answer = read(kManagement);
        return answer != kDead;
    }
    bool managementEnds() const
    {
        using namespace Detail;
        for (uint32_t waited = 0; ; waited += 10) {
            const uint32_t status = read(kStatus);
            if (status == kDead)
                return false;
            if (status & kManagementIdle)
                return true;
            if (waited >= 1000)
                return false;
            m_platform.delay(10);
        }
    }

    Registers m_registers {};
    Platform m_platform {};
    Area m_rings, m_receiveBuffers, m_sendBuffers;
    Options m_options, m_used;                                  // as asked for, and as the GEM runs
    PHY::Link m_link { 1000, true, false };
    uint8_t m_address[6] = {};
    uint64_t m_hash = 0;
    uint32_t m_otherQueues = 0, m_width = Detail::kWidth128;
    uint32_t m_gap = kUsualGap, m_most = kUsual;
    uint32_t m_next = 0;                                        // the receive descriptor that is filled next
    uint32_t m_head = 0, m_tail = 0;                            // packets given to the GEM, and taken back, since the start
    uint32_t m_restarts = 0;
    bool m_busy = false, m_tellsSent = true;                    // many packets go out; the interrupt for them is on
    bool m_running = false, m_promiscuous = false, m_allGroups = false;
};

} // namespace GEM

#endif
