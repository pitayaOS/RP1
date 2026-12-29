//
//  RP1Serial.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  One of RP1's serial controllers for apps, through macOS's own serial ports: /dev/cu.Serial4 and /dev/tty.Serial4, with termios. It has its pins while somebody
//  has it open; RTS and CTS only while it is told to use them.
//
//  The bytes go in the interrupt. What they mean for those who sleep is said by the work loop's thread, or by whoever called.
//

#ifndef RP1Serial_hpp
#define RP1Serial_hpp

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include "AppleSerial.hpp"
#include "RP1Header.hpp"
#include "Serial.hpp"

class RP1Serial : public IOSerialDriverSync
{
    OSDeclareDefaultStructors(RP1Serial)

public:
    struct Wiring { uint32_t registers; const char *name, *number; uint32_t send, receive, cts, rts, function; };
    static constexpr uint32_t kConsole = 0x30000;
    static constexpr Wiring kPorts[] = { { kConsole, "Serial0", "0", 14, 15, 16, 17, 4 }, { 0x40000, "Serial4", "4", 12, 13, 14, 15, 2 } };
    static const Wiring *find(uint32_t registers);

    /// `nub`: RP1's, which has the controller's registers and its interrupt at these places.
    static OSSharedPtr<RP1Serial> withPort(const Wiring &wiring, IOService *nub, unsigned memory, int interrupt);
    /// Only a name that says why there is no port. It is not started.
    static OSSharedPtr<RP1Serial> heldBack(const Wiring &wiring, const char *why);

    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn acquirePort(bool sleep, void *refCon) override;
    IOReturn releasePort(void *refCon) override;
    IOReturn setState(UInt32 state, UInt32 mask, void *refCon) override;
    UInt32 getState(void *refCon) override;
    IOReturn watchState(UInt32 *state, UInt32 mask, void *refCon) override;
    UInt32 nextEvent(void *refCon) override;
    IOReturn executeEvent(UInt32 event, UInt32 data, void *refCon) override;
    IOReturn requestEvent(UInt32 event, UInt32 *data, void *refCon) override;
    IOReturn enqueueEvent(UInt32 event, UInt32 data, bool sleep, void *refCon) override;
    IOReturn dequeueEvent(UInt32 *event, UInt32 *data, bool sleep, void *refCon) override;
    IOReturn enqueueData(UInt8 *buffer, UInt32 size, UInt32 *count, bool sleep, void *refCon) override;
    IOReturn dequeueData(UInt8 *buffer, UInt32 size, UInt32 *count, UInt32 min, void *refCon) override;

private:
    using Port = Serial::Port<HeaderRegisters>;
    struct Time { uint64_t nanoseconds() const; };

    static bool filter(OSObject *owner, IOFilterInterruptEventSource *source);
    static void occurred(OSObject *owner, IOInterruptEventSource *source, int count);
    static void rang(OSObject *owner, IOTimerEventSource *timer);

    bool publish();
    IOReturn open();
    void close();
    IOReturn setFormat(const Serial::Format &format);
    IOReturn setFlow(uint32_t data, uint8_t on, uint8_t off);
    template <class Work> auto with(Work work);
    void update(bool look = false);
    void change(uint32_t state, uint32_t mask);
    IOReturn isUsable() const;
    IOReturn sleepForChange();
    bool mayLog();
    uint32_t mainPins() const { return 1u << _wiring->send | 1u << _wiring->receive; }

    const Wiring *_wiring;
    OSSharedPtr<IOService> _nub;
    unsigned _memoryIndex;
    int _interruptIndex;
    OSSharedPtr<RP1Header> _header;
    OSSharedPtr<IOMemoryMap> _map;
    OSSharedPtr<IOWorkLoop> _workLoop;
    OSSharedPtr<IOFilterInterruptEventSource> _source;
    OSSharedPtr<IOTimerEventSource> _timer;
    OSSharedPtr<IOSerialStreamSync> _stream;
    uint32_t _clock;

    IOSimpleLock *_short;                           ///< Of the port: its registers and its queues. Also at interrupt level
    Port *_port;

    IOLock *_lock;                                  ///< Of all below. The pins' lock and `_short` may be taken inside it
    uint32_t _state;                                ///< Also what they sleep on
    uint32_t _flow;                                 ///< As macOS said it
    uint32_t _flowPins;                             ///< Those of RTS and CTS that we have
    uint64_t _logged;
    bool _ending;
    bool _flushed;                                  ///< What had come was thrown away, and macOS has fetched nothing since, neither bytes nor a mark
    bool _broken;                                   ///< The port has failed, and there is none any more
};

#endif /* RP1Serial_hpp */
