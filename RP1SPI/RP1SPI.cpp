//
//  RP1SPI.cpp
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include "RP1SPI.hpp"
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#define PI_LOG_NAME "RP1SPI"
#define PI_LOG_SHORT "rp1spi"
#include "../RP1/PiLog.h"

#define super AppleARMSPIController
PI_LOG_LEVEL;
OSDefineMetaClassAndStructors(RP1SPI, AppleARMSPIController)


namespace {

IOReturn asIOReturn(SPI::Status status)
{
    switch (status) {
    case SPI::Status::ok: return kIOReturnSuccess;
    case SPI::Status::notThere: return kIOReturnNotResponding;
    case SPI::Status::badSettings: return kIOReturnUnsupported;
    case SPI::Status::badCommand: return kIOReturnBadArgument;
    case SPI::Status::refused: return kIOReturnNotPermitted;
    case SPI::Status::timedOut: return kIOReturnTimeout;
    case SPI::Status::overrun: return kIOReturnOverrun;
    case SPI::Status::noMemory: return kIOReturnVMError;
    }
    return kIOReturnError;
}

/// A command's memory. Whoever sends a descriptor has prepared it, as for Apple's controllers.
struct Data {
    IOMemoryDescriptor *from, *to;
    const UInt8 *fromBytes;
    UInt8 *toBytes;
    UInt64 fromOffset, toOffset;

    bool send(uint64_t at, uint8_t *bytes, uint32_t count) const
    {
        if (from != nullptr) {
            return from->readBytes(fromOffset + at, bytes, count) == count;
        }
        if (fromBytes != nullptr) {
            memcpy(bytes, fromBytes + at, count);
        }
        return fromBytes != nullptr;
    }
    bool receive(uint64_t at, const uint8_t *bytes, uint32_t count) const
    {
        if (to != nullptr) {
            return to->writeBytes(toOffset + at, bytes, count) == count;
        }
        if (toBytes != nullptr) {
            memcpy(toBytes + at, bytes, count);
        }
        return toBytes != nullptr;
    }
};

/// The lists are the properties' own memory. A property that is not a proper list allows nothing.
template <class Controller>
typename Controller::Allowed allowedCommands(const IORegistryEntry *device)
{
    using Allowed = typename Controller::Allowed;
    static const uint8_t none = 0;
    Allowed allowed;
    if (OSObject *property = device->getProperty("allowed-commands"); property != nullptr) {
        OSData *data = OSDynamicCast(OSData, property);
        if (data == nullptr || data->getLength() == 0) {
            return { &none, 0 };
        }
        allowed.commands = static_cast<const uint8_t *>(data->getBytesNoCopy());
        allowed.commandCount = data->getLength();
    }
    if (OSObject *property = device->getProperty("limited-commands"); property != nullptr) {
        OSData *data = OSDynamicCast(OSData, property);
        if (data == nullptr || data->getLength() == 0 || data->getLength() % sizeof(typename Allowed::Limit) != 0) {
            return { &none, 0 };
        }
        allowed.limits = static_cast<const typename Allowed::Limit *>(data->getBytesNoCopy());
        allowed.limitCount = data->getLength() / sizeof(typename Allowed::Limit);
    }
    return allowed;
}

} // namespace

bool RP1SPI::start(IOService *provider)
{
    PiLogStart();
    if (!_access.open(provider)) {
        // Either way it is the tree: a node of the same name may also be in arm-io, outside of RP1's.
        PiError("%s: not on a nub of RP1 with the controller and its chip select", provider->getName());
        return false;
    }
    const SPI::Status status = _controller.start(_access.registers(), _access.chipSelect(), RP1Access::Clock());
    if (status != SPI::Status::ok) {
        PiError("%s", SPI::describe(status));
        return false;
    }
    const UInt32 version = _controller.version();
    PiBasic("SSI %c.%c%c%c, a FIFO of %u", version >> 24, version >> 16 & 0xff, version >> 8 & 0xff, version & 0xff, _controller.fifo());
    if (!sendInitCommands(provider) || !super::start(provider)) {
        return false;
    }
    setProperty("FIFO", _controller.fifo(), 32);
    identify(provider);
    registerService();
    publishBelow(provider);
    return true;
}

void RP1SPI::free()
{
    _access.close();
    super::free();
}

/// False if the controller failed: then nobody should use the device.
bool RP1SPI::sendInitCommands(IOService *provider)
{
    OSIterator *children = provider->getChildIterator(gIODTPlane);
    bool good = true;
    while (IORegistryEntry *device = children != nullptr && good ? OSDynamicCast(IORegistryEntry, children->getNextObject()) : nullptr) {
        OSData *command = OSDynamicCast(OSData, device->getProperty("init-command"));
        OSData *reg = OSDynamicCast(OSData, device->getProperty("reg"));
        if (command == nullptr || command->getLength() == 0 || reg == nullptr || reg->getLength() < sizeof(SPI::Config)) {
            continue;
        }
        SPI::Config config;
        memcpy(&config, reg->getBytesNoCopy(), sizeof(config));
        SPI::Status status = _controller.configure(config);
        if (status == SPI::Status::badSettings) {
            continue;                           // validSPIConfig() says so, when Apple's class makes the nub
        }
        const Data data { .fromBytes = static_cast<const UInt8 *>(command->getBytesNoCopy()) };
        if (status == SPI::Status::ok) {
            status = _controller.execute(command->getLength(), 0, false, allowedCommands<Controller>(device), data);
        }
        if (status != SPI::Status::ok) {
            report(device, status);
            good = status == SPI::Status::refused;
        }
    }
    OSSafeReleaseNULL(children);
    return good;
}

/// Whether the flash chip is there: the property ChipID, its number. RP1Header reads it, by this name. Without an answer everything goes on all the same.
void RP1SPI::identify(IOService *provider)
{
    OSIterator *children = provider->getChildIterator(gIODTPlane);
    while (IORegistryEntry *device = children != nullptr ? OSDynamicCast(IORegistryEntry, children->getNextObject()) : nullptr) {
        OSData *reg = OSDynamicCast(OSData, device->getProperty("reg"));
        OSData *kind = OSDynamicCast(OSData, device->getProperty("compatible"));
        SPI::Config config;
        if (reg == nullptr || reg->getLength() < sizeof(config) || kind == nullptr || kind->getLength() < 9 || memcmp(kind->getBytesNoCopy(), "nor-flash", 9) != 0) {
            continue;                           // to anything but a flash chip the command may mean something else
        }
        memcpy(&config, reg->getBytesNoCopy(), sizeof(config));
        SPI::Status status = _controller.configure(config);
        const UInt8 command = 0x9f;                 // the number that every flash chip knows: maker, kind, size
        UInt8 answer[4] = {};                       // the first is what came in while the command went out
        const Data data { .fromBytes = &command, .toBytes = answer };
        if (status == SPI::Status::ok) {
            status = _controller.execute(1, sizeof(answer), false, allowedCommands<Controller>(device), data);
        }
        const UInt32 all = UInt32(answer[1]) << 16 | UInt32(answer[2]) << 8 | answer[3];
        if (status != SPI::Status::ok) {
            report(device, status);
        } else if (all == 0 || all == 0xffffff) {
            PiError("%s: the chip does not answer", device->getName());
        } else {
            PiBasic("%s: chip %06x", device->getName(), all);
            setProperty("ChipID", all, 32);
        }
    }
    OSSafeReleaseNULL(children);
}

void RP1SPI::setSPIControllerActive(bool active)
{
}

bool RP1SPI::validSPIConfig(AppleARMSPIConfig *config)
{
    const SPI::Config &c = *reinterpret_cast<const SPI::Config *>(config);
    if (Controller::check(c) == SPI::Status::ok) {
        return true;
    }
    PiError("cannot do a device's settings: chip select %u, %u ns, polarity %u, phase %u, order %u, %u bits, pause %u ns", c.chipSelect, c.period,
        c.polarity, c.phase, c.mostSignificantFirst, c.wordBits, c.wordPause);
    return false;
}

void RP1SPI::setSPIConfig(AppleARMSPIConfig *config)
{
    (void)_controller.configure(*reinterpret_cast<const SPI::Config *>(config));
}

void RP1SPI::setSPIPollCtl(AppleARMSPIPollCtl *control)
{
    // How long to poll before waiting for an interrupt. We always poll.
}

/// Done when it returns. Every command has to reach completeSPICommand(), which alone tells Apple's class that the controller is free again, and calls the sender who does not wait.
IOReturn RP1SPI::executeSPICommand(AppleARMSPICommand *command)
{
    const Data data { command->sendDescriptor, command->receiveDescriptor, command->sendBytes, command->receiveBytes,
                      command->sendOffset, command->receiveOffset };
    const SPI::Status status = _controller.execute(command->sendLength, command->receiveLength,
        command->options & AppleARMSPICommand::kKeepSelected, allowedCommands<Controller>(command->device), data);
    if (status != SPI::Status::ok) {
        report(command->device, status);
    }
    command->status = asIOReturn(status);
    completeSPICommand(command);
    return kIOReturnSuccess;
}

void RP1SPI::report(const IORegistryEntry *device, SPI::Status status)
{
    if (_failures++ < 8) {                      // Apple's flash driver tries again and again
        PiError("%s: %s", device->getName(), SPI::describe(status));
    }
}
