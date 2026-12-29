#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""smoke-test.py [runs] [all] [swapped]: four cores, a root file system on a USB disk, input devices on both controllers, and two keyboards unplugged
and plugged in again twelve times each. Needs Tools/build.sh and Tools/XHCI/kc.sh disk.
The controllers are on nubs of RP1; all: Ethernet, SPI and the fan too. A controller's node outside of RP1's is there as well, which the driver must refuse.
The first digits of a location ID must be the controller's bus-number. The one that starts first would be 0 anyway, and that is mostly usb0; so swapped: with the
two numbers exchanged.
See usb_machine.py."""
import concurrent.futures
import os
import re
import sys
import time

os.chdir(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, "Tools/XHCI")
import usb_machine

RETRIED = {}  # by run
WANT = {"controllers": 2, "enumerated": 28, "gone": 24, "root on USB": True, "user space": True, "panic": False, "exceptions": 0, "bus numbers": True}


# In the log besides
NUB = ["RP1: found: xHCI at 0x200000 RUNS", "RP1: found: xHCI at 0x300000 RUNS", "RP1: the way to memory is open, at 0x1000000000",
       "RP1: the USB ports are without power from now on: pin 42 was 0x85\n", "RP1: the USB ports were without power for 1", "RP1: xhci0: pin 42 was 0xe085, pad 0x56; now 0x2, pad 0x56\n", "RP1: xhci0: pin 43 was 0x85, pad 0x56; now 0x2, pad 0x5a\n",
       "RP1: xhci0: 1 ranges, 0 clock registers, 2 pins, 3 interrupts, memory\n", "RP1: xhci1: 1 ranges, 0 clock registers, 0 pins, 3 interrupts, memory\n",
       "RP1: rp1-test=1: administrators can make a false over-current, and take the USB ports' power away\n", "RP1: 2 of 2 devices published", "RP1: the way for interrupts is open\n",
       "DWC3 5533330b, on RP1's nub\n", ": bus settings found: ", ": bus settings after the reset: ", ": bus settings set: ", "RP1XHCI: usb-old: not on a nub of RP1: its node has to be below RP1's\n"]
ALL = [line.replace("2 of 2 devices", "5 of 5 devices") for line in NUB] + ["RP1: gem: 3 ranges, 1 clock registers, 1 pins, 1 interrupts, memory\n",
       "RP1: spi0: 2 ranges, 0 clock registers, 4 pins, 0 interrupts\n", "RP1: cooler: 3 ranges, 3 clock registers, 0 pins, 0 interrupts\n"]


def run(number):
    name = ("-all" if every else "") + ("-swapped" if swapped else "")
    log, disk = f"build/logs/smoke{name}{number}.log", f"build/usbroot{name}{number}.img"
    os.makedirs("build/logs", exist_ok=True)
    usb_machine.small_disk(disk)
    devices = ["usb-storage,drive=stick", "usb-kbd,id=k0", "usb-kbd,id=k1,bus=second.0", "usb-mouse,bus=second.0,usb_version=1"]
    with usb_machine.boot("build/kc/disk.development", log, devices, "rd=disk0 rp1-test=1", ["-drive", f"if=none,id=stick,format=raw,file={disk}"],
                          cpus=4, ramdisk=None, timeout=180, monitor=True, every=every, swapped=swapped) as m:
        if m.wait_for("hello from user space", 90):
            time.sleep(3)
            for i in range(12):
                m.monitor("device_del k0"); m.monitor("device_del k1"); time.sleep(1.2)
                m.monitor(f"device_add usb-kbd,id=k0,bus=xhci.0,usb_version={i % 2 + 1}"); m.monitor("device_add usb-kbd,id=k1,bus=second.0"); time.sleep(2)
            time.sleep(2)
        pins = [int(m.monitor(f"xp /1wx {usb_machine.RP1 + at:#x}").split(":")[1], 16) for at in (0xD8044, 0xF8024, 0xD804C, 0xF8028)] if m.running() else None
        text = m.text()
    usb_machine.remove_disk(disk)
    if pins != [0x2, 0x56, 0x2, 0x5a]:
        print("the pins of USB's power are wrong:", pins)
        text += "panic("
    for line in ALL if every else NUB:
        if line not in text:
            print("not there:", line.strip())
            text += "panic("  # counts as a failure
    count = lambda pattern: len(re.findall(pattern, text))
    if count("enumeration failed"):
        RETRIED[number] = f"({count('enumeration failed')} enumerated at the second try: QEMU's doing, see usb_machine.py)"
    return {"controllers": count(r"RP1XHCI: xhci\d: xHCI"), "enumerated": count("enumerated 0x"), "gone": count("hardware connection lost"),
            "root on USB": "mounted XNURoot" in text and "USB HARDDRIVE" in text, "user space": "hello from user space" in text,
            "panic": "panic(" in text, "exceptions": count("RP1XHCI: .*exception"),
            # the disk is on usb0, the mouse on usb1
            "bus numbers": [set(re.findall(rf"XHCIPort@(\d\d)\d+: .*enumerated 0x.*{what}", text)) for what in ("HARDDRIVE", "USB Mouse")] == [{"01"}, {"00"}][::1 if swapped else -1]}


every, swapped = "all" in sys.argv[1:], "swapped" in sys.argv[1:]
runs = int(next((a for a in sys.argv[1:] if a.isdigit()), 1))
failed = 0
with concurrent.futures.ThreadPoolExecutor(3) as pool:      # at most three machines at once, each with files of its own
    for number, got in enumerate(pool.map(run, range(1, runs + 1)), 1):
        failed += got != WANT
        print(f"run {number}:", "ok" if got == WANT else "FAILED", got, RETRIED.get(number, ""), flush=True)
sys.exit(failed > 0)
