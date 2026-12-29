//
//  HeaderCalls.h
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  How apps reach the pins of the Raspberry Pi 5's header. The whole contract with the driver: plain C, no kernel headers, to be copied into the app's
//  project together with its version. The driver RP1Header has the same file. A number never gets another meaning, and new ones come at the end.
//
//  Find a service by its class, a bus also by its property HeaderName ("I2C1", "SPI0"). A service with the property HeldBack cannot be opened
//  (kIOReturnExclusiveAccess); the text says why. IOServiceOpen(service, mach_task_self(), 0, &connection), then IOConnectCallMethod() with the selectors
//  below. Not from an app in the App Sandbox: macOS's profile for those lists what they may open. A connection does not live on in a child after fork().
//
//  Pins belong to the process: whatever one connection has claimed, the others of the same process may use too. Each connection has its own claims, however
//  often it claimed; when no connection of the process has a claim on a pin any more, because of a release, a close or the end of the process, the pin is
//  again what it was before, unless the process said that it stays (kGPIOKeep). Looking is free for everybody; the right to take a pin is checked in the call.
//
//  Each service can end by itself, for example because its kext is replaced; do not take one for a sign of the others.
//
//  Calls may come from several threads at once. Closing a connection ends every call that is still running on it, with kIOReturnAborted.
//
//  Opening and closing a bus, kI2CSetUp and kSPISetUp do not wait for a transfer of another connection, running or in line. Only transfers wait for each other:
//  kI2CTransfer and kSPITransfer come back when their own is done, after those before it. So not on an app's main thread.
//
//  A call that ends with an error gives no other results: that is how Mach's calls work. So whatever a caller has to know about a failed
//  transfer is in the scalars of a call that itself succeeded: its outcome comes first, one of the kTransfer numbers.
//

#ifndef HeaderCalls_h
#define HeaderCalls_h

#include <stdint.h>

#define kHeaderGPIOService "RP1GPIO"
#define kHeaderPWMService "RP1PWM"
#define kHeaderI2CService "RP1I2C"
#define kHeaderSPIService "RP1SPIBus"           // matches every SPI bus, whatever its own class; take the one with the right HeaderName
// The serial ports. They have no selectors: macOS's own serial layer makes /dev/cu.Serial4 and /dev/tty.Serial4 of the one named "Serial4" (GPIO 12 sends, 13
// receives, with CRTSCTS 14 is CTS and 15 RTS), for termios and everything that uses it. While one is open its pins are its own: kGPIOLook shows them as kPinBus with
// its name. Opening it fails with EBUSY if somebody has one of its two pins, also if that is the same process through RP1GPIO, and for whoever may not take pins; CRTSCTS
// with EINVAL if somebody has 14 or 15. Without CRTSCTS, RTS and DTR can be set, and nothing happens on a pin; DTR never has one
#define kHeaderSerialService "RP1Serial"
#define kHeaderNameProperty "HeaderName"
#define kHeaderHeldBackProperty "HeldBack"

enum { kHeaderVersion = 1, kHeaderPins = 28 };

// Selector 0 of every service. Out: 2 scalars, kHeaderVersion of the driver and how many selectors this service knows
enum { kHeaderInterface = 0 };

// MARK: GPIO. "Pins" is always a mask, bit 0 for GPIO 0

enum {
    // Out: structure, kHeaderPins times HeaderPin. The levels and latches of all pins are of one moment
    kGPIOLook = 1,
    // In: pins. All or none; pins that the process has already are no obstacle. It changes nothing on the pins, and a free one may well be blind (HeaderPin):
    // kGPIOSetUp, as input and as output but not with kGPIOAsIs, kGPIOEdges with any edges and kPWMSet switch the pin's input on, so from then on its level can be read
    kGPIOClaim = 2,
    // In: pins that the process has claimed. This connection's claims only, and its edges on them are off; nothing happens to a pin that only another connection has claimed
    kGPIORelease = 3,
    // In: pins, direction, pull, levels (a mask: HeaderPin's `latch`, for inputs too; written before the pin drives). As often as wanted; edges stay as they
    // are. On a pin with PWM it ends the PWM. With kGPIOAsIs only the pull is set: function, direction, latch, a blind input and a running PWM stay as they
    // are, and `levels` has to be 0, else kIOReturnBadArgument
    kGPIOSetUp = 4,
    // Out: levels of all pins, claimed or not. 0 for a pin that is blind; only kGPIOLook tells that from a low one
    kGPIORead = 5,
    // In: pins, levels. All in one access, and it never waits for another call. On an input it changes only the latch
    kGPIOWrite = 6,
    // In: pins, edges, shortest pulse in nanoseconds, which has to be 0: a filter is refused with kIOReturnUnsupported. Its place is there because RP1 has one for
    // each pin, good for some 100 us at most, so no debouncing for buttons. Out: the shortest pulse that the chip now lets through, 0 without a filter.
    // kGPIOEdgesNone switches the edges off. Each connection gets the edges that it asked for itself. The chip always watches both edges, so both count for kEventTooMany.
    kGPIOEdges = 7,
    // In: time limit in nanoseconds (0: do not wait, UINT64_MAX: none). Out: number of events, and how many were lost since the last call because
    // nobody fetched them; structure, the events, oldest first. No events when the time is over or kGPIOStop was called. Other calls go on meanwhile.
    // One thread at a time for each connection, else kIOReturnBusy
    kGPIOWait = 8,
    // Ends the kGPIOWait that is running on this connection, or the next one if none is
    kGPIOStop = 9,
    // In: pins, 1 or 0. These claimed pins stay as they are, level or PWM, when the process lets go of them or ends, however it ends. Who claims such a pin
    // next gets it as it is, and it goes back to that afterwards. A PWM signal comes back only if its channel is free in that moment: 14 and 18 share one, 15
    // and 19 too. If the other pin has it, the pin becomes what it was without the signal, and the signal does not come back later
    kGPIOKeep = 10,
    // In: pins that the process has claimed. They go back at once to what they were before anybody took them since the driver started, and stay claimed. Their
    // edges are off, for all connections. For pins that somebody left as they are
    kGPIOPutBack = 11,
    // Signals whose times the driver keeps, for sensors that macOS would be too late for. In: kind (kTimed...), data pin and clock pin or 0 (one bit each, as
    // in all calls here), number of bits, the bits (bit 0 goes first).
    // Out: outcome (kTimed...), how many bits are done, the bits that were seen (bit 0 was first), and for how many nanoseconds at most interrupts were off on one processor. A call
    // never says a time, and no app can make that longer. The process has claimed both pins and set them up: the data pin as input, with the pull that it wants, the clock as an output
    // that is low; else kIOReturnBadArgument. That is also how they are after each call, whatever its outcome. The data pin is never driven high, only pulled low. No edges should be
    // asked for on these pins meanwhile. It takes up to 6 ms, and longer while others use pins, so not on an app's main thread; whoever else
    // wants a pin gets a turn between two bits.
    // Only there if kHeaderInterface says more than 12 selectors: ask it before you use this one
    kGPIOTimed = 12,
    kGPIOSelectors
};

enum {
    // 1-Wire's reset, without bits. Bit 0 of what was seen: somebody answered. 0 is certain: if the driver may have missed an answer, it says kTimedLate.
    // It also proves that the line rises within 6 us, which the bits after it need: so each talk begins with one, as the sensors want it, and the pull stays as it is afterwards
    kTimedReset = 1,
    // 1 to 64 bits of 1-Wire. To read, send ones, and take what was seen. Pauses between calls may be as long as one likes. A sensor needs its third wire: feeding it by the data line does not work
    kTimedOneWire = 2,
    // 1 to 32 pulses of a clock, high for a few microseconds; the bits have to be 0. After each one the data pin is looked at. For HX711: 25 to 27 pulses, when data is low. The first bit is the highest.
    // The driver ends a word that takes longer than 2 ms as kTimedLate, but it does not know when data went low: the sheet wants the whole word before the next value is ready, 12.5 ms after
    // that at 80 values a second. An app that comes later than 5 ms after it waits for the next one.
    // Whether a word is whole shows the time: it is if no more than 12 ms lie between when data was last seen high and the return of the call
    kTimedClocked = 3
};
enum {
    kTimedDone = 0,
    kTimedLate = 1,             // macOS or the chip was too slow for the sensor. It ends there, and nothing of that bit is in what was seen. 1-Wire: begin anew with a reset. HX711: the value is lost, and
                                // how many pulses it has counted is not known: one more than the bits that are done, or it was switched off. Hold the clock high for 100 us, then low, and it begins anew
    kTimedStuck = 2             // 1-Wire: the line is low when nobody should pull it, or needs more than about 4 us to rise. A short, no pull-up, or a weak one with a long cable
};

enum { kGPIOInput = 0, kGPIOOutput = 1, kGPIOAsIs = 2 };
enum { kGPIOPullNone = 0, kGPIOPullDown = 1, kGPIOPullUp = 2, kGPIOPullAsIs = 3 };
enum { kGPIOEdgesNone = 0, kGPIOEdgesRising = 1, kGPIOEdgesFalling = 2, kGPIOEdgesBoth = 3 };

enum { kPinFree = 0, kPinApp, kPinBus, kPinDriver, kPinConsole, kPinLeft };     // who has it; kPinLeft: free, and as `process` left it

typedef struct {
    uint8_t function;           // the chip's own number: 0 to 8, 5 is GPIO, 31 is none
    uint8_t output;             // 1: the pin drives
    uint8_t level;
    uint8_t pull;               // kGPIOPull...
    uint8_t holder;             // kPin...
    uint8_t keep;               // 1: stays as it is afterwards
    uint8_t blind;              // 1: the pin's input is switched off, so nobody can read it: level is 0 and means nothing
    uint8_t latch;              // GPIO's output register: what the pin drives as a GPIO output, or would drive if it were made one. `level` is what is on the wire
    int32_t process;            // for kPinApp and kPinLeft, else 0. A process that left a pin may be gone, and its number somebody else's by now
    char name[16];              // of the process or bus, or what people call the device ("NVRAM flash", "console"); ends with a zero
} HeaderPin;

typedef struct {
    uint64_t time;              // mach_absolute_time(), first thing in the interrupt. Events with the same time were found together: their order is not known
    uint8_t pin;
    uint8_t level;              // after the edge
    uint8_t flags;              // kEvent...
    uint8_t reserved[5];
} HeaderEvent;

enum {
    kEventMerged = 1,           // both edges came before anybody looked, or more. Whoever watches the pin gets it, whatever the level: the edge that it asked for may be in there
    kEventTooMany = 2,          // the pin's edges are off from here until the second is over; what comes meanwhile is not counted as lost. This too gets whoever watches the pin,
                                // and whoever begins to watch it before the second is over
    kEventAfterLoss = 4,        // edges were lost just before this event, on this pin or another, as the queue was full: no time across this place is right
    kEventFound = 8,            // no edge was seen: the pin was found at this level. time is when that was, and the edge came at some time before. It also comes when kGPIOEdges
                                // asks for another kind than before, if the level is not the one of this connection's last event any more. After kGPIOEdgesNone it begins anew,
                                // without this event
};
// For each pin 2,000 edges at once are always fine, and 10,000 a second for as long as it lasts; for all pins together 4,000 and 20,000. Beyond that the busiest pin gets kEventTooMany.
// Two edges less than some microseconds apart can look like none, if both come in the moment in which the driver takes the ones before them.
// A full queue keeps what it has, and new events are lost until kGPIOWait has fetched some. Then, and when a pin's edges go on after kEventTooMany, the driver looks at each
// pin that may have missed something: if its level is not the one that this connection knows, from the last event that it got or else from kGPIOEdges, and the connection has asked
// for the edge that leads there, there is one event with kEventFound. So with kGPIOEdgesBoth the last event always tells the level in the end
enum { kGPIOEventsAtOnce = 256, kGPIOEventsKept = 4096 };       // the most that one kGPIOWait gives, and that wait for one

// MARK: PWM

enum {
    // In: structure, 1 to 4 times PWMSignal. All start together; a running one changes at the end of its cycle, and the same values again change nothing.
    // If both cycle and pulse change, there can be one cycle between that has one new value and one old, and then it has the shorter of the two pulses.
    // `inverted` changes at once, in the middle of a cycle
    // Only for pins that the process has claimed with kGPIOClaim, else kIOReturnNotOpen: a signal takes no pin by itself. It belongs to that claim and not to this
    // connection: it runs until kPWMStop, kGPIOSetUp, or the end of the claim, and ends as with kPWMStop if RP1PWM ends. kGPIOSetUp needs no RP1PWM for that. It
    // runs before the pin is switched to it. 14 and 18 have the same signal, so only one of them can have PWM; 15 and 19 likewise: both in one call is
    // kIOReturnBadArgument, and kIOReturnExclusiveAccess if the other one has it already. If one of the signals is refused, none is changed
    kPWMSet = 1,
    // In: pins. They go back to what kGPIOSetUp made of them, or to what they were when they were claimed
    kPWMStop = 2,
    kPWMSelectors
};

typedef struct {
    uint64_t cycle;             // nanoseconds, kPWMShortest to kPWMLongest; made in steps of the chip's clock, some 20 ns
    uint64_t pulse;             // nanoseconds, 0 to cycle; both ends are a steady level
    uint8_t pin;                // 12, 13, 14, 15, 18 or 19
    uint8_t inverted;
    uint8_t reserved[6];        // 0
} PWMSignal;
#define kPWMShortest 1000ull
#define kPWMLongest 80000000000ull

// MARK: transfers on I2C and SPI

enum {
    kTransferDone = 0,
    kTransferNoDevice,          // I2C: no answer to the address
    kTransferNoAnswer,          // I2C: a byte was refused
    kTransferTimeout,
    kTransferBusStuck,          // I2C: a device holds the line, and clock pulses did not free it
    kTransferDisturbed,         // I2C: somebody else drove the line in the middle, or noise
};

// MARK: I2C. The bus has its pins while a connection is open. The opening is refused with kIOReturnExclusiveAccess if one of them is claimed, also by this process

enum {
    // In: speed in Hz (up to 1,000,000), time limit in milliseconds on top of what the bytes need (0: the driver's own, 25; up to 1000). Out: the real speed,
    // never more than asked for. For this connection only; without it 100 kHz. As often as wanted; if it is refused, all stays as it was
    kI2CSetUp = 1,
    // In: address (7 bits), number of messages; structure, that many I2CMessage and then the bytes of all writes. Out: outcome, the message it
    // ended in, bytes done in that message; structure, the bytes of all reads at their places, 0 where nothing was read
    kI2CTransfer = 2,
    kI2CSelectors
};

typedef struct {
    uint16_t length;            // 0 only for a single write: the address alone. kIOReturnUnsupported if the controller cannot do it
    uint16_t flags;             // kI2C...
} I2CMessage;

enum {
    kI2CRead = 1,
    kI2CLengthFromDevice = 2,   // the last message only, a read: the first byte says how many follow. length is the most that is wanted, with that byte;
                                // if the device has more, the rest is not read, and the first byte tells
};
enum { kI2CMessages = 42, kI2CBytes = 8192 };   // the most in one transfer, bytes of all messages together

// MARK: SPI. The bus has the pins that its connections need, from kSPISetUp on, while they are open. If one of them is claimed, also by this process, kSPISetUp is refused
// with kIOReturnExclusiveAccess

enum {
    // In: chip select (0 to 1 on SPI0, 0 to 2 on SPI1, or kSPINoChipSelect), mode (0 to 3), speed in Hz, flags. Out: the real speed, never more than asked
    // for. For this connection only; first of all. As often as wanted; if it is refused, all stays as it was, the pins too. The clock rests as the mode wants it
    // from here on if no other connection has the bus set up and nothing runs; otherwise from the next transfer on, before its chip select.
    // The slowest speed is 3051 Hz: slower is refused with kIOReturnUnsupported, and 0 with kIOReturnBadArgument. The fastest is
    // 50 MHz: more than that gives 50 MHz
    kSPISetUp = 1,
    // In: number of parts; structure, that many SPIPart and then the bytes of all parts that write. Out: outcome, bytes done, how often the send
    // queue ran empty in the middle, so that the clock stood still; structure, the bytes of all parts that read. A transfer that would take more than
    // kSPILongest at these speeds and pauses is refused with kIOReturnBadArgument, as nobody else can use the bus meanwhile
    kSPITransfer = 2,
    kSPISelectors
};

enum { kSPINoChipSelect = 255 };
enum { kSPIOnlyWrites = 1, kSPISelectHigh = 2, kSPINoClock = 4 };       // the data-in pin is not needed; the chip select is active high; nor is the clock's pin

typedef struct {
    uint32_t length;
    uint32_t speed;             // Hz, 0: the connection's. The same limits as in kSPISetUp, but slower is kIOReturnBadArgument here
    uint32_t pause;             // microseconds, after this part
    uint32_t flags;             // kSPI...; with neither read nor write, zeros are sent
} SPIPart;

enum { kSPIRead = 1, kSPIWrite = 2, kSPIDeselectAfter = 4 };    // chip select up for a moment before the next part
enum { kSPIParts = 128, kSPIBytes = 65536, kSPILongest = 10 };  // the most in one transfer: parts, bytes one way, seconds

// Errors: kIOReturnExclusiveAccess   somebody else has a pin, or the bus is held back
//         kIOReturnNotPrivileged     not logged in at the Pi's screen, and not root
//         kIOReturnNotOpen           a pin that this process has not claimed; a connection that is not set up
//         kIOReturnBadArgument       wrong counts, sizes or numbers, one beyond a limit that is written here, or a pin that is not on the header
//         kIOReturnBusy              two threads in kGPIOWait on one connection
//         kIOReturnNoResources       more than 32 connections of one process to RP1GPIO, or too many in all
//         kIOReturnUnsupported       no such selector, another type than 0 at open, or something that this chip cannot do
//         kIOReturnAborted           closed meanwhile, the thread was ended, or the driver ended in the middle. A part of a transfer may be on the bus already
//         kIOReturnNotReady, or an error of Mach's (MACH_SEND_INVALID_DEST)    the driver had ended before the call began: nothing was done, nothing was sent. Close,
//                                    and open it anew if it comes back

#ifdef __cplusplus
#define HEADER_CHECK static_assert
#else
#define HEADER_CHECK _Static_assert
#endif
HEADER_CHECK(sizeof(HeaderPin) == 28 && sizeof(HeaderEvent) == 16 && sizeof(PWMSignal) == 24 && sizeof(I2CMessage) == 4 && sizeof(SPIPart) == 16, "sizes are part of the contract");
HEADER_CHECK(kGPIOEventsAtOnce * sizeof(HeaderEvent) <= 4096, "events fit into a message");
#undef HEADER_CHECK

#endif /* HeaderCalls_h */
