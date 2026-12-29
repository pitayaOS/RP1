#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""enumeration-test.py <boots> [nub|all] [--at-once n] [--busy n]: boots smoke-test.py's machine again and again, only until the first
program runs from the USB disk, and counts requests that timed out and enumerations that failed: a lost interrupt or a lost transfer
shows as one. --at-once: machines side by side (3); --busy: as many processes that only burn time, to see what a busy Mac does.
Needs Tools/build.sh and Tools/XHCI/kc.sh disk. The logs of boots that went wrong are kept in build/logs/enumeration/."""
import argparse
import collections
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import time

os.chdir(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, "Tools/XHCI")
import usb_machine

ap = argparse.ArgumentParser(description=__doc__)
ap.add_argument("boots", type=int)
ap.add_argument("tree", nargs="?", default="all", choices=("nub", "all"))
ap.add_argument("--at-once", type=int, default=3)
ap.add_argument("--busy", type=int, default=0)
ap.add_argument("--args", default="", help="more boot arguments")
ap.add_argument("--trace", nargs="*", metavar="EVENT", help="keep what QEMU's controllers saw and did, beside the log of a boot that went wrong: all of it, or only these of QEMU's\n"
                "trace events. All of it slows the controllers enough to hide a race")
ap.add_argument("--usb3", action="store_true", help="only a USB 3 disk on each controller. Apple's driver repeats the reset of a USB 2 port until 50 ms are over;\n"
                "QEMU ends each at once, so thousands of events fill the ring, and QEMU drops what comes then: a command's answer too")
ap.add_argument("--keep", action="store_true", help="keep the logs of good boots too")
opt = ap.parse_args()
OUT = "build/logs/enumeration"
WRONG = {"timed out": r"timed out after \d+ms", "failed": r"enumeration failed", "command": r"did not generate an event", "exception": r"RP1XHCI: .*exception",
         "panic": r"(?m)^panic\("}
TRACED = ("usb_xhci_doorbell_write", "usb_xhci_fetch_trb", "usb_xhci_queue_event", "usb_xhci_irq_msix", "usb_xhci_runtime_write", "usb_xhci_oper_write", "gicv2m_set_irq")
DEVICES = ["usb-storage,drive=stick", "usb-kbd", "usb-kbd,bus=second.0", "usb-mouse,bus=second.0,usb_version=1"]


def boot(number):
    name = f"{OUT}/{opt.tree}-{os.getpid()}-{number}"
    shutil.copyfile(os.path.join(usb_machine.qemu.snapshot(), "hello-ramdisk.img"), name + ".img")
    start = time.monotonic()
    trace = [a for event in opt.trace or TRACED for a in ("-trace", event)] + ["-msg", "timestamp=on", "-D", os.path.abspath(name + ".trace")] if opt.trace is not None else []
    devices, second = DEVICES, []
    if opt.usb3:
        shutil.copyfile(name + ".img", name + ".2.img")
        devices, second = ["usb-storage,drive=stick", "usb-storage,drive=other,bus=second.0"], ["-drive", f"if=none,id=other,format=raw,file={name}.2.img"]
    with usb_machine.boot("build/kc/disk.development", name + ".log", devices, f"rd=disk0 {opt.args}",
                          ["-drive", f"if=none,id=stick,format=raw,file={name}.img", *second, *trace],
                          cpus=4, ramdisk=None, timeout=120, every=opt.tree == "all") as m:
        there = m.wait_for("hello from user space", 100)
        time.sleep(1)
        text = m.text()
    os.remove(name + ".img")
    if opt.usb3:
        os.remove(name + ".2.img")
    wrong = [what for what, pattern in WRONG.items() if re.search(pattern, text)] + ([] if there else ["no program"])
    if not wrong and not opt.keep:
        os.remove(name + ".log")
        if opt.trace is not None:
            os.remove(name + ".trace")
    return wrong, time.monotonic() - start, name


os.makedirs(OUT, exist_ok=True)
burners = [subprocess.Popen(["/bin/sh", "-c", "while :; do :; done"]) for _ in range(opt.busy)]
try:
    with concurrent.futures.ThreadPoolExecutor(opt.at_once) as pool:
        results = list(pool.map(boot, range(opt.boots)))
finally:
    for burner in burners:
        burner.kill()
bad = [r for r in results if r[0]]
times = sorted(r[1] for r in results)
print(f"{opt.tree}: {len(results)} boots, {len(bad)} went wrong {dict(collections.Counter(w for r in bad for w in r[0]))}; "
      f"{times[len(times) // 2]:.0f} s a boot, {times[-1]:.0f} at most; {opt.at_once} at once, {opt.busy} busy", *(f"{r[2]}.log: {', '.join(r[0])}" for r in bad), sep="\n    ")
sys.exit(bool(bad))
