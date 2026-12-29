//
//  RP1Chip.hpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  What the base driver knows about RP1: which registers a device may have, which are the console's or our own, and how a device's
//  clocks and pins are set before its driver starts.
//
//  Nothing here depends on the kernel, so the unit tests run it on the Mac against a model. A block of registers is any type with
//  `uint32_t read(uint32_t offset) const` and `void write(uint32_t offset, uint32_t value) const`, offsets in bytes. All offsets are
//  RP1's own; where RP1 is, the device tree says.
//
//  Sources: Documents/RP1.md, "Sources".
//

#ifndef RP1Chip_hpp
#define RP1Chip_hpp

#include <stddef.h>
#include <stdint.h>

namespace RP1Chip {

constexpr uint32_t bit(unsigned n) { return 1u << n; }

enum class Status : uint32_t {
    ok,
    malformed,              ///< Not whole entries, or too many
    noRegisters,
    notADevice,             ///< Registers that belong to the console, to the chip as a whole, or to us
    notAPin,
    consolePin,
    badPinValue,
    notAClock,
    notALine,
    taken,                  ///< Another device has it
};

constexpr const char *describe(Status status)
{
    switch (status) {
    case Status::ok: return "ok";
    case Status::malformed: return "`reg`, `clocks`, `pins` or `interrupts` is not whole entries, or has too many";
    case Status::noRegisters: return "it has no `reg`";
    case Status::notADevice: return "its `reg` touches what is not a device's: the console, the chip's own blocks or shared registers";
    case Status::notAPin: return "`pins` names a pin that RP1 does not have";
    case Status::consolePin: return "`pins` names a pin of the console";
    case Status::badPinValue: return "`pins` has bits that are not a pin's function, override or pad";
    case Status::notAClock: return "`clocks` names a register that is not on the list";
    case Status::notALine: return "`interrupts` names a line that is not a device's, or a type that is not 0 or 1";
    case Status::taken: return "another device has one of its registers or lines";
    }
    return "unknown";
}

/// The names in a property of the device tree: one or more strings, each with its zero.
class Names
{
public:
    constexpr Names(const char *text, size_t length) : _text(text), _length(length) { }

    /// At least one, none of them empty, and the last one ends.
    constexpr bool valid() const
    {
        if (_text == nullptr || _length < 2 || _text[0] == 0 || _text[_length - 1] != 0) {
            return false;
        }
        for (size_t i = 1; i < _length; i++) {
            if (_text[i] == 0 && _text[i - 1] == 0) {
                return false;
            }
        }
        return true;
    }

    /// The name after `name`, or the first; null after the last. Only if they are valid.
    constexpr const char *next(const char *name = nullptr) const
    {
        if (name == nullptr) {
            return _text;
        }
        while (*name != 0) {
            name++;
        }
        return name + 1 < _text + _length ? name + 1 : nullptr;
    }

private:
    const char *_text;
    size_t _length;
};

struct Range {
    uint32_t offset, length;

    constexpr uint64_t end() const { return uint64_t(offset) + length; }
    constexpr bool contains(const Range &other) const { return other.offset >= offset && other.end() <= end(); }
    constexpr bool overlaps(const Range &other) const { return offset < other.end() && other.offset < end(); }
};

// MARK: - Pins

/// GPIO n: status and control in io_bank, the pad in pads_bank.
struct Pin {
    uint32_t number;

    static constexpr uint32_t kCount = 54;

    constexpr bool exists() const { return number < kCount; }
    /// UART0, the kernel's console: its output and its input.
    constexpr bool isConsole() const { return number == 14 || number == 15; }
    constexpr Range registers() const { return { 0xd0000 + 0x4000 * bank() + 8 * index(), 8 }; }
    constexpr Range pad() const { return { 0xf0000 + 0x4000 * bank() + 4 + 4 * index(), 4 }; }     // the first word is the bank's voltage
    constexpr uint32_t control() const { return registers().offset + 4; }

private:
    constexpr uint32_t bank() const { return number < 28 ? 0 : number < 34 ? 1 : 2; }
    constexpr uint32_t index() const { return number - (bank() == 0 ? 0 : bank() == 1 ? 28 : 34); }
};

/// Of a pin's control register: function, filter, and the overrides of output, output enable and input. Not its interrupts.
constexpr uint32_t kControlBits = 0x3ffff & ~(3u << 18);
constexpr uint32_t kPadBits = 0xff;

// MARK: - What a device may have

/// The blocks that are one device's each. What is not here is not given away: the chip's own blocks, the clocks, UART0, the pins, the
/// levels and pads, the PCIe endpoint. sysinfo can only be read.
constexpr Range kDeviceBlocks[] = {
    { 0x00000, 0x04000 },           // sysinfo
    { 0x34000, 0x8c000 },           // uart1 to sdio1_cfg
    { 0xc8000, 0x04000 },           // adc
    { 0x100000, 0x08000 },          // eth, eth_cfg
    { 0x110000, 0x40000 },          // mipi, video_out
    { 0x160000, 0x08000 },          // usbhost0_cfg, usbhost1_cfg
    { 0x178000, 0x14000 },          // pio, sdio0, sdio1, dma
    { 0x200000, 0x200000 },         // usbhost0, usbhost1
};

/// Only for the header's driver, whose node has `header-pins`: control, levels and pads of GPIO 0 to 27. The board's own pins, from 28 on, are in none of them.
constexpr uint32_t kHeaderPins = 28;
constexpr uint32_t kFlashPins = 0xf00;                          // GPIO 8 to 11: SPI0 with the NVRAM flash, where there is one
constexpr Range kHeaderBlocks[] = {
    { 0xd0000, 0x04000 },           // io_bank0
    { 0xe0000, 0x04000 },           // sys_rio0
    { 0xf0000, 0x04000 },           // pads_bank0
};

constexpr bool isHeaders(const Range &range)
{
    for (const Range &block : kHeaderBlocks) {
        if (block.offset == range.offset && block.length == range.length) {
            return true;
        }
    }
    return false;
}

/// The registers in clocks_main that `clocks` may name.
constexpr uint32_t kClocks = 0x18000;
constexpr uint32_t kClockRegisters[] = {
    0x68,                           // clk_eth: divider
    0x74, 0x78, 0x7c,               // clk_pwm0: control, divider, fraction
    0x84, 0x88, 0x8c,               // clk_pwm1: control, divider, fraction
};

/// UART0. The kernel's console has it, unless the owner of the device tree says that it is free (`uart0-free`): then it is a device's like the others, with its pins
/// and its line.
constexpr Range kUART0 = { 0x30000, 0x04000 };

constexpr bool isDevices(const Range &range, bool uart0Free = false)
{
    if (range.length == 0 || range.offset % 4 != 0 || range.length % 4 != 0) {
        return false;
    }
    for (const Range &block : kDeviceBlocks) {
        if (block.contains(range)) {
            return true;
        }
    }
    if (uart0Free && kUART0.contains(range)) {
        return true;
    }
    // Or exactly one pin's registers, or one pad.
    for (Pin pin = { 0 }; pin.exists(); pin.number++) {
        const Range registers = pin.registers(), pad = pin.pad();
        if ((range.offset == registers.offset && range.length == registers.length) || (range.offset == pad.offset && range.length == pad.length)) {
            return uart0Free || !pin.isConsole();
        }
    }
    return false;
}

constexpr bool isClock(uint32_t offset)
{
    for (uint32_t known : kClockRegisters) {
        if (known == offset) {
            return true;
        }
    }
    return false;
}

/// RP1's interrupts, and the one that is UART0's.
constexpr uint32_t kLines = 61, kConsoleLine = 25;

constexpr bool isDevicesLine(uint32_t line, bool uart0Free = false) { return line < kLines && (uart0Free || line != kConsoleLine); }

// MARK: - A device

/// What a device's node asks for.
class Device
{
public:
    struct Clock { uint32_t offset, value; };
    struct PinSetting { Pin pin; uint32_t control, pad; };

    static constexpr size_t kMaxRanges = 12, kMaxClocks = 8, kMaxPins = 16, kMaxLines = 8;

    Range ranges[kMaxRanges];
    Clock clocks[kMaxClocks];
    PinSetting pins[kMaxPins];
    uint32_t lines[kMaxLines];
    size_t rangeCount = 0, clockCount = 0, pinCount = 0, lineCount = 0;
    bool header = false;                ///< Set before parse(): its node has `header-pins`
    bool uart0Free = false;             ///< Set before parse(): the kernel has no console there

    /// The node's `reg`, `clocks` and `pins` as 32-bit numbers. Checks everything that can be checked without the other devices.
    Status parse(const uint32_t *reg, size_t regWords, const uint32_t *clock, size_t clockWords, const uint32_t *pin, size_t pinWords)
    {
        rangeCount = regWords / 2;
        clockCount = clockWords / 2;
        pinCount = pinWords / 3;
        if (regWords % 2 != 0 || clockWords % 2 != 0 || pinWords % 3 != 0 || rangeCount > kMaxRanges || clockCount > kMaxClocks ||
            pinCount > kMaxPins) {
            return Status::malformed;
        }
        if (rangeCount == 0) {
            return Status::noRegisters;
        }
        for (size_t i = 0; i < rangeCount; i++) {
            ranges[i] = { reg[2 * i], reg[2 * i + 1] };
            if (!isDevices(ranges[i], uart0Free) && !(header && isHeaders(ranges[i]))) {
                return Status::notADevice;
            }
        }
        for (size_t i = 0; i < clockCount; i++) {
            clocks[i] = { clock[2 * i], clock[2 * i + 1] };
            if (!isClock(clocks[i].offset)) {
                return Status::notAClock;
            }
        }
        for (size_t i = 0; i < pinCount; i++) {
            pins[i] = { { pin[3 * i] }, pin[3 * i + 1], pin[3 * i + 2] };
            if (!pins[i].pin.exists()) {
                return Status::notAPin;
            }
            if (pins[i].pin.isConsole() && !uart0Free) {
                return Status::consolePin;
            }
            if ((pins[i].control & ~kControlBits) != 0 || (pins[i].pad & ~kPadBits) != 0) {
                return Status::badPinValue;
            }
        }
        return Status::ok;
    }

    /// The node's `interrupts`: <line type>.
    Status parseLines(const uint32_t *words, size_t count)
    {
        lineCount = count / 2;
        if (count % 2 != 0 || lineCount > kMaxLines) {
            return Status::malformed;
        }
        for (size_t i = 0; i < lineCount; i++) {
            lines[i] = words[2 * i];
            if (!isDevicesLine(lines[i], uart0Free) || words[2 * i + 1] > 1) {
                return Status::notALine;
            }
        }
        return Status::ok;
    }

    /// Whether the device's registers include this one.
    bool has(uint32_t offset) const
    {
        for (size_t i = 0; i < rangeCount; i++) {
            if (ranges[i].contains({ offset, 4 })) {
                return true;
            }
        }
        return false;
    }

    /// Which of the header's pins are this device's alone, by its `pins` or its `reg`. Bit 0 is GPIO 0.
    uint32_t headerPins() const
    {
        uint32_t mask = 0;
        for (Pin pin = { 0 }; pin.number < kHeaderPins; pin.number++) {
            for (size_t i = 0; i < pinCount; i++) {
                mask |= pins[i].pin.number == pin.number ? bit(pin.number) : 0;
            }
            for (size_t i = 0; i < rangeCount && !header; i++) {
                mask |= ranges[i].overlaps(pin.registers()) || ranges[i].overlaps(pin.pad()) ? bit(pin.number) : 0;
            }
        }
        return mask;
    }

    /// How the node's pins are now: as the firmware left them, before setUp().
    template <class Registers>
    void readPins(const Registers &registers, PinSetting (&now)[kMaxPins]) const
    {
        for (size_t i = 0; i < pinCount; i++) {
            now[i] = { pins[i].pin, registers.read(pins[i].pin.control()), registers.read(pins[i].pin.pad().offset) };
        }
    }

    /// Sets the clocks in the node's order, then the pins. A pin's control register comes before its pad, so that it has its level
    /// before it drives.
    template <class Registers>
    void setUp(const Registers &registers) const
    {
        for (size_t i = 0; i < clockCount; i++) {
            registers.write(kClocks + clocks[i].offset, clocks[i].value);
        }
        for (size_t i = 0; i < pinCount; i++) {
            registers.write(pins[i].pin.control(), pins[i].control);
            registers.write(pins[i].pin.pad().offset, pins[i].pad);
        }
        if (pinCount != 0) {                        // RP1 is behind PCIe: what is written has arrived when a read returns
            (void)registers.read(pins[pinCount - 1].pin.pad().offset);
        } else if (clockCount != 0) {
            (void)registers.read(kClocks + clocks[clockCount - 1].offset);
        }
    }
};

/// Who has what, so that no register goes to two devices.
class Claims
{
public:
    /// All of the device's registers, or nothing. A device may name its own twice: a pin in `pins` and in `reg`. The header's blocks have pins that are taken
    /// already: its driver is told which, and leaves them alone. After it nobody gets a pin of the header any more.
    Status add(const Device &device)
    {
        Range wanted[kMost];
        size_t count = 0;
        for (size_t i = 0; i < device.rangeCount; i++) {
            wanted[count++] = device.ranges[i];
        }
        for (size_t i = 0; i < device.clockCount; i++) {
            wanted[count++] = { kClocks + device.clocks[i].offset, 4 };
        }
        for (size_t i = 0; i < device.pinCount; i++) {
            wanted[count++] = device.pins[i].pin.registers();
            wanted[count++] = device.pins[i].pin.pad();
        }
        for (size_t i = 0; i < count; i++) {
            for (size_t j = 0; j < _count; j++) {
                if (wanted[i].overlaps(_taken[j]) && !(device.header && isHeaders(wanted[i]) && !isHeaders(_taken[j]))) {
                    return Status::taken;
                }
            }
        }
        uint64_t lines = 0;
        for (size_t i = 0; i < device.lineCount; i++) {
            const uint64_t line = uint64_t(1) << device.lines[i];
            if (((_lines | lines) & line) != 0) {
                return Status::taken;
            }
            lines |= line;
        }
        if (count > kCapacity - _count) {
            return Status::malformed;
        }
        for (size_t i = 0; i < count; i++) {
            _taken[_count++] = wanted[i];
        }
        _lines |= lines;
        return Status::ok;
    }

private:
    static constexpr size_t kMost = Device::kMaxRanges + Device::kMaxClocks + 2 * Device::kMaxPins, kCapacity = 128;

    Range _taken[kCapacity];
    size_t _count = 0;
    uint64_t _lines = 0;
};

// MARK: - A test

/// Makes RP1's USB controllers see an over-current that is not there: RP1 can put a pin's input low for whatever has the pin, however the pin is. No
/// current flows that would not flow otherwise.
template <class Registers>
class FalseOverCurrent
{
public:
    static constexpr Pin kPin = { 43 };
    static constexpr uint32_t kFunction = 2, kFunctionBits = 0x1f;              ///< VBUS_OC1. Of the control register
    static constexpr uint32_t kInput = 3u << 16, kInputLow = 2u << 16;
    static constexpr uint32_t kSeen = 1u << 19;                                 ///< Of the status register: the level that the controllers get

    explicit FalseOverCurrent(const Registers &registers) : _registers(registers) {}

    /// False, with nothing written, if the pin does not have its function or its input is not the pin's own.
    bool begin()
    {
        _before = _registers.read(kPin.control());
        if ((_before & (kFunctionBits | kInput)) != kFunction) {
            return false;
        }
        _registers.write(kPin.control(), _before | kInputLow);
        return true;
    }
    /// Whether the controllers get a low level now
    bool isSeen() const { return (_registers.read(kPin.registers().offset) & kSeen) == 0; }
    void end()
    {
        _registers.write(kPin.control(), _before);
        (void)_registers.read(kPin.control());
    }

private:
    const Registers &_registers;
    uint32_t _before = 0;
};

// MARK: - The power of the USB ports

/// All four ports have one switch, which hangs on GPIO 42 (VBUS_EN1, high is on). A device that hangs gets well again only without power: macOS resets its port, but never
/// switches the power off, and gives up after eight tries. RP1 can put a pin's output low for whatever has the pin, so the controllers need not know.
template <class Registers>
class PortPower
{
public:
    static constexpr Pin kPin = { 42 };
    static constexpr uint32_t kFunction = 2, kFunctionBits = 0x1f;              ///< Of the control register
    static constexpr uint32_t kOverrides = 0xfu << 12, kLow = 2u << 12 | 3u << 14;      ///< The output low, and driven

    explicit PortPower(const Registers &registers) : _registers(registers) {}

    /// Whether the controllers have the switch, and nobody has put it to a level
    bool isTheControllers() const { return (_registers.read(kPin.control()) & (kFunctionBits | kOverrides)) == kFunction; }
    bool isOff() const { return (_registers.read(kPin.control()) & kOverrides) == kLow; }
    /// Whoever has the pin keeps it. Returns its control register from before.
    uint32_t off()
    {
        _before = _registers.read(kPin.control());
        _registers.write(kPin.control(), (_before & ~kOverrides) | kLow);
        (void)_registers.read(kPin.control());                                  // it has arrived when a read returns
        return _before;
    }
    /// As it was before off(), unless somebody has set the pin up anew since.
    void on()
    {
        if (isOff()) {
            _registers.write(kPin.control(), _before);
            (void)_registers.read(kPin.control());
        }
    }

private:
    const Registers &_registers;
    uint32_t _before = 0;
};

/// How often the ports may lose their power because a device hangs. The fan may stand still for that time, so a device that hangs again and again must not add it up.
struct PowerCuts {
    static constexpr uint64_t kApart = 600;         ///< Seconds from the end of one to the next, whichever device asks

    uint64_t last;                                  ///< When the last one ended, in seconds since the start of macOS
    bool any;

    bool mayBegin(uint64_t now) const { return !any || (now >= last && now - last >= kApart); }
    void ended(uint64_t now)
    {
        last = now;
        any = true;
    }
};

/// The ports of an xHCI controller, bit n is port n
struct PortStates {
    bool answers;
    uint32_t connected;             ///< Something is plugged in and has power: it pulls a data line up, or ends the lines, out of its own supply
    uint32_t awake;                 ///< The controller has the port's power on and sees no over-current. Else `connected` says nothing about the device
    static constexpr uint32_t kShown = 8;
    uint32_t status[kShown];        ///< PORTSC of the first ports, port 1 first. RP1's controllers have three, QEMU's eight

    /// Only read
    template <class Registers>
    static PortStates read(const Registers &registers, uint32_t offset);
};

template <class Registers>
PortStates PortStates::read(const Registers &registers, uint32_t offset)
{
    const uint32_t first = registers.read(offset), operational = first & 0xff, ports = registers.read(offset + 4) >> 24;
    if (operational < 0x20 || operational > 0x80 || operational % 4 != 0 || first >> 24 != 1 || ports == 0 || ports > 31) {
        return { };
    }
    PortStates states = { true, 0, 0, { } };
    for (uint32_t port = 1; port <= ports; port++) {
        const uint32_t status = registers.read(offset + operational + 0x400 + 0x10 * (port - 1));      // PORTSC
        if (status == ~0u) {
            return { };
        }
        if (port <= PortStates::kShown) {
            states.status[port - 1] = status;
        }
        states.connected |= (status & bit(0)) != 0 ? bit(port) : 0;
        states.awake |= (status & (bit(9) | bit(3))) == bit(9) ? bit(port) : 0;
    }
    return states;
}

/// The ports at which something is plugged in. All bits if the controller does not answer, as nobody knows then.
template <class Registers>
uint32_t connectedPorts(const Registers &registers, uint32_t offset)
{
    const PortStates states = PortStates::read(registers, offset);
    return states.answers ? states.connected : ~0u;
}

/// Did the devices lose their power while pin 42 was low? Only the pin's output is written for that, so a device that vanishes for a controller whose port is awake has no supply any more.
/// The other way round it is less sure: with the controllers halted, at the start, a port can keep the bit for a device that is gone, though with them running the same one vanishes 18 ms after a cut.
struct CutSeen {
    enum Verdict { nothingThere, allGone, stillThere, unknown };

    Verdict verdict;
    uint32_t before, still;         ///< The controller's ports with a device: before the cut, and at its end

    static CutSeen judge(const PortStates &before, const PortStates &end)
    {
        const uint32_t there = before.connected & before.awake;
        const bool known = before.answers && end.answers && before.connected == there && (end.awake & there) == there;
        const uint32_t still = end.connected & there;
        return { !known ? unknown : there == 0 ? nothingThere : still != 0 ? stillThere : allGone, before.connected, still };
    }
    static const char *describe(Verdict verdict)
    {
        return verdict == nothingThere ? "nothing was plugged in" : verdict == allGone ? "every device lost its power" :
               verdict == stillThere ? "A DEVICE STILL SEEMS TO BE THERE" : "whether the devices lost their power cannot be told";
    }
};

// MARK: - The state at the start

/// What the firmware, or Linux before a restart, left behind. Only read.
struct Leftover {
    enum Kind : uint32_t { xHCI = 1, GEM = 2 };     ///< As in the node's `dma-devices`

    bool answers;                                   ///< The registers look like that device's
    bool runs;                                      ///< It may write to memory
    uint32_t control, status;                       ///< USBCMD and USBSTS, or the GEM's network control and status

    template <class Registers>
    static Leftover read(const Registers &registers, uint32_t offset, uint32_t kind)
    {
        Leftover state = { };
        if (kind == xHCI) {
            const uint32_t first = registers.read(offset), operational = first & 0xff, version = first >> 16;
            if (operational >= 0x20 && operational <= 0x80 && operational % 4 == 0 && version >= 0x100 && version < 0x200) {
                state.answers = true;
                state.control = registers.read(offset + operational);
                state.status = registers.read(offset + operational + 4);
                state.runs = (state.control & bit(0)) != 0 || (state.status & bit(0)) == 0;     // run, or not yet halted
            }
        } else if (kind == GEM) {
            state.control = registers.read(offset);
            state.status = registers.read(offset + 8);
            state.answers = state.control != ~0u;
            state.runs = state.answers && (state.control & (bit(2) | bit(3))) != 0;             // receive, transmit
        }
        return state;
    }
};

/// UART0's input, GPIO 15. A serial line at rest is high, but after a reset the pad pulls it down: without a cable the console would see a break without end.
/// The one thing that we write to the console's pins, and only while the kernel has UART0 on that pin.
struct ConsoleInput {
    static constexpr Pin kPin = { 15 };
    static constexpr uint32_t kFunction = 0x1f, kUART0 = 4, kPullUp = 1 << 3, kPullDown = 1 << 2;

    uint32_t before, now;                           ///< The pad. The same if nothing was to do

    template <class Registers>
    static ConsoleInput pullUp(const Registers &registers)
    {
        const uint32_t pad = kPin.pad().offset, before = registers.read(pad);
        const uint32_t wanted = (before & ~kPullDown) | kPullUp;
        if (before == wanted || before == ~0u || (registers.read(kPin.control()) & kFunction) != kUART0) {
            return { before, before };
        }
        registers.write(pad, wanted);
        return { before, registers.read(pad) };
    }
};

/// What people read as the holder of a device's pins: the text `pins-name` of its node, or else the node's name. "console" is nobody else's.
inline const char *holderName(const void *text, size_t length, const char *node)
{
    const auto name = static_cast<const char *>(text);
    if (name == nullptr || length < 2 || name[length - 1] != 0) {
        return node;
    }
    for (size_t i = 0; i + 1 < length; i++) {
        if (name[i] < ' ' || name[i] > '~') {
            return node;
        }
    }
    static constexpr char console[] = "console";
    bool same = length == sizeof(console);
    for (size_t i = 0; same && i < length; i++) {
        same = name[i] == console[i];
    }
    return same ? node : name;
}

/// The PCIe bridge of the BCM2712, as far as the log goes.
struct BridgeState {
    uint32_t index;                                 ///< Whose configuration space is shown; RP1's is 0
    uint32_t command;                               ///< RP1's command register, if the index is 0
    uint32_t windows[3][4];                         ///< Windows 1 to 3: low, high, and the same of the remap
    // What goes down to devices never reaches memory, so kWindow has to lie outside of all this
    uint32_t outbound[4][5];                        ///< Bus address low, high; the CPU's base and limit in MiB, and the upper part of both
    uint32_t port[4];                               ///< The root port's ranges for devices: memory, prefetchable memory, and the upper halves of that one's base and limit
    uint32_t bars[3];                               ///< RP1's, if the index is 0: BAR 1 is where its registers are on the bus

    template <class Registers>
    static BridgeState read(const Registers &bridge)
    {
        BridgeState state;
        state.index = bridge.read(0x9000);
        state.command = state.index == 0 ? bridge.read(0x8004) : ~0u;
        for (uint32_t i = 0; i < 3; i++) {
            state.windows[i][0] = bridge.read(0x402c + 8 * i);
            state.windows[i][1] = bridge.read(0x4030 + 8 * i);
            state.windows[i][2] = bridge.read(0x40ac + 8 * i);
            state.windows[i][3] = bridge.read(0x40b0 + 8 * i);
            state.bars[i] = state.index == 0 ? bridge.read(0x8010 + 4 * i) : ~0u;
        }
        for (uint32_t i = 0; i < 4; i++) {
            const uint32_t at[5] = { 0x400c + 8 * i, 0x4010 + 8 * i, 0x4070 + 4 * i, 0x4080 + 8 * i, 0x4084 + 8 * i };
            for (unsigned k = 0; k < 5; k++) {
                state.outbound[i][k] = bridge.read(at[k]);
            }
        }
        for (uint32_t i = 0; i < 4; i++) {
            state.port[i] = bridge.read(0x20 + 4 * i);
        }
        return state;
    }
};

} // namespace RP1Chip

#endif /* RP1Chip_hpp */
