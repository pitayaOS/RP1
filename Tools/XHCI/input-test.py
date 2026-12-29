#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""input-test.py [cpus]: boots macOS, presses a key of a USB keyboard ten times, moves and clicks a USB mouse, and counts what macOS's
input service got: two events for a key press. About ten minutes. Needs Tools/build.sh and Tools/XHCI/kc.sh mac.
It starts from a copy of the disk with macOS, which goes away again.
See usb_machine.py."""
import atexit
import os
import re
import sys
import time

os.chdir(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path[:0] = ["Tools/XHCI", "Tools/RP1/pi"]
import guest
import usb_machine

COUNT = "ioreg -rc IOHIDEventServiceUserClient -w0 | grep -oE 'EnqueueEventCount\"=[0-9]+' | cut -d= -f2 | tr '\\n' ' '"


def counts(m, name):
    """The event counters of the input devices that have had any"""
    m.type(f"echo \"{name}: $({COUNT}) .\"\r")
    found = m.wait_for(rf"(?m)^{name}: ([\d ]*)\.", 90)
    return sorted(int(n) for n in found[1].split()) if found else None


cpus = int(sys.argv[1]) if len(sys.argv) > 1 else 1
log, mac = "build/logs/input.log", "build/mac/job-input.img"
os.makedirs("build/mac", exist_ok=True)
usb_machine.qemu.clone_disk(guest.IMAGE, mac, once=True)
atexit.register(lambda: os.path.exists(mac) and os.remove(mac))
with usb_machine.boot("build/kc/mac.development", log, ["usb-kbd", "usb-mouse"], "dk=0", cpus=cpus,
                      ramdisk=None, virtio=[mac], boot_uuid=usb_machine.qemu.MAC_UUID, timeout=1800, monitor=True, typed=True) as m:
    if not m.wait_for("shell inside", 1200):
        sys.exit(f"FAILED: no shell, see {log}")
    time.sleep(15)
    before = counts(m, "before")
    for _ in range(10):
        m.monitor("sendkey a"); time.sleep(0.5)
    time.sleep(3)
    keys = counts(m, "keys")
    m.monitor("mouse_move 20 10"); time.sleep(1); m.monitor("mouse_button 1"); time.sleep(0.5); m.monitor("mouse_button 0"); time.sleep(3)
    mouse = counts(m, "mouse")
    text = m.text()
ok = before == [] and keys == [20] and mouse is not None and len(mouse) == 2 and 20 in mouse and not re.search(r"(?m)^panic\(|RP1XHCI: .*exception", text) and "on RP1's nub" in text
print("ok" if ok else "FAILED", {"before": before, "after 10 keys": keys, "after a movement and a click": mouse})
sys.exit(not ok)
