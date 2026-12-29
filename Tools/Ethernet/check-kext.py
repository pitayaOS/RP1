#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""check-kext.py <binary> [stamp]: a build phase, by ../Shared/apple_classes.py (in $SHARED_TOOLS). Fails if

- the kext has instructions that the Pi cannot run; or
- outputStart(), which the public headers do not name (PullModel.hpp), is not where IONetworkingFamily has its own. Needs the KDK of macOS 26.5; without it, a
  warning. For another macOS its KDK has to be named in apple_classes.py first.

Without ../Shared nothing is checked, and a warning says so."""
import os, sys

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
shared = os.environ.get("SHARED_TOOLS", f"{HERE}/../../../Shared")
if os.path.isfile(f"{shared}/apple_classes.py"):
    sys.path.insert(0, shared)
    import apple_classes
    import check_kext
    check_kext.require(sys.argv[1])
    if os.path.isdir(apple_classes.KDK):
        family = apple_classes.slots(f"{apple_classes.EXTENSIONS}/IONetworkingFamily.kext/Contents/MacOS/IONetworkingFamily", "IONetworkController")
        ours = apple_classes.slots(sys.argv[1], "RP1Ethernet")
        method = "outputStart(IONetworkInterface*, unsigned int)"
        at = [[i for i, name in enumerate(table) if name.endswith(f"::{method}")] for table in (family, ours)]
        if len(at[0]) != 1 or at[0] != at[1] or ours[at[1][0]] != f"RP1Ethernet::{method}":
            sys.exit(f"error: IONetworkingFamily has {method} in slot {at[0]}, we have it in {at[1]}")
        print(f"outputStart is in the family's vtable slot, {at[0][0]}")
    else:
        print(f"warning: without {os.path.basename(apple_classes.KDK)} the place of outputStart() is not checked")
else:
    print(f"warning: no {shared}/apple_classes.py: the kext was not checked")
if len(sys.argv) > 2:
    open(sys.argv[2], "w").close()
