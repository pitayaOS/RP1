#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""late-root-test.py [seconds]: the root file system is on a USB disk that is ready only after `seconds` (75, longer than the 60 the kernel waits at a time). Does macOS wait for it?
  waits     wdt=-1, as for a Pi that starts from USB: the kernel asks again without end, and starts from the disk when it comes
  gives up  wdt=0: after 60 s the kernel of macOS on arm64 sets Recovery as the next start and panics (IOFindBSDRoot, IOSetRecoveryBoot). Here for the difference. In QEMU, without
            a memory for NVRAM, it comes as far as the first variable and then waits for one without end; the panic is only read in the source
Needs Tools/build.sh and Tools/XHCI/kc.sh disk."""
import os
import re
import sys
import time

os.chdir(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.dont_write_bytecode = True
sys.path.insert(0, "Tools/XHCI")
import usb_machine

SECONDS = int(sys.argv[1]) if len(sys.argv) > 1 else 75


def run(name, args, starts):
    disk = f"build/late-root-{os.getpid()}.img"
    usb_machine.small_disk(disk)
    wrong = []
    try:
        with usb_machine.boot("build/kc/disk.development", f"build/logs/late-root-{name}.log", ["usb-kbd,id=k0"], f"rd=disk0 {args}", ["-drive", f"if=none,id=stick,format=raw,file={disk}"],
                              cpus=4, ramdisk=None, timeout=SECONDS + 240, monitor=True) as m:
            if not m.wait_for("RP1: 2 of 2 devices published", 120):
                wrong.append("the USB nubs did not come")
            began = time.monotonic()
            gone = r"Event: write\] boot-picker-bringup-reason"
            early = m.wait_for(gone, SECONDS)
            if starts and early:
                wrong.append("the kernel gave up")
            elif not starts and not early:
                wrong.append("the kernel did not give up")
            if starts and not early:
                print(f"{name}: {time.monotonic() - began:.0f} s without the disk; now it is plugged in", flush=True)
                m.monitor("device_add usb-storage,id=late,drive=stick,bus=xhci.0")
                if not m.wait_for("hello from user space", 90):
                    wrong.append("macOS did not start from the disk")
            text = m.text()
    finally:
        usb_machine.remove_disk(disk)
    if starts and re.search(r"(?m)^panic\(", text):
        wrong.append("panic")
    print(f"{name}:", "ok" if not wrong else f"FAILED: {wrong}", flush=True)
    return bool(wrong)


if __name__ == "__main__":
    sys.exit(sum([run("waits", "wdt=-1", True), run("gives-up", "wdt=0", False)]) > 0)
