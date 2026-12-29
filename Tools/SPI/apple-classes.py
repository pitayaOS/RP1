#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""apple-classes.py <out.hpp>: writes RP1SPI/AppleARMSPI.hpp, the declarations of AppleARMSPIController and AppleARMSPIDevice.

Apple publishes no headers for them. The names, order and sizes come from the vtables and metaclasses of AppleARMPlatform in the KDK, so
that our class gets Apple's vtable with our overrides in it. Run it again for another macOS, and then check the command's fields by hand:
they are in no table. check-kext.py compares each build with Apple's. Needs ../Shared, which has what several drivers' tools share."""
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.environ.get("SHARED_TOOLS", f"{HERE}/../../../Shared"))
from apple_classes import EXTENSIONS, named, ours, size, slots

PLATFORM = f"{EXTENSIONS}/AppleARMPlatform.kext/Contents/MacOS/AppleARMPlatform"
SPIMC = (f"{EXTENSIONS}/AppleSPIMC.kext/Contents/MacOS/AppleSPIMC", "AppleSPIMCController")     # Apple's subclass names the pure virtuals
COMMAND_SIZE = 0xc0

# The return types are not in the binaries: IOService's from the public header, the others from what Apple's code returns.
RETURNS = {
    "init": "bool", "free": "void", "start": "bool", "getWorkLoop": "IOWorkLoop *", "callPlatformFunction": "IOReturn",
    "setSPIControllerActive": "void", "validSPIConfig": "bool", "setSPIConfig": "void", "setSPIPollCtl": "void",
    "executeSPICommand": "IOReturn", "updateSPIConfig": "void", "enqueueSPICommandGated": "IOReturn", "completeSPICommand": "void",
    "newSPICommand": "AppleARMSPICommand *", "newDeviceWithRegistryEntry": "AppleARMSPIDevice *", "publishBelow": "void",
    "sleepActionGated": "IOReturn", "arbitrate": "AppleARMSPICommand *", "compareNubName": "bool",
    "compareName": "bool", "matchLocation": "IOService *", "initWithRegistryEntry": "bool", "getSPIConfig": "IOReturn", "transferData": "IOReturn",
}
DEVICE_RETURNS = {"setSPIConfig": "IOReturn"}
PREAMBLE = """//
//  AppleARMSPI.hpp
//  RP1SPI
//
//  Declarations of interfaces of Apple's. Our own text here is under the Apache License 2.0; CREDITS.md says where each declaration comes from.
//
//  The SPI classes of AppleARMPlatform in macOS 26.5 (25F71), for which Apple publishes no headers. Made by Tools/SPI/apple-classes.py from
//  the KDK; do not edit. The order of the methods is the order in Apple's vtables.
//

#ifndef AppleARMSPI_hpp
#define AppleARMSPI_hpp

#include <stddef.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#pragma clang diagnostic ignored "-Wsuggest-override"
#pragma clang diagnostic ignored "-Woverloaded-virtual"

class AppleARMSPIDevice;
struct AppleARMSPIConfig;                       // 32 bytes, the device's `reg`: SPI::Config
struct AppleARMSPIPollCtl;
/// For a caller who does not want to wait.
struct AppleARMSPICompletion {
    void *target;
    void (*action)(void *target, void *parameter, IOReturn status, UInt64 sendLength, UInt64 receiveLength);
    void *parameter;
};

/// One transfer, an IOCommand. Both directions start at byte 0 and run at the same time. Data is behind a descriptor or a pointer.
/// The offsets were read in the code of Apple's controllers; no table in the KDK confirms them.
class AppleARMSPICommand
{
public:
    UInt8 _command[40];
    IOService *device;                          ///< The AppleARMSPIDevice it is for
    void *_dmaCommands[2];
    IOMemoryDescriptor *sendDescriptor, *receiveDescriptor;
    const UInt8 *sendBytes;
    UInt8 *receiveBytes;
    UInt64 sendLength, receiveLength;
    UInt64 sendOffset, receiveOffset;           ///< In the descriptors
    UInt64 options;                             ///< kKeepSelected
    IOReturn status;
    void *completionTarget;                     ///< nullptr: the caller waits. Else completeSPICommand() calls it
    void *_completion[2];
    UInt64 _reserved[3];

    enum : UInt64 { kKeepSelected = 1 };
};
static_assert(offsetof(AppleARMSPICommand, device) == 40);
static_assert(offsetof(AppleARMSPICommand, sendDescriptor) == 64);
static_assert(offsetof(AppleARMSPICommand, sendLength) == 96);
static_assert(offsetof(AppleARMSPICommand, status) == 136);
static_assert(offsetof(AppleARMSPICommand, completionTarget) == 144);
static_assert(sizeof(AppleARMSPICommand) == 0xc0);

"""


def declare(name, returns, pure=False):
    rest = name.split("::", 1)[1].replace("(void)", "()")
    kind = returns[re.match(r"\w+", rest)[0]]
    return f"    virtual {kind}{'' if kind.endswith('*') else ' '}{rest}{' = 0' if pure else ''};\n"


def controller_slots():
    """The controller's vtable, with the names of Apple's subclass where it is pure: [(name, pure)]"""
    return named("AppleARMSPIController", slots(PLATFORM, "AppleARMSPIController"), slots(*SPIMC))


def declaration(cls, names, returns, structors):
    total = size(PLATFORM, cls)
    text = f"class {cls} : public IOService\n{{\n    {structors}({cls})\n\npublic:\n"
    text += "".join(declare(name, returns, pure) for name, pure in names if ours(name, cls))
    return text + f"\nprotected:\n    UInt8 _apple[{total:#x} - sizeof(IOService)];\n}};\nstatic_assert(sizeof({cls}) == {total:#x});\n\n"


def main(path):
    assert size(PLATFORM, "AppleARMSPICommand") == COMMAND_SIZE, "AppleARMSPICommand has another size: look at its fields again"
    controller = controller_slots()
    device = [(n, False) for n in slots(PLATFORM, "AppleARMSPIDevice")]
    text = PREAMBLE + declaration("AppleARMSPIController", controller, RETURNS, "OSDeclareAbstractStructors")
    text += "/// What AppleARMSPIController publishes for each child of our node.\n"
    text += declaration("AppleARMSPIDevice", device, RETURNS | DEVICE_RETURNS, "OSDeclareDefaultStructors")
    text += "#pragma clang diagnostic pop\n\n#endif /* AppleARMSPI_hpp */\n"
    open(path, "w").write(text)
    print(f"{path}: AppleARMSPIController {len(controller)} slots, AppleARMSPIDevice {len(device)}")


if __name__ == "__main__":
    main(sys.argv[1])
