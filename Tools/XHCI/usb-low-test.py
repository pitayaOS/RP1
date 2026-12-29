#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""usb-low-test.py: usb-low.c in macOS in QEMU. This kernel has no low memory, so the tree names 256 MB of the ordinary one as low; only LowPages.kext reads that. QEMU's own trace says which addresses the controllers were given for data:
each place that the program names has to be among them, RP1's 0x10_0000_0000 added, once for each device. So the data goes to the page itself, not to a copy of the kernel's.

Needs Shared's LowPages.kext, built from low-memory/pages, in the collection:
  USBNET=1 bash Tools/XHCI/kc.sh mac usblow build/xcode/Build/Products/Release/RP1Header.kext <LowPages.kext>
COLLECTION: another one. The machine runs here and not elsewhere, because of the trace."""
import collections
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(HERE, "../RP1/pi"))
import guest

os.chdir(guest.ROOT)
OUT, TRACE, WINDOW = "build/usblow", os.path.abspath("build/logs/usb-low.trace"), 0x10_0000_0000
os.makedirs(OUT, exist_ok=True)
subprocess.run(["xcrun", "clang", "-arch", "arm64", "-O1", "-Wall", "-Wextra", "-Werror", "-mmacosx-version-min=26.0", "-framework", "IOKit", "-framework", "CoreFoundation",
                "-o", OUT + "/usb-low", "Tools/XHCI/usb-low.c"], check=True)
subprocess.run(["strip", OUT + "/usb-low"], check=True, capture_output=True)
subprocess.run(["codesign", "-f", "-s", "-", OUT + "/usb-low"], check=True, capture_output=True)
subprocess.run(["tar", "-czf", OUT + "/job.tgz", "--no-xattrs", "-C", OUT, "usb-low"], check=True, env={**os.environ, "COPYFILE_DISABLE": "1"})
LOW, LENGTH = 0x60000000, 0x10000000
with open(os.path.join(guest.usb_machine.qemu.snapshot(), "rpi5.dts")) as f:
    dts, chosen = f.read(), 'name = "chosen";\n'
assert dts.count(chosen) == 1
with open(OUT + "/low.dts", "w") as f:
    f.write(dts.replace(chosen, chosen + f"        low-memory = <{LOW:#x} 0x0 {LENGTH:#x} 0x0>;\n"))
with guest.boot(os.environ.get("COLLECTION", "build/kc/usblow.development"), "build/logs/usb-low.log", "usb-low", dts=OUT + "/low.dts", qemu_args=["-trace", "usb_xhci_fetch_trb", "-D", TRACE]) as m:
    guest.deliver(m, OUT + "/job.tgz", "/tmp/usb-low")
    m.type("./usb-low; echo \"FIRST-\"$?; ./usb-low any; echo \"SECOND-\"$?\r")
    m.wait_for(r"SECOND-\d|panic\(", 600)
    text = m.text().replace("\r", "")
with open(TRACE, errors="replace") as f:
    given = collections.Counter(int(a, 16) for a in re.findall(r"TR_DATA, p 0x([0-9a-f]+)", f.read()))
print("\n".join(line[:300] for line in text.splitlines() if line.startswith("usb-low:")))
bad = []
said = re.findall(r"usb-low: low memory (0x[0-9a-f]+), length (0x[0-9a-f]+); (\d+) pages:((?: [0-9a-f]+)+)", text)
ends = re.findall(r"usb-low: (\d+) devices, 64 pages(, all low)?, 0 wrong: right", text)
if len(said) != 2 or len(ends) != 2 or not ends[0][1] or ends[1][1] or "FIRST-0" not in text or "SECOND-0" not in text or "panic(" in text:
    bad.append("the program did not get to a good end twice")
wanted = collections.Counter()
for run, ((low, length, _, pages), (devices, _)) in enumerate(zip(said, ends)):
    pages = [int(p, 16) for p in pages.split()]
    if (int(low, 16), int(length, 16)) != (LOW, LENGTH) or len(set(pages)) != 64 or devices != str(len(guest.USB)):
        bad.append("another low memory than the tree's, not 64 pages, or not every device")
    if run == 0 and not all(LOW <= p < LOW + LENGTH for p in pages):
        bad.append("pages that are not low are called so")
    for p in pages:
        for place in 0, 4094, 16382:
            wanted[WINDOW + p + place] += int(devices)
short = [at for at, times in wanted.items() if given[at] < times]
if not wanted or short:
    bad.append(f"{len(short)} of {len(wanted)} places were not given to a controller as often as asked")
print(f"asked for {sum(wanted.values())} answers in {len(wanted)} places; the controllers were given {len(wanted) - len(short)} of these themselves, each once for every device")
print("ok" if not bad else "FAILED", *bad, sep="\n    ")
if not bad:
    os.remove(TRACE)
sys.exit(bool(bad))
