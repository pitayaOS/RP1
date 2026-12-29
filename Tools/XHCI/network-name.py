#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""network-name.py: does a network adapter on USB get a name (enX) in macOS in QEMU, and if not, who holds it back? QEMU's usb-net is a CDC ECM device on one of RP1's controllers. A second one is
plugged in later. Needs a collection with Apple's drivers for it: USBNET=1 Tools/XHCI/kc.sh mac usbnet. COLLECTION names another one."""
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path[:0] = [os.path.join(HERE, "../RP1/pi")]
import guest

os.chdir(guest.ROOT)
OUT = "build/network-name"
LOOK = r"""#!/bin/sh
# look.sh <when>: what there is, and what configd says
echo "N: == $1, $(date +%T), up $(sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\),.*/\1/' | { read -r b; echo $(($(date +%s) - b)); }) s"
echo "N: ifconfig -l: $(ifconfig -l)"
ioreg -r -c IOEthernetInterface -l -w0 | grep -E '\+-o|"(BSD Name|IOBuiltin|IOLocation|IOInterfaceNamePrefix|IOInterfaceUnit|HiddenInterface|TrustRequired|IOLinkActiveCount)"' | sed 's/^[ |]*/N: /' | cut -c1-200
ioreg -r -c IOUSBHostDevice -d 1 -l -w0 | grep -E '"(USB Product Name|bCurrentConfigurationValue|kUSBCurrentConfiguration|locationID)"' | sed 's/^[ |]*/N: /'
ioreg -d 1 -k IOConsoleUsers -l -w0 | grep -E '"(IOConsoleUsers|IOConsoleLocked)"' | sed 's/^[ |]*/N: /' | cut -c1-700
echo "N: busy: $(ioreg -w0 | grep -E 'busy [1-9]' | sed 's/^[ |]*//' | cut -c1-140 | head -12 | tr '\n' ';')"
ps -axo pid,etime,comm | grep -E 'configd$|loginwindow|WindowServer|Language Chooser|Setup Assistant' | sed 's/^/N: /'
log show --last 2h --info --debug --style compact --predicate 'process == "configd" AND (category == "InterfaceNamer" OR eventMessage CONTAINS[c] "locked" OR eventMessage CONTAINS "InterfaceNamer")' 2>&1 | tail -40 | sed 's/^/N: /' | cut -c1-330
echo "N: == end of $1"
"""


def look(m, when, limit=300):
    m.type(f"sh look.sh {when}\r")
    if not m.wait_for(f"N: == end of {when}", limit):
        print(f"no answer to {when}")


os.makedirs(OUT, exist_ok=True)
open(OUT + "/look.sh", "w").write(LOOK)
subprocess.run(["tar", "-czf", OUT + "/job.tgz", "--no-xattrs", "-C", OUT, "look.sh"], check=True, env={**os.environ, "COPYFILE_DISABLE": "1"})
log = "build/logs/network-name.log"
with guest.boot(os.environ.get("COLLECTION", "build/kc/usbnet.development"), log, "network-name", timeout=3600, qemu_args=("-device", "usb-net,bus=xhci.0,id=net0,mac=52:54:00:12:34:56")) as m:
    guest.deliver(m, OUT + "/job.tgz", "/tmp/names")
    look(m, "first")
    m.monitor("device_add usb-net,bus=second.0,id=net1,mac=52:54:00:12:34:57")
    time.sleep(30)
    look(m, "plugged")
    time.sleep(270)                     # InterfaceNamer waits up to 240 s for IOKit
    look(m, "later")
print("\n".join(line for line in open(log, errors="replace").read().replace("\r", "").split("\n") if line.startswith("N: ")))
