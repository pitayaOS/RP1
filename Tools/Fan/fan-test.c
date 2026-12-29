// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  fan-test.c: sets fan curves as an app does (FanCalls.h). In macOS in QEMU, as root; Tools/Header/qemu-test.py starts it, and i2c-plugin.cpp plays the temperature and the rotation.
//
//  fan-test                 everything, about four minutes
//  fan-test hold <speed>    sets one speed and waits to be killed
//  fan-test end halt|panic  in QEMU: half speed for an app's curve, and then the machine ends, for end-test.py
//  fan-test degrees <n>     in QEMU: so warm is the chip from now on, for `quiet` in another process
//  fan-test levels          for a Pi: every level from 64 to 255 up and down, 30 seconds each, and the rotation at each. Loud. The fan may be slower than without this program, but never
//                           slower than the driver's lowest curve
//  fan-test quiet <minutes> for a Pi: how warm the chip gets on that lowest curve with all processors busy, 60 minutes at most. It ends at 75 degrees, where this curve
//                           asks for full speed too, or if anything is wrong with the fan. However it ends, the driver's own curve is back within 2 seconds. Quiet, unless the chip gets hot
//
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include "../Header/pico.h"
#include "../../RP1Fan/FanCalls.h"

enum { DEGREES = 10, TURNS = 11 };

static int good, bad;
static const FanCurve lowest = { 5, 0, { { 0, 64 }, { 50000, 77 }, { 60000, 128 }, { 67500, 179 }, { 75000, 255 } } };
static const FanCurve own = { 5, 0, { { 0, 64 }, { 50000, 102 }, { 57000, 153 }, { 64000, 204 }, { 70000, 255 } } };

static bool check(bool right, const char *what) {
    *(right ? &good : &bad) += 1;
    printf("%s %s\n", right ? "ok    " : "FAILED", what);
    fflush(stdout);
    return right;
}

static io_service_t find(void) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RP1Fan"));
    return service ? service : IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RP1Fan"));
}

static kern_return_t open_fan(io_connect_t *fan) {
    io_service_t service = find();
    if (!service) return kIOReturnNotFound;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, fan);
    IOObjectRelease(service);
    return result;
}

static int number(const char *name) {
    int value = -1;
    io_service_t service = find();
    CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    CFTypeRef is = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
    if (is && CFGetTypeID(is) == CFNumberGetTypeID()) CFNumberGetValue(is, kCFNumberIntType, &value);
    if (is) CFRelease(is);
    CFRelease(key);
    IOObjectRelease(service);
    return value;
}

static bool word(const char *name, const char *wanted) {
    char text[80] = "";
    io_service_t service = find();
    CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    CFTypeRef is = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
    if (is && CFGetTypeID(is) == CFStringGetTypeID()) CFStringGetCString(is, text, sizeof(text), kCFStringEncodingUTF8);
    if (is) CFRelease(is);
    CFRelease(key);
    IOObjectRelease(service);
    return !strcmp(text, wanted);
}

static bool yes(const char *name) {
    io_service_t service = find();
    CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    CFTypeRef is = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
    const bool right = is && CFGetTypeID(is) == CFBooleanGetTypeID() && CFBooleanGetValue(is);
    if (is) CFRelease(is);
    CFRelease(key);
    IOObjectRelease(service);
    return right;
}

/// The driver looks every 2 seconds, and QEMU may be slow.
static bool becomes(int level, double seconds) {
    for (int i = 0; i < seconds * 10; i++) {
        if (number("FanLevel") == level) return true;
        usleep(100000);
    }
    printf("       level %d instead of %d\n", number("FanLevel"), level);
    return false;
}

/// For what must not change: three looks of the driver.
static bool stays(int level) {
    for (int i = 0; i < 65; i++) {
        usleep(100000);
        if (number("FanLevel") != level) {
            printf("       level %d instead of %d\n", number("FanLevel"), level);
            return false;
        }
    }
    return true;
}

static kern_return_t set(io_connect_t fan, const FanCurve *curve) {
    return IOConnectCallMethod(fan, kFanSet, NULL, 0, curve, sizeof(*curve), NULL, NULL, NULL, NULL);
}

static kern_return_t one(io_connect_t fan, uint32_t speed) {
    return set(fan, &(FanCurve){ 1, 0, { { 0, speed } } });
}

static kern_return_t reset(io_connect_t fan) {
    return IOConnectCallMethod(fan, kFanReset, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL);
}

static FanLook look(io_connect_t fan) {
    FanLook in;
    size_t size = sizeof(in);
    memset(&in, 0xee, sizeof(in));
    if (IOConnectCallMethod(fan, kFanLook, NULL, 0, NULL, 0, NULL, NULL, &in, &size) || size != sizeof(in)) in.state = 99;
    return in;
}

static uint32_t duty(void) {
    uint32_t in = 0;
    pico_order(2, 0);                                           // so that the plugin looks
    return pico_read(176, &in, sizeof(in)) ? in : 9999;
}

static void calls(io_connect_t fan) {
    uint64_t out[2] = { 0 };
    uint32_t count = 2;
    check(!IOConnectCallMethod(fan, kFanInterface, NULL, 0, NULL, 0, out, &count, NULL, NULL) && out[0] == kFanVersion && out[1] == kFanSelectors, "the interface");
    check(IOConnectCallMethod(fan, kFanSelectors, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL) == kIOReturnUnsupported, "a call that does not exist");
    const FanLook is = look(fan);
    const FanCurve none = { 0 };
    check(is.state == kFanNobody && is.hysteresis == 5000 && !memcmp(&is.own, &own, sizeof(own)) && !memcmp(&is.lowest, &lowest, sizeof(lowest)) && !memcmp(&is.set, &none, sizeof(none)), "the driver's own curve, and the lowest");
    check(number("FanLevel") == 64 && word("FanCurve", "own") && duty() == 502, "the fan follows it");

    check(!one(fan, 128) && becomes(128, 6) && word("FanCurve", "app") && look(fan).state == kFanMine && duty() == 1004, "a faster one counts, and the fan gets it");
    check(!one(fan, 64) && becomes(64, 6) && look(fan).state == kFanMine && look(fan).set.steps[0].speed == 64 && duty() == 502, "the slowest one");
    check(!one(fan, 255) && becomes(255, 6) && duty() == 2000 && word("FanFault", "none"), "full speed");
    check(!reset(fan) && becomes(64, 6) && word("FanCurve", "own") && look(fan).state == kFanNobody && !reset(fan), "given back, also twice");

    static uint8_t large[5000];
    const FanCurve fine = { 1, 0, { { 0, 200 } } };
    memcpy(large, &fine, sizeof(fine));
    static const FanCurve wrong[] = {
        { 0, 0, { { 0, 0 } } }, { 9, 0, { { 0, 100 } } }, { UINT32_MAX, 0, { { 0, 100 } } }, { 1, 1, { { 0, 100 } } }, { 1, 0, { { 0, 63 } } }, { 1, 0, { { 0, 256 } } },
        { 1, 0, { { 0, 2147484 } } }, { 1, 0, { { 1, 100 } } }, { 1, 0, { { 0, 100 }, { 0, 1 } } }, { 2, 0, { { 0, 100 }, { 5000, 120 } } }, { 2, 0, { { 0, 100 }, { 40000, 99 } } },
        { 2, 0, { { 0, 100 }, { 85001, 120 } } }, { 2, 0, { { 0, 100 }, { INT32_MIN, 120 } } }, { 3, 0, { { 0, 100 }, { 40000, 120 }, { INT32_MIN, 130 } } },
    };
    bool right = true;
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        const bool refused = !one(fan, 200) && set(fan, &wrong[i]) == kIOReturnBadArgument && look(fan).state == kFanNobody;
        if (!refused) printf("       number %zu\n", i);
        right = right && refused;
    }
    check(right, "wrong curves are refused, and end the one before");
    // Calls that never come to the driver's own check
    const uint64_t scalar = 1;
    uint8_t room[8];
    size_t some = sizeof(room);
    right = true;
    for (int i = 0; i < 7; i++) {
        static const size_t sizes[] = { 0, 71, 73, 144, 5000 };
        right = right && !one(fan, 200);
        const kern_return_t result = i < 5 ? IOConnectCallMethod(fan, kFanSet, NULL, 0, sizes[i] ? large : NULL, sizes[i], NULL, NULL, NULL, NULL)
            : i == 5 ? IOConnectCallMethod(fan, kFanSet, &scalar, 1, &fine, sizeof(fine), NULL, NULL, NULL, NULL)
                     : IOConnectCallMethod(fan, kFanSet, NULL, 0, &fine, sizeof(fine), NULL, NULL, room, &some);
        const bool refused = result == kIOReturnBadArgument && look(fan).state == kFanNobody;
        if (!refused) printf("       number %d: %x, state %u\n", i, result, look(fan).state);
        right = right && refused;
    }
    mach_port_t port = MACH_PORT_NULL;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    uint64_t reference[8] = { 0 };
    right = right && !one(fan, 200) && IOConnectCallAsyncMethod(fan, kFanSet, port, reference, 1, NULL, 0, &fine, sizeof(fine), NULL, NULL, NULL, NULL) == kIOReturnBadArgument && look(fan).state == kFanNobody;
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    check(right, "calls of a wrong form too");
    check(becomes(64, 6), "and the fan follows the driver's curve");
}

static void temperatures(io_connect_t fan) {
    static const FanCurve steps = { 3, 0, { { 0, 80 }, { 40000, 120 }, { 48000, 200 } } };
    check(!set(fan, &steps) && becomes(120, 6), "45 degrees: the second of three steps");
    check(pico_order(DEGREES, 49) && becomes(200, 6) && pico_order(DEGREES, 44) && stays(200), "a warmer one, and its hysteresis");
    check(!set(fan, &steps) && stays(200), "the same curve again changes nothing");
    check(pico_order(DEGREES, 42) && becomes(120, 6) && pico_order(DEGREES, 30) && becomes(80, 6), "and back");
    check(pico_order(DEGREES, 66) && becomes(200, 6) && stays(200) && word("FanCurve", "app"), "66 degrees: the driver's own would be a little faster");
    check(!one(fan, 64) && becomes(128, 6) && word("FanCurve", "app"), "a curve that is too slow: the lowest counts");
    check(pico_order(DEGREES, 69) && becomes(179, 6) && pico_order(DEGREES, 76) && becomes(255, 6) && word("FanFault", "none"), "and it rises, to full speed at 75");
    check(pico_order(DEGREES, 58) && becomes(128, 6) && !reset(fan) && becomes(153, 6) && word("FanCurve", "own"), "without the app the driver's own is where it would be");
    check(!one(fan, 64) && becomes(128, 6) && pico_order(TURNS, 0) && becomes(255, 6) && look(fan).state == kFanStalled && word("FanCurve", "own"), "the fan stands still at a speed below the driver's own: the curve is given up");
    check(pico_order(TURNS, 24) && becomes(153, 45) && look(fan).state == kFanStalled, "the driver's own afterwards");
    // The sensor has steps of half a degree: 45 reads as 45.2, where the driver's step from 50 does not end yet
    check(pico_order(DEGREES, 45) && becomes(102, 6) && pico_order(DEGREES, 40) && becomes(64, 6) && pico_order(DEGREES, 45) && stays(64), "cool again");
}

static void faults(io_connect_t fan) {
    check(number("FanCount") == 1 && number("FanFaultCode") == 0 && yes("PitayaSensors"), "there is a fan, and others find it");
    check(!one(fan, 100) && becomes(100, 6), "a curve");
    check(pico_order(DEGREES, 0) && becomes(255, 6) && word("FanFault", "the temperature cannot be read") && number("FanFaultCode") == 1 && !one(fan, 100) && !one(fan, 110) && stays(255), "no temperature: full speed, whatever is set");
    check(pico_order(DEGREES, 45) && !reset(fan) && !one(fan, 100) && stays(255) && word("FanFault", "none"), "and for a while after it");
    check(becomes(100, 40) && look(fan).state == kFanMine, "then the curve counts again");
    check(pico_order(TURNS, 0) && becomes(255, 6) && word("FanFault", "the fan does not turn") && number("FanFaultCode") == 3 && look(fan).state == kFanStalled && word("FanCurve", "own"), "the fan stands still: the curve is given up");
    check(pico_order(TURNS, 24) && becomes(64, 45) && look(fan).state == kFanStalled, "the driver's own afterwards, and the app can see why");
    check(number("FanCount") == 1, "a fan that stood still is still one");
    check(!one(fan, 100) && becomes(100, 6) && look(fan).state == kFanMine && !reset(fan) && becomes(64, 6), "set again, it counts");
    check(!one(fan, 100) && becomes(100, 6) && pico_order(DEGREES, 130) && becomes(255, 6) && word("FanFault", "the temperature makes no sense") && number("FanFaultCode") == 2 && number("Temperature") == 0, "130 degrees: full speed");
    check(pico_order(TURNS, 250) && pico_order(DEGREES, 45) && stays(255) && word("FanFault", "the fan's speed makes no sense") && number("FanFaultCode") == 4, "25000 rpm at 45 degrees: it stays at full speed");
    check(pico_order(TURNS, 24) && becomes(100, 45) && word("FanFault", "none") && !reset(fan) && becomes(64, 6), "and the app's curve counts again when both are right");
}

/// A process with a connection and a curve of its own; it says so through the pipe and waits.
static pid_t holder(uint32_t speed, bool leaves) {
    int ends[2];
    char said = 0;
    pipe(ends);
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        io_connect_t fan;
        said = !open_fan(&fan) && (!speed || !one(fan, speed)) ? 'y' : 'n';
        write(ends[1], &said, 1);
        if (leaves) _exit(0);
        while (true) pause();
    }
    close(ends[1]);
    read(ends[0], &said, 1);
    close(ends[0]);
    if (said == 'y') return child;
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    return -1;
}

static void end(pid_t child, int how) {
    if (child <= 0) return;
    if (how) kill(child, how);
    waitpid(child, NULL, 0);
}

static void several(io_connect_t fan) {
    io_connect_t second = 0, third = 0;
    check(!open_fan(&second) && open_fan(&third) == kIOReturnNoResources, "two connections of one process, and no third");
    check(!one(fan, 100) && !one(second, 140) && becomes(140, 6) && look(fan).state == kFanOther && look(fan).set.steps[0].speed == 140 && look(second).state == kFanMine, "the last one counts");
    check(one(fan, 1) == kIOReturnBadArgument && !reset(fan) && look(second).state == kFanMine && stays(140), "nothing of the other's changes that");
    IOServiceClose(second);
    check(becomes(64, 6) && look(fan).state == kFanNobody, "its end gives the driver's own curve, not the one before");

    pid_t child = holder(150, false);
    check(child > 0 && becomes(150, 6) && look(fan).state == kFanOther, "another process");
    end(child, SIGKILL);
    check(becomes(64, 6) && look(fan).state == kFanNobody, "is killed: the driver's own again");
    child = holder(150, true);
    end(child, 0);
    check(child > 0 && becomes(64, 6) && look(fan).state == kFanNobody, "ends by itself: the same");
    bool right = true;
    for (int i = 0; right && i < 200; i++) {
        child = holder(150, i % 2);
        right = child > 0;
        end(child, i % 2 ? 0 : SIGKILL);
        for (int k = 0; k < 50 && look(fan).state != kFanNobody; k++) usleep(20000);
        right = right && look(fan).state == kFanNobody;
    }
    check(right, "200 of them");
    pid_t children[7];
    right = true;
    for (int i = 0; i < 7; i++) {
        children[i] = holder(0, false);
        right = right && children[i] > 0;
    }
    check(right && holder(0, false) < 0, "eight connections in all, and no ninth");
    for (int i = 0; i < 7; i++) end(children[i], SIGKILL);
    usleep(300000);
    child = holder(0, false);
    check(child > 0, "and places again afterwards");
    end(child, SIGKILL);
}

static atomic_bool enough;

static void *load(void *argument) {
    double *numbers = argument;
    while (!enough) for (int i = 0; i < 64; i++) numbers[i] = numbers[i] * 1.0000001 + 0.5 / (numbers[i] + 1);
    return NULL;
}

/// `fan-test quiet` whose main thread hangs, with all processors busy: the driver goes on by itself, and the curve is over with the program.
static void hanging(io_connect_t fan) {
    int ends[2];
    char said = 0;
    pipe(ends);
    fflush(stdout);
    const pid_t child = fork();
    if (child == 0) {
        static double numbers[16][64];
        io_connect_t mine;
        said = !open_fan(&mine) && !set(mine, &lowest) ? 'y' : 'n';
        for (int i = 0; i < sysconf(_SC_NPROCESSORS_ONLN) && i < 16; i++) {
            pthread_t thread;
            pthread_create(&thread, NULL, load, numbers[i]);
        }
        write(ends[1], &said, 1);
        while (true) pause();
    }
    close(ends[1]);
    read(ends[0], &said, 1);
    close(ends[0]);
    check(said == 'y' && pico_order(DEGREES, 58) && becomes(77, 10) && word("FanCurve", "app") && look(fan).state == kFanOther, "a program hangs under full load on the lowest curve: 58 degrees");
    check(pico_order(DEGREES, 69) && becomes(179, 10) && pico_order(DEGREES, 76) && becomes(255, 10), "the driver follows the temperature without it, to full speed");
    check(pico_order(DEGREES, 58) && becomes(128, 10), "and down again");
    end(child, SIGKILL);
    check(becomes(153, 6) && word("FanCurve", "own") && look(fan).state == kFanNobody, "it is killed: the driver's own curve");
    check(pico_order(DEGREES, 40) && becomes(64, 6) && pico_order(DEGREES, 45) && stays(64), "cool again");
}

static void rights(io_connect_t fan) {
    check(!one(fan, 120), "root's curve");
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        io_connect_t mine, late;
        if (open_fan(&mine)) _exit(1);
        if (setgid((gid_t)-2) || setuid((uid_t)-2)) _exit(2);              // nobody: surely not at the screen
        if (open_fan(&late) != kIOReturnNotPrivileged) _exit(3);
        if (one(mine, 200) != kIOReturnNotPrivileged) _exit(4);
        if (look(mine).state != kFanOther) _exit(5);
        _exit(0);
    }
    int status = -1;
    waitpid(child, &status, 0);
    if (status) printf("       %d\n", WEXITSTATUS(status));
    check(!status && look(fan).state == kFanMine, "a user who is not at the screen opens nothing, sets nothing with a connection from before, and ends nobody's curve");
    reset(fan);
}

static atomic_int surprises, sets;

static void *worker(void *argument) {
    unsigned seed = (unsigned)(uintptr_t)argument;
    while (!enough) {
        io_connect_t fan;
        const kern_return_t opened = open_fan(&fan);
        if (opened) {
            if (opened != kIOReturnNoResources) surprises++;
            usleep(1000);
            continue;
        }
        for (int i = 0; i < 20; i++) {
            const int what = rand_r(&seed) % 4;
            const kern_return_t result = what == 0 ? reset(fan) : what == 1 ? (look(fan).state < 99 ? 0 : 1) : one(fan, 64 + rand_r(&seed) % 192);
            if (result) surprises++;
            sets++;
        }
        IOServiceClose(fan);
    }
    return NULL;
}

/// Four processes with two threads each, and one more that closes under the others' calls.
static void many(void) {
    fflush(stdout);
    pid_t children[4];
    for (int i = 0; i < 4; i++) {
        children[i] = fork();
        if (children[i] == 0) {
            pthread_t threads[2];
            for (int k = 0; k < 2; k++) pthread_create(&threads[k], NULL, worker, (void *)(uintptr_t)(10 * i + k + 1));
            sleep(10);
            if (i == 0) kill(getpid(), SIGKILL);                // in the middle of it
            enough = true;
            for (int k = 0; k < 2; k++) pthread_join(threads[k], NULL);
            printf("       %d calls, %d of them wrong\n", sets, surprises);
            fflush(stdout);
            _exit(surprises != 0 || sets < 100);
        }
    }
    bool right = true;
    for (int i = 0; i < 4; i++) {
        int status = 0;
        waitpid(children[i], &status, 0);
        right = right && (i == 0 ? WIFSIGNALED(status) : status == 0);
    }
    check(right, "many at once, opening and closing, one killed in the middle");
}

static int levels(void) {
    static const uint32_t all[] = { 64, 80, 102, 128, 153, 179, 204, 230, 255 };
    enum { COUNT = sizeof(all) / sizeof(all[0]) };
    io_connect_t fan;
    if (!check(!open_fan(&fan), "the fan's driver takes curves")) return 1;
    int turns[2][COUNT];
    for (int i = 0; i < 2 * COUNT; i++) {
        const int k = i < COUNT ? i : 2 * COUNT - 1 - i;
        if (one(fan, all[k])) break;
        sleep(26);
        long sum = 0;
        int least = 1 << 30, most = 0;
        for (int n = 0; n < 4; n++) {
            const int now = number("FanRPM");
            sum += now;
            least = now < least ? now : least;
            most = now > most ? now : most;
            usleep(1000000);
        }
        turns[i >= COUNT][k] = (int)(sum / 4);
        printf("       asked %u, level %d: %d to %d rpm, %d.%d degrees, %s\n", all[k], number("FanLevel"), least, most, number("Temperature") / 1000, number("Temperature") % 1000 / 100,
               look(fan).state == kFanMine ? "ours" : "NOT OURS");
        fflush(stdout);
        check(look(fan).state == kFanMine && least > 0, "it turns, and the curve counts");
    }
    bool rises = true;
    for (int way = 0; way < 2; way++) {
        for (int k = 1; k < COUNT; k++) rises = rises && turns[way][k] > turns[way][k - 1];
    }
    check(rises, "each higher level turns faster, up and down");
    IOServiceClose(fan);
    sleep(5);
    check(word("FanCurve", "own"), "the driver's own curve again");
    return bad != 0;
}

// What the firmware says, through the driver BroadcomBCM2712Mailbox, or one with the name BCM2712Mailbox; only reads. The numbers are from its MailboxCalls.h, version 1, where a number never gets another meaning
enum { MAILBOX_READ = 1, MAILBOX_THROTTLED = 1, MAILBOX_CLOCK_ARM = 2, MAILBOX_TEXT = 2048 };

/// "throttled=0x0" as 0, "frequency(0)=2400000000" as that; -1 if there is no answer.
static long long firmware(io_connect_t mailbox, uint64_t request) {
    char text[MAILBOX_TEXT + 1] = "";
    uint64_t out[2] = { 0 };
    uint32_t count = 2;
    size_t size = MAILBOX_TEXT;
    if (!mailbox || IOConnectCallMethod(mailbox, MAILBOX_READ, &request, 1, NULL, 0, out, &count, text, &size) || (int32_t)out[0]) return -1;
    text[size] = 0;
    const char *value = strchr(text, '=');
    return value ? strtoll(value + 1, NULL, 0) : -1;
}

/// How warm the chip gets on the lowest curve with all processors busy. 75 degrees end it: that curve asks for full speed there too, so there is nothing more to learn, and it is a result.
static int quiet(int minutes) {
    io_connect_t fan, mailbox = 0;
    if (!check(minutes > 0 && minutes <= 60, "1 to 60 minutes") || !check(!open_fan(&fan), "the fan's driver takes curves")) return 1;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BroadcomBCM2712Mailbox"));
    if (!service) service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BCM2712Mailbox"));
    if (service && IOServiceOpen(service, mach_task_self(), 0, &mailbox)) mailbox = 0;
    const FanLook at_first = look(fan);
    if (!check(at_first.state == kFanNobody && memcmp(&at_first.own, &at_first.lowest, sizeof(FanCurve)), "nobody has a curve, and the lowest is another one than the driver's own")) return 1;
    printf("       before: %d.%d degrees, level %d, %d rpm, ARM %lld MHz, throttled 0x%llx\n", number("Temperature") / 1000, number("Temperature") % 1000 / 100, number("FanLevel"), number("FanRPM"),
           firmware(mailbox, MAILBOX_CLOCK_ARM) / 1000000, firmware(mailbox, MAILBOX_THROTTLED));
    if (!check(!set(fan, &at_first.lowest), "the lowest curve")) return 1;
    alarm((unsigned)minutes * 60 + 60);                         // if a call never returns: the end of the program is the end of its curve and of its load
    const int processors = (int)sysconf(_SC_NPROCESSORS_ONLN);
    pthread_t threads[16];
    static double numbers[16][64];
    for (int i = 0; i < processors && i < 16; i++) pthread_create(&threads[i], NULL, load, numbers[i]);
    int most = 0, later = 0, seconds = 0;                       // the warmest, in all and in the last third
    long long slowest = 1LL << 62, fastest = 0, limits = 0;
    bool right = true, hot = false, told = true;
    const time_t start = time(NULL);
    for (int i = 1; seconds < minutes * 60 && right && !hot; i++) {
        sleep(2);
        seconds = (int)(time(NULL) - start);
        const int degrees = number("Temperature"), turns = number("FanRPM"), level = number("FanLevel");
        most = degrees > most ? degrees : most;
        later = seconds >= minutes * 40 && degrees > later ? degrees : later;
        hot = degrees >= 75000;
        right = degrees > 0 && turns > 0 && word("FanFault", "none") && look(fan).state == kFanMine;
        if (i % 5 && right && !hot) continue;
        const long long clock = firmware(mailbox, MAILBOX_CLOCK_ARM), throttled = firmware(mailbox, MAILBOX_THROTTLED);
        told = told && clock > 0 && throttled >= 0;
        slowest = clock < slowest ? clock : slowest;
        fastest = clock > fastest ? clock : fastest;
        limits |= throttled < 0 ? 0 : throttled & 0xf;
        printf("       %4d s: %d.%d degrees, level %d, %d rpm, ARM %lld MHz, throttled 0x%llx\n", seconds, degrees / 1000, degrees % 1000 / 100, level, turns, clock / 1000000, throttled);
        fflush(stdout);
    }
    enough = true;                                              // the load first, then the curve
    for (int i = 0; i < processors && i < 16; i++) pthread_join(threads[i], NULL);
    IOServiceClose(fan);
    if (hot) printf("       RESULT: reached 75 degrees after %d.%d minutes; load and curve are given back\n", seconds / 60, seconds % 60 / 6);
    else printf("       RESULT: %d minutes, at most %d.%d degrees, in the last third %d.%d\n", seconds / 60, most / 1000, most % 1000 / 100, later / 1000, later % 1000 / 100);
    printf("       the processors' clock: %lld to %lld MHz, limits meanwhile 0x%llx\n", slowest / 1000000, fastest / 1000000, limits);
    check(right, "the fan turned, and the curve counted all the time");
    check(told, "the firmware said the clock and its limits each time");
    check(told && !limits && slowest * 100 >= fastest * 95, "the processors were not slowed down, so the temperature is that of full load");
    sleep(5);
    check(word("FanCurve", "own"), "the driver's own curve again");
    return bad != 0;
}

int main(int count, char **arguments) {
    const char *what = count > 1 ? arguments[1] : "";
    int result = 1;
    if (!strcmp(what, "hold") && count > 2) {
        io_connect_t fan;
        if (open_fan(&fan) || one(fan, (uint32_t)atoi(arguments[2]))) return 1;
        while (true) pause();
    } else if (!strcmp(what, "end") && count > 2) {
        io_connect_t fan;
        if (open_fan(&fan) || one(fan, 128) || !becomes(128, 10)) return 1;
        printf("HALF SPEED\n");
        fflush(stdout);
        sleep(8);
        return reboot_np(*arguments[2] == 'p' ? RB_PANIC | RB_QUICK : RB_HALT, "fan-test ends the machine");
    } else if (!strcmp(what, "levels")) {
        result = levels();
    } else if (!strcmp(what, "quiet") && count > 2) {
        result = quiet(atoi(arguments[2]));
    } else if (!strcmp(what, "degrees") && count > 2) {
        result = !pico_open() || !pico_order(DEGREES, (uint32_t)atoi(arguments[2]));
    } else if (*what) {
        printf("fan-test [hold <speed> | end halt|panic | levels | quiet <minutes>]\n");
        return 2;
    } else {
        io_connect_t fan;
        if (check(pico_open() && !open_fan(&fan), "the fan and the plugin's orders open")) {
            calls(fan);
            temperatures(fan);
            faults(fan);
            several(fan);
            hanging(fan);
            rights(fan);
            IOServiceClose(fan);
            many();
            check(becomes(64, 8) && word("FanCurve", "own") && word("FanFault", "none") && duty() == 502, "at the end the fan is as at the beginning");
        }
        result = bad != 0;
    }
    printf("fan-test: %d ok, %d failed\n", good, bad);
    return result;
}
