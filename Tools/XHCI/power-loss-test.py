#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""power-loss-test.py [boots]: do a USB disk, two keyboards and a mouse come back if the ports lose their power for a moment at the start? On the Pi that can
happen when RP1 gives the pins of USB's power their function. QEMU's ports have no power to lose, so the devices are pulled, all of them, some
time after the pins were set, and put back 0.3 s later. The system starts from the disk: "hello from user space" shows that the disk came back and is read.

Each boot has another delay, from 0 to 2 s after the pins, spread evenly. A boot in which the disk is mounted already is not counted: a disk in use that is
pulled is another matter, and it cannot happen by the pins, which are set before a driver of USB starts.
Not shown here: what a real device does when its voltage falls for a moment, and how long RP1 keeps the power off.
Needs Tools/build.sh and Tools/XHCI/kc.sh disk. The logs of boots that went wrong are kept in build/logs/power/."""
import concurrent.futures
import os
import re
import shutil
import sys
import time

os.chdir(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.dont_write_bytecode = True
sys.path.insert(0, "Tools/XHCI")
import usb_machine

OUT, BOOTS, LONGEST = "build/logs/power", int(sys.argv[1]) if len(sys.argv) > 1 else 12, 2.0
DEVICES = {"disk": "usb-storage,drive=stick", "k0": "usb-kbd", "k1": "usb-kbd,bus=second.0", "mouse": "usb-mouse,bus=second.0,usb_version=1"}


def boot(number):
    name, delay = f"{OUT}/{os.getpid()}-{number}", LONGEST * number / max(BOOTS - 1, 1)
    shutil.copyfile(os.path.join(usb_machine.qemu.snapshot(), "hello-ramdisk.img"), name + ".img")
    disk = ["-blockdev", f"driver=raw,node-name=stick,file.driver=file,file.filename={os.path.abspath(name)}.img"]       # outlives its device
    wrong, before = [], ""
    with usb_machine.boot("build/kc/disk.development", name + ".log", [f"{device},id={i}" for i, device in DEVICES.items()], "rd=disk0", disk,
                          cpus=4, ramdisk=None, timeout=180, monitor=True) as m:
        m.monitor("info status")                                    # connects now, so that it takes no time later
        if not m.wait_for(r"xhci0: pin 43 was", 90):
            wrong.append("the pins were not set")
        else:
            time.sleep(delay)
            for i in DEVICES:
                m.monitor(f"device_del {i}")
            before = m.text()
            time.sleep(0.3)
            try:
                said = [m.monitor(f"device_add {device if 'bus=' in device else device + ',bus=xhci.0'},id={i}") for i, device in DEVICES.items()]
            except OSError:                                         # the machine has ended: a system whose disk is gone panics at once
                if "mounted XNURoot" not in before:
                    wrong.append("the machine ended")
                said = []
            if any(said):
                wrong.append(f"QEMU refused: {said}")
            if not m.wait_for("hello from user space", 100):
                wrong.append("no program from the disk")
            m.wait_for(r"(?s)" + "enumerated 0x.*" * (before.count("enumerated 0x") + len(DEVICES)), 20)
        text = m.text()
    os.remove(name + ".img")
    if "mounted XNURoot" in before:
        os.remove(name + ".log")
        return number, delay, None, name
    after = text[len(before):]
    if after.count("enumerated 0x") < len(DEVICES):
        wrong.append(f"only {after.count('enumerated 0x')} of {len(DEVICES)} devices came back")
    wrong += [what for what, pattern in {"exception": r"RP1XHCI: .*exception", "panic": r"(?m)^panic\("}.items() if re.search(pattern, text)]
    if not wrong:
        os.remove(name + ".log")
    return number, delay, (wrong, before.count("enumerated 0x")), name


os.makedirs(OUT, exist_ok=True)
bad = late = 0
with concurrent.futures.ThreadPoolExecutor(3) as pool:
    for number, delay, result, name in pool.map(boot, range(BOOTS)):
        if result is None:
            late += 1
            print(f"--     {delay:.2f} s after the pins: the disk was mounted already, not counted", flush=True)
            continue
        bad += bool(result[0])
        print(f"{'FAILED' if result[0] else 'ok    '} {delay:.2f} s after the pins, {result[1]} devices were there:",
              f"{'; '.join(result[0])}, see {name}.log" if result[0] else "all came back, the system runs from the disk", flush=True)
print(f"{BOOTS - late} boots, {bad} went wrong")
sys.exit(bad > 0 or late == BOOTS)
