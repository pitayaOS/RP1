//
//  Model.cpp
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The modelled chip gets the NVRAM bank that the loader handed over. Then the kernel is asked to save its variables three times, and
//  the log says what reached the chip.
//
//  Boot-args: spisr=<n> the chip's status register at the start. spichip=1: as the Pi's chip is, blank but for a bank at 64 KiB, and no
//  saves from here. spisweep=1: instead of the three saves, cut the power at every write of
//  a save, start again, and save again.
//

#include "ModelAccess.hpp"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IONVRAM.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/zlib.h>
#include <pexpert/pexpert.h>

namespace {

enum : uint32_t { kModelled = 0x20000, kBank = 0x4000 };
Model::Board *board;
thread_call_t call;
uint32_t saves;

void tell(const char *when)
{
    const Model::Flash &f = board->flash;
    IOLog("SPIModel: %s: %u commands, %u erases, %u programs, %u status writes, %u refused, touched %x to %x, crc %08x %08x, violation: %s\n", when,
        f.commands, f.erases, f.programs, f.statusWrites, f.refused, f.first, f.last, (unsigned)crc32(0, f.memory, kBank),
        (unsigned)crc32(0, f.memory + kBank, kBank), board->violation != nullptr ? board->violation : "none");
}

/// Is the bank whole, by its own checksums? Written from the format, not from the kernel's code.
bool intact(uint32_t bank, uint32_t &generation)
{
    const uint8_t *b = board->flash.memory + bank * kBank;
    uint32_t low = 1, high = 0, sum = b[0], adler;
    for (uint32_t i = 2; i < 16; i++) {
        sum += b[i];
    }
    while (sum > 0xff) {
        sum = (sum & 0xff) + (sum >> 8);
    }
    if (b[0] != 0x5a || sum != b[1] || memcmp(b + 4, "2nvram", 7) != 0) {
        return false;
    }
    for (uint32_t i = 20; i < kBank; i++) {
        low = (low + b[i]) % 65521;
        high = (high + low) % 65521;
    }
    memcpy(&generation, b + 20, 4);
    memcpy(&adler, b + 16, 4);
    return adler == (high << 16 | low);
}

IOReturn saveValue(IODTNVRAM *nvram, const char *what)
{
    static uint32_t serial;
    char value[24];
    snprintf(value, sizeof(value), "%s%u", what, serial++);
    static_cast<IORegistryEntry *>(nvram)->setProperty("spitest", value);
    return nvram->sync();
}

/// For every write of a save, in three ways: the power goes there, the kernel starts again, and saves again. The newest whole bank must
/// not be the one that this save erases, and the save must arrive.
void sweep(IODTNVRAM *nvram)
{
    Model::Flash &f = board->flash;
    uint8_t *base = static_cast<uint8_t *>(IOMalloc(kModelled));
    uint32_t runs = 0, damaged = 0, silent = 0, bad = 0, generations[2] = {};
    f.busyLooks = 0;
    nvram->reload();
    for (int i = 0; i < 3; i++) {
        f.writes = 0;
        if (const IOReturn result = saveValue(nvram, "base"); result != kIOReturnSuccess) {
            IOLog("SWEEP: a save without a cut gives %#x\n", result);
        }
    }
    const uint32_t total = f.writes;
    const bool whole = intact(0, generations[0]) && intact(1, generations[1]);
    IOLog("SWEEP: %u writes a save, both banks %s, generations %u %u\n", total, whole ? "whole" : "NOT WHOLE", generations[0], generations[1]);
    memcpy(base, f.memory, kModelled);
    for (uint32_t at = 1; whole && at <= total; at++) {
        const Model::Flash::Cut cuts[] = { Model::Flash::Cut::lost, Model::Flash::Cut::half, Model::Flash::Cut::scrambled };
        for (const Model::Flash::Cut cut : cuts) {
            memcpy(f.memory, base, kModelled);
            f.status = 0;
            nvram->reload();
            f.writes = 0;
            f.cut = cut;
            f.cutAt = at;
            const IOReturn first = saveValue(nvram, "cut");
            f.cutAt = 0;
            f.status = 0;
            const bool good[2] = { intact(0, generations[0]), intact(1, generations[1]) };
            runs++;
            if (!good[0] || !good[1]) {
                damaged++;
                silent += first == kIOReturnSuccess;
            }
            const uint32_t newest = !good[0] ? 1 : !good[1] ? 0 : generations[1] > generations[0];
            nvram->reload();
            f.firstErase = ~0u;
            const IOReturn second = saveValue(nvram, "next");
            uint32_t generation;
            const char *wrong = !good[0] && !good[1] ? "no whole bank" : f.firstErase / kBank == newest ? "the next save erases the only good bank" :
                second != kIOReturnSuccess || !intact(1 - newest, generation) ? "the next save does not arrive" : nullptr;
            if (wrong != nullptr && bad++ < 8) {
                IOLog("SWEEP: cut %u.%u: %s\n", at, unsigned(cut), wrong);
            }
        }
    }
    tell("swept");
    IOLog("SWEEP: done, %u cuts, %u left a bank damaged, %u of them without an error, %u bad\n", runs, damaged, silent, bad);
    IOFree(base, kModelled);
}

/// In the middle of a save the controller stops, loses bytes, or RP1 does not answer, for the rest of that save. What was not written has to be told as an error, a whole bank has to be left, and
/// the next save has to arrive.
void fail(IODTNVRAM *nvram)
{
    enum : uint32_t { kPlaces = 40, kKinds = 3 };
    static constexpr const char *kinds[kKinds] = { "the controller stops", "bytes are lost", "the link goes down" };
    Model::Flash &f = board->flash;
    uint32_t runs = 0, silent = 0, bad = 0, errors[kKinds] = {}, generations[2] = {};
    f.busyLooks = 0;
    nvram->reload();
    (void)saveValue(nvram, "base");
    const uint32_t bytes = board->passed, accesses = board->accesses;
    (void)saveValue(nvram, "base");
    const uint32_t byBytes = (board->passed - bytes) / kPlaces, byAccesses = (board->accesses - accesses) / kPlaces;
    for (uint32_t kind = 0; kind < kKinds; kind++) {
        for (uint32_t place = 0; place < kPlaces; place++) {
            (kind == 2 ? board->diesAt : kind == 1 ? board->losesAfter : board->stopsAfter) = kind == 2 ? board->accesses + place * byAccesses + 1 : board->passed + place * byBytes + place % 7 + 1;
            const IOReturn first = saveValue(nvram, "fail");
            board->diesAt = board->losesAfter = board->stopsAfter = ~0u;
            board->linkDown = board->stuck = board->losesBytes = false;
            const bool good[2] = { intact(0, generations[0]), intact(1, generations[1]) };
            runs++;
            errors[kind] += first != kIOReturnSuccess;
            silent += first == kIOReturnSuccess && !(good[0] && good[1]);
            nvram->reload();
            const IOReturn second = saveValue(nvram, "next");
            uint32_t now[2];
            const char *wrong = !good[0] && !good[1] ? "no whole bank" : second != kIOReturnSuccess || !(intact(0, now[0]) || intact(1, now[1])) ? "the next save does not arrive" : nullptr;
            if (wrong != nullptr && bad++ < 8) {
                IOLog("FAIL: %s, place %u: %s (%#x, then %#x)\n", kinds[kind], place, wrong, first, second);
            }
        }
        IOLog("FAIL: %s: %u of %u saves with an error\n", kinds[kind], errors[kind], kPlaces);
    }
    tell("failed");
    IOLog("FAIL: done, %u faults, %u banks damaged without an error, %u bad\n", runs, silent, bad);
}

void save(thread_call_param_t, thread_call_param_t)
{
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (options == nullptr) {
        IOLog("SPIModel: no /options\n");
        return;
    }
    if (saves == 0) {
        tell("attached");
        uint32_t sweeping = 0;
        if (PE_parse_boot_argn("spisweep", &sweeping, sizeof(sweeping)) && sweeping != 0) {
            (sweeping == 2 ? fail : sweep)(static_cast<IODTNVRAM *>(options));
            options->release();
            return;
        }
    }
    char value[8];
    snprintf(value, sizeof(value), "n%u", saves);
    options->setProperty("spitest", value);
    static_cast<IODTNVRAM *>(options)->sync();
    options->release();
    tell("saved");
    if (++saves < 3) {
        uint64_t deadline;
        clock_interval_to_deadline(1, kSecondScale, &deadline);
        thread_call_enter_delayed(call, deadline);
    } else {
        IOLog("SPIModel: done\n");
    }
}

} // namespace

bool RP1Access::open(IOService *provider)
{
    board = new Model::Board;
    board->speed = 16;
    board->flash.memory = static_cast<uint8_t *>(IOMalloc(kModelled));
    board->flash.size = kModelled;
    memset(board->flash.memory, 0xff, kModelled);
    uint32_t status = 0, old = 0;
    PE_parse_boot_argn("spichip", &old, sizeof(old));
    PE_parse_boot_argn("spisr", &status, sizeof(status));
    uint32_t dead = 0;
    PE_parse_boot_argn("spidead", &dead, sizeof(dead));
    board->flash.dead = dead != 0;
    board->flash.status = uint8_t(status);
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *bank = chosen != nullptr ? OSDynamicCast(OSData, chosen->getProperty("nvram-proxy-data")) : nullptr;
    if (bank != nullptr && bank->getLength() >= kBank) {
        memcpy(board->flash.memory + (old != 0 ? 0x10000 : 0), bank->getBytesNoCopy(), kBank);
    }
    OSSafeReleaseNULL(chosen);
    _board = board;
    tell("made");
    if (old != 0) {
        return true;
    }
    call = thread_call_allocate(save, nullptr);
    uint64_t deadline;
    clock_interval_to_deadline(6, kSecondScale, &deadline);
    thread_call_enter_delayed(call, deadline);
    return true;
}
