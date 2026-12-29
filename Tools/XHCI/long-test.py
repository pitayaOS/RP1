#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""long-test.py: long.c in macOS in QEMU, with a USB disk that Apple's older disk driver serves (bulk only, up to 1 MiB in one request) and that holds only zeros. Up to 1.4.1 the driver set no limit for one
piece of memory, and a transfer block has 17 bits for its length: a piece of 128 KiB became one of 0.

line.c runs here too, but only to show that the program itself is right: what it looks for only a Pi can have.

Needs Tools/build.sh and Shared's LowPages.kext in the collection, as usb-low-test.py:
  bash Tools/XHCI/kc.sh mac usbmac <LowPages.kext>
COLLECTION: another one. The machine can run elsewhere (PI_FAR)."""
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(HERE, "../RP1/pi"))
import guest

os.chdir(guest.ROOT)
OUT, SIZE, ROUNDS = "build/usblong", 208 << 20, 256
os.makedirs(OUT, exist_ok=True)
for program in "long", "line":
    subprocess.run(["xcrun", "clang", "-arch", "arm64", "-O1", "-Wall", "-Wextra", "-Werror", "-mmacosx-version-min=26.0", "-framework", "IOKit", "-framework", "CoreFoundation",
                    "-o", f"{OUT}/{program}", f"Tools/XHCI/{program}.c"], check=True)
    subprocess.run(["strip", f"{OUT}/{program}"], check=True, capture_output=True)
    subprocess.run(["codesign", "-f", "-s", "-", f"{OUT}/{program}"], check=True, capture_output=True)
subprocess.run(["tar", "-czf", OUT + "/job.tgz", "--no-xattrs", "-C", OUT, "long", "line"], check=True, env={**os.environ, "COPYFILE_DISABLE": "1"})
kernel = os.environ.get("COLLECTION", "build/kc/usbmac.development")
name = os.path.basename(kernel).split(".")[0]
with guest.boot(kernel, f"build/logs/long-{name}.log", f"long-{name}", usb=guest.USB[:2]) as m:
    guest.deliver(m, OUT + "/job.tgz", "/tmp/long")
    for command in f"drive_add 0 if=none,id=zeros,driver=null-co,size={SIZE},read-zeroes=on", "device_add usb-storage,bus=second.0,port=2,drive=zeros,id=stick":
        print(m.monitor(command).strip(), end="")
    time.sleep(20)                                          # macOS finds it, and looks for a file system
    m.type(f"./line 300; echo \"LINE-\"$?; ./long {SIZE} {ROUNDS}; echo \"LONG-\"$?\r")
    m.wait_for(r"LONG-\d|panic\(", 900)
    text = m.text().replace("\r", "")
print("\n".join(line[:240] for line in text.splitlines() if line.startswith(("long:", "line:"))))
bad = [line[:200] for line in text.splitlines() if re.search(r"RP1XHCI: .*exception|panic\(|I/O error|USBMSC.*(reset|error)", line)][:6]
if "LONG-0" not in text:
    bad.insert(0, "the program did not end well")
if "LINE-0" not in text:
    bad.insert(0, "line.c did not end well")
print("ok" if not bad else "FAILED", *bad, sep="\n    ")
sys.exit(bool(bad))
