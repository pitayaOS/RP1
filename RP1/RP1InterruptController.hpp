//
//  RP1InterruptController.hpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  RP1's interrupts, for the drivers of its devices: they register, enable and disable them on their nub like any other. A node's
//  `interrupts` are <line type>: RP1's line, and 0 for an edge or 1 for a level.
//
//  Behind it, line n is interrupt n of RP1's own node, at the GIC. A line is taken there and opened in RP1 only when a driver registers
//  it, so another driver can keep its own. Masking is the GIC's: the line stays on in RP1, or an edge would be lost. What is ours is
//  the acknowledge of a level (RP1Chip::LineState).
//

#ifndef RP1InterruptController_hpp
#define RP1InterruptController_hpp

#include <IOKit/IOInterruptController.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSSharedPtr.h>
#include "DeviceRegisters.hpp"

class RP1InterruptController : public IOInterruptController
{
    OSDeclareDefaultStructors(RP1InterruptController)

public:
    static constexpr size_t kMaxMasters = 8;

    /// `node` is RP1's, with the GIC's interrupts. `link` must live as long as this. `lock` guards its slow calls.
    static OSSharedPtr<RP1InterruptController> withLink(IOService *node, const DeviceLink *link, IOLock *lock, uint32_t tableOffset);

    /// What can write to memory, once it is known whose it is. Before the first registration.
    void setMasters(const RP1Chip::Master *masters, size_t count);
    /// The kernel has no console on UART0: its line may be registered like the others. Before the first registration.
    void setUART0Free();
    /// Under the name that the device tree's nodes have for it. They can be matched from then on.
    bool publish();

    void free() override;

    IOReturn registerInterrupt(IOService *nub, int source, void *target, IOInterruptHandler handler, void *refCon) override;
    IOReturn unregisterInterrupt(IOService *nub, int source) override;
    IOReturn getInterruptType(IOService *nub, int source, int *type) override;
    IOReturn enableInterrupt(IOService *nub, int source) override;
    IOReturn disableInterrupt(IOService *nub, int source) override;
    IOReturn causeInterrupt(IOService *nub, int source) override;

private:
    struct Line {
        IOService *nub;                 ///< None: nobody has it
        int source;
        void *target;
        IOInterruptHandler handler;
        void *refCon;
        RP1Chip::LineState state;
    };

    bool decode(IOService *nub, int source, uint32_t &line, bool &level) const;
    bool owns(IOService *nub, int source, uint32_t &line);
    static void taken(OSObject *target, void *refCon, IOService *node, int line);
    static bool serializeCounts(void *target, void *, OSSerialize *serializer);

    IOService *_node;
    const DeviceLink *_link;
    IOLock *_lock;                      ///< The link's, and who has which line
    IOSimpleLock *_stateLock;           ///< The lines' states, at interrupt level
    uint32_t _tableOffset;
    RP1Chip::Master _masters[kMaxMasters];
    size_t _masterCount;
    bool _uart0Free;
    bool _messages;                     ///< The way is open
    Line _lines[RP1Chip::kLines];
    uint64_t _counts[RP1Chip::kLines];  ///< How often each came since the start, with the states' lock: the property Interrupts
};

#endif /* RP1InterruptController_hpp */
