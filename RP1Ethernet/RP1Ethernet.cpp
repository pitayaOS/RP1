//
//  RP1Ethernet.cpp
//  RP1Ethernet
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include "RP1Ethernet.hpp"
#define PI_LOG_NAME "RP1Ethernet"
#define PI_LOG_SHORT "rp1eth"
#include "../RP1/PiLog.h"
#include "../RP1/Uncached.hpp"

extern "C" {
#include <net/ethernet.h>
#include <net/kpi_interface.h>
#include <pexpert/pexpert.h>
#include <sys/socket.h>
#include <sys/kpi_mbuf.h>
#include <sys/sysctl.h>
}

#define super IOEthernetController
OSDefineMetaClassAndStructors(RP1Ethernet, IOEthernetController)

PI_LOG_LEVEL;

// MARK: - net.rp1eth

/// The one GEM there is, while it runs
static RP1Ethernet *gDriver;
static bool gRegistered;                                ///< The sysctl is there: a little longer than gDriver
static IOLock *gSysctlLock = IOLockAlloc();

static int optionsHandler SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    IOLockLock(gSysctlLock);
    int value = gDriver != nullptr ? static_cast<int>(gDriver->wantedOptions()) : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error == 0 && req->newptr != USER_ADDR_NULL) {
        if (gDriver == nullptr || value < 0 || value > 15) {
            error = EINVAL;
        } else {
            gDriver->wantOptions(static_cast<uint32_t>(value));
        }
    }
    IOLockUnlock(gSysctlLock);
    return error;
}

static int queueHandler SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    IOLockLock(gSysctlLock);
    int value = gDriver != nullptr ? static_cast<int>(gDriver->queue()) : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error == 0 && req->newptr != USER_ADDR_NULL) {
        error = gDriver != nullptr && gDriver->setQueue(value) ? 0 : EINVAL;
    }
    IOLockUnlock(gSysctlLock);
    return error;
}

static int gapHandler SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    IOLockLock(gSysctlLock);
    int value = gDriver != nullptr ? static_cast<int>(gDriver->gap()) : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error == 0 && req->newptr != USER_ADDR_NULL) {
        error = gDriver != nullptr && gDriver->setGap(value) ? 0 : EINVAL;
    }
    IOLockUnlock(gSysctlLock);
    return error;
}

static int streamGapHandler SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    IOLockLock(gSysctlLock);
    int value = gDriver != nullptr ? static_cast<int>(gDriver->streamGap()) : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error == 0 && req->newptr != USER_ADDR_NULL) {
        error = gDriver != nullptr && gDriver->setStreamGap(value) ? 0 : EINVAL;
    }
    IOLockUnlock(gSysctlLock);
    return error;
}

static int sparingHandler SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    IOLockLock(gSysctlLock);
    int value = gDriver != nullptr && gDriver->sparing() ? 1 : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error == 0 && req->newptr != USER_ADDR_NULL) {
        if (gDriver == nullptr || value < 0 || value > 1) {
            error = EINVAL;
        } else {
            gDriver->setSparing(value == 1);
        }
    }
    IOLockUnlock(gSysctlLock);
    return error;
}

static int countsHandler SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    char text[256] = "";
    IOLockLock(gSysctlLock);
    if (gDriver != nullptr) {
        const RP1Ethernet::Counts now = gDriver->counts();
        snprintf(text, sizeof(text), "passes %llu idle %llu received %llu sent %llu nobuffer %llu overruns %llu fulls %llu busy %llu busyms %llu longms %llu",
            now.passes, now.idlePasses, now.received, now.sent, now.noBuffer, now.overruns, now.fulls, now.busyTimes, now.busyFor / 1000, now.longGap / 1000);
    }
    IOLockUnlock(gSysctlLock);
    return sysctl_handle_string(oidp, text, sizeof(text), req);
}

SYSCTL_DECL(_net);
SYSCTL_NODE(_net, OID_AUTO, rp1eth, CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, "RP1's Ethernet");
SYSCTL_PROC(_net_rp1eth, OID_AUTO, options, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, optionsHandler, "I",
            "1 receive checksums, 2 transmit checksums, 4 cached receive buffers, 8 no EEE; from the interface's next up");
SYSCTL_PROC(_net_rp1eth, OID_AUTO, queue, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, queueHandler, "I",
            "packets that may wait in the ring for the wire, 8 to 511; at once");
SYSCTL_PROC(_net_rp1eth, OID_AUTO, gap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, gapHandler, "I",
            "microseconds between two interrupts for received packets, 0 to 200; within a second");
SYSCTL_PROC(_net_rp1eth, OID_AUTO, streamgap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, streamGapHandler, "I",
            "the same while a stream comes in, if that is longer, 0 to 200; 0: no difference");
SYSCTL_PROC(_net_rp1eth, OID_AUTO, sparing, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, sparingHandler, "I",
            "1: while many packets go out, no interrupts for them unless one waits for room; at once");
SYSCTL_PROC(_net_rp1eth, OID_AUTO, counts, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, countsHandler, "A",
            "what the work loop did since the driver's start, for measurements");

/// The options without the boot-arg rp1eth
static constexpr uint32_t kDefaultOptions = 4 | 16 | 32;

// MARK: - Memory

bool RP1Ethernet::SharedMemory::allocate(const RP1Chip::Window &window, size_t size, IOOptionBits cache)
{
    // The GEM has one upper half of the address for all of a ring, so none of these may cross a multiple of 4 GiB: aligned to its own size it cannot
    uint64_t alignment = 0x4000;
    while (alignment < size) {
        alignment <<= 1;
    }
    memory.reset(IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous |
        cache, size, (window.size - 1) & ~(alignment - 1)), OSNoRetain);
    if (!memory || memory->prepare() != kIOReturnSuccess) {
        memory.reset();
        return false;
    }
    const uint64_t bus = window.toBus(memory->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone), size);
    if (bus == 0) {
        return false;
    }
    area = { static_cast<uint8_t *>(memory->getBytesNoCopy()), bus };
    if (cache == kIOMapWriteCombineCache && !isUncached(area.bytes)) {
        PiError("%lu bytes for the GEM are cached", size);
        return false;
    }
    bzero(area.bytes, size);
    return true;
}

void RP1Ethernet::SharedMemory::release()
{
    if (memory) {
        memory->complete();
        memory.reset();
    }
    area = { };
}

/// Keeps a map for as long as the driver lives. Without one it gives registers that must not be used, and _maps is gone.
DeviceRegisters RP1Ethernet::keep(OSSharedPtr<IOMemoryMap> map)
{
    if (!map || !_maps || !_maps->setObject(map.get())) {
        _maps.reset();
        return DeviceRegisters();
    }
    return DeviceRegisters(map.get());
}

// MARK: - IOService

bool RP1Ethernet::start(IOService *provider)
{
    PiLogStart();
    auto address = OSDynamicCast(OSData, provider->getProperty("local-mac-address"));
    if (address == nullptr || address->getLength() != sizeof(_address.bytes)) {
        PiError("the device tree has no local-mac-address");
        return false;
    }
    memcpy(_address.bytes, address->getBytesNoCopy(), sizeof(_address.bytes));
    if (!GEM::isStationAddress(_address.bytes)) {
        const uint8_t *a = _address.bytes;
        PiError("the device tree's local-mac-address %02x:%02x:%02x:%02x:%02x:%02x is no station's: not filled in?", a[0], a[1], a[2], a[3], a[4], a[5]);
        return false;
    }
    // A node of the same name may also be in arm-io, outside of RP1's, where nobody opens RP1's way to memory for us.
    if (provider->getProperty("rp1-nub") == nullptr) {
        PiError("%s: not on a nub of RP1: its node has to be below RP1's", provider->getName());
        return false;
    }
    _kernelAsks = askInSleep(true) && askInSleep(false);    // before the family asks registerWithPolicyMaker()
    if (!super::start(provider)) {
        return false;
    }

    provider->setProperty("built-in", kOSBooleanTrue);     // IONetworkInterface looks here when it is made. Otherwise macOS takes the port for one that can be unplugged
    bool ready = prepareHardware(provider) && publishMedia();
    if (ready) {
        _interruptSource.reset(IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventSource::Action,
            this, &RP1Ethernet::interruptOccurred), provider, 0), OSNoRetain);
        _timer.reset(IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this,
            &RP1Ethernet::timerFired)), OSNoRetain);
        _watch.reset(IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this,
            &RP1Ethernet::watchFired)), OSNoRetain);
        ready = _interruptSource && _timer && _watch && _workLoop->addEventSource(_interruptSource.get()) == kIOReturnSuccess &&
            _workLoop->addEventSource(_timer.get()) == kIOReturnSuccess && _workLoop->addEventSource(_watch.get()) == kIOReturnSuccess;
        if (!ready) {
            PiError("no interrupt or no timer");
        } else if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&_interface), true)) {
            PiError("no interface");
            ready = false;
        }
    }
    if (!ready) {
        stop(provider);
        return false;
    }
    PiBasic("ready, %02x:%02x:%02x:%02x:%02x:%02x", _address.bytes[0], _address.bytes[1], _address.bytes[2], _address.bytes[3],
        _address.bytes[4], _address.bytes[5]);
    IOLockLock(gSysctlLock);
    if (!gRegistered) {
        gRegistered = true;
        gDriver = this;
        _sysctl = true;
        sysctl_register_oid(&sysctl__net_rp1eth);
        sysctl_register_oid(&sysctl__net_rp1eth_options);
        sysctl_register_oid(&sysctl__net_rp1eth_queue);
        sysctl_register_oid(&sysctl__net_rp1eth_gap);
        sysctl_register_oid(&sysctl__net_rp1eth_streamgap);
        sysctl_register_oid(&sysctl__net_rp1eth_sparing);
        sysctl_register_oid(&sysctl__net_rp1eth_counts);
    }
    IOLockUnlock(gSysctlLock);
    return true;
}

void RP1Ethernet::stop(IOService *provider)
{
    if (_sysctl) {
        IOLockLock(gSysctlLock);                        // a handler that has us ends first
        gDriver = nullptr;
        IOLockUnlock(gSysctlLock);
        sysctl_unregister_oid(&sysctl__net_rp1eth_options);     // waits for handlers, which want the lock: so not with it
        sysctl_unregister_oid(&sysctl__net_rp1eth_queue);
        sysctl_unregister_oid(&sysctl__net_rp1eth_gap);
        sysctl_unregister_oid(&sysctl__net_rp1eth_streamgap);
        sysctl_unregister_oid(&sysctl__net_rp1eth_sparing);
        sysctl_unregister_oid(&sysctl__net_rp1eth_counts);
        sysctl_unregister_oid(&sysctl__net_rp1eth);
        IOLockLock(gSysctlLock);
        gRegistered = false;
        IOLockUnlock(gSysctlLock);
        _sysctl = false;
    }
    if (_interface != nullptr) {
        detachInterface(_interface, true);              // disables it
        OSSafeReleaseNULL(_interface);
    }
    if (_timer) {
        _timer->cancelTimeout();
        _workLoop->removeEventSource(_timer.get());
    }
    if (_watch) {
        _watch->cancelTimeout();
        _workLoop->removeEventSource(_watch.get());
    }
    if (_interruptSource) {
        _interruptSource->disable();
        _workLoop->removeEventSource(_interruptSource.get());
    }
    endListening();
    if (_hardwareReady) {
        _gem.stop();
        _hardwareReady = false;
    }
    super::stop(provider);
}

void RP1Ethernet::free()
{
    _timer.reset();
    _watch.reset();
    _interruptSource.reset();
    _media.reset();
    _rings.release();
    _receiveBuffers.release();
    _cachedReceiveBuffers.release();
    _transmitBuffers.release();
    _maps.reset();
    _workLoop.reset();
    super::free();
}

bool RP1Ethernet::prepareHardware(IOService *provider)
{
    // Without the boot-arg: cached receive buffers and fewer interrupts, which help on a Pi; the rest shows no gain there
    if (!PE_parse_boot_argn("rp1eth", &_options, sizeof(_options))) {
        _options = kDefaultOptions;
    }
    _sparing = (_options & 16) != 0;                    // these two only for the start; at run time net.rp1eth.sparing and .streamgap say it
    _streamGap = (_options & 32) != 0 ? GEMDevice::kLongestGap : 0;
    _options &= 15;
    _wantedOptions = _options;
    setProperty("Options", _options, 32);
    _maps.reset(OSArray::withCapacity(3), OSNoRetain);
    int type;
    if (provider->getInterruptType(0, &type) != kIOReturnSuccess || (type & kIOInterruptTypeLevel) == 0) {
        PiError("the device tree's `interrupts` is not a level");
        return false;
    }
    auto property = OSDynamicCast(OSData, provider->getProperty("dma-window"));
    RP1Chip::Window window;
    if (property == nullptr || property->getLength() != sizeof(window)) {
        PiError("the nub has no dma-window: does its node have needs-dma?");
        return false;
    }
    memcpy(&window, property->getBytesNoCopy(), sizeof(window));
    DeviceRegisters ranges[3];                          // the GEM, ETH_CFG, GPIO 32
    for (unsigned i = 0; i < 3; i++) {
        ranges[i] = keep(OSSharedPtr<IOMemoryMap>(provider->mapDeviceMemoryWithIndex(i, kIOMapInhibitCache), OSNoRetain));
    }
    if (!_maps) {
        PiError("the nub's `reg` is not the GEM, ETH_CFG and GPIO 32");
        return false;
    }
    return prepareMemory(window) && prepareDevice(ranges[0], ranges[1], PHY::OwnPin<DeviceRegisters> { ranges[2] });
}

bool RP1Ethernet::prepareMemory(const RP1Chip::Window &window)
{
    // Both kinds of receive buffers, so that option 4 can be switched without allocating while macOS runs
    if (!_rings.allocate(window, GEMDevice::kRingsSize) || !_receiveBuffers.allocate(window, GEMDevice::kBuffersSize) ||
        !_cachedReceiveBuffers.allocate(window, GEMDevice::kBuffersSize, kIOMapCopybackCache) ||
        !_transmitBuffers.allocate(window, GEMDevice::kBuffersSize)) {
        PiError("no memory that is fit for the rings and buffers");
        return false;
    }
    return true;
}

bool RP1Ethernet::prepareDevice(const DeviceRegisters &registers, const DeviceRegisters &settings,
                                           const PHY::OwnPin<DeviceRegisters> &pin)
{
    const Kernel kernel;
    // As the firmware leaves it, or a reset: 0x54 is the AXI pipeline, the others say how this GEM was built
    PiDetail("found: GEM %08x, pipeline %08x, design 1 %08x, 2 %08x, 5 %08x", registers.read(GEM::kModule), registers.read(0x54), registers.read(0x280), registers.read(0x284), registers.read(0x290));
    _registers = registers;
    _settings = settings;
    _gem = GEMDevice(registers, kernel);
    _gem.setMemory(_rings.area, (_options & 4) != 0 ? _cachedReceiveBuffers.area : _receiveBuffers.area, _transmitBuffers.area);
    _gem.setAddress(_address.bytes);
    _gem.setOptions({ .checkReceived = (_options & 1) != 0, .makeChecksums = (_options & 2) != 0, .cachedBuffers = (_options & 4) != 0 });
    if (!_gem.takeOver()) {
        PiError("no GEM there (%08x)", registers.read(GEM::kModule));
        return false;
    }
    _hardwareReady = true;
    logDelays("found");
    uint32_t waited = 0;
    const PHY::Reset reset = PHY::reset(_gem, pin, kernel, waited);
    logDelays("after its reset");
    uint32_t identifier;
    PHY::Energy energy;
    _energyAsReset = PHY::readEnergy(_gem, energy) ? energy.advertised : -1;
    if ((_options & 8) != 0) {
        _offerOwed = !PHY::offerEnergy(_gem, 0);        // before setUp(), which negotiates
    }
    if (!PHY::setUp(_gem, identifier, PHY::Offer::everything())) {
        PiError("no PHY (%08x)", identifier);
        return false;
    }
    PiBasic("on RP1; GEM %08x, PHY %08x, %s, ready after %u us; queues %08x, CLKGEN %03x, options %x", registers.read(GEM::kModule), identifier,
        PHY::describe(reset), waited, registers.read(GEM::kDesign6), settings.read(0x14), _options);
    logManagementClock();
    return true;
}

// MARK: - IONetworkController

bool RP1Ethernet::createWorkLoop()
{
    _workLoop.reset(IOWorkLoop::workLoop(), OSNoRetain);
    return static_cast<bool>(_workLoop);
}

IOWorkLoop *RP1Ethernet::getWorkLoop() const
{
    return _workLoop.get();
}

const OSString *RP1Ethernet::newVendorString() const
{
    return OSString::withCString("Raspberry Pi");
}

const OSString *RP1Ethernet::newModelString() const
{
    return OSString::withCString("RP1 Gigabit Ethernet");
}

bool RP1Ethernet::configureInterface(IONetworkInterface *interface)
{
    if (!super::configureInterface(interface)) {
        return false;
    }
    IONetworkData *ethernet = interface->getNetworkData(kIOEthernetStatsKey);
    _ethernetCounters = ethernet != nullptr ? static_cast<IOEthernetStats *>(const_cast<void *>(ethernet->getBuffer())) : nullptr;
    return _ethernetCounters != nullptr && PullModel::configure(interface, (GEMDevice::kMost + 1), PullModel::kOnWorkLoop, 0, 0, 0) == kIOReturnSuccess;
}

IOReturn RP1Ethernet::enable(IONetworkInterface *)
{
    if (!_enabled) {
        endListening();
        if (wantedOptions() != _options) {
            applyOptions(wantedOptions());
        }
        _enabled = true;
        _pause = Pause::none;
        _linkKnown = false;
        _interrupted = true;                            // nothing can have been lost yet
        _interruptSource->enable();                     // first: an edge that comes before it would be lost
        _gem.start();
        timerFired(_timer.get());
        PullModel::start(_interface, 0);
    }
    return kIOReturnSuccess;
}

/// Options from the sysctl, while the GEM is stopped: before it starts in enable().
void RP1Ethernet::applyOptions(uint32_t options)
{
    _options = options;
    setProperty("Options", _options, 32);
    _gem.setMemory(_rings.area, (_options & 4) != 0 ? _cachedReceiveBuffers.area : _receiveBuffers.area, _transmitBuffers.area);
    _gem.setOptions({ .checkReceived = (_options & 1) != 0, .makeChecksums = (_options & 2) != 0, .cachedBuffers = (_options & 4) != 0 });
    const bool phy = offerAll();
    // The stack asks for checksums by what the interface offers; the family read that only once, from getChecksumSupport().
    constexpr ifnet_offload_t sums = IFNET_CSUM_IP | IFNET_CSUM_TCP | IFNET_CSUM_UDP | IFNET_CSUM_TCPIPV6 | IFNET_CSUM_UDPIPV6;
    ifnet_t ifnet = _interface != nullptr ? _interface->getIfnet() : nullptr;
    errno_t offload = ENXIO;
    if (ifnet != nullptr) {
        const ifnet_offload_t now = ifnet_offload(ifnet);
        offload = ifnet_set_offload(ifnet, (_options & 2) != 0 ? now | sums : now & ~sums);
    }
    if (!phy) {
        PiError("the PHY did not take the options: they are written again until it does");
    }
    PiDetail("options now %x%s", _options, offload == 0 ? "" : "; the stack's checksums are as they were");
    _linkKnown = false;
}

/// The PHY offers EEE or not, as the options say, and the speeds of the medium, and negotiates again
bool RP1Ethernet::offerAll()
{
    _offerOwed = !PHY::offerAll(_gem, (_options & 8) != 0 ? 0 : _energyAsReset, _offer);
    return !_offerOwed;
}

IOReturn RP1Ethernet::disable(IONetworkInterface *)
{
    if (_enabled) {
        PullModel::stop(_interface, 0);
        PullModel::flush(_interface, 0);
        _timer->cancelTimeout();
        _watch->cancelTimeout();
        _watching = false;
        _interruptSource->disable();
        _enabled = false;
        if (_wakeAsked && _gem.listen() && askInSleep(true)) {
            _listening = true;
            PiBasic("listens for a magic packet while macOS sleeps");
        } else {
            _gem.stop();
        }
    }
    return kIOReturnSuccess;
}

// MARK: - Sleep

// In sleep this board's kernel switches nothing off but the other cores, so the GEM can go on receiving. A packet's interrupt would wake the machine whatever
// is in it, and most packets to everybody are no magic ones. So the interrupt stays off, as the family leaves it, and the kernel asks this every 30 ms
// instead (XNU, osfmk/arm64/machine_routines_bcm2712.c), with interrupts off and all else standing still.
UInt32 RP1Ethernet::lookForMagicPacket(void *driver)
{
    auto *self = static_cast<RP1Ethernet *>(driver);
    self->_gem.look([self](const uint8_t *data, uint32_t length, GEM::Checked) {
        self->_woken = self->_woken || MagicPacket::isIn(data, length, self->_address.bytes);
        return true;
    });
    return self->_woken ? 2 : 0;                            // the network
}

/// False: this kernel does not ask, or all its places are taken.
bool RP1Ethernet::askInSleep(bool on)
{
    OSSharedPtr<const OSSymbol> name(OSSymbol::withCStringNoCopy("bcm2712-wake-check"), OSNoRetain);
    return name && getPlatform()->callPlatformFunction(name.get(), false, reinterpret_cast<void *>(&RP1Ethernet::lookForMagicPacket), this,
        reinterpret_cast<void *>(on ? 1ul : 0ul), const_cast<char *>("Enet.MagicPacket")) == kIOReturnSuccess;
}

/// The family calls enable() while the machine wakes. The kernel has told the root power domain who woke it; a magic packet asks for the whole machine.
void RP1Ethernet::endListening()
{
    if (!_listening)
        return;
    _listening = false;
    askInSleep(false);
    if (_woken) {
        _woken = false;
        PiBasic("a magic packet has woken the machine");
        getPMRootDomain()->requestUserActive(this, "Enet.MagicPacket");
    }
}

/// Without two states of our own the family says "no power management", and the interface never hears of a sleep. Before one the family calls
/// setWakeOnMagicPacket() and disable(), after it enable(): there is nothing left to do here.
IOReturn RP1Ethernet::registerWithPolicyMaker(IOService *policyMaker)
{
    static IOPMPowerState states[2] = {
        { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    return _kernelAsks ? policyMaker->registerPowerDriver(this, states, 2) : super::registerWithPolicyMaker(policyMaker);
}

IOReturn RP1Ethernet::setPowerState(unsigned long, IOService *)
{
    return kIOPMAckImplied;
}

/// macOS shows "Wake for network access" because of this.
IOReturn RP1Ethernet::getPacketFilters(const OSSymbol *group, UInt32 *filters) const
{
    if (_kernelAsks && group == gIOEthernetWakeOnLANFilterGroup) {
        *filters = kIOEthernetWakeOnMagicPacket;
        return kIOReturnSuccess;
    }
    return super::getPacketFilters(group, filters);
}

/// Before each sleep with true. The family takes it back after each waking, behind enable().
IOReturn RP1Ethernet::setWakeOnMagicPacket(bool active)
{
    _wakeAsked = active;
    return kIOReturnSuccess;
}

IOReturn RP1Ethernet::getChecksumSupport(UInt32 *mask, UInt32 family, bool isOutput)
{
    // The family offers the stack only what is there for both ways. Received packets say for themselves what was checked, so the claim
    // for them does no harm without checkReceived.
    if (family != kChecksumFamilyTCPIP || !_gem.options().makeChecksums) {
        return super::getChecksumSupport(mask, family, isOutput);
    }
    *mask = kChecksumIP | kChecksumTCP | kChecksumUDP | kChecksumTCPIPv6 | kChecksumUDPIPv6;
    return kIOReturnSuccess;
}

/// The fields that the GEM fills in. If it cannot, the kernel does it here and there are none.
Checksum::Fields RP1Ethernet::prepareChecksums(mbuf_t packet, uint32_t length)
{
    uint8_t headers[Checksum::kHeaders] = { };
    if (!_gem.options().makeChecksums || mbuf_copydata(packet, 0, IOMin(length, uint32_t(sizeof(headers))), headers) != 0) {
        return { };
    }
    const Checksum::Fields fields = Checksum::find(headers, length);
    UInt32 demand = 0;
    getChecksumDemand(packet, kChecksumFamilyTCPIP, &demand);
    if (!fields.found() && demand != 0) {
        const bool tagged = headers[12] == 0x81 && headers[13] == 0x00;
        const uint32_t offset = tagged ? 18 : 14;
        mbuf_outbound_finalize(packet, headers[offset - 2] == 0x86 && headers[offset - 1] == 0xdd ? PF_INET6 : PF_INET, offset);
    }
    return fields;
}

/// Is there a free place in the ring, if need be after taking out what has been sent?
bool RP1Ethernet::makeRoom()
{
    if (_gem.full()) {
        GEM::Report report;
        _gem.reap(report);
        account(report);
    }
    return !_gem.full();
}

/// The ring is full, and outputStart() is about to wait for an interrupt: is it sure to come?
bool RP1Ethernet::roomAfterAll()
{
    GEM::Report report;
    const bool room = _gem.roomAfterAll(report);
    account(report);
    count(_counts.fulls, room ? 0 : 1);
    return room;
}

/// The kernel has packets for us. What does not fit into the ring stays in the kernel's queue, which slows the senders down; interruptOccurred() asks for it.
///
/// The family calls this with the work loop's gate closed, and again at once after kIOReturnSuccess as long as the kernel's queue is not empty, also if nothing
/// was taken from it. So it never returns that: a queue that gives nothing for now (a limit of the interface's speed, a shutdown) would keep the gate closed for
/// good. After any other error the kernel calls when the next packet comes or the limit allows one.
IOReturn RP1Ethernet::outputStart(IONetworkInterface *interface, IOOptionBits)
{
    constexpr uint32_t kMostAtOnce = 128;               // then the gate opens for what has come in: small packets can leave as fast as they are copied
    if (!_enabled) {
        return kIOReturnOffline;                        // the thread was on its way here when disable() ran
    }
    if (!_gem.running()) {
        return kIOReturnNoResources;                    // checkGEM() signals when it runs again, and only after this answer that wakes the thread
    }
    if (_pause == Pause::turn || (_pause == Pause::full && !_gem.halfEmpty())) {
        return kIOReturnNoResources;                    // each new packet calls this, too, and would mostly be here before the work loop has woken up
    }
    _pause = Pause::none;
    _gem.setMost(queue());
    uint32_t sent = 0;
    while (sent < kMostAtOnce && (makeRoom() || roomAfterAll())) {
        mbuf_t packet = nullptr;
        if (PullModel::fetch(interface, 1, &packet, nullptr, nullptr, nullptr) != kIOReturnSuccess || packet == nullptr) {
            return kIOReturnNoFrames;
        }
        sent += send(packet);
    }
    if (sent < kMostAtOnce) {
        _pause = Pause::full;                           // packets are in the ring, so an interrupt comes
    } else {
        _pause = Pause::turn;
        _interruptSource->interruptOccurred(nullptr, nullptr, 0);   // the work loop's turn, now: the GEM's interrupt may be long in coming if the other end has it wait
    }
    return kIOReturnNoResources;
}

/// Into the ring, which has room, with a copy. False: it could not be sent, and is gone.
bool RP1Ethernet::send(mbuf_t packet)
{
    const size_t length = mbuf_pkthdr_len(packet);
    bool sent = false;
    if (length <= (GEMDevice::kBuffersSize / (GEMDevice::kMost + 1))) {
        const Checksum::Fields fields = prepareChecksums(packet, static_cast<uint32_t>(length));
        sent = _gem.send(static_cast<uint32_t>(length), [packet, length, &fields](uint8_t *buffer) {
            if (mbuf_copydata(packet, 0, length, buffer) != 0) {
                return false;
            }
            Checksum::clear(buffer, fields);
            return true;
        });
    }
    if (sent && !_watching) {
        watch(1);
    }
    countOutput(sent ? 1 : 0, sent ? 0 : 1);
    freePacket(packet);
    return sent;
}

// MARK: - Interrupts

void RP1Ethernet::interruptOccurred(IOInterruptEventSource *, int)
{
    _interrupted = true;
    if (_enabled) {
        serve();
    }
}

/// Looks again after so many milliseconds. The GEM misses a start that comes while it is just stopping. serve() repeats it after each packet that goes out; but should the
/// last of these come too early as well, no interrupt follows, and what waits would stay until the next packet. No document says that this cannot be.
void RP1Ethernet::watch(uint32_t milliseconds)
{
    _watching = true;
    _waited = !_gem.empty();
    _watchedFor = milliseconds;
    _sentBefore = _sent;
    _watch->setTimeoutMS(milliseconds);
}

void RP1Ethernet::watchFired(IOTimerEventSource *)
{
    constexpr uint32_t kLongest = 64;                   // ms, if nothing moves at all, as without a link
    constexpr uint32_t kMany = 8, kFew = 4;             // in a millisecond. A stream that comes in at 1000 Mbit/s has us send about 18
    _watching = false;
    const uint64_t now = microseconds();
    count(_counts.busyFor, _gem.busy() ? now - _busyFrom : 0);
    _busyFrom = now;
    if (!_enabled || (!_gem.empty() && serve().gone)) {
        return;
    }
    const uint32_t gone = _sent - _sentBefore;
    const bool busy = sparing() && _watchedFor == 1 && gone >= (_gem.busy() ? kFew : kMany);
    count(_counts.busyTimes, busy && !_gem.busy() ? 1 : 0);
    _gem.setBusy(busy);
    if (_gem.empty() && !_gem.busy()) {
        return;
    }
    if (gone != 0 || !_waited) {
        watch(1);                                       // a busy GEM needs this also with an empty ring: nothing else finds out that it is not busy any more
        return;                                         // and then what waits now came later than that, and has not stood still
    }
    // Not one packet has gone out in all that time. At 1000 Mbit/s a millisecond is enough for 80 of the longest
    _standstills += _watchedFor == 1 && _linkKnown && _link.megabits == 1000;
    watch(_watchedFor * 2 > kLongest ? kLongest : _watchedFor * 2);
}

/// The GEM's turn, for an interrupt or because something has waited for long
GEM::Report RP1Ethernet::serve()
{
    const GEM::Report report = _gem.service([this](const uint8_t *data, uint32_t length, GEM::Checked checked) {
        constexpr uint32_t shift = 2;                   // the IP header on a multiple of four
        mbuf_t packet = allocatePacket(length + shift);
        if (packet == nullptr) {
            return false;
        }
        mbuf_adj(packet, shift);
        memcpy(mbuf_data(packet), data, length);
        if (checked != GEM::Checked::nothing) {
            const UInt32 right = kChecksumIP | (checked == GEM::Checked::tcp ? kChecksumTCP : checked == GEM::Checked::udp ? kChecksumUDP : 0);
            setChecksumResult(packet, kChecksumFamilyTCPIP, right, right);
        }
        _interface->inputPacket(packet, length, IONetworkInterface::kInputOptionQueuePacket);
        return true;
    });
    count(_counts.passes, 1);
    count(_counts.idlePasses, report.received + report.receiveErrors + report.noMemory == 0 ? 1 : 0);
    account(report);
    adaptGap(report);
    if (report.received != 0) {
        _interface->flushInputQueue();
    }
    if (report.fatal != 0) {
        PiErrorOnce(_restarts, "the GEM had to start again (interrupts %x); from here on only the property Restarts counts", report.fatal);
        setProperty("Restarts", _restarts, 32);
    }
    if (report.gone) {
        PiErrorOnce(_silent, "RP1 does not answer");
    }
    if (_pause == Pause::turn || (_pause == Pause::full && _gem.halfEmpty())) {
        _pause = Pause::none;
        PullModel::signal(_interface, 0);
    }
    return report;
}

uint64_t RP1Ethernet::microseconds()
{
    uint64_t nanoseconds;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
    return nanoseconds / 1000;
}

/// The gap between two interrupts that fits what comes in
void RP1Ethernet::adaptGap(const GEM::Report &report)
{
    const bool ran = _stream.runs();
    const uint32_t passed = _stream.look(microseconds(), report.received + report.receiveErrors + report.noMemory, report.receivedBytes, report.noBuffer);
    if (passed == 0) {
        return;
    }
    const uint32_t own = gap(), longer = streamGap();
    count(_counts.longGap, ran && _gem.gap() > own ? passed : 0);
    const uint32_t wanted = _stream.runs() && longer > own ? longer : own;
    if (wanted != _gem.gap()) {
        _gem.setGap(wanted);
    }
}

/// For netstat and Activity Monitor. IONetworkStats, which the family wants for this, stays 0: its if_output() takes the difference to what it saw last without a
/// lock, and when two threads send at once that can be negative: it then adds almost 2^32 packets, and on a Pi
/// that is not rare. When both see the same old value, it counts packets twice.
void RP1Ethernet::countOutput(UInt32 packets, UInt32 errors)
{
    ifnet_stat_increment_out(_interface->getIfnet(), packets, 0, errors);      // the bytes the family counts itself
}

void RP1Ethernet::account(const GEM::Report &report)
{
    _sent += report.sent + report.sendErrors;
    count(_counts.received, report.received);
    count(_counts.sent, report.sent);
    count(_counts.noBuffer, report.noBuffer);
    count(_counts.overruns, report.overruns);
    if (report.receiveErrors != 0) {
        // Only the errors: since the kernel keeps the packets that go out (PullModel), it also counts by itself what comes in.
        ifnet_stat_increment_in(_interface->getIfnet(), 0, 0, report.receiveErrors);
    }
    if (report.sendErrors != 0) {
        countOutput(0, report.sendErrors);
    }
    _ethernetCounters->dot3RxExtraEntry.resourceErrors += report.noMemory;
    _ethernetCounters->dot3RxExtraEntry.overruns += report.noBuffer + report.overruns;
}

// MARK: - The link

bool RP1Ethernet::publishMedia()
{
    static constexpr IOMediumType types[] = {
        kIOMediumEthernetAuto,
        kIOMediumEthernet10BaseT | kIOMediumOptionHalfDuplex, kIOMediumEthernet10BaseT | kIOMediumOptionFullDuplex,
        kIOMediumEthernet100BaseTX | kIOMediumOptionHalfDuplex, kIOMediumEthernet100BaseTX | kIOMediumOptionFullDuplex,
        kIOMediumEthernet1000BaseT | kIOMediumOptionFullDuplex,
    };
    _media.reset(OSDictionary::withCapacity(sizeof(types) / sizeof(types[0])), OSNoRetain);
    if (!_media) {
        return false;
    }
    for (IOMediumType type : types) {
        OSSharedPtr<IONetworkMedium> medium(IONetworkMedium::medium(type, 0), OSNoRetain);
        if (!medium || !IONetworkMedium::addMedium(_media.get(), medium.get())) {
            return false;
        }
    }
    return publishMediumDictionary(_media.get()) &&
        setSelectedMedium(IONetworkMedium::getMediumWithType(_media.get(), kIOMediumEthernetAuto));
}

/// "Automatic" offers every speed; another medium only its own, and the switch follows. Also while the interface is down. The link stays as it is if
/// nothing changes: macOS may well select "automatic" by itself.
IOReturn RP1Ethernet::selectMedium(const IONetworkMedium *medium)
{
    if (medium == nullptr) {
        return kIOReturnBadArgument;
    }
    const IOMediumType type = medium->getType();
    const bool full = (type & kIOMediumOptionFullDuplex) != 0;
    uint32_t megabits = 0;
    switch (type & (kIOMediumNetworkTypeMask | kIOMediumSubTypeMask)) {
    case kIOMediumEthernetAuto: break;
    case kIOMediumEthernet10BaseT: megabits = 10; break;
    case kIOMediumEthernet100BaseTX: megabits = 100; break;
    case kIOMediumEthernet1000BaseT: megabits = 1000; break;
    default: return kIOReturnUnsupported;
    }
    return getCommandGate()->runActionBlock(^IOReturn {     // the PHY is the work loop's
        const PHY::Offer offer = megabits != 0 ? PHY::Offer::only(megabits, full) : PHY::Offer::everything();
        if (offer == _offer && !_offerOwed) {
            setSelectedMedium(medium);
            return kIOReturnSuccess;
        }
        if (!PHY::negotiate(_gem, offer)) {
            _offerOwed = true;                          // some of the new offer may be there: back to _offer
            PiError("the medium cannot be selected: the PHY does not answer");
            return kIOReturnIOError;
        }
        _offer = offer;
        setSelectedMedium(medium);
        if (megabits != 0) {
            PiDetail("offers %u Mbit/s, %s duplex, and nothing else", megabits, full ? "full" : "half");
            if (_partner.known() && !_partner.offers(megabits, full)) {
                PiBasic("the other end did not offer %u Mbit/s, %s duplex: expect no link until another speed is selected", megabits, full ? "full" : "half");
            }
        } else {
            PiDetail("offers every speed");
        }
        return kIOReturnSuccess;
    });
}

/// What the PHY has for the delays of its two clocks. No data sheet of this chip is public, and those of its relatives do not name the same bit for the receive clock.
/// The writes only choose which of several registers the next read shows (B50610-DS07, "register 18h, shadow 111" and "register 1Ch"); they change no setting.
void RP1Ethernet::logDelays(const char *when)
{
    uint16_t miscellaneous = 0, clocks = 0;
    if (_gem.phyWrite(0x18, 0x7007) && _gem.phyRead(0x18, miscellaneous) && _gem.phyWrite(0x1c, 0x0c00) && _gem.phyRead(0x1c, clocks)) {
        PiDetail("the PHY's delays, %s: 18h %04x, 1Ch %04x", when, miscellaneous, clocks);
    } else {
        PiDetail("the PHY's delays, %s: no answer", when);
    }
}

/// How long one access to the PHY takes: 64 bits at the GEM's clock divided by what the configuration says. No document says how fast that clock is in RP1. Interrupts are off for some
/// 60 us, once, at the start. The GEM's registers are used directly: 0x034 for the access, bit 2 of 0x008 for its end (SAMA7G5, 68.8.3 and 68.8.13).
void RP1Ethernet::logManagementClock()
{
    static constexpr uint16_t kDividers[8] = { 8, 16, 32, 48, 64, 96, 128, 224 };
    const uint32_t divider = kDividers[_registers.read(0x004) >> 18 & 7];
    uint64_t shortest = ~0ull;
    for (int i = 0; i < 3; i++) {
        const boolean_t interrupts = ml_set_interrupts_enabled(FALSE);
        const uint64_t before = mach_absolute_time();
        _registers.write(0x034, 1u << 30 | 2u << 28 | 1u << 23 | 1u << 18 | 2u << 16);         // reads register 1 of the PHY at address 1
        (void)_registers.read(0x008);
        for (int looks = 0; looks < 400 && !(_registers.read(0x008) & 1u << 2); looks++) { }
        uint64_t nanoseconds;
        absolutetime_to_nanoseconds(mach_absolute_time() - before, &nanoseconds);
        ml_set_interrupts_enabled(interrupts);
        shortest = nanoseconds < shortest ? nanoseconds : shortest;
        (void)_registers.read(0x034);
    }
    PiDetail("an access to the PHY takes %llu ns with the divider %u: the GEM's clock is about %llu MHz", shortest, divider, shortest != 0 ? 64ull * divider * 1000 / shortest : 0);
}

/// Packets that came over the wire damaged: the GEM drops them by itself and counts them (FreeBSD's if_cgem_hw.h: check sequence, symbols, alignment). A read clears its counters.
void RP1Ethernet::countDamaged()
{
    uint32_t now = 0;
    static constexpr uint32_t kCounters[] = { 0x190, 0x198, 0x19c };
    for (uint32_t at : kCounters) {
        const uint32_t value = _registers.read(at);
        now += value != ~0u ? value : 0;
    }
    if (now != 0) {
        _damaged += now;
        setProperty("DamagedPackets", _damaged, 64);
        GEM::Report report;
        report.receiveErrors = now;
        account(report);
    }
}

void RP1Ethernet::timerFired(IOTimerEventSource *)
{
    checkGEM();                                         // first: a link that is told as active must carry packets
    if (_offerOwed && offerAll()) {
        PiBasic("the PHY has taken the options and the medium after all");
    }
    checkLink();
    countDamaged();
    if (_standstills != _standstillsTold) {
        _standstillsTold = _standstills;
        setProperty("Standstills", _standstills, 32);
    }
    adaptGap({ });                                      // also if nothing comes in any more
    if (_gem.options().checkReceived) {
        GEM::Report report;
        report.receiveErrors = _gem.checksumErrors();
        account(report);
    }
    _timer->setTimeoutMS(1000);
}

/// Whether the GEM needs help. After a second without an interrupt one may have been lost. RP1 then sends no more until that one is acknowledged, which enable() does;
/// where none was lost this does no harm.
void RP1Ethernet::checkGEM()
{
    if (!_interrupted) {
        serve();
        _interruptSource->enable();
    }
    _interrupted = false;
    if (!_gem.stillRuns()) {
        if (!_gem.start()) {
            PiErrorOnce(_silent, "RP1 does not answer");
            return;
        }
        _pause = Pause::none;
        PullModel::signal(_interface, 0);
    }
    if (_silent != 0) {
        _silent = 0;
        PiBasic("RP1 answers again, and the GEM has started anew");
    }
}

void RP1Ethernet::checkLink()
{
    constexpr uint32_t kMostUnread = 3;                 // one look without an answer says nothing, and macOS would leave the network for it
    PHY::Link link = _link;
    if (!_gem.running() || !PHY::readLink(_gem, link)) {
        if (++_linkUnread == kMostUnread) {
            _link = { };
            _linkKnown = false;
            setLinkStatus(kIONetworkLinkValid);
            PiError("the PHY does not answer: the link counts as down");
        }
        return;
    }
    _linkUnread = 0;
    if (_linkKnown && link == _link) {
        return;
    }
    _link = link;
    _linkKnown = true;
    if (link.megabits == 0) {
        setLinkStatus(kIONetworkLinkValid);
        PiBasic("link down");
        return;
    }
    _gem.setLink(link);
    const IOMediumType speed = link.megabits == 1000 ? kIOMediumEthernet1000BaseT :
        link.megabits == 100 ? kIOMediumEthernet100BaseTX : kIOMediumEthernet10BaseT;
    const IOMediumType duplex = link.fullDuplex ? kIOMediumOptionFullDuplex : kIOMediumOptionHalfDuplex;
    setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, IONetworkMedium::getMediumWithType(_media.get(), speed | duplex),
        link.megabits * 1'000'000ull);
    PHY::Energy energy;
    const bool known = PHY::readEnergy(_gem, energy);
    PiBasic("link up, %u Mbit/s, %s duplex%s, EEE %s (%x, %x)", link.megabits, link.fullDuplex ? "full" : "half", link.pause ? ", pause" : "",
        !known ? "unknown" : energy.agreed(link) ? "on" : "off", energy.advertised, energy.partner);
    uint16_t seen[6] = { };
    static constexpr uint32_t kSeen[6] = { 0x19, 1, 4, 5, 9, 10 };
    for (unsigned i = 0; i < 6; i++) {
        _gem.phyRead(kSeen[i], seen[i]);
    }
    _gem.phyRead(1, seen[1]);                           // keeps a lost link until it is read, so only the second look tells the present
    PiDetail("the PHY with this link: 19h %04x, 1 %04x, 4 %04x, 5 %04x, 9 %04x, 10 %04x; CLKGEN %03x", seen[0], seen[1], seen[2], seen[3], seen[4], seen[5], _settings.read(0x14));
    logDelays("with this link");
    PHY::Partner partner;
    if (_offer == PHY::Offer::everything() && PHY::readPartner(_gem, partner) && partner != _partner) {
        _partner = partner;
        PiDetail("the other end offers%s%s%s%s%s (%x, %x)", partner.offers(10, false) ? " 10 half" : "", partner.offers(10, true) ? " 10 full" : "",
            partner.offers(100, false) ? " 100 half" : "", partner.offers(100, true) ? " 100 full" : "", partner.offers(1000, true) ? " 1000 full" : "",
            partner.base, partner.gigabit);
    }
}

// MARK: - IOEthernetController

IOReturn RP1Ethernet::getHardwareAddress(IOEthernetAddress *address)
{
    *address = _address;
    return kIOReturnSuccess;
}

// The base class knows promiscuous mode and multicast groups, but not "all multicast" (IFF_ALLMULTI), which a multicast router sets.

IOReturn RP1Ethernet::getPacketFilters(UInt32 *filters) const
{
    const IOReturn result = super::getPacketFilters(filters);
    if (result == kIOReturnSuccess) {
        *filters |= kIOPacketFilterMulticastAll;
    }
    return result;
}

IOReturn RP1Ethernet::enablePacketFilter(const OSSymbol *group, UInt32 filter, UInt32 enabledFilters, IOOptionBits options)
{
    if (group == gIONetworkFilterGroup && filter == kIOPacketFilterMulticastAll) {
        _gem.setAllMulticast(true);
        return kIOReturnSuccess;
    }
    return super::enablePacketFilter(group, filter, enabledFilters, options);
}

IOReturn RP1Ethernet::disablePacketFilter(const OSSymbol *group, UInt32 filter, UInt32 enabledFilters, IOOptionBits options)
{
    if (group == gIONetworkFilterGroup && filter == kIOPacketFilterMulticastAll) {
        _gem.setAllMulticast(false);
        return kIOReturnSuccess;
    }
    return super::disablePacketFilter(group, filter, enabledFilters, options);
}

IOReturn RP1Ethernet::setPromiscuousMode(bool active)
{
    _gem.setPromiscuous(active);
    return kIOReturnSuccess;
}

IOReturn RP1Ethernet::setMulticastMode(bool)
{
    return kIOReturnSuccess;                            // the filter is always on; setMulticastList() says what passes
}

IOReturn RP1Ethernet::setMulticastList(IOEthernetAddress *addresses, UInt32 count)
{
    static_assert(sizeof(IOEthernetAddress) == 6);
    _gem.setMulticast(reinterpret_cast<const uint8_t *>(addresses), count);
    return kIOReturnSuccess;
}
