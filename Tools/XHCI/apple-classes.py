#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""apple-classes.py <out.hpp>: writes RP1XHCI/AppleUSBXHCI.hpp, the declarations of AppleUSBHostController and AppleUSBXHCI.

Apple publishes no headers for them. The names, order and sizes come from the vtables and metaclasses in the KDK's kexts, so that our
class gets Apple's vtable with our overrides in it. Run it again for another macOS; check-kext.py compares each build with Apple's."""
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.environ.get("SHARED_TOOLS", f"{HERE}/../../../Shared"))
from apple_classes import EXTENSIONS, ours, size, slots

FAMILY = f"{EXTENSIONS}/IOUSBHostFamily.kext/Contents"
CONTROLLER = (f"{FAMILY}/MacOS/IOUSBHostFamily", "AppleUSBHostController")
XHCI = (f"{FAMILY}/PlugIns/AppleUSBXHCI.kext/Contents/MacOS/AppleUSBXHCI", "AppleUSBXHCI")

# What IOService declares and Apple overrides, with the return types of the public header; and what we override or call ourselves.
RETURNS = {
    "init": "bool", "setProperties": "IOReturn", "didTerminate": "bool", "systemWillShutdown": "void", "registerService": "void",
    "start": "bool", "stop": "void", "open": "bool", "close": "void", "handleOpen": "bool", "handleClose": "void",
    "handleIsOpen": "bool", "terminate": "bool", "matchPropertyTable": "bool", "attach": "bool", "getWorkLoop": "IOWorkLoop *",
    "message": "IOReturn", "PMstop": "void", "setPowerState": "IOReturn", "maxCapabilityForDomainState": "unsigned long",
    "initialPowerStateForDomainState": "unsigned long", "powerStateWillChangeTo": "IOReturn", "powerStateDidChangeTo": "IOReturn",
    "free": "void",
    "copyMapper": "IOMapper *", "getDMACommand": "IODMACommand *", "returnDMACommand": "void", "reset": "IOReturn",
    "stringFromHardwareException": "const char *", "createDevice": "IOUSBHostDevice *",
    "regRead16": "UInt16", "regRead32": "UInt32", "regRead64": "UInt64", "regWrite32": "void", "regWrite64": "void",
}
PREAMBLE = """//
//  AppleUSBXHCI.hpp
//  RP1XHCI
//
//  Declarations of interfaces of Apple's. Our own text here is under the Apache License 2.0; CREDITS.md says where each declaration comes from.
//
//  The classes of IOUSBHostFamily and AppleUSBXHCI in macOS 26.5 (25F71), for which Apple publishes no headers. Made by
//  Tools/XHCI/apple-classes.py from the KDK; do not edit. The order of the methods is the order in Apple's vtables. Return types are not
//  in the binaries: a method whose type we do not need says `void`, so do not call it before you have looked and added its type to
//  the script.
//

#ifndef AppleUSBXHCI_hpp
#define AppleUSBXHCI_hpp

#include <IOKit/IODMACommand.h>
#include <IOKit/IOMapper.h>
#include <IOKit/IOService.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#pragma clang diagnostic ignored "-Wsuggest-override"
#pragma clang diagnostic ignored "-Woverloaded-virtual"

class AppleUSBHostPort; class AppleUSBHostRequest; class IOUSBHostDevice; class IOUSBHostInterface; class IOUSBHostStream;
class IOFilterInterruptEventSource; class IOInterruptEventSource; class IOBufferMemoryDescriptor;
class AppleUSBXHCIDevice; class AppleUSBXHCIEndpoint; class AppleUSBXHCIInterrupter; class AppleUSBXHCITransferRing;
class IOUSBHostPipe { public: struct StandardUSBDescriptors; };
enum tInternalUSBHostConnectionSpeed : int; enum tRegisterHubFlags : int; enum tUSBLinkState : int; enum tUSBLPMExitLatency : int;
enum tAppleUSBHostControllerFilterRequest : int;
namespace StandardUSB { struct EndpointDescriptor; struct ConfigurationDescriptor; struct HubDescriptor; struct SuperSpeedHubDescriptor; }
namespace StandardUSBXHCI { struct StandardUSBXHCITRB; struct StandardUSBXHCIProtocolCapability; enum tXHCITestMode : int; }

/// Only called, never subclassed, so its virtual methods are missing here.
class AppleUSBHostDMACommandPool : public OSObject
{
public:
    static AppleUSBHostDMACommandPool *withSpecification(IOWorkLoop *workLoop, IODMACommand::SegmentFunction segmentFunction,
                                                         unsigned int options, unsigned char addressBits,
                                                         unsigned long long maxSegmentSize, IODMACommand::MappingOptions mappingOptions,
                                                         unsigned long long maxTransferSize, unsigned int alignment,
                                                         unsigned int minimumAlignment, IOMapper *mapper);
    IODMACommand *getCommand(unsigned int alignment, unsigned int length);
    void returnCommand(IODMACommand *command);
};

"""


def declare(name, pure=False):
    cls, rest = name.split("::", 1)
    method = re.match(r"~?\w+", rest)[0]
    rest = rest.replace(f"{cls}::", "").replace("(void)", "()")
    returns = RETURNS.get(method, "void")
    return f"    virtual {returns}{'' if returns.endswith('*') else ' '}{rest}{' = 0' if pure else ''};\n"


def main(path):
    base, xhci = slots(*CONTROLLER), slots(*XHCI)
    first = next(i for i, n in enumerate(base) if ours(n, "AppleUSBHostController") and i > max(k for k, m in enumerate(base) if m.startswith("IOService::")))
    assert len(base) < len(xhci) and all("pure" not in n for n in xhci), "AppleUSBXHCI is not as expected"
    text = PREAMBLE + "class AppleUSBHostController : public IOService\n{\n    OSDeclareAbstractStructors(AppleUSBHostController)\npublic:\n"
    text += "    struct CreatePipeArgs; struct tControllerDidTerminateArguments;\n"
    for i, name in enumerate(base):
        if "pure" in name:
            text += declare(xhci[i].replace("AppleUSBXHCI::", "AppleUSBHostController::", 1), True)
        elif ours(name, "AppleUSBHostController"):
            text += declare(name)
    text += f"protected:\n    UInt8 _apple1[{size(*CONTROLLER):#x} - sizeof(IOService)];\n}};\n"
    text += f"static_assert(sizeof(AppleUSBHostController) == {size(*CONTROLLER):#x});\n\n"
    text += "class AppleUSBXHCI : public AppleUSBHostController\n{\n    OSDeclareAbstractStructors(AppleUSBXHCI)\npublic:\n"
    text += "    enum tCapability : int; struct XHCIPeriodicBandwidthUsage;\n"
    for name in xhci:
        if ours(name, "AppleUSBXHCI"):
            text += declare(name)
    text += f"protected:\n    UInt8 _apple2[{size(*XHCI):#x} - {size(*CONTROLLER):#x}];\n}};\nstatic_assert(sizeof(AppleUSBXHCI) == {size(*XHCI):#x});\n"
    text += "\n#pragma clang diagnostic pop\n\n#endif /* AppleUSBXHCI_hpp */\n"
    text = text.replace("public:\n    struct", "\npublic:\n    struct").replace("public:\n    enum", "\npublic:\n    enum")
    open(path, "w").write(text)
    print(f"{path}: IOService {first} slots, AppleUSBHostController {len(base)}, AppleUSBXHCI {len(xhci)}")


if __name__ == "__main__":
    main(sys.argv[1])
