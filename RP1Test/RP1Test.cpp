//
//  RP1Test.cpp
//  RP1Test
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  A driver for a device that does not exist, to test the nubs of RP1 with: it uses them the way a real driver does, and
//  links nothing of the base driver's. For the node `compatible = "xcr,rp1-test"`. Not for a system that is in use.
//
//    test-write          <range offset value>, optional: writes the value to that register, reads it back and restores what was there
//    test-read           <range offset>..., optional: registers to show, before anything is written
//    test-raise          <range offset value>: the register that raises the first interrupt, a level, while it has that value. An edge
//                        is raised by causeInterrupt()
//    test-load           <milliseconds>, optional: so long the interrupt is raised again and again while all cores are busy and another
//                        thread disables and enables it
//    test-compute        <milliseconds>, optional: so long all cores compute, without interrupts, to warm the chip
//    test-cooling        <class name>, optional: a load starts only when this driver reports a fan that turns below full speed, and ends when the fan
//                        fails or the chip is at 80 degrees. Its properties Temperature, FanRPM, FanLevel and FanFault are logged
//    test-quiet          <class name>, alone: this driver of a fan is asked for quiet, as a driver that knows of a listening microphone does, and its answers are looked at
//    test-fake           <address>, 64 bits: in QEMU, where the memory is that plays RP1 (FakeRP1.hpp)
//

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSSharedPtr.h>
#include "FakeRP1.hpp"
#include "Spin.hpp"

#define Log(format, ...) IOLog("RP1Test: " format "\n", ##__VA_ARGS__)

static uint64_t milliseconds()
{
    uint64_t now, nanoseconds;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &nanoseconds);
    return nanoseconds / 1'000'000;
}

class RP1Test : public IOService
{
    OSDeclareDefaultStructors(RP1Test)

public:
    bool start(IOService *provider) override;
    void free() override;

private:
    static constexpr unsigned kMaxRanges = 8, kRounds = 200;

    bool testRegisters(IOService *provider);
    bool testInterrupt(IOService *provider);
    bool rounds(const char *what);
    bool eventSource(IOService *provider);
    bool filter(IOService *provider);
    bool held(IOService *provider);
    bool disabled(IOService *provider);
    bool unregistered(IOService *provider);
    bool loaded(IOService *provider, uint32_t length);
    bool isCooled(IOService *fan, bool say) const;
    bool hasReserve(IOService *fan, bool say) const { return isCooled(fan, say) && isBelowFullSpeed(fan); }
    static bool isBelowFullSpeed(IOService *fan);
    bool startThread(thread_continue_t function);
    static void keepBusy(void *argument, wait_result_t);
    static void toggle(void *argument, wait_result_t);
    static void compute(void *argument, wait_result_t);
    bool findFan(IOService *provider, OSSharedPtr<IOService> &fan);
    bool computed(IOService *provider, uint32_t length);
    static void askForQuiet(void *argument, wait_result_t);
    static bool quietBecomes(IOService *fan, bool quiet);

    void raise();
    void lower();
    bool comes(unsigned before, unsigned more = 1) const;
    void action(IOInterruptEventSource *, int);
    bool says(IOFilterInterruptEventSource *);
    static void handler(OSObject *target, void *, IOService *, int);

    const char *_name;
    IOService *_nub;
    OSSharedPtr<IOMemoryMap> _maps[kMaxRanges];
    OSSharedPtr<IOWorkLoop> _workLoop;
    volatile uint32_t *_register;
    uint32_t _value;
    bool _level;
    volatile unsigned _calls;
    volatile bool _loading;
    volatile SInt32 _threads;
    volatile unsigned _toggles;
    volatile unsigned _leaveUp;         ///< So many calls leave the line up
};

#define super IOService
OSDefineMetaClassAndStructors(RP1Test, IOService)

bool RP1Test::start(IOService *provider)
{
    if (!super::start(provider)) {
        return false;
    }
    const uint64_t start = milliseconds();
    _nub = provider;
    _name = provider->getName();
    if (provider->getProperty("test-quiet") != nullptr) {
        return startThread(&RP1Test::askForQuiet);
    }
    bool good = testRegisters(provider);
    int type;
    if (provider->getInterruptType(0, &type) == kIOReturnSuccess) {
        _level = type == kIOInterruptTypeLevel;
        good = testInterrupt(provider) && good;
    }
    Log("%s: from %llu to %llu ms after the kernel's start", _name, start, milliseconds());
    Log("%s: %s", _name, good ? "passed" : "FAILED");
    static SInt32 finished = 0;
    Log("%d finished", static_cast<int>(OSIncrementAtomic(&finished)) + 1);
    registerService();
    return true;
}

void RP1Test::free()
{
    _workLoop.reset();
    for (auto &map : _maps) {
        map.reset();
    }
    super::free();
}

// MARK: - Registers

bool RP1Test::testRegisters(IOService *provider)
{
    const unsigned count = static_cast<unsigned>(provider->getDeviceMemoryCount());
    uint64_t window[2] = { 0, 0 };
    auto data = OSDynamicCast(OSData, provider->getProperty("dma-window"));
    if (data != nullptr && data->getLength() == sizeof(window)) {
        memcpy(window, data->getBytesNoCopy(), sizeof(window));
    }
    Log("%s: %s, %u ranges, memory at 0x%llx, 0x%llx bytes", _name, provider->getProperty("rp1-nub") != nullptr ? "on a nub" : "NOT ON A NUB", count, window[0], window[1]);

    uint32_t test[3] = { ~0u, 0, 0 };
    data = OSDynamicCast(OSData, provider->getProperty("test-write"));
    if (data != nullptr && data->getLength() == sizeof(test)) {
        memcpy(test, data->getBytesNoCopy(), sizeof(test));
    }
    bool good = count != 0 && count <= kMaxRanges && provider->getProperty("rp1-nub") != nullptr;
    for (unsigned i = 0; i < count && i < kMaxRanges; i++) {
        _maps[i].reset(provider->mapDeviceMemoryWithIndex(i, kIOMapInhibitCache), OSNoRetain);
        if (!_maps[i]) {
            Log("%s: range %u CANNOT BE MAPPED", _name, i);
            good = false;
            continue;
        }
        auto words = reinterpret_cast<volatile uint32_t *>(_maps[i]->getVirtualAddress());
        Log("%s: range %u: 0x%llx bytes at 0x%llx, first word %08x", _name, i, _maps[i]->getLength(), _maps[i]->getPhysicalAddress(), words[0]);
        data = OSDynamicCast(OSData, provider->getProperty("test-read"));
        for (unsigned k = 0; data != nullptr && 8 * (k + 1) <= data->getLength(); k++) {
            uint32_t place[2];
            memcpy(place, static_cast<const uint8_t *>(data->getBytesNoCopy()) + 8 * k, sizeof(place));
            if (place[0] == i && place[1] % 4 == 0 && uint64_t(place[1]) + 4 <= _maps[i]->getLength()) {
                Log("%s: 0x%llx is %08x", _name, _maps[i]->getPhysicalAddress() + place[1], words[place[1] / 4]);
            }
        }
        if (test[0] == i && test[1] % 4 == 0 && uint64_t(test[1]) + 4 <= _maps[i]->getLength()) {
            volatile uint32_t &word = words[test[1] / 4];
            const uint32_t before = word;
            word = test[2];
            const uint32_t after = word;
            word = before;
            const uint32_t restored = word;
            const bool same = after == test[2] && restored == before;
            Log("%s: register 0x%x: was %08x, wrote %08x, read %08x, restored %08x: %s", _name, test[1], before, test[2], after, restored, same ? "ok" : "WRONG");
            good = good && same;
        }
    }
    return good;
}

// MARK: - Interrupts

void RP1Test::raise()
{
    if (_level) {
        *_register = _value;
        (void)*_register;
    } else {
        _nub->causeInterrupt(0);
    }
}

void RP1Test::lower()
{
    if (_level) {
        *_register = 0;
        (void)*_register;               // arrived in RP1 before anybody acknowledges the interrupt
    }
}

/// Waits for `more` calls after `before` of them, 100 ms or so at most. It sleeps between looks after a while: early in the boot there is
/// one core, and whoever only spins there keeps everybody else from running.
bool RP1Test::comes(unsigned before, unsigned more) const
{
    for (unsigned i = 0; i < 120; i++) {
        if (_calls - before >= more) {
            return true;
        }
        if (i < 20) {
            spin(10);
        } else {
            IOSleep(1);
        }
    }
    return false;
}

void RP1Test::action(IOInterruptEventSource *, int)
{
    if (_leaveUp != 0) {
        _leaveUp = _leaveUp - 1;
    } else {
        lower();
    }
    _calls = _calls + 1;
}

/// Does the whole work at interrupt level and lets no action follow.
bool RP1Test::says(IOFilterInterruptEventSource *)
{
    lower();
    _calls = _calls + 1;
    return false;
}

void RP1Test::handler(OSObject *target, void *, IOService *, int)
{
    static_cast<RP1Test *>(target)->says(nullptr);
}

bool RP1Test::rounds(const char *what)
{
    unsigned missed = 0;
    const unsigned first = _calls;
    const uint64_t start = milliseconds();
    for (unsigned i = 0; i < kRounds && missed < 5; i++) {
        const unsigned before = _calls;
        raise();
        missed += !comes(before);
    }
    Log("%s: %s: %u rounds, %u calls, %u missed, %llu ms%s", _name, what, kRounds, _calls - first, missed, milliseconds() - start, missed != 0 ? ": WRONG" : "");
    return missed == 0;
}

bool RP1Test::eventSource(IOService *provider)
{
    OSSharedPtr<IOInterruptEventSource> source(IOInterruptEventSource::interruptEventSource(this,
        OSMemberFunctionCast(IOInterruptEventSource::Action, this, &RP1Test::action), provider, 0), OSNoRetain);
    if (!source || _workLoop->addEventSource(source.get()) != kIOReturnSuccess) {
        Log("%s: event source: WRONG: it cannot be made", _name);
        return false;
    }
    source->enable();
    bool good = rounds("event source");
    if (_level) {
        good = held(provider) && good;
    }
    source->disable();
    _workLoop->removeEventSource(source.get());
    return good;
}

/// The action leaves the line up five times: it must be called again each time.
bool RP1Test::held(IOService *)
{
    IOSleep(5);
    const unsigned before = _calls;
    _leaveUp = 5;
    raise();
    const bool good = comes(before, 6);
    IOSleep(20);
    const unsigned calls = _calls - before;
    Log("%s: a level that stays up: %u calls%s", _name, calls, good && calls <= 8 ? "" : ": WRONG");
    _leaveUp = 0;
    lower();
    return good && calls <= 8;
}

bool RP1Test::filter(IOService *provider)
{
    OSSharedPtr<IOFilterInterruptEventSource> source(IOFilterInterruptEventSource::filterInterruptEventSource(this,
        OSMemberFunctionCast(IOInterruptEventSource::Action, this, &RP1Test::action),
        OSMemberFunctionCast(IOFilterInterruptEventSource::Filter, this, &RP1Test::says), provider, 0), OSNoRetain);
    if (!source || _workLoop->addEventSource(source.get()) != kIOReturnSuccess) {
        Log("%s: filter: WRONG: it cannot be made", _name);
        return false;
    }
    source->enable();
    const bool good = rounds("a filter that says no");
    source->disable();
    _workLoop->removeEventSource(source.get());
    return good;
}

/// Without an event source. Nothing comes while the interrupt is disabled, and nothing is forgotten.
bool RP1Test::disabled(IOService *provider)
{
    if (provider->registerInterrupt(0, this, &RP1Test::handler) != kIOReturnSuccess) {
        Log("%s: disable: WRONG: cannot register", _name);
        return false;
    }
    unsigned early = 0, missed = 0;
    provider->enableInterrupt(0);
    for (unsigned i = 0; i < 20; i++) {
        provider->disableInterrupt(0);
        const unsigned before = _calls;
        raise();
        IOSleep(2);
        early += _calls != before;
        provider->enableInterrupt(0);
        missed += !comes(before);
    }
    provider->disableInterrupt(0);
    provider->unregisterInterrupt(0);
    const bool second = provider->unregisterInterrupt(0) == kIOReturnSuccess;
    Log("%s: raised while disabled: 20 rounds, %u early, %u missed%s", _name, early, missed, early + missed != 0 || second ? ": WRONG" : "");
    return early + missed == 0 && !second;
}

bool RP1Test::unregistered(IOService *provider)
{
    unsigned refused = 0, missed = 0;
    for (unsigned i = 0; i < 50; i++) {
        refused += provider->registerInterrupt(0, this, &RP1Test::handler) != kIOReturnSuccess;
        provider->enableInterrupt(0);
        raise();
        refused += provider->unregisterInterrupt(0) != kIOReturnSuccess;        // while the interrupt is on its way
        const unsigned before = _calls;
        spin(200);
        missed += _calls != before;                                             // a call after the end
        lower();
    }
    // It works after all that.
    refused += provider->registerInterrupt(0, this, &RP1Test::handler) != kIOReturnSuccess;
    provider->enableInterrupt(0);
    const bool good = rounds("a plain handler, after 50 times on and off");
    provider->unregisterInterrupt(0);
    Log("%s: on and off: %u refused, %u calls too late%s", _name, refused, missed, refused + missed != 0 ? ": WRONG" : "");
    return good && refused + missed == 0;
}

bool RP1Test::startThread(thread_continue_t function)
{
    thread_t thread;
    OSIncrementAtomic(&_threads);
    if (kernel_thread_start(function, this, &thread) != KERN_SUCCESS) {
        OSDecrementAtomic(&_threads);
        return false;
    }
    thread_deallocate(thread);
    return true;
}

/// Three quarters of a core. The sleep lets everybody else go on.
void RP1Test::keepBusy(void *argument, wait_result_t)
{
    auto self = static_cast<RP1Test *>(argument);
    while (self->_loading) {
        spin(3000);
        IOSleep(1);
    }
    OSDecrementAtomic(&self->_threads);
    thread_terminate(current_thread());
}

void RP1Test::toggle(void *argument, wait_result_t)
{
    auto self = static_cast<RP1Test *>(argument);
    while (self->_loading) {
        self->_nub->disableInterrupt(0);
        spin(self->_toggles % 23);                  // every place in the interrupt's way comes up
        self->_nub->enableInterrupt(0);
        spin(self->_toggles % 37);
        self->_toggles = self->_toggles + 1;
        if (self->_toggles % 64 == 0) {
            IOSleep(1);
        }
    }
    OSDecrementAtomic(&self->_threads);
    thread_terminate(current_thread());
}

static uint32_t number(IOService *service, const char *name)
{
    OSSharedPtr<OSObject> property(service->copyProperty(name), OSNoRetain);
    auto value = OSDynamicCast(OSNumber, property.get());
    return value != nullptr ? value->unsigned32BitValue() : 0;
}

bool RP1Test::isCooled(IOService *fan, bool say) const
{
    const uint32_t temperature = number(fan, "Temperature"), rpm = number(fan, "FanRPM");
    OSSharedPtr<OSObject> property(fan->copyProperty("FanFault"), OSNoRetain);
    auto fault = OSDynamicCast(OSString, property.get());
    if (say) {
        Log("%s: %u.%u degrees, fan at %u rpm, level %u, fault: %s", _name, temperature / 1000, temperature % 1000 / 100, rpm, number(fan, "FanLevel"),
            fault != nullptr ? fault->getCStringNoCopy() : "not known yet");
    }
    return temperature != 0 && temperature < 80'000 && rpm != 0 && fault != nullptr && fault->isEqualTo("none");
}

bool RP1Test::isBelowFullSpeed(IOService *fan)
{
    return number(fan, "FanLevel") < 255;
}

/// One device after the other, or their busy threads keep each other from running.
static IOLock *gLoadLock = IOLockAlloc();

/// The fan's driver, if the node names one. False: a load must not start.
bool RP1Test::findFan(IOService *provider, OSSharedPtr<IOService> &fan)
{
    auto name = OSDynamicCast(OSData, provider->getProperty("test-cooling"));
    if (name == nullptr) {
        return true;
    }
    OSSharedPtr<OSDictionary> matching(IOService::serviceMatching(static_cast<const char *>(name->getBytesNoCopy())), OSNoRetain);
    fan.reset(IOService::waitForMatchingService(matching.get(), 5 * NSEC_PER_SEC), OSNoRetain);
    for (unsigned i = 0; fan && i < 45 && !hasReserve(fan.get(), i % 5 == 4); i++) {
        IOSleep(1000);                              // after a fault, such as a standstill, its driver stays at full speed for 30 seconds
    }
    if (!fan || !hasReserve(fan.get(), true)) {
        Log("%s: no load: WRONG: %s", _name, fan ? "the fan does not turn below full speed, says its driver" : "the fan's driver does not run");
        return false;
    }
    return true;
}

/// Within the two seconds that it may take, and a little more.
bool RP1Test::quietBecomes(IOService *fan, bool quiet)
{
    const uint64_t from = milliseconds();
    for (;;) {
        OSSharedPtr<OSObject> property(fan->copyProperty("FanQuiet"), OSNoRetain);
        const bool there = property.get() == (quiet ? kOSBooleanTrue : kOSBooleanFalse);
        const uint64_t took = milliseconds() - from;
        if (there || took > 3000) {
            IOSleep(100);                           // the speed is written after it
            Log("FanQuiet %s after %llu ms, level %u%s", quiet ? "yes" : "no", took, number(fan, "FanLevel"), there ? "" : ": WRONG: it is not");
            return there;
        }
        IOSleep(10);
    }
}

void RP1Test::askForQuiet(void *argument, wait_result_t)
{
    auto self = static_cast<RP1Test *>(argument);
    bool good = false;
    if (auto name = OSDynamicCast(OSData, self->_nub->getProperty("test-quiet"))) {      // in here, as thread_terminate() never returns and would leave the references behind
        OSSharedPtr<OSDictionary> matching(IOService::serviceMatching(static_cast<const char *>(name->getBytesNoCopy())), OSNoRetain);
        OSSharedPtr<IOService> fan(IOService::waitForMatchingService(matching.get(), 30 * NSEC_PER_SEC), OSNoRetain);
        OSSharedPtr<const OSSymbol> quiet(OSSymbol::withCString("fan-quiet"), OSNoRetain), other(OSSymbol::withCString("fan-quite"), OSNoRetain);
        if (fan) {
            const auto call = [&](const OSSymbol *what, uintptr_t value, IOReturn want) {
                const IOReturn got = fan->callPlatformFunction(what, false, reinterpret_cast<void *>(value), nullptr, nullptr, nullptr);
                Log("%s %llu: 0x%x%s", what->getCStringNoCopy(), static_cast<unsigned long long>(value), got, got == want ? "" : ": WRONG");
                return got == want;
            };
            IOSleep(5000);                              // two updates: its own speed
            Log("before: level %u", number(fan.get(), "FanLevel"));
            good = quietBecomes(fan.get(), false);
            good = call(other.get(), 1, kIOReturnUnsupported) && good;
            good = call(quiet.get(), 2, kIOReturnBadArgument) && good;
            good = call(quiet.get(), ~0ul, kIOReturnBadArgument) && good;
            good = quietBecomes(fan.get(), false) && good;
            good = call(quiet.get(), 1, kIOReturnSuccess) && quietBecomes(fan.get(), true) && good;
            good = call(quiet.get(), 0, kIOReturnSuccess) && quietBecomes(fan.get(), false) && good;
            good = call(quiet.get(), 1, kIOReturnSuccess) && quietBecomes(fan.get(), true) && good;
        }
    }
    Log("quiet: %s", good ? "passed" : "FAILED");
    OSDecrementAtomic(&self->_threads);
    thread_terminate(current_thread());
}

/// All of a core, but for a moment in every 50 ms that lets the others go on.
void RP1Test::compute(void *argument, wait_result_t)
{
    auto self = static_cast<RP1Test *>(argument);
    constexpr size_t kWords = 4096;
    auto words = IONewData(uint64_t, kWords);
    uint64_t a = 0x9e3779b97f4a7c15, b = 1, c = 2, d = 3;
    for (size_t i = 0; words != nullptr && i < kWords; i++) {
        words[i] = a * i;
    }
    while (words != nullptr && self->_loading) {
        const uint64_t end = milliseconds() + 50;
        while (milliseconds() < end) {
            for (size_t i = 0; i < kWords; i += 4) {
                b = words[i] * a + c;
                c = words[i + 1] * b + d;
                d = words[i + 2] * a ^ b;
                words[i + 3] += d * c;
            }
        }
        IOSleep(1);
    }
    if (words != nullptr) {
        IODeleteData(words, uint64_t, kWords);
    }
    OSDecrementAtomic(&self->_threads);
    thread_terminate(current_thread());
}

bool RP1Test::computed(IOService *provider, uint32_t length)
{
    IOSleep(1000);                                  // the other devices' loads first
    IOLockLock(gLoadLock);
    OSSharedPtr<IOService> fan;
    bool good = findFan(provider, fan);
    if (good) {
        Log("%s: all cores compute for %u s", _name, length / 1000);
        _loading = true;
        for (unsigned i = 0; i < 4; i++) {
            good = startThread(&RP1Test::compute) && good;
        }
        const uint64_t start = milliseconds();
        bool cooled = true;
        for (unsigned i = 1; cooled && milliseconds() - start < length; i++) {
            IOSleep(1000);
            cooled = !fan || isCooled(fan.get(), i % 10 == 0);
        }
        const uint64_t took = milliseconds() - start;
        _loading = false;
        while (_threads != 0) {
            IOSleep(1);
        }
        if (!cooled) {
            isCooled(fan.get(), true);
        }
        good = good && cooled;
        Log("%s: computed for %llu s%s", _name, took / 1000, good ? "" : ": WRONG: ended early");
    }
    IOLockUnlock(gLoadLock);
    return good;
}

/// Nothing may be lost, however the interrupt, the disable and the enable fall together.
bool RP1Test::loaded(IOService *provider, uint32_t length)
{
    IOLockLock(gLoadLock);
    IOSleep(3000);                                  // until the other cores are there
    OSSharedPtr<IOService> fan;
    if (!findFan(provider, fan)) {
        IOLockUnlock(gLoadLock);
        return false;
    }
    if (provider->registerInterrupt(0, this, &RP1Test::handler) != kIOReturnSuccess) {
        IOLockUnlock(gLoadLock);
        Log("%s: load: WRONG: cannot register", _name);
        return false;
    }
    provider->enableInterrupt(0);
    _loading = true;
    bool good = startThread(&RP1Test::toggle);
    for (unsigned i = 0; i < 4; i++) {
        good = startThread(&RP1Test::keepBusy) && good;
    }
    unsigned raised = 0, missed = 0;
    const uint64_t start = milliseconds();
    const unsigned first = _calls;
    uint64_t longest = 0, next = start + 1000;
    bool cooled = true;
    while (milliseconds() - start < length && missed < 5 && cooled) {
        if (fan && milliseconds() >= next) {
            next += 1000;
            cooled = isCooled(fan.get(), true);
        }
        const unsigned before = _calls;
        const uint64_t from = milliseconds();
        raise();
        raised++;
        missed += !comes(before);
        const uint64_t took = milliseconds() - from;
        longest = took > longest ? took : longest;
    }
    const uint64_t took = milliseconds() - start;
    _loading = false;
    while (_threads != 0) {
        IOSleep(1);
    }
    provider->disableInterrupt(0);
    provider->unregisterInterrupt(0);
    lower();
    IOLockUnlock(gLoadLock);
    if (!cooled) {
        Log("%s: the load ended early: WRONG: the fan or the temperature, see above", _name);
    }
    good = good && cooled && missed == 0 && raised >= length / 10;        // else it was no test
    Log("%s: under load: %llu ms, %u raised, %u calls, %u times off and on, %u missed, the longest wait %llu ms%s", _name, took, raised, _calls - first,
        _toggles, missed, longest, good ? "" : ": WRONG");
    return good;
}

bool RP1Test::testInterrupt(IOService *provider)
{
    uint32_t place[3] = { 0, 0, 0 }, line[2] = { 0, 0 };
    auto data = OSDynamicCast(OSData, provider->getProperty("test-raise"));
    if (data != nullptr && data->getLength() == sizeof(place)) {
        memcpy(place, data->getBytesNoCopy(), sizeof(place));
    }
    data = OSDynamicCast(OSData, provider->getProperty("interrupts"));
    if (data != nullptr && data->getLength() >= sizeof(line)) {
        memcpy(line, data->getBytesNoCopy(), sizeof(line));
    }
    if (place[0] >= kMaxRanges || !_maps[place[0]] || uint64_t(place[1]) + 4 > _maps[place[0]]->getLength() || (_level && place[2] == 0)) {
        Log("%s: `test-raise` is WRONG", _name);
        return false;
    }
    _register = reinterpret_cast<volatile uint32_t *>(_maps[place[0]]->getVirtualAddress() + place[1]);
    _value = place[2];
    _workLoop.reset(IOWorkLoop::workLoop(), OSNoRetain);

    FakeRP1 fake;
    data = OSDynamicCast(OSData, provider->getProperty("test-fake"));
    if (data != nullptr && data->getLength() == sizeof(uint64_t)) {
        uint64_t at;
        memcpy(&at, data->getBytesNoCopy(), sizeof(at));
        if (!fake.start(provider->getProvider()->getProvider(), at, line[0], _level, _register)) {
            Log("%s: the fake RP1 does not start: WRONG", _name);
            return false;
        }
    }
    int type;
    bool good = _workLoop && provider->getInterruptType(1, &type) != kIOReturnSuccess;
    Log("%s: line %u, %s", _name, line[0], _level ? "a level" : "an edge");
    good = good && eventSource(provider);
    good = filter(provider) && good;
    good = disabled(provider) && good;
    good = unregistered(provider) && good;
    uint32_t length = 0;
    data = OSDynamicCast(OSData, provider->getProperty("test-load"));
    if (data != nullptr && data->getLength() == sizeof(length)) {
        memcpy(&length, data->getBytesNoCopy(), sizeof(length));
        good = loaded(provider, length) && good;
    }
    data = OSDynamicCast(OSData, provider->getProperty("test-compute"));
    if (data != nullptr && data->getLength() == sizeof(length)) {
        memcpy(&length, data->getBytesNoCopy(), sizeof(length));
        good = computed(provider, length) && good;
    }
    fake.stop();
    return good;
}
