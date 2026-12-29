//
//  RP1.cpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <pexpert/pexpert.h>
#include "RP1.hpp"
#include "Log.hpp"
#include "RP1Nub.hpp"

#define super IOService
OSDefineMetaClassAndStructors(RP1, IOService)

PI_LOG_LEVEL;

/// How long the USB ports are without power, in milliseconds. How fast the voltage falls depends on what is plugged in; of three devices on a Pi the slowest was gone after 28 ms.
static constexpr uint32_t kPortsOff = 1000;

namespace {

/// A property of the device tree that is 32-bit numbers. None if it is not there; `whole` is false if it is not whole numbers.
struct Words {
    const uint32_t *words = nullptr;
    size_t count = 0;
    bool whole = true;

    Words(const IORegistryEntry *entry, const char *name)
    {
        auto data = OSDynamicCast(OSData, entry->getProperty(name));
        if (data != nullptr) {
            words = static_cast<const uint32_t *>(data->getBytesNoCopy());
            count = data->getLength() / sizeof(uint32_t);
            whole = data->getLength() % sizeof(uint32_t) == 0;
        }
    }
};

} // namespace

static const char *holderOf(const IORegistryEntry *entry, const char *name)
{
    auto text = OSDynamicCast(OSData, entry->getProperty("pins-name"));
    return RP1Chip::holderName(text != nullptr ? text->getBytesNoCopy() : nullptr, text != nullptr ? text->getLength() : 0, name);
}

/// What keeps a child from being published although its own node is right: another driver's node for the same device.
static bool isThereTwice(const IORegistryEntry *entry, IORegistryEntry *neighbours, bool report)
{
    OSObject *property = entry->getProperty("replaces");
    if (property == nullptr) {
        return false;
    }
    const char *name = entry->getName(gIODTPlane);
    auto old = OSDynamicCast(OSData, property);
    const RP1Chip::Names names(old != nullptr ? static_cast<const char *>(old->getBytesNoCopy()) : nullptr, old != nullptr ? old->getLength() : 0);
    if (!names.valid() || neighbours == nullptr) {
        if (report) {
            PiError("%s: refused: `replaces` cannot be checked", name);
        }
        return true;
    }
    for (const char *each = names.next(); each != nullptr; each = names.next(each)) {
        OSSharedPtr<IORegistryEntry> found(neighbours->childFromPath(each, gIODTPlane), OSNoRetain);
        if (found) {
            if (report) {
                PiError("%s: refused: another driver's node `%s` is there too", name, each);
            }
            return true;
        }
    }
    return false;
}

/// The children of RP1's node. A list, since each nub takes its node's place among them.
static OSSharedPtr<OSArray> copyChildren(IOService *provider)
{
    OSSharedPtr<OSArray> entries(OSArray::withCapacity(8), OSNoRetain);
    OSSharedPtr<OSIterator> children(provider->getChildIterator(gIODTPlane), OSNoRetain);
    while (OSObject *next = entries && children ? children->getNextObject() : nullptr) {
        if (OSDynamicCast(IORegistryEntry, next) != nullptr) {
            entries->setObject(next);
        }
    }
    return entries;
}

bool RP1::start(IOService *provider)
{
    PiLogStart();
    if (!super::start(provider)) {
        return false;
    }
    _claims = IONew(RP1Chip::Claims, 1);
    _linkLock = IOLockAlloc();
    if (_claims == nullptr || _linkLock == nullptr || !mapRegisters(provider)) {
        stop(provider);
        return false;
    }
    new (_claims) RP1Chip::Claims();
    const uint32_t chip = DeviceRegisters(_maps[peripherals]).read(0);      // sysinfo's first register
    if (chip == ~0u) {
        PiError("RP1 does not answer at 0x%llx: no devices", _ranges[peripherals].address);
        stop(provider);
        return false;
    }
    PiBasic("RP1 (%08x) at 0x%llx", chip, _ranges[peripherals].address);
    uint32_t testing = 0;
    _testing = PE_parse_boot_argn("rp1-test", &testing, sizeof(testing)) && testing == 1;
    if (_testing) {
        PiBasic("rp1-test=1: administrators can make a false over-current, and take the USB ports' power away");
    }
    _portsOff = kPortsOff;
    uint32_t portsOff;
    if (PE_parse_boot_argn("rp1-usb-off", &portsOff, sizeof(portsOff))) {
        _portsOff = portsOff < 5000 ? portsOff : 5000;
    }
    (void)PE_parse_boot_argn("rp1-usb-ignore", &_portsIgnored, sizeof(_portsIgnored));
    _uart0Free = provider->getProperty("uart0-free") != nullptr;
    findMasters(provider);
    logState();                         // before anything is written
    if (_uart0Free) {
        PiBasic("the kernel has no console on UART0, says `uart0-free`: its registers, its interrupt and the pins 14 and 15 may be given away");
    } else {
        const auto input = RP1Chip::ConsoleInput::pullUp(DeviceRegisters(_maps[peripherals]));
        if (input.before != input.now) {
            PiDetail("the console's input, pin 15, has a pull-up now: pad was 0x%x, is 0x%x", input.before, input.now);
        }
    }
    prepareInterrupts(provider);        // before any nub: IOKit waits without end for a controller that is not there
    publishDevices(provider);
    registerService();
    return true;
}

IOReturn RP1::setProperties(OSObject *properties)
{
    auto dictionary = OSDynamicCast(OSDictionary, properties);
    auto time = dictionary != nullptr ? OSDynamicCast(OSNumber, dictionary->getObject("TestOverCurrent")) : nullptr;
    const auto powerOff = dictionary != nullptr && time == nullptr ? OSDynamicCast(OSNumber, dictionary->getObject("TestPortPower")) : nullptr;
    if (_testing && powerOff != nullptr) {
        const IOReturn allowed = IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator);
        const uint64_t off = powerOff->unsigned64BitValue();
        return allowed != kIOReturnSuccess ? allowed : off == 0 || off > 5000 ? kIOReturnBadArgument : cyclePortPower(static_cast<uint32_t>(off), false);
    }
    if (!_testing || time == nullptr) {
        return super::setProperties(properties);
    }
    if (const IOReturn result = IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator); result != kIOReturnSuccess) {
        return result;
    }
    const uint64_t milliseconds = time->unsigned64BitValue();
    if (milliseconds == 0 || milliseconds > 2000) {
        return kIOReturnBadArgument;
    }
    if (!OSCompareAndSwap(0, 1, &_testRuns)) {
        return kIOReturnBusy;
    }
    const DeviceRegisters registers(_maps[peripherals]);
    RP1Chip::FalseOverCurrent<DeviceRegisters> test(registers);
    const bool begun = test.begin();
    if (begun) {
        IOSleep(1);
        const bool seen = test.isSeen();
        PiBasic("test: a false over-current for %llu ms, %s", milliseconds, seen ? "the controllers see it" : "BUT THE CONTROLLERS DO NOT SEE IT");
        IOSleep(static_cast<unsigned>(milliseconds));           // no signal ends this: the pin gets its input back in any case
        test.end();
        PiBasic("test: the false over-current is over");
    } else {
        PiError("test: no false over-current: pin %u does not have its function", test.kPin.number);
    }
    OSCompareAndSwap(1, 0, &_testRuns);
    return begun ? kIOReturnSuccess : kIOReturnNotReady;
}

/// Whether the node is a USB controller's.
bool RP1::isUSB(IORegistryEntry *entry) const
{
    const Words reg(entry, "reg");
    RP1Chip::Device device;
    if (device.parse(reg.words, reg.count, nullptr, 0, nullptr, 0) != RP1Chip::Status::ok) {
        return false;
    }
    for (size_t i = 0; i < _masterCount; i++) {
        if (_masters[i].kind == RP1Chip::Leftover::xHCI && device.has(_masters[i].offset)) {
            return true;
        }
    }
    return false;
}

/// While macOS runs. The controllers see that the devices are gone, and that they come.
/// Seconds since the start of macOS
static uint64_t uptime()
{
    uint64_t nanoseconds = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
    return nanoseconds / NSEC_PER_SEC;
}

void RP1::readPorts(RP1Chip::PortStates (&states)[kControllers]) const
{
    size_t number = 0;
    for (size_t i = 0; i < _masterCount && number < kControllers; i++) {
        if (_masters[i].kind == RP1Chip::Leftover::xHCI) {
            states[number++] = RP1Chip::PortStates::read(DeviceRegisters(_maps[peripherals]), _masters[i].offset);
        }
    }
}

/// At the end of a time without power, before it comes back
void RP1::logCut(const RP1Chip::PortStates (&before)[kControllers]) const
{
    RP1Chip::PortStates end[kControllers] = { };
    readPorts(end);
    for (size_t i = 0; i < kControllers; i++) {
        const auto seen = RP1Chip::CutSeen::judge(before[i], end[i]);
        PiDetail("USB controller %lu without the ports' power: %s (ports 0x%x before, 0x%x at the end)", i, RP1Chip::CutSeen::describe(seen.verdict), seen.before, seen.still);
        for (uint32_t port = 1; port <= RP1Chip::PortStates::kShown; port++) {
            if ((seen.before & RP1Chip::bit(port)) != 0) {
                PiDetail("USB controller %lu, port %u: %08x before, %08x at the end", i, port, before[i].status[port - 1], end[i].status[port - 1]);
            }
        }
    }
}

/// `forDevice`: because a device hangs, which has a limit. An administrator's test has none.
IOReturn RP1::cyclePortPower(uint32_t milliseconds, bool forDevice)
{
    if (!OSCompareAndSwap(0, 1, &_testRuns)) {
        return kIOReturnBusy;
    }
    if (forDevice && !_powerCuts.mayBegin(uptime())) {
        OSCompareAndSwap(1, 0, &_testRuns);
        return kIOReturnNotPermitted;
    }
    const DeviceRegisters registers(_maps[peripherals]);
    RP1Chip::PortPower<DeviceRegisters> power(registers);
    const bool can = power.isTheControllers();
    if (can) {
        RP1Chip::PortStates before[kControllers] = { };
        readPorts(before);
        power.off();
        IOSleep(milliseconds);
        logCut(before);
        power.on();
        if (forDevice) {
            _powerCuts.ended(uptime());
        }
        PiBasic("the USB ports were without power for %u ms", milliseconds);
    } else {
        PiError("the USB ports keep their power: pin %u does not have its function", power.kPin.number);
    }
    OSCompareAndSwap(1, 0, &_testRuns);
    return can ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn RP1::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (name == nullptr || !name->isEqualTo("rp1-cycle-usb-power")) {
        return super::callPlatformFunction(name, wait, p1, p2, p3, p4);
    }
    const uint64_t offset = reinterpret_cast<uint64_t>(p1) - _ranges[peripherals].address, port = reinterpret_cast<uint64_t>(p2);
    if (_portsOff == 0) {
        return kIOReturnUnsupported;
    }
    const DeviceRegisters registers(_maps[peripherals]);
    bool known = false;
    unsigned number = 0;                // of the controllers
    for (size_t i = 0; i < _masterCount; i++) {
        if (_masters[i].kind != RP1Chip::Leftover::xHCI) {
            continue;
        }
        uint32_t connected = RP1Chip::connectedPorts(registers, _masters[i].offset);
        if (_masters[i].offset == offset && port >= 1 && port < 32) {
            known = true;
            connected &= connected == ~0u ? ~0u : ~RP1Chip::bit(static_cast<uint32_t>(port));
        }
        if (connected != ~0u && number < 2) {
            connected &= ~(_portsIgnored >> 16 * number & 0xffff);
        }
        number++;
        if (connected != 0) {
            return kIOReturnBusy;
        }
    }
    return known ? cyclePortPower(_portsOff, true) : kIOReturnBadArgument;
}

void RP1::free()
{
    _interrupts.reset();
    _pinHolders.reset();
    if (_link != nullptr) {
        IODelete(_link, DeviceLink, 1);
        _link = nullptr;
    }
    if (_linkLock != nullptr) {
        IOLockFree(_linkLock);
        _linkLock = nullptr;
    }
    if (_claims != nullptr) {
        IODelete(_claims, RP1Chip::Claims, 1);
        _claims = nullptr;
    }
    for (auto &map : _maps) {
        map.reset();
    }
    super::free();
}

/// Only RP1 itself is necessary. Without one of the others there are neither interrupts nor a way to memory.
bool RP1::mapRegisters(IOService *provider)
{
    auto data = OSDynamicCast(OSData, provider->getProperty("registers"));
    if (data == nullptr || data->getLength() != sizeof(_ranges)) {
        PiError("the node's `registers` are missing or not %u ranges", kBlocks);
        return false;
    }
    memcpy(_ranges, data->getBytesNoCopy(), sizeof(_ranges));
    constexpr uint64_t needed[kBlocks] = { 0x400000, 16 * RP1Chip::kLines, 0x9310, 0x80 };
    for (unsigned i = 0; i < kBlocks; i++) {
        if (_ranges[i].size < needed[i]) {
            continue;
        }
        OSSharedPtr<IOMemoryDescriptor> memory(IOMemoryDescriptor::withAddressRange(_ranges[i].address, _ranges[i].size, kIODirectionInOut, nullptr), OSNoRetain);
        _maps[i].reset(memory ? memory->map(kIOMapInhibitCache) : nullptr, OSNoRetain);
    }
    if (!_maps[peripherals]) {
        PiError("cannot map 0x%llx bytes at 0x%llx", _ranges[peripherals].size, _ranges[peripherals].address);
        return false;
    }
    if (_maps[messageTable] && _maps[bridge] && _maps[mip]) {
        _link = IONew(DeviceLink, 1);
        if (_link != nullptr) {
            new (_link) DeviceLink(DeviceRegisters(_maps[peripherals]), DeviceRegisters(_maps[messageTable]), DeviceRegisters(_maps[bridge]),
                                   DeviceRegisters(_maps[mip]), _ranges[mip].address, KernelClock());
        }
    }
    return true;
}

/// What can write to memory, and whether another driver may have it.
void RP1::findMasters(IOService *provider)
{
    const Words devices(provider, "dma-devices");
    const auto entries = copyChildren(provider);
    IORegistryEntry *neighbours = provider->getParentEntry(gIODTPlane);
    for (size_t i = 0; i + 1 < devices.count; i += 2) {
        const uint32_t offset = devices.words[i], kind = devices.words[i + 1];
        if (_masterCount == sizeof(_masters) / sizeof(_masters[0]) || !RP1Chip::isDevices({ offset, 0x1000 }) ||
            (kind != RP1Chip::Leftover::xHCI && kind != RP1Chip::Leftover::GEM)) {
            PiError("`dma-devices`: 0x%x, kind %u, is left out", offset, kind);
            continue;
        }
        bool ours = false;
        for (unsigned k = 0; entries && k < entries->getCount(); k++) {
            auto entry = static_cast<IORegistryEntry *>(entries->getObject(k));
            const Words reg(entry, "reg");
            RP1Chip::Device device;
            ours = ours || (device.parse(reg.words, reg.count, nullptr, 0, nullptr, 0) == RP1Chip::Status::ok && device.has(offset) &&
                            !isThereTwice(entry, neighbours, false));
        }
        _masters[_masterCount++] = { offset, kind, ours };
    }
}

void RP1::logState() const
{
    if (_maps[bridge]) {
        const auto state = RP1Chip::BridgeState::read(DeviceRegisters(_maps[bridge]));
        PiDetail("found: index %x, command %08x", state.index, state.command);
        for (unsigned i = 0; i < 3; i++) {
            const uint32_t *window = state.windows[i];
            PiDetail("found: window %u %08x %08x -> %08x %08x", i + 1, window[0], window[1], window[2], window[3]);
        }
        for (unsigned i = 0; i < 4; i++) {
            const uint32_t *way = state.outbound[i];
            PiDetail("found: way %u to devices: bus %08x %08x, base and limit %08x, %08x %08x", i, way[0], way[1], way[2], way[3], way[4]);
        }
        PiDetail("found: the port's ranges %08x, %08x %08x %08x; RP1's BARs %08x %08x %08x", state.port[0], state.port[1], state.port[2], state.port[3],
            state.bars[0], state.bars[1], state.bars[2]);
        // The bridge's own receiver of messages. If it is on, at the address of ours, they would end there and not at the MIP
        const DeviceRegisters bridgeItself(_maps[bridge]);
        PiDetail("found: the bridge's own receiver of messages %08x %08x", bridgeItself.read(0x4044), bridgeItself.read(0x4048));
    } else {
        PiError("found: no bridge");
    }
    for (uint32_t clock : RP1Chip::kClockRegisters) {
        PiDetail("found: clock register 0x%x %08x", clock, DeviceRegisters(_maps[peripherals]).read(RP1Chip::kClocks + clock));
    }
    // How fast the filter of the header's pins runs: RP1 Peripherals does not say what the firmware makes of it
    const DeviceRegisters chip(_maps[peripherals]);
    PiDetail("found: ticks of the pins: control %08x, cycles %08x, count %08x", chip.read(0x17403c), chip.read(0x174040), chip.read(0x174044));
    logMasters("found");
}

/// What can write to memory, and whether it runs
void RP1::logMasters(const char *when) const
{
    for (size_t i = 0; i < _masterCount; i++) {
        const auto state = RP1Chip::Leftover::read(DeviceRegisters(_maps[peripherals]), _masters[i].offset, _masters[i].kind);
        PiBasic("%s: %s at 0x%x %s, control %08x, status %08x", when, _masters[i].kind == RP1Chip::Leftover::xHCI ? "xHCI" : "GEM", _masters[i].offset,
            !state.answers ? "does not answer" : state.runs ? "RUNS" : "is quiet", state.control, state.status);
    }
}

void RP1::prepareInterrupts(IOService *provider)
{
    if (_link == nullptr) {
        PiError("no interrupts and no way to memory: the bridge, the MIP or the MSI-X table is missing");
        return;
    }
    const uint64_t table = _ranges[messageTable].address - _ranges[peripherals].address;
    _interrupts = RP1InterruptController::withLink(provider, _link, _linkLock, static_cast<uint32_t>(table));
    if (_interrupts) {
        _interrupts->setMasters(_masters, _masterCount);
        if (_uart0Free) {
            _interrupts->setUART0Free();
        }
        if (!_interrupts->attach(this) || !_interrupts->publish()) {
            _interrupts.reset();
        }
    }
    if (!_interrupts) {
        PiError("no interrupts: the node is not an interrupt controller with %u edges at the GIC", RP1Chip::kLines);
    }
}

void RP1::publishDevices(IOService *provider)
{
    const auto entries = copyChildren(provider);
    if (!entries) {
        return;
    }
    IORegistryEntry *neighbours = provider->getParentEntry(gIODTPlane);
    const Words phandle(provider, "AAPL,phandle");
    unsigned published = 0;
    bool usb = false, foreign = false;  // the second: another driver has one of the USB controllers, and all ports have one switch
    _pinHolders.reset(OSDictionary::withCapacity(4), OSNoRetain);
    uint32_t console = 0;
    for (RP1Chip::Pin pin = { 0 }; pin.number < RP1Chip::kHeaderPins; pin.number++) {
        console |= pin.isConsole() && !_uart0Free ? RP1Chip::bit(pin.number) : 0;
    }
    hold("console", console);
    // The flash may still be on a node beside RP1's, and then no child here names its pins
    static constexpr const char *oldFlash[] = { "nvram-flash", "spi0" };
    for (const char *old : oldFlash) {
        OSSharedPtr<IORegistryEntry> flash(neighbours != nullptr ? neighbours->childFromPath(old, gIODTPlane) : nullptr, OSNoRetain);
        if (flash) {
            hold(holderOf(flash.get(), old), RP1Chip::kFlashPins);
        }
    }
    const DeviceRegisters registers(_maps[peripherals]);
    RP1Chip::PortPower<DeviceRegisters> power(registers);
    RP1Chip::PortStates before[kControllers] = { };
    uint64_t since = 0;                 // when the USB ports lost their power, in microseconds
    // First what needs no memory: it must not wait for a device that has to be halted, or fail with it. The header after those whose pins it has to know. USB last: its ports are without
    // power meanwhile, so that every device begins from nothing, whatever the firmware or the system before did to it. No driver of USB runs yet, so no disk is in use.
    for (unsigned pass = 0; pass < 4; pass++) {
        for (unsigned i = 0; i < entries->getCount(); i++) {
            auto entry = static_cast<IORegistryEntry *>(entries->getObject(i));
            const unsigned turn = isUSB(entry) ? 3 : entry->getProperty("header-pins") != nullptr ? 2 : entry->getProperty("needs-dma") != nullptr ? 1 : 0;
            if (turn == 3 && pass == 0) {
                usb = true;
                foreign = foreign || isThereTwice(entry, neighbours, false);
            }
            if (turn != pass) {
                continue;
            }
            if (pass == 3 && since != 0) {
                const uint64_t passed = (KernelClock().microseconds() - since) / 1000;
                if (passed < _portsOff) {
                    IOSleep(static_cast<unsigned>(_portsOff - passed));
                }
                PiBasic("the USB ports were without power for %llu ms, %llu of them nothing else was to do", (KernelClock().microseconds() - since) / 1000,
                    passed < _portsOff ? _portsOff - passed : 0);
                logCut(before);
                since = 0;
            }
            published += publish(entry, neighbours, phandle.count == 1 ? phandle.words[0] : 0);
        }
        if (pass == 0) {
            readPorts(before);          // as the firmware left them
        }
        // Not before the controllers are halted: they would write to memory that the ports have changed
        if (pass == 0 && usb && !foreign && _portsOff != 0 && openMemory()) {
            [[maybe_unused]] const uint32_t was = power.off();      // not in the line itself: its arguments count only if it is logged
            PiDetail("the USB ports are without power from now on: pin %u was 0x%x", power.kPin.number, was);
            since = KernelClock().microseconds();
        }
    }
    if (power.isOff()) {
        power.on();                     // no USB controller's node has set the pin up
        PiError("no USB controller has the ports' power: it is as it was");
    }
    PiBasic("%u of %u devices published", published, entries->getCount());
}

/// Writes down who has pins of the header.
bool RP1::hold(const char *name, uint32_t pins)
{
    auto more = _pinHolders ? OSDynamicCast(OSNumber, _pinHolders->getObject(name)) : nullptr;     // two devices may have the same `pins-name`
    OSSharedPtr<OSNumber> mask(OSNumber::withNumber(pins | (more != nullptr ? more->unsigned32BitValue() : 0), 32), OSNoRetain);
    return pins == 0 || (_pinHolders && mask && _pinHolders->setObject(name, mask.get()));
}

/// Once, for the first device that needs it.
bool RP1::openMemory()
{
    if (_memory == untried) {
        RP1Chip::LinkStatus status = RP1Chip::LinkStatus::windowRefused;
        for (unsigned attempt = 0; _link != nullptr && attempt < 2; attempt++) {
            IOLockLock(_linkLock);
            status = _link->openMemory(_masters, _masterCount);
            IOLockUnlock(_linkLock);
            if (status != RP1Chip::LinkStatus::doesNotHalt) {
                break;
            }
            // Once, on a Pi, one did not say in 20 ms that it had halted, after a test had changed its settings. Now it has 100
            logMasters(attempt == 0 ? "100 ms after the halt" : "500 ms later");
            if (attempt == 0) {
                IOSleep(500);
            }
        }
        _memory = status == RP1Chip::LinkStatus::ok ? open : failed;
        if (_memory == open) {
            PiBasic("the way to memory is open, at 0x%llx", RP1Chip::kWindow);
        } else {
            PiError("no way to memory: %s", _link != nullptr ? RP1Chip::describe(status) : "no bridge");
        }
    }
    return _memory == open;
}

/// Checks a device's node, sets its clocks and pins, and publishes its nub. Nothing is written for a node that is refused.
bool RP1::publish(IORegistryEntry *entry, IORegistryEntry *neighbours, uint32_t phandle)
{
    const char *name = entry->getName(gIODTPlane);
    if (isThereTwice(entry, neighbours, true)) {
        return false;
    }
    const Words reg(entry, "reg"), clocks(entry, "clocks"), pins(entry, "pins"), lines(entry, "interrupts"), parent(entry, "interrupt-parent");
    if (lines.count != 0 && (!_interrupts || parent.count != 1 || parent.words[0] != phandle)) {
        PiError("%s: refused: %s", name, _interrupts ? "its `interrupt-parent` is not RP1" : "it needs interrupts");
        return false;
    }
    RP1Chip::Device device;
    device.header = entry->getProperty("header-pins") != nullptr;
    device.uart0Free = _uart0Free;
    RP1Chip::Status status = RP1Chip::Status::malformed;
    if (reg.whole && clocks.whole && pins.whole && lines.whole) {
        status = device.parse(reg.words, reg.count, clocks.words, clocks.count, pins.words, pins.count);
    }
    if (status == RP1Chip::Status::ok) {
        status = device.parseLines(lines.words, lines.count);
    }
    if (status == RP1Chip::Status::ok) {
        status = _claims->add(device);
    }
    if (status != RP1Chip::Status::ok) {
        PiError("%s: refused: %s", name, RP1Chip::describe(status));
        return false;
    }
    // Its pins are taken from here on, also if there is no nub in the end
    if (!hold(holderOf(entry, name), device.headerPins())) {
        PiError("%s: no memory for its pins", name);
        return false;
    }
    const bool memoryToo = entry->getProperty("needs-dma") != nullptr;
    if (memoryToo && !openMemory()) {
        PiError("%s: refused: it needs a way to memory", name);
        return false;
    }

    OSSharedPtr<OSArray> memory(OSArray::withCapacity(RP1Chip::Device::kMaxRanges), OSNoRetain);
    for (size_t i = 0; memory && i < device.rangeCount; i++) {
        OSSharedPtr<IODeviceMemory> range(IODeviceMemory::withRange(_ranges[peripherals].address + device.ranges[i].offset, device.ranges[i].length), OSNoRetain);
        if (!range || !memory->setObject(range.get())) {
            memory.reset();
        }
    }
    auto nub = memory ? RP1Nub::withEntry(entry) : nullptr;
    if (!nub || !nub->attach(this)) {
        PiError("%s: no memory for its nub", name);
        return false;
    }
    nub->setDeviceMemory(memory.get());
    nub->setProperty("rp1-nub", true);
    if (device.header) {
        nub->setProperty("pin-holders", _pinHolders.get());
    }
    if (memoryToo) {
        uint64_t window[2] = { RP1Chip::kWindow, RP1Chip::kWindowSize };
        nub->setProperty("dma-window", window, sizeof(window));
    }
    const DeviceRegisters registers(_maps[peripherals]);
    RP1Chip::Device::PinSetting before[RP1Chip::Device::kMaxPins];
    device.readPins(registers, before);
    device.setUp(registers);
    for (size_t i = 0; i < device.pinCount; i++) {
        const RP1Chip::Device::PinSetting &now = device.pins[i], &old = before[i];
        if (old.control != now.control || old.pad != now.pad) {
            PiDetail("%s: pin %u was 0x%x, pad 0x%x; now 0x%x, pad 0x%x", nub->getName(), now.pin.number, old.control, old.pad, now.control, now.pad);
        }
    }
    for (size_t i = 0; i < device.clockCount; i++) {
        PiDetail("%s: clock register 0x%x is %08x", nub->getName(), device.clocks[i].offset, registers.read(RP1Chip::kClocks + device.clocks[i].offset));
    }
    PiDetail("%s: %lu ranges, %lu clock registers, %lu pins, %lu interrupts%s", nub->getName(), device.rangeCount, device.clockCount, device.pinCount,
        device.lineCount, memoryToo ? ", memory" : "");
    nub->registerService(kIOServiceAsynchronous);
    return true;
}
