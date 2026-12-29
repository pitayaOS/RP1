#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""check-kext.py <binary> [stamp]: a build phase, by ../Shared/apple_classes.py (in $SHARED_TOOLS). Fails if

- the kext has instructions that the Pi cannot run; or
- our controller's vtable is not AppleARMSPIController's but for the methods we override. Needs the KDK of macOS 26.5; without it, a warning.

Without ../Shared nothing is checked, and a warning says so."""
import importlib.util, os, sys

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
shared = os.environ.get("SHARED_TOOLS", f"{HERE}/../../../Shared")
if os.path.isfile(f"{shared}/apple_classes.py"):
    sys.path.insert(0, shared)
    import apple_classes
    spec = importlib.util.spec_from_file_location("classes", f"{HERE}/apple-classes.py")
    classes = importlib.util.module_from_spec(spec); spec.loader.exec_module(classes)
    apple_classes.check(sys.argv[1], "RP1SPI", lambda: [name for name, _ in classes.controller_slots()])
else:
    print(f"warning: no {shared}/apple_classes.py: the kext was not checked")
if len(sys.argv) > 2:
    open(sys.argv[2], "w").close()
