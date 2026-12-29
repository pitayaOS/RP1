#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""check-kext.py <binary> [stamp]: the last build phase of RP1Header. Fails if

- the kext has instructions that the Pi cannot run; or
- Apple's header (Apple/IOSerialFamily) does not fit the IOSerialDriverSync of macOS 26.5: the size of an instance, and each slot of the vtable but for the methods that RP1Serial overrides. The pure
  ones have no name in Apple's vtable, and Apple has no subclass of it. But Apple's stream passes every call on to the method of the same name, so its code tells which
  slot that is. Needs the KDK of macOS 26.5; without it, a warning.

Both are done by ../Shared/apple_classes.py, in $SHARED_TOOLS. Without it nothing is checked: a warning."""
import os
import re
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
SHARED = os.environ.get("SHARED_TOOLS", f"{HERE}/../../../Shared")
CLASS, BASE, STREAM = "RP1Serial", "IOSerialDriverSync", "IOSerialStreamSync"


def called(family, first, count):
    """{slot: the method that Apple's stream calls there}, for the slots of the driver's own methods"""
    with open(family, "rb") as f:
        data = f.read()
    parts = [struct.unpack_from(">5I", data, 8 + 20 * i) for i in range(struct.unpack_from(">I", data, 4)[0])]     # objdump heeds no architecture: give it the arm64e part
    at, length = next((o, z) for cpu, _, o, z, _ in parts if cpu == 0x100000C)
    with tempfile.NamedTemporaryFile() as thin:
        thin.write(data[at:at + length])
        thin.flush()
        code = subprocess.run(["xcrun", "objdump", "-d", "--no-show-raw-insn", thin.name], capture_output=True, text=True, check=True).stdout
    code = subprocess.run(["c++filt"], input=code, capture_output=True, text=True, check=True).stdout
    found = {}
    for name, arguments, body in re.findall(rf"^[0-9a-f]+ <{STREAM}::(\w+)\((.*?)\)>:\n(.*?)\n\n", code, re.M | re.S):
        used = {int(n, 16) // 8 for n in re.findall(r"mov\s+x17, #(0x[0-9a-f]+)", body)} & set(range(first, first + count))
        if used:
            assert len(used) == 1 and not used & set(found), f"{name} calls {used}"
            found[used.pop()] = f"{BASE}::{name}({arguments}{', ' if arguments else ''}void*)"
    return found


def check(binary):
    sys.path.insert(0, SHARED)
    import apple_classes
    family = f"{apple_classes.EXTENSIONS}/IOSerialFamily.kext/Contents/MacOS/IOSerialFamily"

    def slots():
        table = apple_classes.slots(family, BASE)
        pure = [i for i, name in enumerate(table) if "pure" in name]
        names = called(family, pure[0], len(pure))
        return [names.get(i, name) for i, name in enumerate(table)]

    def size():
        real = apple_classes.size(family, BASE)
        return [] if real == 0x88 else [f"an {BASE} has {real:#x} bytes, and not those of an IOService, as the header says"]

    apple_classes.check(binary, CLASS, slots, size)


if __name__ == "__main__":
    if os.path.isfile(f"{SHARED}/apple_classes.py"):
        check(sys.argv[1])
    else:
        print(f"warning: no {SHARED}/apple_classes.py: the kext was not checked")
    if len(sys.argv) > 2:
        open(sys.argv[2], "w").close()
