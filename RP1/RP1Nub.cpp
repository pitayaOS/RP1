//
//  RP1Nub.cpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//

#include <IOKit/IODeviceTreeSupport.h>
#include "RP1Nub.hpp"

#define super IOService
OSDefineMetaClassAndStructors(RP1Nub, IOService)

OSSharedPtr<RP1Nub> RP1Nub::withEntry(IORegistryEntry *entry)
{
    OSSharedPtr<RP1Nub> nub(OSTypeAlloc(RP1Nub), OSNoRetain);
    if (!nub || !nub->init(entry, gIODTPlane)) {
        return nullptr;
    }
    return nub;
}

bool RP1Nub::compareName(OSString *name, OSString **matched) const
{
    return IODTCompareNubName(this, name, matched) || super::compareName(name, matched);
}

IOService *RP1Nub::matchLocation(IOService *)
{
    return this;
}
