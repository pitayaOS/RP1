// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// rp1check.c: checks for macOS on the Pi, for job/run.sh. Only devices below a RP1XHCI are touched.
//
//   rp1check requests <seconds>    to every device at once, "get status" again and again. macOS sends each one to the device. ("Get
//                              descriptor" it answers from its memory: of 3000 at most 236 reached a device in QEMU.) A lost interrupt shows as a request that takes its whole time limit, two seconds.
//                              One slower than LATE seconds is wrong too: 0.5 without LATE in the environment, more only for QEMU on a busy Mac
//   rp1check delays <seconds>  the same with a witness beside each asker: a thread that asks the same device every 2 ms and that the scheduler prefers. For each asker its three longest
//                              answers: when, how long, and how many the witness got meanwhile. Many: USB went on, and only the asker was not let onto a processor. Hardly any: the
//                              witness was asleep (its longest sleep is said, for a busy QEMU), or its own longest answer is about as long, and then USB or the whole machine stood still
//   rp1check replug <n>        n times for each device: it is enumerated anew, as if it had been pulled and plugged in, and must come back
//   rp1check replug-one <vendor:product>   the same once, for the one device with these numbers. If there is none, or more than one, nothing is done
//   rp1check list              each device: where it is, vendor:product
//   rp1check burn <seconds>    all cores multiply, for the temperature
//
// Built by make-job.py. Exit code 0: nothing was wrong.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <arm_neon.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef IOUSBDeviceInterface320 **Device;
enum { kMost = 16, kLimit = 2000 };     // devices; milliseconds for a request
static double late = 0.5;               // seconds

static double seconds(void)
{
    static mach_timebase_info_data_t base;
    if (base.denom == 0) mach_timebase_info(&base);
    return (double)mach_absolute_time() * base.numer / base.denom / 1e9;
}

static uint32_t number(io_service_t service, CFStringRef key)
{
    uint32_t value = 0;
    CFTypeRef property = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
    if (property != NULL && CFGetTypeID(property) == CFNumberGetTypeID()) CFNumberGetValue(property, kCFNumberSInt32Type, &value);
    if (property != NULL) CFRelease(property);
    return value;
}

static bool isOurs(io_service_t service)
{
    io_registry_entry_t at = service, up;
    IOObjectRetain(at);
    bool ours = false;
    while (!ours && IORegistryEntryGetParentEntry(at, kIOServicePlane, &up) == KERN_SUCCESS) {
        IOObjectRelease(at);
        at = up;
        ours = IOObjectConformsTo(at, "RP1XHCI");
    }
    IOObjectRelease(at);
    return ours;
}

/// The devices below our controllers now; the caller releases them.
static int devices(io_service_t found[kMost])
{
    io_iterator_t all;
    int count = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &all) != KERN_SUCCESS) return 0;
    for (io_service_t next; (next = IOIteratorNext(all)) != 0;) {
        if (count < kMost && isOurs(next)) found[count++] = next; else IOObjectRelease(next);
    }
    IOObjectRelease(all);
    return count;
}

static Device open_interface(io_service_t service)
{
    IOCFPlugInInterface **plugin = NULL;
    Device device = NULL;
    SInt32 score;
    if (IOCreatePlugInInterfaceForService(service, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plugin, &score) != KERN_SUCCESS || plugin == NULL) return NULL;
    (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&device);
    IODestroyPlugInInterface(plugin);
    return device;
}

static IOReturn status(Device device, void *to, uint32_t *got)
{
    IOUSBDevRequestTO request = { .bmRequestType = USBmakebmRequestType(kUSBIn, kUSBStandard, kUSBDevice), .bRequest = kUSBRqGetStatus,
                                  .wValue = 0, .wIndex = 0, .wLength = 2, .pData = to, .noDataTimeout = kLimit, .completionTimeout = kLimit };
    IOReturn result = (*device)->DeviceRequestTO(device, &request);
    *got = request.wLenDone;
    return result;
}

// MARK: - requests

struct Asked { io_service_t service; int wanted, done, failed, different, slow; double least, most, sum; IOReturn error; };

static void *ask(void *argument)
{
    struct Asked *a = argument;
    Device device = open_interface(a->service);
    uint32_t got;
    a->least = 1e9;
    if (device == NULL) { a->failed = 1; return NULL; }
    for (const double end = seconds() + a->wanted; seconds() < end;) {
        uint8_t answer[2] = { 0xa5, 0xa5 };
        const double start = seconds();
        const IOReturn result = status(device, answer, &got);
        const double took = seconds() - start;
        if (result != kIOReturnSuccess) { a->failed++; a->error = result; if (a->failed > 5) break; continue; }
        a->different += got != 2 || (answer[0] & ~3) != 0 || answer[1] != 0;       // two bits: powered by itself, may wake the host
        a->slow += took > late;
        a->least = took < a->least ? took : a->least; a->most = took > a->most ? took : a->most; a->sum += took; a->done++;
    }
    (*device)->Release(device);
    return NULL;
}

static int requests(int n)
{
    io_service_t found[kMost];
    struct Asked asked[kMost] = { };
    pthread_t threads[kMost];
    const int count = devices(found);
    int bad = count == 0;
    for (int i = 0; i < count; i++) {
        asked[i] = (struct Asked) { .service = found[i], .wanted = n };
        pthread_create(&threads[i], NULL, ask, &asked[i]);
    }
    for (int i = 0; i < count; i++) {
        pthread_join(threads[i], NULL);
        const struct Asked *a = &asked[i];
        printf("%08x %04x:%04x: %d answered, %d failed (0x%x), %d different, %d slower than %.1f s; %.2f/%.2f/%.2f ms\n",
               number(found[i], CFSTR("locationID")), number(found[i], CFSTR("idVendor")), number(found[i], CFSTR("idProduct")), a->done, a->failed,
               a->error, a->different, a->slow, late, a->least * 1e3, a->done ? a->sum / a->done * 1e3 : 0, a->most * 1e3);
        bad += a->done == 0 || a->failed || a->different || a->slow;
        IOObjectRelease(found[i]);
    }
    printf("%d devices, %s\n", count, bad ? "WRONG" : "all right");
    return bad != 0;
}

// MARK: - delays

struct Long { double at, took; int meanwhile; };
struct Pair { struct Asked asker, witness; atomic_int answers; double zero, slept; struct Long longest[3]; bool preferred; };

static bool once(struct Asked *a, Device device, double *start, double *took)
{
    uint8_t answer[2] = { 0xa5, 0xa5 };
    uint32_t got;
    *start = seconds();
    const IOReturn result = status(device, answer, &got);
    *took = seconds() - *start;
    if (result != kIOReturnSuccess) { a->failed++; a->error = result; return false; }
    a->different += got != 2 || (answer[0] & ~3) != 0 || answer[1] != 0;
    a->slow += *took > late;
    a->most = *took > a->most ? *took : a->most; a->sum += *took; a->done++;
    return true;
}

static void *witness(void *argument)
{
    struct Pair *p = argument;
    p->preferred = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0;
    Device device = open_interface(p->witness.service);
    if (device == NULL) { p->witness.failed = 1; return NULL; }
    double start, took;
    while (seconds() < p->zero + p->witness.wanted && p->witness.failed <= 5) {
        if (once(&p->witness, device, &start, &took)) atomic_fetch_add(&p->answers, 1);
        const double asleep = seconds();
        usleep(2000);
        const double slept = seconds() - asleep;
        p->slept = slept > p->slept ? slept : p->slept;
    }
    (*device)->Release(device);
    return NULL;
}

static void *asker(void *argument)
{
    struct Pair *p = argument;
    Device device = open_interface(p->asker.service);
    if (device == NULL) { p->asker.failed = 1; return NULL; }
    while (seconds() < p->zero + p->asker.wanted && p->asker.failed <= 5) {
        const int before = atomic_load(&p->answers);
        struct Long now;
        if (!once(&p->asker, device, &now.at, &now.took)) continue;
        now.meanwhile = atomic_load(&p->answers) - before;
        now.at -= p->zero;
        for (int i = 0; i < 3; i++) {
            if (now.took > p->longest[i].took) { const struct Long less = p->longest[i]; p->longest[i] = now; now = less; }
        }
    }
    (*device)->Release(device);
    return NULL;
}

static int delays(int n)
{
    io_service_t found[kMost];
    static struct Pair pairs[kMost];
    pthread_t threads[kMost][2];
    const int count = devices(found);
    int bad = count == 0;
    const double zero = seconds();
    for (int i = 0; i < count; i++) {
        pairs[i].asker = pairs[i].witness = (struct Asked) { .service = found[i], .wanted = n };
        pairs[i].zero = zero;
        pthread_create(&threads[i][0], NULL, witness, &pairs[i]);
        pthread_create(&threads[i][1], NULL, asker, &pairs[i]);
    }
    for (int i = 0; i < count; i++) {
        pthread_join(threads[i][0], NULL);
        pthread_join(threads[i][1], NULL);
        const struct Pair *p = &pairs[i];
        printf("%08x %04x:%04x\n", number(found[i], CFSTR("locationID")), number(found[i], CFSTR("idVendor")), number(found[i], CFSTR("idProduct")));
        for (int k = 0; k < 2; k++) {
            const struct Asked *a = k ? &p->witness : &p->asker;
            printf("   %s: %d answered, %d failed (0x%x), %d different, %d slower than %.1f s; %.2f ms on average, longest %.2f\n", k ? "witness" : "asker", a->done, a->failed, a->error,
                   a->different, a->slow, late, a->done ? a->sum / a->done * 1e3 : 0, a->most * 1e3);
            bad += a->done == 0 || a->failed || a->different || a->slow;
        }
        for (int k = 0; k < 3; k++) {
            printf("   %.2f ms, begun at %.3f s: the witness had %d answers meanwhile\n", p->longest[k].took * 1e3, p->longest[k].at, p->longest[k].meanwhile);
        }
        printf("   the witness's longest sleep: %.2f ms\n", p->slept * 1e3);
        if (!p->preferred) { printf("   the witness is an ordinary thread: this says nothing\n"); bad++; }
        IOObjectRelease(found[i]);
    }
    printf("%d devices, %s\n", count, bad ? "WRONG" : "all right");
    return bad != 0;
}

static int list(void)
{
    io_service_t found[kMost];
    const int count = devices(found);
    for (int i = 0; i < count; i++) {
        printf("%08x %04x:%04x\n", number(found[i], CFSTR("locationID")), number(found[i], CFSTR("idVendor")), number(found[i], CFSTR("idProduct")));
        IOObjectRelease(found[i]);
    }
    return count == 0;
}

// MARK: - replug

/// How many of the services below `service` have a driver of the HID family that is an input device for macOS
static int inputs(io_service_t service)
{
    io_iterator_t below;
    int count = 0;
    if (IORegistryEntryCreateIterator(service, kIOServicePlane, kIORegistryIterateRecursively, &below) != KERN_SUCCESS) return 0;
    for (io_service_t next; (next = IOIteratorNext(below)) != 0; IOObjectRelease(next)) count += IOObjectConformsTo(next, "IOHIDEventService");
    IOObjectRelease(below);
    return count;
}

static uint64_t identity(io_service_t service)
{
    uint64_t id = 0;
    IORegistryEntryGetRegistryEntryID(service, &id);
    return id;
}

/// The device at `location` that is not `old`, with as many input devices as before; 0 if it does not come within ten seconds
static io_service_t come_back(uint32_t location, uint64_t old, int wanted)
{
    for (const double end = seconds() + 10; seconds() < end; usleep(20000)) {
        io_service_t found[kMost], it = 0;
        const int count = devices(found);
        for (int i = 0; i < count; i++) {
            if (it == 0 && number(found[i], CFSTR("locationID")) == location && identity(found[i]) != old && inputs(found[i]) >= wanted) it = found[i];
            else IOObjectRelease(found[i]);
        }
        if (it != 0) return it;
    }
    return 0;
}

static int replug(int n, const char *only)
{
    io_service_t found[kMost];
    int count = devices(found);
    unsigned v, p;
    if (only != NULL) {
        int kept = 0;
        if (sscanf(only, "%4x:%4x", &v, &p) != 2) return 2;
        for (int i = 0; i < count; i++) {
            if (number(found[i], CFSTR("idVendor")) == v && number(found[i], CFSTR("idProduct")) == p) found[kept++] = found[i];
            else IOObjectRelease(found[i]);
        }
        count = kept;
        if (count != 1) { printf("%d devices are %s: nothing done\n", count, only); return 1; }
    }
    int bad = count == 0;
    for (int i = 0; i < count; i++) {
        io_service_t now = found[i];
        const uint32_t location = number(now, CFSTR("locationID")), vendor = number(now, CFSTR("idVendor")), product = number(now, CFSTR("idProduct"));
        const int wanted = inputs(now);
        int good = 0;
        double most = 0;
        const char *why = "";
        IOReturn result = kIOReturnSuccess;
        for (int k = 0; k < n && now != 0 && *why == 0; k++) {
            Device device = open_interface(now);
            const uint64_t old = identity(now);
            const double start = seconds();
            if (device == NULL) { why = "; no user client"; break; }
            result = (*device)->USBDeviceOpenSeize(device);
            if (result == kIOReturnSuccess) {
                result = (*device)->USBDeviceReEnumerate(device, 0);
                (*device)->USBDeviceClose(device);
            }
            (*device)->Release(device);
            if (result != kIOReturnSuccess) { why = "; it could not be enumerated anew"; break; }
            IOObjectRelease(now);
            now = come_back(location, old, wanted);
            if (now == 0) { why = "; IT DID NOT COME BACK"; break; }
            const double took = seconds() - start;
            most = took > most ? took : most;
            good++;
        }
        printf("%08x %04x:%04x: %d of %d times back with its %d input devices, %.2f s at most%s (0x%x)\n", location, vendor, product, good, n, wanted, most, why, result);
        bad += good != n;
        if (now != 0) IOObjectRelease(now);
    }
    printf("%d devices, %s\n", count, bad ? "WRONG" : "all right");
    return bad != 0;
}

// MARK: - burn

static double burnUntil;
static void *burn(void *result)
{
    float32x4_t a[8], b = vdupq_n_f32(1.0000001f), c = vdupq_n_f32(1e-7f);
    for (int i = 0; i < 8; i++) a[i] = vdupq_n_f32(1.0f + i);
    while (seconds() < burnUntil) {
        for (int k = 0; k < 1000000; k++) for (int i = 0; i < 8; i++) a[i] = vfmaq_f32(c, a[i], b);
    }
    for (int i = 1; i < 8; i++) a[0] = vaddq_f32(a[0], a[i]);
    *(float *)result = vaddvq_f32(a[0]);
    return NULL;
}

int main(int argc, char **argv)
{
    const int n = argc == 3 ? atoi(argv[2]) : 0;
    if (getenv("LATE") != NULL && atof(getenv("LATE")) > 0) late = atof(getenv("LATE"));
    setlinebuf(stdout);
    if (argc == 2 && strcmp(argv[1], "list") == 0) return list();
    if (n > 0 && strcmp(argv[1], "requests") == 0) return requests(n);
    if (n > 0 && strcmp(argv[1], "delays") == 0) return delays(n);
    if (n > 0 && strcmp(argv[1], "replug") == 0) return replug(n, NULL);
    if (argc == 3 && strcmp(argv[1], "replug-one") == 0) return replug(1, argv[2]);
    if (n > 0 && strcmp(argv[1], "burn") == 0) {
        const long cores = sysconf(_SC_NPROCESSORS_ONLN);
        pthread_t threads[64];
        float results[64];
        burnUntil = seconds() + n;
        for (long i = 0; i < cores && i < 64; i++) pthread_create(&threads[i], NULL, burn, &results[i]);
        for (long i = 0; i < cores && i < 64; i++) pthread_join(threads[i], NULL);
        printf("%ld cores for %d s\n", cores, n);
        return 0;
    }
    fprintf(stderr, "rp1check requests|delays|replug|burn <n> | replug-one <vendor:product> | list\n");
    return 2;
}
