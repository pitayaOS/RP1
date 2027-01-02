//
//  RP1Ethernet.hpp
//  RP1Ethernet
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The Raspberry Pi 5's network connector as an IOEthernetController: the Cadence GEM in RP1 with a BCM54213PE PHY. GEM.hpp, PHY.hpp
//  and RP1Chip.hpp know the hardware; this class connects them to IONetworkingFamily.
//
//  The provider is a nub of the base driver RP1, which has opened the way to memory and set the clock and the pin. Its node is
//  in DeviceTree/ethernet-rp1.dtsi: `reg` with the GEM, ETH_CFG and GPIO 32's registers, the interrupt as a level, and `local-mac-address`,
//  which the loader fills in. The nub also has `dma-window`.
//
//  Boot-arg `rp1eth`, a sum: 1 the GEM checks received packets, 2 it makes the checksums of sent ones, 4 keeps the receive buffers in
//  cached memory, 8 does not offer Energy Efficient Ethernet, 16 is net.rp1eth.sparing, 32 net.rp1eth.streamgap. Without it: 4 + 16 + 32; `rp1eth=0` is none.
//  The sum of the first four can be changed while macOS runs, as root: `sysctl -w net.rp1eth.options=<sum>`. It takes effect when the interface
//  comes up next (`ifconfig <it> down; ifconfig <it> up`); reading it gives the sum asked for, the property `Options` the one in force.
//
//  Everything after start() runs on the work loop: interrupts, the timer, the family's commands, and outputStart().
//

#ifndef RP1Ethernet_hpp
#define RP1Ethernet_hpp

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include "PullModel.hpp"
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSSharedPtr.h>
#include "Checksum.hpp"
#include "GEM.hpp"
#include "MagicPacket.hpp"
#include "PHYExtra.hpp"
#include "RP1Chip.hpp"

/// Registers of a device, mapped uncached. The map belongs to somebody else.
class DeviceRegisters
{
public:
    DeviceRegisters() = default;
    explicit DeviceRegisters(IOMemoryMap *map) : _base(reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress())) { }
    uint32_t read(uint32_t offset) const { return *reinterpret_cast<volatile uint32_t *>(_base + offset); }
    void write(uint32_t offset, uint32_t value) const { *reinterpret_cast<volatile uint32_t *>(_base + offset) = value; }

private:
    volatile uint8_t *_base = nullptr;
};

struct Kernel {
    /// Outer shareable: RP1 is not in the processors' inner domain.
    void barrier() const { __asm__ volatile ("dmb osh" ::: "memory"); }
    void delay(uint32_t microseconds) const
    {
        if (microseconds >= 1000) {
            IOSleep((microseconds + 999) / 1000);
        } else {
            IODelay(microseconds);
        }
    }
    /// Cleans and invalidates to the point of coherency, where RP1 sees memory. The caller's reads come after it.
    void refresh(const uint8_t *bytes, size_t size) const
    {
        uint64_t type;
        __asm__ volatile ("mrs %0, ctr_el0" : "=r" (type));
        const uintptr_t line = 4ul << (type >> 16 & 15), end = reinterpret_cast<uintptr_t>(bytes) + size;
        for (uintptr_t at = reinterpret_cast<uintptr_t>(bytes) & ~(line - 1); at < end; at += line) {
            __asm__ volatile ("dc civac, %0" : : "r" (at) : "memory");
        }
        __asm__ volatile ("dsb sy" ::: "memory");
    }
};

class RP1Ethernet : public IOEthernetController
{
    OSDeclareDefaultStructors(RP1Ethernet)

public:
    // IOService
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override;

    // IONetworkController
    bool createWorkLoop() override;
    bool configureInterface(IONetworkInterface *interface) override;
    IOReturn enable(IONetworkInterface *interface) override;
    IOReturn disable(IONetworkInterface *interface) override;
    IOReturn selectMedium(const IONetworkMedium *medium) override;
    IOReturn registerWithPolicyMaker(IOService *policyMaker) override;
    IOReturn setPowerState(unsigned long state, IOService *policyMaker) override;
    IOReturn outputStart(IONetworkInterface *interface, IOOptionBits options) override;
    IOReturn getChecksumSupport(UInt32 *mask, UInt32 family, bool isOutput) override;
    const OSString *newVendorString() const override;
    const OSString *newModelString() const override;

    // IOEthernetController
    using IOEthernetController::getPacketFilters;
    IOReturn getHardwareAddress(IOEthernetAddress *address) override;
    IOReturn getPacketFilters(UInt32 *filters) const override;
    IOReturn enablePacketFilter(const OSSymbol *group, UInt32 filter, UInt32 enabledFilters, IOOptionBits options) override;
    IOReturn disablePacketFilter(const OSSymbol *group, UInt32 filter, UInt32 enabledFilters, IOOptionBits options) override;
    IOReturn setPromiscuousMode(bool active) override;
    IOReturn setMulticastMode(bool active) override;
    IOReturn setMulticastList(IOEthernetAddress *addresses, UInt32 count) override;
    IOReturn getPacketFilters(const OSSymbol *group, UInt32 *filters) const override;
    IOReturn setWakeOnMagicPacket(bool active) override;

private:
    using GEMDevice = GEM::Device<DeviceRegisters, Kernel>;

    /// Memory for RP1 and the CPU: in one piece, below the window's end, uncached unless said otherwise.
    struct SharedMemory {
        OSSharedPtr<IOBufferMemoryDescriptor> memory;
        GEM::Area area;
        bool allocate(const RP1Chip::Window &window, size_t size, IOOptionBits cache = kIOMapWriteCombineCache);
        void release();
    };

    DeviceRegisters keep(OSSharedPtr<IOMemoryMap> map);
    bool prepareMemory(const RP1Chip::Window &window);
    bool prepareDevice(const DeviceRegisters &registers, const DeviceRegisters &settings, const PHY::OwnPin<DeviceRegisters> &pin);
    bool prepareHardware(IOService *provider);
    bool publishMedia();
    void interruptOccurred(IOInterruptEventSource *source, int count);
    void timerFired(IOTimerEventSource *source);
    void watch(uint32_t milliseconds);
    void watchFired(IOTimerEventSource *source);
    GEM::Report serve();
    void adaptGap(const GEM::Report &report);
    static uint64_t microseconds();
    void checkGEM();
    void checkLink();
    void logDelays(const char *when);
    void logManagementClock();
    void countDamaged();
    void account(const GEM::Report &report);
    bool makeRoom();
    bool roomAfterAll();
    bool send(mbuf_t packet);
    void countOutput(UInt32 packets, UInt32 errors);
    Checksum::Fields prepareChecksums(mbuf_t packet, uint32_t length);
    void applyOptions(uint32_t options);
    bool offerAll();
    static UInt32 lookForMagicPacket(void *driver);
    bool askInSleep(bool on);
    void endListening();

public:
    /// For the sysctl: what was asked for last, and a new sum, which enable() takes over.
    uint32_t wantedOptions() const { return __atomic_load_n(&_wantedOptions, __ATOMIC_RELAXED); }
    void wantOptions(uint32_t options) { __atomic_store_n(&_wantedOptions, options, __ATOMIC_RELAXED); }
    /// How many packets may wait in the ring. outputStart() takes a new number over.
    uint32_t queue() const { return __atomic_load_n(&_queue, __ATOMIC_RELAXED); }
    bool setQueue(int packets)
    {
        const bool good = packets >= static_cast<int>(GEMDevice::kFewest) && packets <= static_cast<int>(GEMDevice::kMost);
        if (good) {
            __atomic_store_n(&_queue, static_cast<uint32_t>(packets), __ATOMIC_RELAXED);
        }
        return good;
    }
    /// The least time between two interrupts for received packets, in microseconds. The timer takes a new one over.
    uint32_t gap() const { return __atomic_load_n(&_wantedGap, __ATOMIC_RELAXED); }
    bool setGap(int microseconds)
    {
        const bool good = microseconds >= 0 && microseconds <= static_cast<int>(GEMDevice::kLongestGap);
        if (good) {
            __atomic_store_n(&_wantedGap, static_cast<uint32_t>(microseconds), __ATOMIC_RELAXED);
        }
        return good;
    }

    /// Whether the GEM may keep quiet about packets that went out while there are many. watchFired() takes a new answer over.
    bool sparing() const { return __atomic_load_n(&_sparing, __ATOMIC_RELAXED); }
    void setSparing(bool on) { __atomic_store_n(&_sparing, on, __ATOMIC_RELAXED); }
    /// The gap while a stream comes in, if it is longer than the other; 0: always the other. serve() takes it over
    uint32_t streamGap() const { return __atomic_load_n(&_streamGap, __ATOMIC_RELAXED); }
    bool setStreamGap(int microseconds)
    {
        const bool good = microseconds >= 0 && microseconds <= static_cast<int>(GEMDevice::kLongestGap);
        if (good) {
            __atomic_store_n(&_streamGap, static_cast<uint32_t>(microseconds), __ATOMIC_RELAXED);
        }
        return good;
    }
    /// Since the driver's start, for measurements: only the work loop writes them, and a reader may see one a moment before another.
    struct Counts {
        uint64_t passes, idlePasses;                    ///< Turns of the work loop at the GEM, and those that found nothing received, though perhaps packets that had gone out
        uint64_t received, sent, noBuffer, overruns;    ///< Packets; lost as the ring was full, and as the GEM had no room or the bus was slow
        uint64_t longGap;                               ///< Microseconds with the gap for a stream
        uint64_t fulls, busyTimes, busyFor;             ///< How often the ring for sending was full and the GEM began to be busy, and microseconds that it was
    };
    Counts counts() const
    {
        const auto now = [](const uint64_t &count) { return __atomic_load_n(&count, __ATOMIC_RELAXED); };
        return { now(_counts.passes), now(_counts.idlePasses), now(_counts.received), now(_counts.sent), now(_counts.noBuffer), now(_counts.overruns),
            now(_counts.longGap), now(_counts.fulls), now(_counts.busyTimes), now(_counts.busyFor) };
    }

private:
    static void count(uint64_t &counter, uint64_t more) { __atomic_store_n(&counter, counter + more, __ATOMIC_RELAXED); }

    GEMDevice _gem;
    DeviceRegisters _settings;                          ///< RP1's block beside the GEM, ETH_CFG
    DeviceRegisters _registers;                         ///< The GEM's, for what only this driver reads itself
    uint64_t _damaged;                                  ///< The property DamagedPackets
    OSSharedPtr<OSArray> _maps;                         ///< What DeviceRegisters point into
    SharedMemory _rings, _receiveBuffers, _transmitBuffers;
    SharedMemory _cachedReceiveBuffers;                 ///< For option 4, so that it can be switched without allocating
    bool _hardwareReady = false;                        ///< The GEM is ours and may be stopped
    uint32_t _options = 0;                              ///< In force: boot-arg rp1eth, then the sysctl
    uint32_t _wantedOptions = 0;                        ///< From the sysctl, for the next enable()
    uint32_t _queue = 48;                               ///< Or from the sysctl. Short answers wait behind so many packets; with 64 a stream alone is no faster
    uint32_t _wantedGap = GEMDevice::kUsualGap;         ///< The same; timerFired() hands it to the GEM
    uint32_t _streamGap = 0;                            ///< net.rp1eth.streamgap, microseconds; see streamGap()
    GEM::Stream _stream;
    bool _sparing = false;                              ///< net.rp1eth.sparing; see sparing()
    Counts _counts { };
    int32_t _energyAsReset = -1;                        ///< What the PHY offered of EEE after its reset, to offer it again
    bool _sysctl = false;                               ///< net.rp1eth is ours, and goes with us

    IOEthernetAddress _address { };
    OSSharedPtr<IOWorkLoop> _workLoop;
    OSSharedPtr<IOInterruptEventSource> _interruptSource;
    OSSharedPtr<IOTimerEventSource> _timer, _watch;     ///< Once a second; and a millisecond after something was sent, for as long as anything waits
    OSSharedPtr<OSDictionary> _media;
    IOEthernetInterface *_interface = nullptr;
    IOEthernetStats *_ethernetCounters = nullptr;       ///< In the interface

    PHY::Link _link;
    PHY::Offer _offer = PHY::Offer::everything();       ///< The speeds of the medium that macOS has selected
    PHY::Partner _partner;                              ///< What the other end offers, from the last link with every speed offered
    bool _linkKnown = false;                            ///< The family was told about _link
    uint32_t _linkUnread = 0;                           ///< So many times in a row the PHY did not say what the link is
    bool _offerOwed = false;                            ///< The PHY may have taken only half of _offer or of the options: timerFired() writes them again
    bool _enabled = false;
    bool _kernelAsks = false;                           ///< This kernel can sleep and asks its drivers then. Without that, macOS hears of no wake-on-LAN
    bool _wakeAsked = false;                            ///< macOS wants to be woken by a magic packet: "Wake for network access" is on, and there is a link
    bool _listening = false;                            ///< The GEM was left running for lookForMagicPacket()
    bool _woken = false;                                ///< It has found one
    bool _interrupted = false;                          ///< The work loop had an interrupt since the timer looked last
    uint32_t _silent = 0;                               ///< Times that RP1 did not answer, since it last did
    uint32_t _restarts = 0;                             ///< The property Restarts: how often an error made the GEM start again
    /// Why outputStart() has stopped although the kernel's queue may have more: the ring is full, which lasts until half of it is empty, or the work loop had to
    /// have a turn, which outputStart() asks for itself. One must not be taken for the other: a ring that is half full would then never get full.
    enum class Pause { none, full, turn };
    Pause _pause = Pause::none;
    bool _watching = false;                             ///< _watch is set
    bool _waited = false;                               ///< Something waited in the ring when _watch was set
    uint64_t _busyFrom = 0;                             ///< Microseconds: what of a busy time is in _counts already
    uint32_t _watchedFor = 0, _sent = 0, _sentBefore = 0;   ///< ms; packets that the GEM is done with, now and when _watch was set
    uint32_t _standstills = 0, _standstillsTold = 0;    ///< The property Standstills: how often packets waited and none went out for a whole millisecond
};

#endif /* RP1Ethernet_hpp */
