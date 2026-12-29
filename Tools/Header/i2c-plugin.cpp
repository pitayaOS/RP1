//
//  i2c-plugin.cpp: a QEMU plugin that plays RP1's I2C1 with some devices on its bus, UART4 and UART0 with somebody at the other end, SPI1 and SPI0 with a device at
//  each chip select, GPIO 0 to 27, and the way of their interrupts.
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  In QEMU plain memory stands where RP1's registers are. The controller and the pins are the models of the unit tests (Tests/Header), in the Mac's own time.
//  Before each load of the drivers' code the plugin puts into memory what the load shall find, and after each load and store it does what the hardware would do.
//  A counter of the guest's code sees to it that time also passes while the driver sleeps, as long as any processor of the guest is busy.
//
//  Arguments: free=1 (the kernel has no console on UART0, and there is no flash at SPI0), rp1=, table= (RP1's MSI-X table), and from= and to=, twice: where the code of RP1Header (first) and of RP1 is.
//
//  Devices: 0x50  a memory of 256 bytes, each its place at first. 0x51 the same, but it refuses the fourth byte of a write. 0x52 the same, but it holds the
//  clock for 300 ms before each byte. 0x53 says how many bytes follow: 5, then 0xa1 to 0xa5. 0x54 takes orders, two bytes, that count once the bus is idle:
//    1 n   holds the data line until it has seen n clocks         2 n   holds the clock line for n times 100 ms
//    3 n   somebody else drives the line at the n-th byte from now on the wire, once
//    4 n   says how the controller and the pins were used, with the number n
//    5 n   what is outside at a pin: 0x80 | (0 low, 1 high, 2 nothing) << 5 | pin
//    6 n   a wire from a pin to the next one: 0x80 | pin, with 0x40 it is taken away
//    9 c, 10 n   the serial port that was chosen last, UART4 at first. The other end always has our speed and format; c is
//          1 it sends everything back, 2 not any more; 3 it sends n times 256 bytes, the k-th is 7 * k + k / 256; 4 a break; 5 an 'x' without a stop bit; 6 a 'y' with a wrong
//          parity; 7 whether it is ready (CTS); 8 whether it heeds our RTS; 9 it sends the byte n; 10 it says how it was, with the number n; 11 it counts anew; 12 chooses UART n
//          Its memory from 32 on says how it is: numbers of 32 bits: baud, bits of a byte with all around it, bytes from us, their FNV-1a, breaks, milliseconds of the last
//          one, RTS, the line control, bytes that came to a full queue, bytes to come
//    11 c, 12 n   SPI; c is 1 chooses, for all that follows here, n = 4 * bus + device: bus 0 is SPI1, 1 is SPI0; device 0 to 2 is at that chip select, 3 is whoever hears
//          bytes that nobody is selected for; 2 the bus counts anew; 3 a wire between the two data lines, n = 1, or not; 4 it says how it was, with the number n
//          Its memory from 96 on says what that device had: numbers of 32 bits: bytes, their FNV-1a, how often it was selected, the last one's mode and divider, how often the
//          clock stood still while it was selected, and for how many us at most.
//          Device 2 of SPI1 is selected by a high level, all others by a low one. Each answers with 0xa5, and then with what came before, inverted
//    13 n  sensors with exact times: 5 none yet; 1 two DS18B20 at pin 22, and an HX711 with its clock at 23 and its data at 24; 2 the same, and now and then an access takes up to 1 ms;
//          3 they say what they had; 4 they go away
//    7 n   noise at a pin, 0x80 | pin, for as long as 8 n said before: n times 100 ms
//
#include <dlfcn.h>
#include <qemu-plugin.h>
#include <glib.h>
#include <pthread.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include "../../Tests/Header/I2CModel.hpp"
#include "../../Tests/Header/PinsModel.hpp"
#include "../../Tests/Header/SerialModel.hpp"
#include "../../Tests/Header/SPIModel.hpp"
#include "../../Tests/Header/PWMModel.hpp"
#include "../../Tests/Header/SensorModel.hpp"

extern "C" QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

namespace {

constexpr uint32_t kI2C = 0x74000, kPins = 0xd0000, kRIO = 0xe0000, kPads = 0xf0000, kLines = 0x108008, kSDA = 2, kSCL = 3;
uint32_t others = 0xf << 8 | 3 << 14;               // the flash's pins and the console's: never written by RP1Header. None with free=1
bool uart0Free;
constexpr uint32_t kReadable[] = { 0x04, 0x10, 0x2c, 0x34, 0x6c, 0x70, 0x74, 0x78, 0x80, 0x9c, 0xf4, 0xfc };

pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
uint64_t rp1, table, from[2], to[2];
Bus bus;
std::map<uint64_t, uint32_t> shown;                 // what is in memory
PinsModel pins;
PWMModel pwm;
uint32_t fighting;                                  // pins
uint32_t violations, noisyPin;
uint64_t noiseUntil, lastNoise;
bool handData, handClock, begun;
/// One of RP1's interrupts: a level. RP1 sends a message when it rises, and after an acknowledge if it is still up
struct Line {
    uint32_t number, settings, sent;
    bool up, waits;
};
// I2C1's, the pins', UART4's, UART0's, SPI1's, SPI0's
Line lines[] = { { 8, 0, 0, false, false }, { 0, 0, 0, false, false }, { 45, 0, 0, false, false }, { 25, 0, 0, false, false }, { 20, 0, 0, false, false }, { 19, 0, 0, false, false } };
Line &busLine = lines[0], &pinsLine = lines[1];
constexpr uint32_t kSerialReadable[] = { 0x00, 0x04, 0x18, 0x24, 0x28, 0x2c, 0x30, 0x34, 0x38, 0x3c, 0x40, 0x48 };
struct UART {
    const char *name;
    uint32_t base;
    Line &line;
    uint32_t send, receive, cts, rts, function;
    SerialModel model;
    bool echo, ready;
    uint32_t count, hash;
    bool has(uint32_t pin) const { return (pins.control[pin] & 31) == function; }
};
UART uarts[] = { { "UART4", 0x40000, lines[2], 12, 13, 14, 15, 2, {}, false, true, 0, 2166136261u }, { "UART0", 0x30000, lines[3], 14, 15, 16, 17, 4, {}, false, true, 0, 2166136261u } };
UART *chosen = &uarts[0];
constexpr uint32_t kSPIReadable[] = { 0x00, 0x08, 0x10, 0x14, 0x20, 0x24, 0x28, 0x2c, 0x48, 0x60 };
struct SPIBus {
    struct Device { uint32_t bytes, hash, selects, mode, divider, pauses; uint64_t longest, last; uint8_t before; bool fresh; };
    const char *name;
    uint32_t base;
    Line &line;
    uint32_t clock, out, in, selects[3], count;
    SPIModel model;
    Device devices[4];
    uint32_t selected;
    bool wire;
    bool has(uint32_t pin) const { return (pins.control[pin] & 31) == 0; }
    bool isThere() const { return base != 0x50000 || uart0Free; }
    void countAnew()
    {
        for (Device &device : devices) {
            device = { 0, 2166136261u, 0, 0, 0, 0, 0, 0, 0, true };
        }
    }
};
SPIBus spis[] = { { "SPI1", 0x54000, lines[4], 21, 20, 19, { 18, 17, 16 }, 3, {}, {}, 0, false }, { "SPI0", 0x50000, lines[5], 11, 10, 9, { 8, 7, 0 }, 2, {}, {}, 0, false } };
uint32_t chosenSPI;                                 // 4 * bus + device
bool away;                                          // no device is there
std::atomic<bool> awake;                            // something can happen by itself
gint64 origin;
double pace = 1;             // the guest's nanoseconds in one of the host's, see "counter"
struct qemu_plugin_scoreboard *board;
qemu_plugin_u64 blocks;

void complain(const char *what, uint32_t value)
{
    if (violations++ < 20) {
        fprintf(stdout, "I2C model: VIOLATION: %s (%x)\n", what, value);
        fflush(stdout);
    }
}

void put32(uint64_t address, uint32_t value)
{
    GByteArray *array = g_byte_array_sized_new(4);
    g_byte_array_append(array, reinterpret_cast<const guint8 *>(&value), 4);
    if (qemu_plugin_write_memory_hwaddr(address, array) != QEMU_PLUGIN_HWADDR_OPERATION_OK) {
        complain("a write to memory failed", uint32_t(address));
    }
    g_byte_array_free(array, TRUE);
}

uint32_t get32(uint64_t address)
{
    uint32_t value = 0;
    GByteArray *array = g_byte_array_new();
    if (qemu_plugin_read_memory_hwaddr(address, array, 4) == QEMU_PLUGIN_HWADDR_OPERATION_OK && array->len >= 4) {
        memcpy(&value, array->data, 4);
    }
    g_byte_array_free(array, TRUE);
    return value;
}

void show(uint32_t offset, uint32_t value)
{
    const auto it = shown.find(offset);
    if (it == shown.end() || it->second != value) {
        shown[offset] = value;
        put32(rp1 + offset, value);
    }
}

// MARK: The interrupts

void send(Line &line)
{
    const uint64_t entry = table + 16 * line.number;
    if ((line.settings & 1) != 0 && !line.waits && get32(entry + 12) == 0 && get32(entry + 8) == line.number) {
        line.waits = (line.settings & 8) != 0;
        line.sent++;
        put32(0x0800'0200 + 4 * ((160 + line.number) / 32), 1u << (160 + line.number) % 32);        // GICD_ISPENDR of QEMU's `virt`
    }
}

void setLine(Line &line, uint32_t alias, uint32_t value)
{
    const uint32_t before = line.settings;
    line.settings = alias == 0x800 ? line.settings | value : alias == 0xc00 ? line.settings & ~value : value;
    const bool acknowledged = (line.settings & 4) != 0;
    line.settings &= ~4u;
    if (acknowledged || (line.settings & 8) == 0) {
        line.waits = false;
    }
    if (line.up && (acknowledged || ((before & 1) == 0 && (line.settings & 1) != 0))) {
        send(line);
    }
}

void setLevel(Line &line, bool up)
{
    const bool rises = up && !line.up;
    line.up = up;
    if (rises) {
        send(line);
    }
}

// MARK: PWM

/// Which channel makes this pin's signal, or -1
int channelOf(uint32_t pin)
{
    const uint32_t function = pins.control[pin] & 31;
    return pin >= 12 && pin < 16 && function == 0 ? int(pin) - 12 : (pin == 18 || pin == 19) && function == 3 ? int(pin) - 16 : -1;
}

/// The Pico's meter at GPIO 18, as Tools/Pico/partner.c tells it. Its ticks are PWM's own here
struct Meter {
    struct { uint32_t cycles, shortest, longest, least, most, lost, second, zero; uint64_t all, high; } says = { .second = 50'000'000 };
    uint64_t rise = 0, fall = 0;
    bool level = false;
    uint32_t skip = 0;                              // cycles that are not whole

    void countAnew() { says = { .second = 50'000'000 }; }
    void look(bool up, uint64_t now)
    {
        if (up == level) {
            return;
        }
        level = up;
        if (!up) {
            fall = now;
            return;
        }
        const uint32_t cycle = uint32_t(now - rise), high = uint32_t(fall - rise);
        if (skip != 0) {
            skip--;
        } else {
            says.shortest = says.cycles == 0 || cycle < says.shortest ? cycle : says.shortest;
            says.least = says.cycles == 0 || high < says.least ? high : says.least;
            says.longest = cycle > says.longest ? cycle : says.longest;
            says.most = high > says.most ? high : says.most;
            says.cycles++;
            says.all += cycle;
            says.high += high;
        }
        rise = now;
    }
} meter;
uint32_t picoState;                                 // 1 SPI, 2 the meter

/// Between two transfers, that is: nobody looks at the pin while the clock runs
void showClocks()
{
    for (const SPIBus &spi : spis) {
        const bool ours = spi.isThere() && spi.has(spi.clock);
        pins.peripheralDrives[spi.clock] = ours;
        pins.peripheralLevel[spi.clock] = ours && (spi.model.control & 1u << 7) != 0;
    }
}

void showPWM()
{
    for (uint32_t pin : { 12, 13, 14, 15, 18, 19 }) {
        const int channel = channelOf(pin);
        pins.peripheralDrives[pin] = channel >= 0;
        pins.peripheralLevel[pin] = channel >= 0 && pwm.level(uint32_t(channel));
    }
    showClocks();
    pins.settle();
    if (picoState == 2) {
        meter.look(pins.levelOf(18), pwm.now);
    }
    for (uint32_t pin = 0; pin < 28; pin++) {
        fighting |= pins.fights(pin) ? 1u << pin : 0;
    }
}

// MARK: The devices

/// A byte on an SPI bus, and what comes back
uint8_t heardSPI(SPIBus &spi, uint8_t byte)
{
    if (!spi.has(spi.out)) {
        complain("a byte leaves while the pin is not the bus's", spi.base);
    }
    if ((spi.selected & (spi.selected - 1)) != 0) {
        complain("two devices are selected", spi.selected);
    }
    const bool hears = spi.selected != 0 && spi.has(spi.clock);             // who wants a chip select and no clock may have it, and reaches nobody
    SPIBus::Device &device = spi.devices[hears ? __builtin_ctz(spi.selected) : 3];
    const uint64_t frame = 5ull * spi.model.divider * 8 * spi.model.size();
    if (!device.fresh && spi.model.now > device.last + frame) {
        device.pauses++;
        device.longest = std::max(device.longest, spi.model.now - device.last - frame);
    }
    const uint8_t answer = device.fresh ? 0xa5 : uint8_t(~device.before);
    device.bytes++;
    device.hash = (device.hash ^ byte) * 16777619u;
    device.mode = spi.model.control >> 6 & 3;
    device.divider = spi.model.divider;
    device.last = spi.model.now;
    device.before = byte;
    device.fresh = false;
    return !spi.has(spi.in) || (pins.pad[spi.in] & 0xc0) != 0xc0 ? 0 : spi.wire ? byte : hears && !away ? answer : 0xff;
}

void selectSPI(SPIBus &spi)
{
    uint32_t now = 0;
    for (uint32_t i = 0; i < spi.count; i++) {
        now |= pins.drivesWire(spi.selects[i]) && (pins.control[spi.selects[i]] & 31) == 5 && pins.levelOf(spi.selects[i]) == (i == 2) ? 1u << i : 0;
    }
    if (now == spi.selected) {
        return;
    }
    if (spi.model.busy()) {
        complain("a chip select moves in the middle", now << 4 | spi.selected);
    }
    for (uint32_t i = 0; i < spi.count; i++) {
        if ((now & ~spi.selected & 1u << i) != 0) {
            spi.devices[i].selects++;
            spi.devices[i].fresh = true;
        }
    }
    spi.devices[3].fresh = true;
    spi.selected = now;
}

void orderSPI(uint8_t what, uint8_t number)
{
    SPIBus &spi = spis[chosenSPI >> 2 & 1];
    switch (what) {
    case 1: chosenSPI = number & 7; break;
    case 2:
        spi.countAnew();
        meter.countAnew();
        break;
    case 3: spi.wire = number != 0; break;
    case 4:
        fprintf(stdout, "I2C model: report %u of %s: interrupts %u, violations %u\n", number, spi.name, spi.line.sent, violations);
        fflush(stdout);
        break;
    case 5: case 6: break;                          // only for the Pico: its rests, and its mode
    case 7: picoState = number != 0 ? 1 : 0; break;
    case 8:
        picoState = number != 0 && picoState != 1 ? 2 : picoState & 1;
        meter.skip = 1;
        break;
    case 9: away = number != 0; break;
    // For fan-test.c: the fan's registers and its sensor are memory (Tools/XHCI/usb_machine.py)
    case 10: put32(rp1 + 0x3f0200, number == 0 ? 0 : 1u << 10 | (450'000 - 1000 * number) / 550); break;     // degrees; 0: the sensor has nothing
    case 11: put32(rp1 + 0x9c03c, 100u * number); break;                                                     // turns
    default: complain("an order for SPI that does not exist", what);
    }
}

void tellSPI()
{
    if (!bus.isIdle()) {
        return;                                     // what somebody reads is of one moment
    }
    const SPIBus::Device &device = spis[chosenSPI >> 2].devices[chosenSPI & 3];
    const uint32_t says[] = { device.bytes, device.hash, device.selects, device.mode, device.divider, device.pauses, uint32_t(device.longest / 1000) };
    memcpy(&bus.devices[0x54].memory[96], says, sizeof(says));
    memcpy(&bus.devices[0x54].memory[124], &picoState, sizeof(picoState));
    memcpy(&bus.devices[0x54].memory[128], &meter.says, sizeof(meter.says));
    const uint32_t duty = get32(rp1 + 0x9c050);     // what the fan really gets, of 2000
    memcpy(&bus.devices[0x54].memory[176], &duty, sizeof(duty));
}

void begin()
{
    begun = true;
    origin = g_get_monotonic_time();
    bus.readCost = bus.writeCost = 0;
    for (uint32_t address : { 0x50, 0x51, 0x52, 0x53, 0x54 }) {
        for (unsigned i = 0; i < 256; i++) {
            bus.devices[address].memory[i] = address == 0x54 ? 0 : uint8_t(i);
        }
    }
    bus.devices[0x51].refuseAt = 3;
    bus.devices[0x52].stretch = 300'000'000;
    bus.devices[0x53].give = [](unsigned n) { return uint8_t(n == 0 ? 5 : 0xa0 + n); };
    for (UART &uart : uarts) {
        uart.model.readCost = uart.model.writeCost = 0;
        uart.model.heard = [&uart](uint8_t byte) {
            if (!uart.has(uart.send)) {
                complain("a byte leaves while the pin is not the port's", byte);
            }
            uart.count++;
            uart.hash = (uart.hash ^ byte) * 16777619u;
            if (uart.echo) {
                uart.model.toUs.push_back(byte);
            }
        };
    }
    for (UART &uart : uarts) {
        uart.model.heardBreak = [&uart] {
            if (uart.echo) {
                uart.model.toUs.push_back(SerialModel::kBreak);
            }
        };
    }
    pwm.changed = showPWM;
    pwm.readCost = pwm.writeCost = 0;
    for (SPIBus &spi : spis) {
        spi.countAnew();
        spi.model.readCost = spi.model.writeCost = 0;
        spi.model.needsSelect = false;
        spi.model.device = [&spi](uint8_t byte, size_t) { return heardSPI(spi, byte); };
    }
    for (uint32_t pin : { 14, 15 }) {                                       // as the firmware leaves them: UART0
        pins.control[pin] = 0x84;
        pins.pad[pin] = 0x56;
    }
}

void serialOrder(uint8_t what, uint8_t number)
{
    UART &uart = *chosen;
    switch (what) {
    case 1: uart.echo = true; break;
    case 2: uart.echo = false; break;
    case 3:
        for (uint32_t i = 0; i < 256u * number; i++) {
            uart.model.toUs.push_back((7 * i + i / 256) & 0xff);
        }
        break;
    case 4: uart.model.toUs.push_back(SerialModel::kBreak); break;
    case 5: uart.model.toUs.push_back('x' | SerialModel::kBadStop); break;
    case 6: uart.model.toUs.push_back('y' | SerialModel::kBadParity); break;
    case 7: uart.ready = number != 0; break;
    case 8: uart.model.peerHeedsRTS = number != 0; break;
    case 9: uart.model.toUs.push_back(number); break;
    case 10:
        fprintf(stdout, "I2C model: report %u of %s: interrupts %u, lost %u, violations %u\n", number, uart.name, uart.line.sent, uart.model.lost, violations);
        fflush(stdout);
        break;
    case 11:
        uart.count = 0;
        uart.hash = 2166136261u;
        uart.model.breaks.clear();
        uart.model.lost = 0;
        break;
    case 12: chosen = &uarts[number == 0]; break;
    default: complain("an order that does not exist", what);
    }
}

void tellSerial()
{
    const UART &uart = *chosen;
    const SerialModel &model = uart.model;
    const uint32_t last = model.breaks.empty() ? 0 : uint32_t((model.breaks.back().to - model.breaks.back().from) / 1'000'000);
    const uint32_t says[] = { model.baud(), model.frame(), uart.count, uart.hash, uint32_t(model.breaks.size()), last, model.rts() && uart.has(uart.rts), model.lineControl(), model.lost,
                              uint32_t(model.toUs.size()) };
    memcpy(&bus.devices[0x54].memory[32], says, sizeof(says));
}

// MARK: Sensors with exact times

constexpr uint32_t kWire = 22, kScalesClock = 23, kScalesData = 24;
struct Sensors {
    std::atomic<bool> on, slow;
    std::vector<OneWireSensor> wire;
    ScalesModel scales;
    uint64_t origin = 0, now = 0, lastPins = 0, random = 1;
    uint32_t delays = 0;
} sensors;

/// The guest's time, as signalclock.c has it; without that, the real one. `takes`: this is an access to a pin, and lasts so long; `begins`: a signal may begin with it
uint64_t nanoseconds(uint64_t takes = 0, bool begins = false)
{
    static const auto clock = reinterpret_cast<uint64_t (*)(uint64_t, int)>(dlsym(RTLD_DEFAULT, "signal_clock"));
    if (clock != nullptr) {
        return clock(takes, begins);
    }
    timespec time;
    clock_gettime(CLOCK_MONOTONIC_RAW, &time);
    return uint64_t(time.tv_sec) * 1'000'000'000 + uint64_t(time.tv_nsec);
}

/// What they do up to now, and what the driver does with their lines from now on. `at` is the host's time
void runSensors(uint64_t at)
{
    const uint64_t now = at > sensors.origin ? uint64_t(double(at - sensors.origin) * pace) : 0;
    sensors.now = now > sensors.now ? now : sensors.now;
    const bool low = pins.drivesWire(kWire) && !pins.drivenLevel(kWire);
    if (pins.drivesWire(kWire) && pins.drivenLevel(kWire)) {
        complain("1-Wire is driven high", kWire);
    }
    if (pins.drivesWire(kScalesData)) {
        complain("the scales' data pin is driven", kScalesData);
    }
    bool pulled = false;
    for (OneWireSensor &sensor : sensors.wire) {
        sensor.run(sensors.now, low);
        pulled = pulled || sensor.pulls();
    }
    sensors.scales.run(sensors.now, pins.drivesWire(kScalesClock) && pins.drivenLevel(kScalesClock));
    pins.outside[kWire] = pulled ? PinsModel::low : sensors.wire.empty() ? PinsModel::nothing : PinsModel::high;
    pins.outside[kScalesData] = sensors.scales.data() ? PinsModel::high : PinsModel::low;
    pins.settle(kWire, kScalesData + 1);
}

void orderSensors(uint8_t what)
{
    if (what == 1 || what == 2 || what == 5) {
        sensors.wire.clear();
        if (what != 5) {
            sensors.wire = { OneWireSensor(0x1234), OneWireSensor(0x9234) };
            sensors.wire[1].raw = -0x00a2;
            sensors.wire[1].answerAfter = 60'000;
            sensors.wire[1].answerFor = 240'000;
        }
        sensors.scales = ScalesModel();
        sensors.origin = nanoseconds();
        sensors.now = 0;
        sensors.delays = 0;
        sensors.slow = what == 2;
        sensors.on = true;
        return;
    }
    if (what == 3) {
        uint32_t wrong = sensors.scales.wrong.count, slots = 0, resets = 0, conversions = 0;
        for (const OneWireSensor &sensor : sensors.wire) {
            wrong += sensor.wrong.count;
            slots += sensor.slots;
            resets += sensor.resets;
            conversions += sensor.conversions;
            for (size_t i = 0; i < sensor.wrong.count && i < Complaints::kKept; i++) {
                fprintf(stdout, "I2C model: a DS18B20 had: %s (%llu)\n", sensor.wrong.list[i].what, (unsigned long long)sensor.wrong.list[i].time);
            }
        }
        for (size_t i = 0; i < sensors.scales.wrong.count && i < Complaints::kKept; i++) {
            fprintf(stdout, "I2C model: the HX711 had: %s (%llu)\n", sensors.scales.wrong.list[i].what, (unsigned long long)sensors.scales.wrong.list[i].time);
        }
        fprintf(stdout, "I2C model: report of the sensors: resets %u, slots %u, conversions %u, words %u, off %u, delays %u, wrong %u, violations %u\n", resets, slots, conversions,
                sensors.scales.readings, sensors.scales.sleeps, sensors.delays, wrong, violations);
        fflush(stdout);
        return;
    }
    sensors.on = sensors.slow = false;
    pins.setOutside(kWire, PinsModel::nothing);
    pins.setOutside(kScalesData, PinsModel::nothing);
}

/// 0x54's memory at 1 to 4 is where an order's number goes
void orders()
{
    auto &memory = bus.devices[0x54].memory;
    if (!bus.isIdle() || (memory[1] | memory[2] | memory[3] | memory[4] | memory[5] | memory[6] | memory[7] | memory[9] | memory[11] | memory[13]) == 0) {
        return;
    }
    if (memory[1] != 0) {
        bus.stuckClocks = memory[1];
    }
    if (memory[2] != 0) {
        bus.clockHeldUntil = bus.now + memory[2] * 100'000'000ull;
    }
    if (memory[3] != 0) {
        bus.loseSoon(memory[3]);
    }
    if (memory[4] != 0) {
        fprintf(stdout, "I2C model: report %u: lost %u, overflow %u %u, wrong %u, by hand %u, interrupts %u, violations %u\n", memory[4], bus.lostWrites, bus.sendOver,
                bus.receiveOver, bus.wrongWrites, bus.manualStops, busLine.sent, violations);
        fprintf(stdout, "I2C model: report %u of the pins: interrupts %u, edges of pin 22 %u\n", memory[4], pinsLine.sent, pins.edges[22]);
        fprintf(stdout, "I2C model: report %u of PWM: updates %u, violations %u\n", memory[4], pwm.updates, violations);
        fflush(stdout);
    }
    if (memory[5] != 0 && (memory[5] & 31) < 28) {
        pins.setOutside(memory[5] & 31, (memory[5] >> 5 & 3) == 0 ? PinsModel::low : (memory[5] >> 5 & 3) == 1 ? PinsModel::high : PinsModel::nothing);
    }
    if (memory[6] != 0 && (memory[6] & 31) < 27) {
        const int pin = memory[6] & 31;
        const bool away = (memory[6] & 0x40) != 0;
        pins.wire[pin] = away ? -1 : pin + 1;
        pins.wire[pin + 1] = away ? -1 : pin;
        pins.settle();
    }
    if (memory[7] != 0 && (memory[7] & 31) < 28) {
        noisyPin = memory[7] & 31;
        noiseUntil = bus.now + memory[8] * 100'000'000ull;
    }
    if (memory[9] != 0) {
        serialOrder(memory[9], memory[10]);
        memory[9] = 0;
    }
    if (memory[11] != 0) {
        orderSPI(memory[11], memory[12]);
        memory[11] = 0;
    }
    if (memory[13] != 0) {
        orderSensors(memory[13]);
        memory[13] = 0;
    }
    for (int i = 1; i <= 7; i++) {
        memory[i] = 0;
    }
}

// MARK: Time and memory

/// What a load of the pins' registers finds
void refreshPins()
{
    for (uint32_t pin = 0; pin < 28; pin++) {
        show(kPins + 8 * pin, pins.read(kPins + 8 * pin));
        show(kPins + 8 * pin + 4, pins.control[pin]);
        show(kPads + 4 + 4 * pin, pins.pad[pin]);
        if (pins.history[pin].size() > 1000) {
            pins.history[pin].clear();
        }
    }
    for (uint32_t at : { kPins + 0x11c, kPins + 0x124, kRIO, kRIO + 4, kRIO + 8, kRIO + 0xc }) {
        show(at, pins.read(at));
    }
    for (const char *what : pins.complaints) {
        complain(what, 0);
    }
    if (fighting != 0) {
        complain("two outputs drive one wire against each other", fighting);
        fighting = 0;
    }
    pins.complaints.clear();
}

/// What has happened by now, and what a load finds
void refresh()
{
    if (!begun) {
        begin();
    }
    const uint64_t now = uint64_t(double(g_get_monotonic_time() - origin) * 1000 * pace);     // it only grows: a double holds this for months
    bus.pass(now > bus.now ? now - bus.now : 0);
    for (UART &uart : uarts) {
        SerialModel &model = uart.model;
        model.peerReady = uart.ready && uart.has(uart.cts);
        model.peerBaud = model.baud() != 0 ? model.baud() : 9600;
        model.peerFrame = model.frame();
        model.run(now > model.now ? now - model.now : 0);
        for (const std::string &what : model.wrong) {
            complain(what.c_str(), uart.base);
        }
        model.wrong.clear();
        if (model.fromUs.size() > 1 << 16) {
            model.fromUs.clear();
            model.times.clear();
        }
        for (uint32_t at : kSerialReadable) {
            if (uart.base != 0x30000 || uart0Free) {
                show(uart.base + at, at == 0 ? model.front() : model.read(at));
            }
        }
    }
    bool transfers = false;
    for (SPIBus &spi : spis) {
        SPIModel &model = spi.model;
        if (!spi.isThere()) {
            continue;
        }
        model.run(now > model.now ? now - model.now : 0);
        for (const std::string &what : model.wrong) {
            complain(what.c_str(), spi.base);
        }
        model.wrong.clear();
        if (model.wire.size() > 1 << 16) {
            model.wire.clear();
        }
        for (uint32_t at : kSPIReadable) {
            show(spi.base + at, at == 0x60 ? model.front() : model.read(at));
        }
        setLevel(spi.line, model.interrupt());
        transfers = transfers || model.busy() || spi.line.up;
    }
    const uint64_t ticks = now / 20 - pwm.now;
    if (pwm.global != 0) {
        uint32_t shortest = ~0u;
        for (const auto &channel : pwm.channels) {
            shortest = channel.on && channel.setRange < shortest ? channel.setRange : shortest;
        }
        shortest += shortest == 0;
        const bool all = ticks / shortest < 2000;
        meter.says.lost |= all || picoState != 2 ? 0 : 1;
        pwm.pass(ticks, all);
    } else {
        pwm.now += ticks;
        showPWM();
    }
    for (const std::string &what : pwm.wrong) {
        complain(what.c_str(), 0x98000);
    }
    pwm.wrong.clear();
    for (uint32_t at = 0; at <= 0x54; at += 4) {
        show(0x98000 + at, pwm.peek(at));
    }
    tellSPI();
    tellSerial();
    orders();
    if (bus.wire.size() > 1 << 20) {
        bus.wire.clear();
    }
    for (uint32_t at : kReadable) {
        show(kI2C + at, at == 0x10 ? bus.front() : bus.read(at));
    }
    if (sensors.on) {
        runSensors(nanoseconds());
    }
    pins.outside[kSDA] = bus.data() ? PinsModel::high : PinsModel::low;
    pins.outside[kSCL] = bus.clock() ? PinsModel::high : PinsModel::low;
    pins.settle();
    if (noiseUntil > bus.now) {
        if (bus.now - lastNoise > 2000) {
            lastNoise = bus.now;
            pins.setOutside(noisyPin, pins.outside[noisyPin] == PinsModel::high ? PinsModel::low : PinsModel::high);
        }
    } else if (noiseUntil != 0) {
        noiseUntil = 0;
        pins.setOutside(noisyPin, PinsModel::nothing);
    }
    refreshPins();
    setLevel(busLine, bus.interrupt());
    setLevel(pinsLine, pins.flagged() != 0);
    bool serial = false;
    for (UART &uart : uarts) {
        setLevel(uart.line, uart.model.interrupt());
        serial = serial || uart.model.busy();
    }
    awake.store((sensors.on && pins.interrupts != 0) || !bus.isIdle() || busLine.up || pinsLine.up || !bus.clock() || noiseUntil != 0 || serial || transfers || pwm.global != 0, std::memory_order_relaxed);
}

/// A write to one of the pins' three blocks, by whatever alias
void setPins(uint32_t offset, uint32_t value, bool byHeader)
{
    const uint32_t at = offset & ~0x3000u;
    const bool isControl = at >= kPins && at < kPins + 8 * 28 && at % 8 == 4, isPad = at > kPads && at <= kPads + 4 * 28;
    const uint32_t touched = isControl ? 1u << (at - kPins) / 8 : isPad ? 1u << ((at - kPads) / 4 - 1) : value;
    if (byHeader && (touched & others) != 0) {
        complain("RP1Header writes to a pin of somebody else", offset);
    }
    pins.write(offset, value);
    pins.writes.clear();
    showPWM();
    if (isControl && ((at - kPins) / 8 == kSDA || (at - kPins) / 8 == kSCL)) {
        const uint32_t pin = (at - kPins) / 8, now = pins.control[pin];
        if ((now & 31) == 3 && (now >> 14 & 3) == 3 && (now >> 12 & 3) != 2) {
            complain("a line of the bus is driven high", now);
        }
        // It may leave a controller that was switched off and cannot end, as a device holds the clock line, or did until just now: the driver does not wait for that for ever
        if ((now & 31) != 3 && !bus.isOff() && !bus.cannotEnd()) {
            complain("a pin leaves the bus while the controller works", now);
        }
    }
    if (isControl && channelOf((at - kPins) / 8) >= 0 && (pwm.global >> channelOf((at - kPins) / 8) & 1) == 0) {
        complain("a pin gets a PWM channel that does not run", (at - kPins) / 8);
    }
    for (const UART &uart : uarts) {
        if (isControl && uart.model.isOn() && !uart.model.loops() && ((at - kPins) / 8 == uart.send || (at - kPins) / 8 == uart.receive) && !uart.has((at - kPins) / 8)) {
            complain("a pin leaves the serial port while it is on", (at - kPins) / 8);
        }
    }
    for (SPIBus &spi : spis) {
        if (spi.isThere()) {
            selectSPI(spi);
            if (isControl && (at - kPins) / 8 == spi.out && !spi.has(spi.out) && spi.model.busy()) {
                complain("a pin leaves the SPI bus in the middle of a transfer", offset);
            }
        }
    }
    const auto low = [](uint32_t pin) { return pins.drivesWire(pin) && !pins.drivenLevel(pin); };
    if (low(kSDA) != handData || low(kSCL) != handClock) {
        handData = low(kSDA);
        handClock = low(kSCL);
        bus.hold(handData, handClock);
    }
}

void stored(uint32_t offset, uint32_t value, bool byHeader)
{
    shown[offset] = value;
    if (offset >= kI2C && offset < kI2C + 0x100) {
        if (offset == kI2C + 0x6c && (value & 1) != 0 && ((pins.control[kSDA] & 31) != 3 || (pins.control[kSCL] & 31) != 3 || (pins.pad[kSDA] & 0xc8) != 0x48)) {
            complain("the controller is switched on without its pins", pins.control[kSDA]);
        }
        bus.write(offset - kI2C, value);
    } else if ((offset & ~0x3fffu) == kPins || (offset & ~0x3fffu) == kRIO || (offset & ~0x3fffu) == kPads) {
        setPins(offset, value, byHeader);
    }
    if (offset >= 0x98000 && offset < 0x98000 + 0x4000) {
        pwm.write(offset - 0x98000, value);
        for (uint32_t pin = 12; pin < 20; pin++) {
            if (channelOf(pin) >= 0 && (pwm.global >> channelOf(pin) & 1) == 0) {
                complain("a PWM channel stops while a pin still has it", pin);
            }
        }
    }
    for (UART &uart : uarts) {
        if (offset >= uart.base && offset < uart.base + 0x4000) {
            const uint32_t at = offset - uart.base;
            if (uart.base == 0x30000 && !uart0Free) {
                complain("a write to the console's controller", offset);
            } else if (at == 0x30 && (value & 1) != 0 && (value & 1 << 7) == 0
                       && (!uart.has(uart.send) || !uart.has(uart.receive) || (pins.pad[uart.receive] & 0xcc) != 0x48 || (pins.pad[uart.send] & 0x80) != 0)) {
                complain("the serial port is switched on without its pins, or without a pull-up", pins.pad[uart.receive]);
            } else if (at == 0x30 && ((value & 1 << 15) != 0 && !uart.has(uart.cts))) {
                complain("it heeds CTS without a pin for it", value);
            }
            uart.model.write(at, value);
        }
    }
    for (SPIBus &spi : spis) {
        if (offset >= spi.base && offset < spi.base + 0x4000) {
            if (!spi.isThere()) {
                complain("a write to the flash's controller", offset);
            } else {
                spi.model.write(offset - spi.base, value);
            }
        }
    }
    for (Line &line : lines) {
        if ((offset & ~0xc00u) == kLines + 4 * line.number) {
            setLine(line, offset & 0xc00, value);
        }
    }
}

// MARK: The guest's code

uint32_t offsetOf(qemu_plugin_meminfo_t info, uint64_t vaddr)
{
    struct qemu_plugin_hwaddr *where = qemu_plugin_get_hwaddr(info, vaddr);
    const uint64_t address = where != nullptr ? qemu_plugin_hwaddr_phys_addr(where) : 0;
    return address >= rp1 && address < rp1 + 0x200000 ? uint32_t(address - rp1) : ~0u;
}

/// With sensors the pins have to answer within a microsecond or two: then an access to them moves on nothing but the pins and the sensors
bool isPins(uint32_t offset)
{
    const uint32_t block = offset & ~0x3fffu;
    return block == kPins || block == kRIO || block == kPads;
}

void showSensors(uint32_t written = ~0u)
{
    static struct { uint32_t at; const uint32_t *is; } places[10];             // looking them up takes longer than everything else
    static bool found = false;
    if (!found) {
        uint32_t count = 0;
        for (uint32_t at : { kRIO, kRIO + 4, kRIO + 8, kRIO + 0xc }) { places[count++].at = at; }
        for (uint32_t pin : { kWire, kScalesClock, kScalesData }) {
            places[count++].at = kPins + 8 * pin;
            places[count++].at = kPins + 8 * pin + 4;
        }
        for (auto &place : places) {
            show(place.at, pins.read(place.at));
            place.is = &shown[place.at];            // stays where it is, in a map
        }
        found = true;
    }
    if (written != ~0u) {
        shown[written] = pins.read(written) + 1;    // what the guest has written there is not what it reads
        show(written, pins.read(written));
    }
    for (const auto &place : places) {
        if (const uint32_t now = pins.read(place.at); now != *place.is) {
            show(place.at, now);
        }
    }
}

/// The controls of the sensors' pins, and RIO: nothing else happens there
bool isSensors(uint32_t offset)
{
    const uint32_t at = offset & ~0x3000u;
    return at == kPins + 8 * kWire + 4 || at == kPins + 8 * kScalesClock + 4 || at == kPins + 8 * kScalesData + 4;
}

bool standsStill()
{
    static const bool is = dlsym(RTLD_DEFAULT, "signal_clock") != nullptr;
    return is;
}

void beSlow()
{
    if (!sensors.slow) {
        return;
    }
    pthread_mutex_lock(&gLock);
    sensors.random ^= sensors.random << 13;
    sensors.random ^= sensors.random >> 7;
    sensors.random ^= sensors.random << 17;
    const uint64_t random = sensors.random;
    const bool now = random % 5000 == 0;
    sensors.delays += now;
    pthread_mutex_unlock(&gLock);
    if (now) {
        if (standsStill()) {
            nanoseconds(random / 5000 % 1000 * 1000 + 1);
        } else {
            g_usleep(random / 5000 % 1000);
        }
    }
}

constexpr uint64_t kAccess = 300;                   // ns, about what it takes on a Pi

void beforeLoad(unsigned, void *)
{
    if (sensors.on) {
        beSlow();
        pthread_mutex_lock(&gLock);
        const uint64_t time = nanoseconds();
        if (time - sensors.lastPins < 200'000) {    // in the middle of a signal
            runSensors(time);
            showSensors();
            pthread_mutex_unlock(&gLock);
            return;
        }
        pthread_mutex_unlock(&gLock);
    }
    pthread_mutex_lock(&gLock);
    refresh();
    pthread_mutex_unlock(&gLock);
}

void onAccess(unsigned, qemu_plugin_meminfo_t info, uint64_t vaddr, void *byHeader)
{
    const uint32_t offset = offsetOf(info, vaddr);
    if (offset == ~0u) {
        return;
    }
    if (sensors.on && isPins(offset)) {
        const uint64_t time = nanoseconds(kAccess, qemu_plugin_mem_is_store(info) && (isSensors(offset) || (offset & ~0x3fffu) == kRIO));
        pthread_mutex_lock(&gLock);
        sensors.lastPins = time;
        if (!qemu_plugin_mem_is_store(info)) {
            runSensors(time);
            showSensors();
        } else {
            const uint32_t value = qemu_plugin_mem_get_value(info).data.u32;
            if (isSensors(offset)) {
                pins.write(offset, value);
                pins.writes.clear();
                runSensors(time);
                showSensors(offset);
            } else {
                shown[offset] = value;
                setPins(offset, value, byHeader != nullptr);
                runSensors(time);
                refreshPins();
            }
        }
        pthread_mutex_unlock(&gLock);
        beSlow();
        return;
    }
    pthread_mutex_lock(&gLock);
    refresh();
    if (qemu_plugin_mem_is_store(info)) {
        stored(offset, qemu_plugin_mem_get_value(info).data.u32, byHeader != nullptr);
        refresh();
    } else if (offset == uarts[0].base || (offset == uarts[1].base && uart0Free)) {
        uarts[offset == uarts[1].base].model.read(0);
        refresh();
    } else if (offset == spis[0].base + 0x60 || (offset == spis[1].base + 0x60 && uart0Free)) {
        spis[offset == spis[1].base + 0x60].model.read(0x60);
        refresh();
    } else if (offset == kI2C + 0x10 || offset == kI2C + 0x40) {            // these change something when they are read
        bus.read(offset - kI2C);
        refresh();
    }
    pthread_mutex_unlock(&gLock);
}

void onTime(unsigned processor, void *)
{
    qemu_plugin_u64_set(blocks, processor, 0);
    if (awake.load(std::memory_order_relaxed) && pthread_mutex_trylock(&gLock) == 0) {
        if (!sensors.on || nanoseconds() - sensors.lastPins > 200'000) {        // not in the middle of a signal, which would wait for it
            refresh();
        }
        pthread_mutex_unlock(&gLock);
    }
}

void onTranslation(struct qemu_plugin_tb *block, void *)
{
    const uint64_t at = qemu_plugin_tb_vaddr(block);
    if ((at >= from[0] && at < to[0]) || (at >= from[1] && at < to[1])) {
        for (size_t i = 0; i < qemu_plugin_tb_n_insns(block); i++) {
            struct qemu_plugin_insn *instruction = qemu_plugin_tb_get_insn(block, i);
            uint32_t code = 0;
            qemu_plugin_insn_data(instruction, &code, 4);
            const uint32_t kind = code & 0xffc00000;                        // ldr w and str w: at a fixed offset, with an update, at a register's
            const bool load = kind == 0xb9400000 || kind == 0xb8400000, store = kind == 0xb9000000 || kind == 0xb8000000;
            if (load) {
                qemu_plugin_register_vcpu_insn_exec_cb(instruction, beforeLoad, QEMU_PLUGIN_CB_NO_REGS, nullptr);
            }
            if (load || store) {
                qemu_plugin_register_vcpu_mem_cb(instruction, onAccess, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_RW, at >= from[0] && at < to[0] ? &pins : nullptr);
            }
        }
        return;
    }
    qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(block, QEMU_PLUGIN_INLINE_ADD_U64, blocks, 1);
    qemu_plugin_register_vcpu_tb_exec_cond_cb(block, onTime, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_COND_GE, blocks, 1000, nullptr);
}

} // namespace

extern "C" QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *, int count, char **arguments)
{
    int froms = 0, tos = 0;
    for (int i = 0; i < count; i++) {
        const char *value = strchr(arguments[i], '=');
        const uint64_t number = value != nullptr ? strtoull(value + 1, nullptr, 0) : 0;
        switch (arguments[i][0]) {
        case 'r': rp1 = number; break;
        case 'c':
            // counter=<Hz>: QEMU makes a tick a whole number of nanoseconds, rounded down, so the guest's clock is fast: 1.6 % at 24 MHz, 2.8 % at 54. The guest measures us with it
            if (number == 0 || number > 1000000000) {
                return 1;
            }
            pace = 1e9 / double(number) / double(1000000000 / number);
            break;
        case 't': (strncmp(arguments[i], "table", 5) == 0 ? table : to[tos++ & 1]) = number; break;
        case 'f':
            if (strncmp(arguments[i], "free", 4) == 0) {
                uart0Free = number != 0;
                others = uart0Free ? 0 : others;
            } else {
                from[froms++ & 1] = number;
            }
            break;
        default: return 1;
        }
    }
    board = qemu_plugin_scoreboard_new(sizeof(uint64_t));
    blocks = qemu_plugin_scoreboard_u64(board);
    qemu_plugin_register_vcpu_tb_trans_cb(id, onTranslation, nullptr);
    return rp1 == 0 || table == 0 || froms != 2 || tos != 2;
}
