// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
//
//  serial-test.c: uses RP1Header's serial ports as apps do, through /dev and termios. As root, or as whoever is logged in at the screen.
//
//  serial-test               Serial4 in QEMU, where i2c-plugin.cpp plays the controller and the other end: it takes its orders through I2C1. The kernel has its console
//  serial-test free          in QEMU, on a device tree in which UART0 is free: flow control, and Serial0
//  serial-test pi            on a Pi, Serial4: what needs no wire, and if there is one from GPIO 12 to 13 (header pins 32 and 33) also "wire Serial4". It says whether it found one.
//                            "pi slow": its rehearsal in QEMU, which is too slow for more than 230400 baud, and 115200 both ways at once. "echo" before it is the wire
//  serial-test wire <name>   on a Pi, with a wire from the port's TX to its RX: /dev/cu.<name>, all speeds, formats, breaks. "wire4": with one from RTS to CTS too
//  serial-test hold          opens Serial4 and waits to be killed
//
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/ioss.h>
#include <IOKit/serial/IOSerialKeys.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include "../../RP1Header/HeaderCalls.h"

#define SPEED4 _IOW('T', 2, uint32_t)                           // 0x80045402: with a speed of 4 bytes, as pyserial asks

static int good, bad;
static const char *path = "/dev/cu.Serial4";
static int pin_out = 12, pin_in = 13;

static void check(bool right, const char *what) {
    *(right ? &good : &bad) += 1;
    printf("%s %s\n", right ? "ok    " : "FAILED", what);
    fflush(stdout);
}

static void too_long(int number) {
    static const char text[] = "FAILED a part of the test does not end\nserial-test: 0 ok, 1 failed\n";
    (void)number;
    write(STDOUT_FILENO, text, sizeof(text) - 1);
    _exit(1);
}

// What may wait for ever is ended by a signal after 10 seconds
static unsigned left;
static void nothing(int number) { (void)number; }
static void limited(void) {
    struct sigaction action = { .sa_handler = nothing };                                // without SA_RESTART
    sigaction(SIGALRM, &action, NULL);
    left = alarm(10);
}
static void unlimited(void) {
    signal(SIGALRM, too_long);
    alarm(left);
}

static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

// MARK: the header's services

static io_service_t find(const char *class, const char *name) {
    io_iterator_t all = 0;
    io_service_t found = 0, one;
    IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(class), &all);
    while (!found && (one = IOIteratorNext(all))) {
        CFStringRef has = IORegistryEntryCreateCFProperty(one, CFSTR(kHeaderNameProperty), NULL, 0);
        char text[64] = "";
        if (has && CFGetTypeID(has) == CFStringGetTypeID()) CFStringGetCString(has, text, sizeof(text), kCFStringEncodingUTF8);
        if (has) CFRelease(has);
        if (!strcmp(text, name)) found = one;
        else IOObjectRelease(one);
    }
    IOObjectRelease(all);
    return found;
}

static bool property(io_service_t service, CFStringRef key, char *text, size_t size) {
    CFTypeRef value = service ? IORegistryEntrySearchCFProperty(service, kIOServicePlane, key, NULL, kIORegistryIterateRecursively) : NULL;
    text[0] = 0;
    long long number = 0;
    if (value && CFGetTypeID(value) == CFStringGetTypeID()) CFStringGetCString(value, text, (CFIndex)size, kCFStringEncodingUTF8);
    if (value && CFGetTypeID(value) == CFNumberGetTypeID()) CFNumberGetValue(value, kCFNumberLongLongType, &number), snprintf(text, size, "%lld", number);
    if (value) CFRelease(value);
    return value != NULL;
}

static io_connect_t open_service(const char *class) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(class));
    io_connect_t connection = 0;
    if (service) IOServiceOpen(service, mach_task_self(), 0, &connection);
    if (service) IOObjectRelease(service);
    return connection;
}

static HeaderPin look(int pin) {
    static io_connect_t gpio;
    HeaderPin pins[kHeaderPins] = { 0 };
    size_t size = sizeof(pins);
    if (!gpio) gpio = open_service(kHeaderGPIOService);
    if (IOConnectCallMethod(gpio, kGPIOLook, NULL, 0, NULL, 0, NULL, NULL, pins, &size)) check(false, "a look at the pins");
    return pins[pin];
}

static kern_return_t pin_call(io_connect_t gpio, uint32_t selector, uint64_t pins) { return IOConnectCallMethod(gpio, selector, &pins, 1, NULL, 0, NULL, NULL, NULL, NULL); }

// MARK: the other end, in QEMU

typedef struct { uint32_t baud, frame, count, hash, breaks, last, rts, line, lost, to_come; } Peer;
enum { SEND_BACK = 1, QUIET, FLOOD, BREAK, BAD_STOP, BAD_PARITY, READY, HEEDS_RTS, BYTE, REPORT, ANEW, CHOOSE };
static io_connect_t bus;

static void i2c(const uint8_t *bytes, uint16_t size, void *in, uint16_t room) {
    uint8_t out[64] = { 0 };
    I2CMessage messages[2] = { { size, 0 }, { room, kI2CRead } };
    int count = room ? 2 : 1;
    memcpy(out, messages, (size_t)count * sizeof(I2CMessage));
    memcpy(out + (size_t)count * sizeof(I2CMessage), bytes, size);
    uint64_t scalars[2] = { 0x54, (uint64_t)count }, said[3] = { 9 };
    uint32_t saids = 3;
    size_t got = room;
    // On a busy Mac a transfer can run out of its time. A read is repeated, an order not: it may have arrived
    for (int i = 0;; i++) {
        saids = 3;
        got = room;
        kern_return_t result = IOConnectCallMethod(bus, kI2CTransfer, scalars, 2, out, (size_t)count * sizeof(I2CMessage) + size, said, &saids, in, room ? &got : NULL);
        if (!result && !said[0]) return;
        printf("       I2C, %s: %x, outcome %llu in message %llu after %llu bytes\n", room ? "a look" : "an order", result, said[0], said[1], said[2]);
        if (!room || result || said[0] != kTransferTimeout || i == 4) break;
    }
    check(false, "an order to the model");
}
static void order(uint8_t what, uint8_t number) {
    i2c((uint8_t[]){ 9, what, number }, 3, NULL, 0);
    usleep(20000);
}
static Peer peer(void) {
    Peer says = { 0 };
    i2c((uint8_t[]){ 32 }, 1, &says, sizeof(says));
    return says;
}
static uint32_t hash(const uint8_t *bytes, size_t count) {
    uint32_t value = 2166136261u;
    for (size_t i = 0; i < count; i++) value = (value ^ bytes[i]) * 16777619u;
    return value;
}

// MARK: the port

static bool set(int port, speed_t speed, tcflag_t control, tcflag_t input) {
    struct termios t;
    if (tcgetattr(port, &t)) return false;
    cfmakeraw(&t);
    t.c_iflag = input;
    t.c_cflag = CREAD | CLOCAL | control;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    cfsetspeed(&t, speed);
    return tcsetattr(port, TCSANOW, &t) == 0;
}

static int open_port(speed_t speed) {
    int port = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (port < 0) {
        printf("       %s: %s\n", path, strerror(errno));
        return -1;
    }
    fcntl(port, F_SETFL, 0);
    if (!set(port, speed, CS8, 0)) printf("       settings: %s\n", strerror(errno));
    return port;
}

// Until so many have come, or none for so long
static size_t receive(int port, void *bytes, size_t wanted, double limit) {
    size_t have = 0;
    for (double last = now(); have < wanted && now() - last < limit;) {
        struct timeval wait = { 0, 50000 };
        fd_set set;
        FD_ZERO(&set);
        FD_SET(port, &set);
        if (select(port + 1, &set, NULL, NULL, &wait) != 1) continue;
        ssize_t got = read(port, (char *)bytes + have, wanted - have);
        if (got < 0) return have;
        if (got > 0) last = now();
        have += (size_t)got;
    }
    return have;
}

static void fill(uint8_t *bytes, size_t count, uint32_t seed) {
    for (size_t i = 0; i < count; i++) bytes[i] = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
}

typedef struct { int port; const uint8_t *bytes; size_t count; ssize_t wrote; } Writer;
static void *writes(void *argument) {
    Writer *writer = argument;
    writer->wrote = write(writer->port, writer->bytes, writer->count);
    return NULL;
}

// There and back. It reads while it writes: without flow control nobody keeps more than the driver's 16 KiB for a program that does not read
static bool talks(int port, size_t count, uint32_t mask) {
    static uint8_t out[65536], in[65536];
    fill(out, count, (uint32_t)count);
    for (size_t i = 0; i < count; i++) out[i] &= mask;
    Writer writer = { port, out, count, -1 };
    pthread_t thread;
    if (pthread_create(&thread, NULL, writes, &writer)) return false;
    size_t got = receive(port, in, count, 3000);
    pthread_join(thread, NULL);
    bool same = writer.wrote == (ssize_t)count && got == count && !memcmp(in, out, count);
    if (!same) {
        size_t i = 0;
        while (i < got && in[i] == out[i]) i++;
        printf("       %zu of %zu bytes came, the same up to %zu\n", got, count, i);
    }
    return same;
}

// MARK: the parts

static void found(bool is_free) {
    char text[128], why[128];
    io_service_t port = find(kHeaderSerialService, "Serial4"), console = find(kHeaderSerialService, "Serial0");
    check(port && property(port, CFSTR(kIOCalloutDeviceKey), text, sizeof(text)) && !strcmp(text, "/dev/cu.Serial4"), "Serial4 is found, with /dev/cu.Serial4");
    long clock = port && property(port, CFSTR("Clock"), text, sizeof(text)) ? atol(text) : 0;
    // 50 MHz on a Pi, 48 in QEMU, as RP1's document has it. Which one it is, the times of the bytes prove below
    check(labs(clock - 48000000) <= 240000 || labs(clock - 50000000) <= 250000, "its clock is measured right, within the half percent that the driver asks of itself");
    printf("       %ld Hz\n", clock);
    bool held = console && property(console, CFSTR(kHeaderHeldBackProperty), why, sizeof(why)), node = access("/dev/cu.Serial0", F_OK) == 0;
    check(is_free ? console && !held && node : held && !node, is_free ? "Serial0 is there too" : "Serial0 says why it is held back, and there is no such port");
    if (held) printf("       held back: %s\n", why);
}

static void opening(bool on_a_pi) {
    HeaderPin before = look(pin_out), before_in = look(pin_in);
    int port = open_port(B9600);
    HeaderPin out = look(pin_out), in = look(pin_in);
    check(port >= 0, "it opens");
    check(out.holder == kPinBus && in.holder == kPinBus && !strcmp(out.name, "Serial4") && in.pull == kGPIOPullUp && !in.blind, "its pins are its own, with a pull-up on the input");
    io_connect_t gpio = open_service(kHeaderGPIOService);
    check(pin_call(gpio, kGPIOClaim, 1ull << pin_in) == kIOReturnExclusiveAccess, "nobody gets such a pin meanwhile");
    int second = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    check(second >= 0, "it can be opened twice, as every port");
    close(second);
    check(ioctl(port, TIOCEXCL) == 0, "TIOCEXCL");
    if (port >= 0) close(port);
    HeaderPin after = look(pin_out), after_in = look(pin_in);
    before.level = after.level = before_in.level = after_in.level = 0;
    check(!memcmp(&before, &after, sizeof(after)) && !memcmp(&before_in, &after_in, sizeof(after)), "after the last close the pins are what they were");
    check(!pin_call(gpio, kGPIOClaim, 1ull << pin_out), "and can be claimed");
    errno = 0;
    check(open(path, O_RDWR | O_NOCTTY | O_NONBLOCK) < 0 && errno == EBUSY, "EBUSY while the same process has one of them");
    check(!pin_call(gpio, kGPIORelease, 1ull << pin_out), "the pin is let go");
    port = open_port(B9600);
    check(port >= 0, "then it opens again");
    if (port >= 0) close(port);
    IOServiceClose(gpio);
    if (on_a_pi) return;                                                                // there somebody is at the screen
    pid_t child = fork();
    if (!child) {
        if (setgid(20) || setuid(501)) _exit(3);
        _exit(open(path, O_RDWR | O_NOCTTY | O_NONBLOCK) < 0 && errno == EBUSY ? 0 : 1);
    }
    int status = 0;
    waitpid(child, &status, 0);
    check(status == 0, "EBUSY for a user who is not at the screen");
}

static void speeds(void) {
    static const struct { speed_t speed; uint32_t baud; } all[] = { { B50, 50 }, { B75, 75 }, { B110, 110 }, { B300, 300 }, { B1200, 1200 }, { B2400, 2400 }, { B4800, 4800 },
        { B9600, 9600 }, { B19200, 19200 }, { B38400, 38400 }, { B57600, 57600 }, { B115200, 115200 }, { B230400, 230400 } };
    int port = open_port(B9600);
    order(SEND_BACK, 0);
    bool right = true;
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        bool one = set(port, all[i].speed, CS8, 0);
        uint32_t baud = peer().baud, off = baud > all[i].baud ? baud - all[i].baud : all[i].baud - baud;
        one = one && off * 100 <= all[i].baud && (all[i].baud < 300 || talks(port, 20, 255));
        if (!one) printf("       %u baud: on the wire %u\n", all[i].baud, baud);
        right = right && one;
    }
    check(right, "macOS's speeds from 50 to 230400");
    right = true;
    for (int i = 0; i < 3; i++) {                                                       // as pyserial does it
        uint32_t speed = (uint32_t[]){ 460800, 921600, 3000000 }[i];
        bool one = set(port, B38400, CS8, 0) && ioctl(port, SPEED4, &speed) == 0;
        uint32_t baud = peer().baud, off = baud > speed ? baud - speed : speed - baud;
        one = one && off * 100 <= speed && talks(port, 20, 255);
        if (!one) printf("       %u baud: on the wire %u, %s\n", speed, baud, strerror(errno));
        right = right && one;
    }
    check(right, "38400, then 460800, 921600 and 3000000 with IOSSIOSPEED of 4 bytes");
    speed_t large = 250000;
    check(ioctl(port, IOSSIOSPEED, &large) == 0 && peer().baud == 250000 && talks(port, 20, 255), "250000 with IOSSIOSPEED of 8 bytes");
    uint32_t speed = 5000000;
    check(set(port, B38400, CS8, 0) && ioctl(port, SPEED4, &speed) != 0, "5000000 is refused");
    check(peer().baud / 100 == 384 && talks(port, 20, 255), "and it still works, at 38400");
    order(QUIET, 0);
    close(port);
}

static void formats(void) {
    int port = open_port(B9600);
    order(SEND_BACK, 0);
    static const struct { tcflag_t flags; uint32_t line, frame, mask; const char *name; } all[] = {
        { CS8, 0x70, 10, 255, "8N1" }, { CS7 | PARENB, 0x56, 10, 127, "7E1" }, { CS8 | PARENB | PARODD | CSTOPB, 0x7a, 12, 255, "8O2" }, { CS5, 0x10, 7, 31, "5N1" }, { CS6 | CSTOPB, 0x38, 9, 63, "6N2" } };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        bool taken = set(port, B9600, all[i].flags, 0);
        Peer says = peer();
        if (says.line != all[i].line || says.frame != all[i].frame) printf("       line control %x, %u bits\n", says.line, says.frame);
        check(taken && says.line == all[i].line && says.frame == all[i].frame && talks(port, 30, all[i].mask), all[i].name);
    }
    order(QUIET, 0);
    close(port);
}

static void sending(void) {
    static uint8_t bytes[20000];
    fill(bytes, sizeof(bytes), 7);
    int port = open_port(B9600);
    order(ANEW, 0);
    double start = now();
    write(port, bytes, 96);
    double wrote = now() - start;
    tcdrain(port);
    double drained = now() - start;
    Peer says = peer();
    check(wrote < 80 && drained >= 98 && says.count == 96 && says.hash == hash(bytes, 96), "tcdrain() ends when the last byte has left");
    printf("       written after %.1f ms, drained after %.1f of 100\n", wrote, drained);
    set(port, B230400, CS8, 0);
    order(ANEW, 0);
    start = now();
    ssize_t all = write(port, bytes, sizeof(bytes));
    tcdrain(port);
    drained = now() - start;
    says = peer();
    check(all == sizeof(bytes) && says.count == sizeof(bytes) && says.hash == hash(bytes, sizeof(bytes)), "20000 bytes at 230400 leave whole");
    printf("       in %.0f ms, the wire needs 868\n", drained);
    set(port, B9600, CS8, 0);
    order(ANEW, 0);
    write(port, bytes, 200);
    close(port);
    says = peer();
    check(says.count == 200 && says.hash == hash(bytes, 200), "a close waits until all has left");
    port = open_port(B9600);
    order(ANEW, 0);
    write(port, bytes, 1000);
    usleep(50000);
    check(tcflush(port, TCOFLUSH) == 0 && tcdrain(port) == 0 && (says = peer()).count < 300 && says.count >= 32, "tcflush() drops what has not left");
    order(ANEW, 0);
    check(tcflow(port, TCOOFF) == 0, "tcflow() stops it");
    fcntl(port, F_SETFL, O_NONBLOCK);
    write(port, bytes, 40);
    usleep(300000);
    check(peer().count == 0, "nothing leaves");
    check(tcflow(port, TCOON) == 0 && tcdrain(port) == 0 && (says = peer()).count == 40 && says.hash == hash(bytes, 40), "and it goes on");
    close(port);
}

static void breaks(void) {
    uint8_t in[16] = { 0 };
    int port = open_port(B9600);
    order(ANEW, 0);
    write(port, "0123456789", 10);
    tcdrain(port);
    double start = now();
    check(tcsendbreak(port, 0) == 0, "tcsendbreak()");
    double took = now() - start;
    write(port, "a", 1);
    tcdrain(port);
    Peer says = peer();
    check(says.breaks == 1 && says.last >= 250 && says.last < 1500 && says.count == 11, "one break of a quarter of a second at least, between the bytes");
    printf("       %u ms, the call took %.0f\n", says.last, took);
    tcflush(port, TCIOFLUSH);
    order(BREAK, 0);
    order(BYTE, 'b');
    check(receive(port, in, 3, 500) == 2 && in[0] == 0 && in[1] == 'b', "a break comes in as a zero");
    set(port, B9600, CS8 | PARENB, PARMRK | INPCK);
    order(BREAK, 0);
    order(BAD_PARITY, 0);
    order(BAD_STOP, 0);
    order(BYTE, 'c');
    size_t got = receive(port, in, sizeof(in), 700);
    check(got == 10 && !memcmp(in, "\377\0\0\377\0y\377\0xc", 10), "with PARMRK breaks and wrong bytes are marked");
    if (got != 10) printf("       %zu bytes: %02x %02x %02x %02x %02x %02x\n", got, in[0], in[1], in[2], in[3], in[4], in[5]);
    set(port, B9600, CS8 | PARENB, IGNPAR | INPCK | IGNBRK);
    order(BREAK, 0);
    order(BAD_PARITY, 0);
    order(BYTE, 'd');
    check(receive(port, in, sizeof(in), 500) == 1 && in[0] == 'd', "with IGNBRK and IGNPAR they are left out");
    close(port);
}

static void flushed(void) {
    for (int turn = 0; turn < 2; turn++) {
        int port = open_port(B9600);
        struct termios t;
        tcgetattr(port, &t);
        t.c_cc[VMIN] = 1;
        tcsetattr(port, TCSANOW, &t);
        order(FLOOD, 5);                                                                // 1280: more than macOS's terminal holds
        usleep(2000000);
        tcflush(port, TCIFLUSH);
        order(turn ? BREAK : BYTE, 'f');
        uint8_t in = 0xee;
        limited();
        ssize_t got = read(port, &in, 1);                                               // without select(), which would wake the driver's reader
        unlimited();
        check(got == 1 && in == (turn ? 0 : 'f'), turn ? "and a break too" : "after a flush of a full terminal the next byte ends a read that waits");
        close(port);
    }
}

static void stopped(void) {
    static uint8_t bytes[8192];
    int port;
    for (int turn = 0; turn < 2; turn++) {
        bool right = true;
        for (size_t size = 5000; size <= 8192; size += 3192) {                          // how full the queue gets depends on the pieces that macOS makes
            port = open_port(B9600);
            right = right && ioctl(port, TIOCSBRK) == 0;
            usleep(500000);
            right = right && tcflow(port, TCOOFF) == 0;
            fcntl(port, F_SETFL, O_NONBLOCK);
            for (int i = 0; i < 5; i++) write(port, bytes, size), usleep(50000);
            double start = now();
            limited();
            right = (!turn || ioctl(port, TIOCCBRK) == 0) && right;
            close(port);
            unlimited();
            right = right && now() - start < 5000;
        }
        check(right, turn ? "and so does TIOCCBRK" : "with a break on, sending stopped and all queues full, a close ends");
    }
    port = open_port(B9600);
    order(ANEW, 0);
    write(port, "on", 2);
    tcdrain(port);
    Peer says = peer();
    check(says.count == 2 && says.hash == hash((const uint8_t *)"on", 2), "the port still works");
    close(port);
}

static void lines(void) {
    int port = open_port(B9600), dtr = TIOCM_DTR, rts = TIOCM_RTS, state = 0;
    HeaderPin before[2] = { look(14), look(15) };
    bool right = ioctl(port, TIOCMBIC, &dtr) == 0 && ioctl(port, TIOCMBIC, &rts) == 0 && ioctl(port, TIOCMGET, &state) == 0 && !(state & (TIOCM_DTR | TIOCM_RTS));
    right = right && ioctl(port, TIOCMBIS, &dtr) == 0 && ioctl(port, TIOCMBIS, &rts) == 0 && ioctl(port, TIOCMGET, &state) == 0 && (state & TIOCM_DTR) && (state & TIOCM_RTS);
    check(right, "DTR and RTS can be set without flow control");
    check((state & (TIOCM_CTS | TIOCM_CD | TIOCM_DSR)) == (TIOCM_CTS | TIOCM_CD | TIOCM_DSR), "CTS, carrier and DSR are on");
    HeaderPin after[2] = { look(14), look(15) };
    before[0].level = before[1].level = after[0].level = after[1].level = 0;
    check(!memcmp(before, after, sizeof(before)), "and no pin has changed");
    int waiting = -1;
    order(BYTE, 'q');
    usleep(100000);
    check(ioctl(port, FIONREAD, &waiting) == 0 && waiting == 1, "FIONREAD");
    close(port);
    int in = open("/dev/tty.Serial4", O_RDWR | O_NOCTTY);
    check(in >= 0, "/dev/tty.Serial4 opens at once");
    if (in >= 0) close(in);
}

static void characters(void) {                                                          // XON and XOFF
    int port = open_port(B9600);
    set(port, B9600, CS8, IXON);
    order(BYTE, 0x13);
    usleep(100000);
    order(ANEW, 0);
    write(port, "held", 4);
    usleep(300000);
    check(peer().count == 0, "XOFF from the other side holds our bytes");
    order(BYTE, 0x11);
    tcdrain(port);
    Peer says = peer();
    check(says.count == 4 && says.hash == hash((const uint8_t *)"held", 4), "XON lets them go");
    close(port);
}

static void refused_flow(void) {
    int port = open_port(B9600);
    errno = 0;
    check(!set(port, B9600, CS8 | CRTSCTS, 0) && errno == EINVAL, "CRTSCTS is refused while the console has the pins");
    check(set(port, B9600, CS8, 0), "and it can be set up without");
    order(SEND_BACK, 0);
    check(talks(port, 50, 255), "and still works");
    order(QUIET, 0);
    close(port);
}

static void flow(const char *what, int cts, int rts) {
    static uint8_t in[20000];
    char text[160];
    snprintf(text, sizeof(text), "%s: CRTSCTS takes its pins", what);
    int port = open_port(B38400);
    uint32_t speed = 921600;
    check(set(port, B38400, CS8 | CRTSCTS, 0) && ioctl(port, SPEED4, &speed) == 0 && look(cts).holder == kPinBus && look(rts).holder == kPinBus && look(cts).pull == kGPIOPullUp, text);
    order(ANEW, 0);
    order(READY, 0);
    write(port, "wait", 4);
    usleep(300000);
    int state = 0;
    ioctl(port, TIOCMGET, &state);
    check(peer().count == 0 && !(state & TIOCM_CTS), "without CTS nothing leaves, and TIOCMGET says so");
    order(READY, 1);
    tcdrain(port);
    ioctl(port, TIOCMGET, &state);
    check(peer().count == 4 && (state & TIOCM_CTS), "with CTS it does");
    order(HEEDS_RTS, 1);
    order(FLOOD, 75);                                                                   // 19200: more than our queue, less than that and macOS's
    usleep(1500000);
    size_t got = 0;
    bool same = true;
    for (size_t part; got < 19200 && (part = receive(port, in + got, 700, 3000)); got += part) usleep(2000);
    for (size_t i = 0; i < got; i++) same = same && in[i] == (uint8_t)(7 * i + i / 256);
    Peer says = peer();
    check(got == 19200 && same && says.lost == 0, "19200 bytes at 921600 while nobody reads: none is lost");
    printf("       %zu came, %u lost\n", got, says.lost);
    order(SEND_BACK, 0);
    check(talks(port, 30000, 255), "30000 bytes there and back at 921600");
    order(QUIET, 0);
    order(HEEDS_RTS, 0);
    check(set(port, B9600, CS8, 0) && look(cts).holder != kPinBus && look(rts).holder != kPinBus, "without CRTSCTS they are given back");
    close(port);
}

// macOS waits at each open until DTR has been off for two seconds, on every Mac and for every serial port
static void often(int times) {
    bool right = true;
    for (int i = 0; i < times && right; i++) {
        int port = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
        right = port >= 0 && (i % 3 != 0 || write(port, "abc", 3) == 3);
        if (port >= 0) close(port);
    }
    char text[64];
    snprintf(text, sizeof(text), "opened and closed %d times", times);
    check(right, text);
}

static void killed(void) {
    int ends[2];
    pipe(ends);
    pid_t child = fork();
    if (!child) {
        int port = open_port(B9600);
        write(port, "abcdefgh", 8);
        write(ends[1], port >= 0 ? "y" : "n", 1);
        for (;;) pause();
    }
    char ready = 0;
    read(ends[0], &ready, 1);
    bool had = ready == 'y' && look(pin_out).holder == kPinBus;
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    for (int i = 0; i < 50 && look(pin_out).holder == kPinBus; i++) usleep(20000);
    check(had && look(pin_out).holder != kPinBus && look(pin_in).holder != kPinBus, "whoever is killed leaves the pins free");
}

// On a Pi, with a wire
static void wire(bool four, bool slow) {
    static const uint32_t speeds[] = { 1200, 9600, 38400, 115200, 230400, 460800, 921600, 1500000, 3000000 };
    int port = open_port(B38400);
    if (port < 0) {
        check(false, "it opens");
        return;
    }
    char text[96];
    for (size_t i = 0; i < sizeof(speeds) / sizeof(speeds[0]) && !(slow && speeds[i] > 115200); i++) {
        uint32_t speed = speeds[i];
        size_t count = speed / 10 < 200 ? 200 : speed / 10 > 60000 ? 60000 : speed / 10;                                // a second or less
        snprintf(text, sizeof(text), "%zu bytes at %u%s", count, speed, four ? " with RTS and CTS" : "");
        double start = now();
        bool right = set(port, B38400, CS8 | (four ? CRTSCTS : 0), 0) && ioctl(port, SPEED4, &speed) == 0 && talks(port, count, 255);
        check(right, text);
        printf("       %.0f ms, the wire needs %.0f\n", now() - start, count * 1e4 / speed);
    }
    check(set(port, B9600, CS7 | PARENB | CSTOPB, 0) && talks(port, 100, 127), "7E2");
    uint8_t in[4] = { 0 };
    set(port, B9600, CS8, PARMRK);
    check(tcsendbreak(port, 0) == 0 && receive(port, in, 3, 1000) == 3 && !memcmp(in, "\377\0\0", 3), "a break there and back");
    if (four) {
        int rts = TIOCM_RTS, state = 0, off = 0;
        set(port, B9600, CS8 | CRTSCTS, 0);
        ioctl(port, TIOCMBIC, &rts);
        ioctl(port, TIOCMGET, &off);
        ioctl(port, TIOCMBIS, &rts);
        ioctl(port, TIOCMGET, &state);
        check(!(off & TIOCM_CTS) && (state & TIOCM_CTS), "CTS follows RTS over the wire");
    }
    close(port);
}

static void counted(void) {
    io_service_t port = find(kHeaderSerialService, "Serial4");
    static const char *const names[] = { "Received", "Sent", "Overruns", "Dropped", "FramingErrors", "ParityErrors", "Breaks", "Freed" };
    printf("       the driver's count at the last close:");
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char text[32];
        CFStringRef key = CFStringCreateWithCString(NULL, names[i], kCFStringEncodingUTF8);
        printf(" %s %s", names[i], port && property(port, key, text, sizeof(text)) ? text : "?");
        CFRelease(key);
    }
    printf("\n");
    if (port) IOObjectRelease(port);
}

static void on_a_pi(bool slow) {
    static uint8_t bytes[200000];
    static const struct { uint32_t speed; size_t count; } all[] = { { 9600, 96 }, { 230400, 20000 }, { 921600, 90000 }, { 3000000, 200000 } };
    fill(bytes, sizeof(bytes), 7);
    found(false);
    opening(true);
    int port = open_port(B38400);
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]) && !(slow && all[i].speed > 230400); i++) {  // the interrupt has to come many times for that
        char text[96];
        uint32_t speed = all[i].speed;
        double wire = all[i].count * 1e4 / speed;
        bool right = set(port, B38400, CS8, 0) && ioctl(port, SPEED4, &speed) == 0;
        double start = now();
        right = right && write(port, bytes, all[i].count) == (ssize_t)all[i].count && tcdrain(port) == 0;
        double took = now() - start;
        snprintf(text, sizeof(text), "%zu bytes leave at %u, and in their time", all[i].count, speed);
        check(right && took > wire * 0.98 && took < wire * 1.2 + 20, text);
        printf("       %.1f ms, the wire needs %.1f\n", took, wire);
        tcflush(port, TCIFLUSH);
    }
    errno = 0;
    check(!set(port, B9600, CS8 | CRTSCTS, 0) && errno == EINVAL, "CRTSCTS is refused while the console has the pins");
    close(port);
    counted();
    often(10);
    killed();
    port = open_port(B9600);
    tcflush(port, TCIOFLUSH);
    uint8_t in[8] = { 0 };
    write(port, "wire?", 5);
    bool there = receive(port, in, 5, 500) == 5 && !memcmp(in, "wire?", 5);
    close(port);
    printf("%s\n", there ? "       there is a wire from GPIO 12 to 13" : "NO WIRE from GPIO 12 to 13 (header pins 32 and 33): the part that needs one is left out");
    if (!there) return;
    wire(false, slow);
    counted();
}

int main(int count, char **arguments) {
    const char *what = count > 1 ? arguments[1] : "";
    char own[64];
    signal(SIGALRM, too_long);
    alarm(900);
    if (!strcmp(what, "hold")) {
        int port = open_port(B9600);
        printf("%s\n", port >= 0 ? "holding" : "not open");
        fflush(stdout);
        alarm(0);
        for (;;) pause();
    }
    if (!strcmp(what, "echo")) {                                                        // in QEMU, for a rehearsal of "pi": as if there were a wire
        bus = open_service(kHeaderI2CService);
        order(SEND_BACK, 0);
        return bad != 0;
    }
    if (!strcmp(what, "pi")) {
        alarm(180);
        on_a_pi(count > 2 && !strcmp(arguments[2], "slow"));
    } else if (!strncmp(what, "wire", 4) && count > 2) {
        snprintf(own, sizeof(own), "/dev/cu.%s", arguments[2]);
        path = own;
        wire(what[4] == '4', false);
    } else {
        bus = open_service(kHeaderI2CService);
        check(bus != 0, "I2C1, for the orders");
        bool is_free = !strcmp(what, "free");
        found(is_free);
        if (is_free) {
            flow("Serial4", 14, 15);
            order(REPORT, 1);
            path = "/dev/cu.Serial0";
            order(CHOOSE, 0);
            int port = open_port(B9600);
            order(SEND_BACK, 0);
            check(port >= 0 && talks(port, 100, 255), "Serial0 works");
            order(QUIET, 0);
            if (port >= 0) close(port);
            flow("Serial0", 16, 17);
            order(REPORT, 2);
        } else {
            opening(false);
            speeds();
            formats();
            sending();
            breaks();
            flushed();
            stopped();
            lines();
            characters();
            refused_flow();
            often(100);
            killed();
            order(REPORT, 1);
        }
    }
    printf("serial-test: %d ok, %d failed\n", good, bad);
    return bad != 0;
}
