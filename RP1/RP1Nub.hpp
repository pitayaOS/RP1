//
//  RP1Nub.hpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  One device of RP1. Its driver uses IOKit's own interfaces only: device memory, and the node's properties. This class is not part of
//  the interface; what tells a driver that it is on RP1's nub and not on a node outside of RP1's is the property `rp1-nub`.
//
//  It has no power management and no `iommu-parent`, and we never open it: Apple's USB controller driver counts on all three.
//

#ifndef RP1Nub_hpp
#define RP1Nub_hpp

#include <IOKit/IOService.h>
#include <libkern/c++/OSSharedPtr.h>

class RP1Nub : public IOService
{
    OSDeclareDefaultStructors(RP1Nub)

public:
    /// Takes the place of `entry` in the device tree, with its properties and its children.
    static OSSharedPtr<RP1Nub> withEntry(IORegistryEntry *entry);

    /// Matches `compatible` too. IOService's own looks at the name only.
    bool compareName(OSString *name, OSString **matched = nullptr) const override;
    IOService *matchLocation(IOService *client) override;
};

#endif /* RP1Nub_hpp */
