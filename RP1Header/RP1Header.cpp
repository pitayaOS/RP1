//
//  RP1Header.cpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "RP1GPIO.hpp"
#include "RP1Header.hpp"
#include "RP1I2C.hpp"
#include "RP1PWM.hpp"
#include "RP1Serial.hpp"
#include "RP1SPIBus.hpp"
#define PI_LOG_NAME "RP1Header"
#define PI_LOG_SHORT "rp1header"
#include "../RP1/PiLog.h"

#define super IOService
PI_LOG_LEVEL;
OSDefineMetaClassAndStructors(RP1Header, IOService)

bool RP1Header::start(IOService *provider)
{
    PiLogStart();
    if (!super::start(provider)) {
        return false;
    }
    if (!provider->propertyExists("rp1-nub") || !provider->propertyExists("pin-holders")) {
        PiError("not on a nub of RP1 that has the pins: not started");
        stop(provider);
        return false;
    }
    static constexpr uint32_t blocks[kBlocks] = { 0xd0000, 0xe0000, 0xf0000 };
    auto reg = OSDynamicCast(OSData, provider->getProperty("reg"));
    const uint32_t *words = reg != nullptr ? static_cast<const uint32_t *>(reg->getBytesNoCopy()) : nullptr;
    const unsigned ranges = reg != nullptr ? reg->getLength() / 8 : 0;
    bool right = ranges >= kBlocks;
    for (unsigned i = 0; i < kBlocks && right; i++) {
        right = words[2 * i] == blocks[i] && map(provider, i, _maps[i], _registers[i]);
    }
    _lock = IOLockAlloc();
    _outLock = IOSimpleLockAlloc();
    _table = right ? IONew(Table, 1) : nullptr;
    _services.reset(OSArray::withCapacity(4), OSNoRetain);
    if (_table == nullptr || _lock == nullptr || _outLock == nullptr || !_services) {
        PiError("%s: not started", right ? "no memory" : "the node's `reg` does not begin with the pins' three blocks");
        stop(provider);
        return false;
    }
    new (_table) Table(_registers[0], _registers[1], _registers[2], Host { _outLock });
    reserve(provider);
    PiDetail("found: output %08x, enabled %08x, levels %08x", _registers[1].read(Pins::kOut), _registers[1].read(Pins::kEnable), _registers[1].read(Pins::kIn));

    auto gpio = RP1GPIO::withNub(provider, static_cast<int>(ranges - kBlocks));     // its interrupt comes after the buses'
    if (gpio && gpio->attach(this)) {
        if (gpio->start(this)) {
            _services->setObject(gpio.get());
        } else {
            gpio->detach(this);
        }
    }
    unsigned buses = 0;
    bool hasFlashBus = false;
    for (unsigned i = kBlocks; i < ranges; i++) {
        const RP1I2C::Bus *bus = nullptr;
        for (const RP1I2C::Bus &known : RP1I2C::kBuses) {
            bus = known.registers == words[2 * i] ? &known : bus;
        }
        const RP1Serial::Wiring *port = RP1Serial::find(words[2 * i]);
        const SPIBus::Wiring *spi = RP1SPIBus::find(words[2 * i]);
        OSSharedPtr<IOService> service;
        if (bus != nullptr) {
            service = RP1I2C::withBus(*bus, provider, i, static_cast<int>(i - kBlocks));
        } else if (port != nullptr) {
            service = RP1Serial::withPort(*port, provider, i, static_cast<int>(i - kBlocks));
        } else if (spi != nullptr) {
            service = RP1SPIBus::withBus(*spi, provider, i, static_cast<int>(i - kBlocks));
            hasFlashBus = hasFlashBus || spi->registers == RP1SPIBus::kFlash;
        } else if (words[2 * i] == PWM::kRegisters) {
            service = RP1PWM::withNub(provider, i);         // its interrupt is in the node because each controller has one there
        }
        if (!service || !service->attach(this)) {
            PiError("nothing is known of a controller at 0x%x", words[2 * i]);
        } else if (service->start(this)) {
            _services->setObject(service.get());
            buses++;
        } else {
            service->detach(this);
        }
    }
    if (_consoles) {                                                    // so that whoever looks for it finds why it is not there
        auto console = RP1Serial::heldBack(*RP1Serial::find(RP1Serial::kConsole), "the kernel's console");
        if (console && console->attach(this)) {
            console->registerService();
            _services->setObject(console.get());
        }
    }
    if (!hasFlashBus) {
        holdBackFlash();
    }
    PiBasic("started: the pins, %u of %u controllers", buses, ranges - kBlocks);
    registerService();
    return true;
}

/// SPI0 where the NVRAM flash has it: a name that says so. Whether there is a chip its driver tells, and until then nobody knows that it answers.
void RP1Header::holdBackFlash()
{
    HeaderPin pins[kHeaderPins];
    locked([&](Table &table) { table.look(pins); });
    const SPIBus::Wiring &wiring = *RP1SPIBus::find(RP1SPIBus::kFlash);
    if (pins[wiring.clock].holder != kPinDriver) {
        PiBasic("the node has neither the registers of %s nor a flash there: it is not offered", wiring.name);
        return;
    }
    const bool isOurs = strcmp(pins[wiring.clock].name, "NVRAM flash") == 0;        // else another driver's node
    auto bus = RP1SPIBus::heldBack(wiring, isOurs ? "NVRAM flash, which does not answer" : "NVRAM flash");
    if (!bus || !bus->attach(this)) {
        return;
    }
    bus->registerService();
    _services->setObject(bus.get());
    _flash = bus;
    if (isOurs) {
        OSSharedPtr<OSDictionary> matching(serviceMatching("RP1SPI"), OSNoRetain);
        _flashNotifier = matching ? addMatchingNotification(gIOPublishNotification, matching.get(), &RP1Header::flashSpoke, this) : nullptr;
    }
}

bool RP1Header::flashSpoke(void *target, void *, IOService *driver, IONotifier *)
{
    auto self = static_cast<RP1Header *>(target);
    if (driver->propertyExists("ChipID")) {
        self->_flash->setProperty(kHeaderHeldBackProperty, "NVRAM flash");
    } else {
        PiError("SPI0 is held back for a flash chip that does not answer. If this Pi has none, its node has to go from the device tree");
    }
    return true;
}

/// Other drivers' pins and the console's.
void RP1Header::reserve(IOService *provider)
{
    OSSharedPtr<OSObject> property(provider->copyProperty("pin-holders"), OSNoRetain);
    auto holders = OSDynamicCast(OSDictionary, property.get());
    OSSharedPtr<OSCollectionIterator> names(holders != nullptr ? OSCollectionIterator::withCollection(holders) : nullptr, OSNoRetain);
    if (!names) {
        _table->reserve(Pins::kAll, false, "unknown");      // whose they are cannot be told: then none is ours
        PiError("`pin-holders` cannot be read: no pin is free");
        return;
    }
    while (OSObject *next = names->getNextObject()) {
        auto name = OSDynamicCast(OSSymbol, next);
        auto mask = name != nullptr ? OSDynamicCast(OSNumber, holders->getObject(name)) : nullptr;
        if (mask != nullptr) {
            _consoles = _consoles || name->isEqualTo("console");
            _table->reserve(mask->unsigned32BitValue(), name->isEqualTo("console"), name->getCStringNoCopy());
            PiDetail("pins 0x%07x are taken: %s", mask->unsigned32BitValue(), name->getCStringNoCopy());
        }
    }
}

bool RP1Header::map(IOService *provider, unsigned index, OSSharedPtr<IOMemoryMap> &map, HeaderRegisters &registers)
{
    map.reset(provider->mapDeviceMemoryWithIndex(index, kIOMapInhibitCache), OSNoRetain);
    if (!map || map->getLength() < 0x4000) {
        return false;
    }
    registers.base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    return true;
}

void RP1Header::stop(IOService *provider)
{
    if (_flashNotifier != nullptr) {
        _flashNotifier->remove();                   // and nobody is in flashSpoke() any more
        _flashNotifier = nullptr;
    }
    if (_services) {
        _services->flushCollection();
    }
    super::stop(provider);
}

void RP1Header::free()
{
    if (_table != nullptr) {
        IODelete(_table, Table, 1);
        _table = nullptr;
    }
    if (_outLock != nullptr) {
        IOSimpleLockFree(_outLock);
        _outLock = nullptr;
    }
    if (_lock != nullptr) {
        IOLockFree(_lock);
        _lock = nullptr;
    }
    _services.reset();
    _flash.reset();
    for (auto &map : _maps) {
        map.reset();
    }
    super::free();
}

bool RP1Header::take(uint32_t mask, uint32_t function, uint32_t pad, const char *name)
{
    return locked([&](Table &table) { return table.take(mask, function, pad, name); });
}

void RP1Header::giveBack(uint32_t mask)
{
    locked([&](Table &table) { table.giveBack(mask); });
}

IOReturn RP1Header::mayTake(task_t task)
{
    if (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess) {
        return kIOReturnSuccess;
    }
    uint32_t onlyRoot = 0;
    if (PE_parse_boot_argn("rp1header-root", &onlyRoot, sizeof(onlyRoot)) && onlyRoot != 0) {
        return kIOReturnNotPrivileged;
    }
    // kIOClientPrivilegeConsoleUser of IOKitKeysPrivate.h: logged in, and the one whose session is on the screen now. "local" would also take who was switched away
    return IOUserClient::clientHasPrivilege(task, "console") == kIOReturnSuccess ? kIOReturnSuccess : kIOReturnNotPrivileged;
}

// MARK: - The clients

#undef super
#define super IOUserClient
OSDefineMetaClassAndAbstractStructors(RP1HeaderClient, IOUserClient)

bool RP1HeaderClient::start(IOService *provider)
{
    if (!super::start(provider)) {
        return false;
    }
    setProperty(kIOUserClientEntitlementsKey, kOSBooleanFalse);         // who may is asked above
    // With the kernel's own lock IOServiceClose() would wait for a call that runs, instead of ending it
    setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse);
    setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanFalse);
    setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanFalse);
    return true;
}

/// Also when the app has ended, however it did.
IOReturn RP1HeaderClient::clientClose()
{
    terminate();
    return kIOReturnSuccess;
}
