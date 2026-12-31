#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""apple-classes.py [folder]: writes the declarations of AppleUSBHostController and AppleUSBXHCI, for the macOS of the kit in use (KDK=<folder>; without it 26.5):
macOS 26: AppleUSBXHCI.hpp; macOS 27: AppleUSBXHCI27.hpp, and AppleUSBRequestPool27.hpp with its pools of requests. Without a folder into RP1XHCI/.

Apple publishes no headers for them. The names, order and sizes come from the vtables and metaclasses in the KDK's kexts, so that our
class gets Apple's vtable with our overrides in it. Run it again for another macOS; check-kext.py compares each build with Apple's."""
import os, plistlib, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.environ.get("SHARED_TOOLS", f"{HERE}/../../../Shared"))
from apple_classes import EXTENSIONS, ours, size, slots

FAMILY = f"{EXTENSIONS}/IOUSBHostFamily.kext/Contents"
CONTROLLER = (f"{FAMILY}/MacOS/IOUSBHostFamily", "AppleUSBHostController")
XHCI = (f"{FAMILY}/PlugIns/AppleUSBXHCI.kext/Contents/MacOS/AppleUSBXHCI", "AppleUSBXHCI")
# macOS 27: each is the base class of the next; the last two are what our own pools are made of
POOLS = ((f"{EXTENSIONS}/AppleUSBCommon.kext/Contents/MacOS/AppleUSBCommon", "AppleUSBRequestPool"), (CONTROLLER[0], "AppleUSBHostRequestPool"),
         (XHCI[0], "AppleUSBXHCIRequestPool"), (XHCI[0], "AppleUSBXHCIIsochronousRequestPool"))


def macos():
    """Which macOS the kit is for: 26 or 27"""
    with open(f"{FAMILY}/Info.plist", "rb") as f:
        return int(plistlib.load(f)["DTPlatformVersion"].split(".")[0])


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
RETURNS27 = {
    "getDMASpecification": "IODMACommand::SegmentOptions", "getBufferSpecification": "IODMACommand::SegmentOptions",
    "getMapperSpecification": "IODMACommand::SegmentOptions", "alignedMapper": "bool", "getBufferOptions": "IOOptionBits",
    "deferBufferTeardown": "IOReturn", "createRequestPool": "AppleUSBRequestPool *",
    "initWithWorkLoop": "bool", "initWithWorkLoopAndController": "bool", "getCommand": "IOCommand *", "returnCommand": "void",
    "gatedGetCommand": "IOReturn", "gatedReturnCommand": "IOReturn", "allocateCommand": "IOCommand *", "allocateCopyBuffer": "IOBufferMemoryDescriptor *",
    "allocateDMACommand": "IODMACommand *", "getCopyBufferCapacity": "size_t", "getCopyBuffer": "IOBufferMemoryDescriptor *", "gatedStop": "IOReturn",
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


POOLS_PREAMBLE = """//
//  AppleUSBRequestPool27.hpp
//  RP1XHCI
//
//  Declarations of interfaces of Apple's. Our own text here is under the Apache License 2.0; CREDITS.md says where each declaration comes from.
//
//  The pools of requests of AppleUSBCommon, IOUSBHostFamily and AppleUSBXHCI in macOS 27.3.1 (26C91), for which Apple publishes no headers.
//  Made by Tools/XHCI/apple-classes.py from the KDK; do not edit. See AppleUSBXHCI27.hpp.
//

#ifndef AppleUSBRequestPool27_hpp
#define AppleUSBRequestPool27_hpp

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandPool.h>
#include <IOKit/IODMACommand.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#pragma clang diagnostic ignored "-Wsuggest-override"
#pragma clang diagnostic ignored "-Woverloaded-virtual"

class AppleUSBHostController; class AppleUSBXHCITD;

"""


def declare(name, pure=False):
    cls, rest = name.split("::", 1)
    method = re.match(r"~?\w+", rest)[0]
    rest = rest.replace(f"{cls}::", "").replace("(void)", "()")
    returns = RETURNS.get(method, "void")
    return f"    virtual {returns}{'' if returns.endswith('*') else ' '}{rest}{' = 0' if pure else ''};\n"


def preamble27():
    """PREAMBLE, with what is another in macOS 27: no pool of the controller's, but classes of which there are only names"""
    text = PREAMBLE[:PREAMBLE.index("/// Only called, never subclassed")]
    for old, new in (("//  AppleUSBXHCI.hpp\n", "//  AppleUSBXHCI27.hpp\n"), ("macOS 26.5 (25F71)", "macOS 27.3.1 (26C91)"), ("#ifndef AppleUSBXHCI_hpp\n#define AppleUSBXHCI_hpp", "#ifndef AppleUSBXHCI27_hpp\n#define AppleUSBXHCI27_hpp"),
                     ("class IOUSBHostPipe {", "class AppleUSBRequestPool; class IOUSBHostIOSource;\nclass IOUSBHostPipe {")):
        assert text.count(old) == 1
        text = text.replace(old, new)
    return text


def write_pools(path):
    text, parent, before = POOLS_PREAMBLE, "IOCommandPool", "sizeof(IOCommandPool)"
    last = slots(*POOLS[-1])
    for binary, cls in POOLS:
        abstract = any("pure" in name for name in slots(binary, cls))
        text += f"class {cls} : public {parent}\n{{\n    OSDeclare{'Abstract' if abstract else 'Default'}Structors({cls})\n\npublic:\n"
        for i, name in enumerate(slots(binary, cls)):
            if "pure" in name:
                if cls == POOLS[0][1]:  # those of the second are the same
                    text += declare(f"{cls}::{last[i].split('::', 1)[1]}", True)
            elif ours(name, cls):
                text += declare(name)
        whole = size(binary, cls)
        if cls != POOLS[-1][1]:
            text += f"protected:\n    UInt8 _apple{cls[8:]}[{whole:#x} - {before}];\n"
        text += f"}};\nstatic_assert(sizeof({cls}) == {whole:#x});\n\n"
        parent, before = cls, f"{whole:#x}"
    open(path, "w").write(text + "#pragma clang diagnostic pop\n\n#endif /* AppleUSBRequestPool27_hpp */\n")


def main(folder):
    new = macos() >= 27
    if new:
        RETURNS.update(RETURNS27)
    base, xhci = slots(*CONTROLLER), slots(*XHCI)
    first = next(i for i, n in enumerate(base) if ours(n, "AppleUSBHostController") and i > max(k for k, m in enumerate(base) if m.startswith("IOService::")))
    assert len(base) < len(xhci) and all("pure" not in n for n in xhci), "AppleUSBXHCI is not as expected"
    text = (preamble27() if new else PREAMBLE) + "class AppleUSBHostController : public IOService\n{\n    OSDeclareAbstractStructors(AppleUSBHostController)\npublic:\n"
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
    text += "\n#pragma clang diagnostic pop\n\n#endif /* AppleUSBXHCI" + "27" * new + "_hpp */\n"
    text = text.replace("public:\n    struct", "\npublic:\n    struct").replace("public:\n    enum", "\npublic:\n    enum")
    path = f"{folder}/AppleUSBXHCI{'27' * new}.hpp"
    open(path, "w").write(text)
    if new:
        write_pools(f"{folder}/AppleUSBRequestPool27.hpp")
    print(f"{path}: IOService {first} slots, AppleUSBHostController {len(base)}, AppleUSBXHCI {len(xhci)}")


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else f"{HERE}/../../RP1XHCI")
