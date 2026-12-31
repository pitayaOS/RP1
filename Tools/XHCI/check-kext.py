#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""check-kext.py <binary> [stamp]: a build phase. Fails if

- the kext has instructions that the Pi cannot run; or
- our controller's vtable is not AppleUSBXHCI's but for the methods we override, and in the program for macOS 27 those of our pools of requests in the same way; or
- the kit is of another macOS than the program (RP1_MACOS, a setting of the target).
  Needs Apple's debug kit: of macOS 26.5, or the one that KDK names; without it, a warning.

Both checks are in ../Shared/apple_classes.py ($SHARED_TOOLS). Without it nothing is checked, and the build warns."""
import importlib.util, os, sys

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
shared = os.environ.get("SHARED_TOOLS", f"{HERE}/../../../Shared")
if os.path.isfile(f"{shared}/apple_classes.py"):
    sys.path.insert(0, shared)
    import apple_classes
    spec = importlib.util.spec_from_file_location("classes", f"{HERE}/apple-classes.py")
    classes = importlib.util.module_from_spec(spec); spec.loader.exec_module(classes)

    def rest():
        """What check() cannot know of: a list of what is wrong"""
        with open(sys.argv[1], "rb") as f:
            bad, kit, ours = [], classes.macos(), b"__ZTV14RP1RequestPool" in f.read()
        wanted = int(os.environ.get("RP1_MACOS") or (27 if ours else 26))
        if kit != wanted or (kit >= 27) != ours:
            return [f"the kit is of macOS {kit}, this program is for macOS {wanted}" + ("" if (wanted >= 27) == ours else ", and has the other one's code")]
        for cls, (binary, apple) in (("RP1RequestPool", classes.POOLS[2]), ("RP1IsochronousRequestPool", classes.POOLS[3])) if ours else ():
            mine = classes.slots(sys.argv[1], cls)
            own, wrong = apple_classes.compare(mine, classes.slots(binary, apple), cls)
            bad += [f"{cls}: {line}" for line in wrong]
            print(f"{cls}: {len(mine)} vtable slots looked at, ours: {' '.join(own)}")
        return bad

    apple_classes.check(sys.argv[1], "RP1XHCI", lambda: classes.slots(*classes.XHCI), rest)
else:
    print(f"warning: no {shared}/apple_classes.py: the kext was not checked")
if len(sys.argv) > 2:
    open(sys.argv[2], "w").close()
