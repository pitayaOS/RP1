//
//  RP1InterruptController.cpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include "RP1InterruptController.hpp"
#include "Log.hpp"

#define super IOInterruptController
OSDefineMetaClassAndStructors(RP1InterruptController, IOInterruptController)


OSSharedPtr<RP1InterruptController> RP1InterruptController::withLink(IOService *node, const DeviceLink *link, IOLock *lock, uint32_t tableOffset)
{
    OSSharedPtr<RP1InterruptController> controller(OSTypeAlloc(RP1InterruptController), OSNoRetain);
    if (!controller || !controller->init()) {
        return nullptr;
    }
    controller->_node = node;
    controller->_link = link;
    controller->_lock = lock;
    controller->_tableOffset = tableOffset;
    controller->_stateLock = IOSimpleLockAlloc();
    return controller->_stateLock != nullptr ? controller : nullptr;
}

void RP1InterruptController::free()
{
    if (_stateLock != nullptr) {
        IOSimpleLockFree(_stateLock);
        _stateLock = nullptr;
    }
    super::free();
}

void RP1InterruptController::setUART0Free()
{
    _uart0Free = true;
}

void RP1InterruptController::setMasters(const RP1Chip::Master *masters, size_t count)
{
    _masterCount = count < kMaxMasters ? count : kMaxMasters;
    memcpy(_masters, masters, _masterCount * sizeof(*masters));
}

/// Made at each reading: only the lines that have had one, by number
bool RP1InterruptController::serializeCounts(void *target, void *, OSSerialize *serializer)
{
    auto self = static_cast<RP1InterruptController *>(target);
    OSSharedPtr<OSDictionary> counts(OSDictionary::withCapacity(8), OSNoRetain);
    for (uint32_t line = 0; counts && line < RP1Chip::kLines; line++) {
        const uint64_t count = self->_counts[line];
        OSSharedPtr<OSNumber> number(count != 0 ? OSNumber::withNumber(count, 64) : nullptr, OSNoRetain);
        if (number) {
            char name[4];
            snprintf(name, sizeof(name), "%u", line);
            counts->setObject(name, number.get());
        }
    }
    return counts && counts->serialize(serializer);
}

bool RP1InterruptController::publish()
{
    OSSharedPtr<OSSerializer> counts(OSSerializer::forTarget(this, serializeCounts), OSNoRetain);
    if (counts) {
        setProperty("Interrupts", counts.get());
    }
    // The node's interrupts are the GIC's, one for each line.
    int type;
    if (_node->getProperty("AAPL,phandle") == nullptr || _node->getProperty("interrupt-controller") == nullptr ||
        _node->getInterruptType(RP1Chip::kLines - 1, &type) != kIOReturnSuccess || type != kIOInterruptTypeEdge) {
        return false;
    }
    OSSharedPtr<const OSSymbol> name(IODTInterruptControllerName(_node), OSNoRetain);
    return name && getPlatform()->registerInterruptController(const_cast<OSSymbol *>(name.get()), this) == kIOReturnSuccess;
}

/// What the nub's node says. IOService has seen to it that `source` exists.
bool RP1InterruptController::decode(IOService *nub, int source, uint32_t &line, bool &level) const
{
    if (nub == nullptr || source < 0 || source >= nub->_numInterruptSources || nub->_interruptSources == nullptr) {
        return false;
    }
    const IOInterruptSource &entry = nub->_interruptSources[source];
    if (entry.interruptController != this || entry.vectorData == nullptr || entry.vectorData->getLength() != 2 * sizeof(uint32_t)) {
        return false;
    }
    uint32_t words[2];
    memcpy(words, entry.vectorData->getBytesNoCopy(), sizeof(words));
    line = words[0];
    level = words[1] == kIOInterruptTypeLevel;
    return RP1Chip::isDevicesLine(line, _uart0Free) && words[1] <= kIOInterruptTypeLevel;
}

/// Whether the nub has registered this one.
bool RP1InterruptController::owns(IOService *nub, int source, uint32_t &line)
{
    bool level;
    return decode(nub, source, line, level) && _lines[line].nub == nub && _lines[line].source == source;
}

IOReturn RP1InterruptController::registerInterrupt(IOService *nub, int source, void *target, IOInterruptHandler handler, void *refCon)
{
    uint32_t number;
    bool level;
    if (handler == nullptr || !decode(nub, source, number, level)) {
        return kIOReturnBadArgument;
    }
    IOLockLock(_lock);
    Line &line = _lines[number];
    IOReturn result = line.nub != nullptr ? kIOReturnNoResources : kIOReturnSuccess;
    if (result == kIOReturnSuccess && !_messages) {
        bool agrees;
        const RP1Chip::LinkStatus status = _link->openMessages(_masters, _masterCount, _tableOffset, agrees);
        if (status != RP1Chip::LinkStatus::ok) {
            PiError("no interrupts: %s", RP1Chip::describe(status));
            result = kIOReturnNotReady;
        } else {
            _messages = true;
            PiBasic("the way for interrupts is open%s", agrees ? "" : "; RP1 HAS ITS MSI-X TABLE ELSEWHERE than the device tree says");
        }
    }
    if (result == kIOReturnSuccess) {
        line = { nub, source, target, handler, refCon, { level, false, false } };
        // The GIC has it disabled until the driver enables it. It keeps a message that comes before.
        result = _node->registerInterrupt(static_cast<int>(number), this, &RP1InterruptController::taken, nullptr);
        if (result == kIOReturnSuccess) {
            const RP1Chip::LinkStatus opened = _link->openLine(number, level, _uart0Free);
            if (opened != RP1Chip::LinkStatus::ok) {
                PiError("%s: line %u cannot be opened: %s", nub->getName(), number, RP1Chip::describe(opened));
                _link->closeLine(number, _uart0Free);
                if (_node->unregisterInterrupt(static_cast<int>(number)) == kIOReturnSuccess) {
                    line = { };
                }
                result = kIOReturnNotReady;
            }
        } else {
            PiError("%s: line %u is taken at the GIC (0x%x)", nub->getName(), number, result);
            line = { };
        }
    }
    IOLockUnlock(_lock);
    return result;
}

IOReturn RP1InterruptController::unregisterInterrupt(IOService *nub, int source)
{
    uint32_t number;
    IOLockLock(_lock);
    IOReturn result = kIOReturnNoInterrupt;
    if (owns(nub, source, number)) {
        _link->closeLine(number, _uart0Free);
        result = _node->unregisterInterrupt(static_cast<int>(number));      // waits for a handler that runs
        if (result == kIOReturnSuccess) {
            _lines[number] = { };
        }
    }
    IOLockUnlock(_lock);
    return result;
}

IOReturn RP1InterruptController::getInterruptType(IOService *nub, int source, int *type)
{
    uint32_t line;
    bool level;
    if (type == nullptr || !decode(nub, source, line, level)) {
        return kIOReturnBadArgument;
    }
    *type = level ? kIOInterruptTypeLevel : kIOInterruptTypeEdge;
    return kIOReturnSuccess;
}

/// Called at interrupt level too, as is disableInterrupt().
IOReturn RP1InterruptController::enableInterrupt(IOService *nub, int source)
{
    uint32_t number;
    if (!owns(nub, source, number)) {
        return kIOReturnNoInterrupt;
    }
    IOInterruptState interrupts = IOSimpleLockLockDisableInterrupt(_stateLock);
    const bool acknowledge = _lines[number].state.enable();
    IOSimpleLockUnlockEnableInterrupt(_stateLock, interrupts);
    const IOReturn result = _node->enableInterrupt(static_cast<int>(number));
    if (acknowledge) {
        _link->acknowledge(number);
    }
    return result;
}

IOReturn RP1InterruptController::disableInterrupt(IOService *nub, int source)
{
    uint32_t number;
    if (!owns(nub, source, number)) {
        return kIOReturnNoInterrupt;
    }
    IOInterruptState interrupts = IOSimpleLockLockDisableInterrupt(_stateLock);
    _lines[number].state.disable();
    IOSimpleLockUnlockEnableInterrupt(_stateLock, interrupts);
    return _node->disableInterrupt(static_cast<int>(number));       // from a thread, it waits for a handler that runs
}

IOReturn RP1InterruptController::causeInterrupt(IOService *nub, int source)
{
    uint32_t number;
    if (!owns(nub, source, number)) {
        return kIOReturnNoInterrupt;
    }
    _link->cause(number);
    return kIOReturnSuccess;
}

/// At interrupt level: the GIC has RP1's message.
void RP1InterruptController::taken(OSObject *target, void *, IOService *, int number)
{
    auto self = static_cast<RP1InterruptController *>(target);
    Line &line = self->_lines[number];              // it does not change while the GIC has this handler
    IOInterruptState interrupts = IOSimpleLockLockDisableInterrupt(self->_stateLock);
    line.state.taken();
    self->_counts[number]++;
    IOSimpleLockUnlockEnableInterrupt(self->_stateLock, interrupts);

    line.handler(line.target, line.refCon, line.nub, line.source);

    interrupts = IOSimpleLockLockDisableInterrupt(self->_stateLock);
    const bool acknowledge = line.state.finished();
    IOSimpleLockUnlockEnableInterrupt(self->_stateLock, interrupts);
    if (acknowledge) {
        self->_link->acknowledge(static_cast<uint32_t>(number));
    }
}
