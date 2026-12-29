//
//  Reader.cpp
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  A client of the SPI controller that only reads: the flash chip's ID, and its NVRAM banks in three ways, whose checksums must agree.
//  In QEMU it reads the model, on the Pi the real chip. It is a device's driver like any other: node `test,spi-reader` below the
//  controller. With `stress` = 1 or 2 it does something else: several threads ask for the chip's status all the time, while other
//  devices' drivers use it. 1: each in one transfer. 2: in two, with the chip selected between them; a lock keeps its own threads out.
//
//  Then one command whose sender does not wait but wants to be called; the next ordinary one has to come through all the same.
//
//  With `saves` = n it asks the kernel, some seconds later, to save its NVRAM variables n times. It writes nothing itself: that is for
//  Apple's drivers. Before each save it reads the chip's ID again, and stops if that is not a W25Q128's.
//

#include "../../../RP1SPI/AppleARMSPI.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IONVRAM.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <libkern/zlib.h>

#define LOG(format, ...) IOLog("SPIReader: " format "\n", ##__VA_ARGS__)

class RP1SPIReader : public IOService
{
    OSDeclareDefaultStructors(RP1SPIReader)

    enum : UInt32 { kBank = 0x4000, kThreads = 4, kRounds = 3000 };
    AppleARMSPIDevice *_device;
    IOLock *_lock;
    UInt32 _stress, _saves;
    thread_call_t _saving;
    SInt32 _left, _errors;

    /// One read command in one transfer, in one buffer, as Apple's flash driver does it.
    IOReturn readAtOnce(UInt32 at, UInt8 *buffer, UInt32 count)
    {
        address(buffer, at);
        return _device->transferData(buffer, 4, buffer, count + 4, nullptr, 0);
    }
    static void address(UInt8 *command, UInt32 at)
    {
        command[0] = 3;
        command[1] = UInt8(at >> 16);
        command[2] = UInt8(at >> 8);
        command[3] = UInt8(at);
    }
    void readBank(UInt32 at, UInt8 *buffer, IOBufferMemoryDescriptor *memory);
    static void stress(thread_call_param_t me, thread_call_param_t);
    static void called(void *me, void *count, IOReturn status, UInt64 sent, UInt64 received);
    void sendsWithoutWaiting();
    bool knowsTheChip();
    void readBanks();
    static void save(thread_call_param_t me, thread_call_param_t);
    UInt32 number(const char *property) const
    {
        OSData *data = OSDynamicCast(OSData, _device->getProperty(property));
        return data != nullptr && data->getLength() == 4 ? *static_cast<const UInt32 *>(data->getBytesNoCopy()) : 0;
    }
    static UInt64 microseconds()
    {
        UInt64 now, ns;
        clock_get_uptime(&now);
        absolutetime_to_nanoseconds(now, &ns);
        return ns / 1000;
    }

public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(RP1SPIReader, IOService)

void RP1SPIReader::readBank(UInt32 at, UInt8 *buffer, IOBufferMemoryDescriptor *memory)
{
    const UInt64 start = microseconds();
    const IOReturn one = readAtOnce(at, buffer, kBank);
    LOG("%06x: %u bytes in %llu us", at, kBank, microseconds() - start);
    const UInt32 first = UInt32(crc32(0, buffer + 4, kBank));
    UInt8 head[32];
    memcpy(head, buffer + 4, sizeof(head));

    // The command, then the data in two pieces, with the chip selected all the time.
    UInt8 command[4];
    address(command, at);
    memset(buffer, 0, kBank);
    IOReturn two = _device->transferData(command, 4, static_cast<void *>(nullptr), 0, nullptr, AppleARMSPICommand::kKeepSelected);
    if (two == kIOReturnSuccess) {
        two = _device->transferData(static_cast<void *>(nullptr), 0, buffer, 1001, nullptr, AppleARMSPICommand::kKeepSelected);
    }
    if (two == kIOReturnSuccess) {
        two = _device->transferData(static_cast<void *>(nullptr), 0, buffer + 1001, kBank - 1001, nullptr, 0);
    }
    const UInt32 second = UInt32(crc32(0, buffer, kBank));

    // Through a descriptor, from its byte 12 on.
    UInt8 *bytes = static_cast<UInt8 *>(memory->getBytesNoCopy());
    memset(bytes, 0, memory->getCapacity());
    const IOReturn three = _device->transferData(command, 4, memory, kBank + 4, 12, nullptr, 0);
    const UInt32 third = UInt32(crc32(0, bytes + 16, kBank));

    LOG("%06x: crc %08x %08x %08x, %s (%x %x %x)", at, first, second, third,
        first == second && second == third && one == 0 && two == 0 && three == 0 ? "agree" : "DIFFER", one, two, three);
    char line[3 * sizeof(head) + 1];
    for (UInt32 i = 0; i < sizeof(head); i++) {
        snprintf(line + 3 * i, 4, "%02x ", head[i]);
    }
    LOG("%06x: %s", at, line);
}

void RP1SPIReader::stress(thread_call_param_t me, thread_call_param_t)
{
    RP1SPIReader *const self = static_cast<RP1SPIReader *>(me);
    SInt32 errors = 0;
    for (UInt32 i = 0; i < kRounds; i++) {
        UInt8 status[2] = { 5, 0xff };
        IOReturn result;
        if (self->_stress == 1) {
            result = self->_device->transferData(status, 2, status, 2, nullptr, 0);
        } else {
            IOLockLock(self->_lock);
            result = self->_device->transferData(status, 1, static_cast<void *>(nullptr), 0, nullptr, AppleARMSPICommand::kKeepSelected);
            result = result != kIOReturnSuccess ? result : self->_device->transferData(static_cast<void *>(nullptr), 0, status + 1, 1, nullptr, 0);
            IOLockUnlock(self->_lock);
        }
        errors += result != kIOReturnSuccess || (status[1] & 0xfc);     // only "busy" and "write enabled" are ever set
        IOSleep(1);
    }
    OSAddAtomic(errors, &self->_errors);
    if (OSDecrementAtomic(&self->_left) == 1) {
        LOG("stress %u: %u transfers, %d errors", self->_stress, kThreads * kRounds, self->_errors);
    }
}

bool RP1SPIReader::start(IOService *provider)
{
    _device = OSDynamicCast(AppleARMSPIDevice, provider);
    if (_device == nullptr || !IOService::start(provider)) {
        return false;
    }
    _stress = number("stress");
    if (_stress != 0) {
        _lock = IOLockAlloc();
        _left = kThreads;
        for (UInt32 i = 0; i < kThreads; i++) {
            thread_call_enter(thread_call_allocate_with_options(stress, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE));
        }
        return true;
    }
    (void)knowsTheChip();
    const UInt64 begin = microseconds();
    UInt8 status[2];
    for (UInt32 i = 0; i < 100; i++) {
        status[0] = 5;
        status[1] = 0xff;
        (void)_device->transferData(status, 2, status, 2, nullptr, 0);
    }
    LOG("status %02x, 100 looks in %llu us", status[1], microseconds() - begin);
    readBanks();
    sendsWithoutWaiting();
    LOG("done");
    _saves = number("saves");
    if (_saves != 0) {
        _saving = thread_call_allocate_with_options(save, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
        UInt64 deadline;
        clock_interval_to_deadline(8, kSecondScale, &deadline);
        thread_call_enter_delayed(_saving, deadline);
    }
    return true;
}

void RP1SPIReader::called(void *, void *count, IOReturn status, UInt64 sent, UInt64 received)
{
    ++*static_cast<UInt32 *>(count);
    LOG("called: %x, %llu and %llu bytes", status, sent, received);
}

void RP1SPIReader::sendsWithoutWaiting()
{
    UInt32 calls = 0;
    UInt8 status[2] = { 5, 0xff }, again[2] = { 5, 0xff };
    AppleARMSPICompletion completion = { this, called, &calls };
    const IOReturn one = _device->transferData(status, 2, status, 2, &completion, 0);
    LOG("without waiting: %x", one);
    const IOReturn two = _device->transferData(again, 2, again, 2, nullptr, 0);     // if the controller still counts as busy, it never returns
    LOG("without waiting: called %u times, status %02x; the next one %x, status %02x", calls, status[1], two, again[1]);
}

bool RP1SPIReader::knowsTheChip()
{
    UInt8 id[4] = { 0x9f, 0, 0, 0 };
    const IOReturn result = _device->transferData(id, 4, id, 4, nullptr, 0);
    LOG("ID %02x %02x %02x (%x)", id[1], id[2], id[3], result);
    return result == kIOReturnSuccess && id[1] == 0xef && id[2] == 0x40 && id[3] == 0x18;
}

void RP1SPIReader::save(thread_call_param_t me, thread_call_param_t)
{
    RP1SPIReader *const self = static_cast<RP1SPIReader *>(me);
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    IODTNVRAM *nvram = OSDynamicCast(IODTNVRAM, options);
    for (UInt32 i = 1; nvram != nullptr && i <= self->_saves; i++) {
        if (!self->knowsTheChip()) {
            LOG("this is not the chip: nothing more is saved");
            break;
        }
        char value[16];
        snprintf(value, sizeof(value), "save%u", i);
        options->setProperty("spitest", value);
        const UInt64 start = microseconds();
        const IOReturn result = nvram->sync();
        LOG("save %u: %x, %llu us", i, result, microseconds() - start);
        if (result != kIOReturnSuccess) {
            break;
        }
    }
    OSSafeReleaseNULL(options);
    self->readBanks();
    LOG("saves done");
}

void RP1SPIReader::readBanks()
{
    UInt8 *buffer = static_cast<UInt8 *>(IOMalloc(kBank + 4));
    IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::withCapacity(kBank + 16, kIODirectionIn);
    if (buffer != nullptr && memory != nullptr && memory->prepare() == kIOReturnSuccess) {
        const UInt32 banks[] = { 0, 0x4000, 0x10000 };
        for (const UInt32 at : banks) {
            readBank(at, buffer, memory);
        }
        memory->complete();
    }
    OSSafeReleaseNULL(memory);
    if (buffer != nullptr) {
        IOFree(buffer, kBank + 4);
    }
}
