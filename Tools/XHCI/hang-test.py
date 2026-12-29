#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""hang-test.py: what happens when a USB device is there but takes no address, as the receiver of a wireless keyboard once did? QEMU has no such device, so this builds the driver
once more, in a folder of its own beside this one, with a createDevice() that fails at one place (boot arguments hang-at, a location ID, and hang-times). Shown is what our drivers do then:
  alone       nothing else is plugged in: the ports lose their power once, after the third time, and the device comes
  other       a mouse is plugged in at the other controller: nothing loses its power, the log says what to do, and the mouse stays
  beside      the mouse is at the same controller as the device that hangs: as other
  ignored     the same, but rp1-usb-ignore names the mouse's port: as alone
  never       rp1-usb-off=0: the power stays at the start too
  again       the device comes after the cut, is pulled, and its next one hangs as well: no second cut within 10 minutes, as the fan may stand still for each
Not shown: whether a real device is well again then, as QEMU's ports have no power."""
import os
import re
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)
sys.dont_write_bytecode = True
sys.path.insert(0, "Tools/XHCI")
import usb_machine

THERE, KC = ROOT + "-hang", "build/kc/hang.development"
BEFORE = "    IOUSBHostDevice *device = super::createDevice(speed, location, options);\n"
AFTER = """    static UInt32 hung;
    uint32_t hangAt = 0, hangTimes = 0;
    uint32_t again = 0;                         // hang-again=1: only one try works, the one after hang-times
    PE_parse_boot_argn("hang-again", &again, sizeof(again));
    const bool here = PE_parse_boot_argn("hang-at", &hangAt, sizeof(hangAt)) && hangAt == location && PE_parse_boot_argn("hang-times", &hangTimes, sizeof(hangTimes));
    const uint32_t before = here ? static_cast<uint32_t>(OSIncrementAtomic(&hung)) : 0;
    const bool hangs = here && (before < hangTimes || (again != 0 && before > hangTimes));
    IOUSBHostDevice *device = hangs ? nullptr : super::createDevice(speed, location, options);
"""
HUNG, MOUSE = "usb-kbd,id=hung,bus=second.0,port=1", "usb-mouse,id=mouse,bus=xhci.0,port=1"      # port 5 of 8 for a USB 2 device
CUT, PULL = r"RP1: the USB ports were without power for \d+ ms\n", "Pull it and plug it in again"
CASES = {"alone": ([HUNG], "hang-times=3", 1, True, "Nothing else is plugged in"), "other": ([HUNG, MOUSE], "hang-times=99", 0, False, PULL + ": the ports have one switch"),
         "beside": ([HUNG, "usb-mouse,id=mouse,bus=second.0,port=2"], "hang-times=99", 0, False, PULL + ": the ports have one switch"),
         "ignored": ([HUNG, MOUSE], "hang-times=3 rp1-usb-ignore=0x20", 1, True, "Nothing else is plugged in"), "never": ([HUNG], "hang-times=99 rp1-usb-off=0", 0, False, PULL),
         "again": ([HUNG], "hang-times=3 hang-again=1", 1, True, PULL + ": the ports were without power less than 10 minutes ago")}


def build():
    subprocess.run(["git", "worktree", "remove", "--force", THERE], capture_output=True)
    subprocess.run(["git", "worktree", "add", "-q", "--detach", THERE, "HEAD"], check=True)
    try:
        path = THERE + "/RP1XHCI/RP1XHCI.cpp"
        text = open(path).read()
        assert text.count(BEFORE) == 1
        text = text.replace(BEFORE, AFTER).replace("const bool hangs = _failures", "const bool many = _failures").replace("    if (hangs) {", "    if (many) {").replace("    if (hangs &&", "    if (many &&")
        text = text.replace("#include <IOKit/IOLocks.h>\n", "#include <IOKit/IOLocks.h>\n#include <libkern/OSAtomic.h>\n#include <pexpert/pexpert.h>\n", 1)
        open(path, "w").write(text)
        for command in (["Tools/build.sh", "RP1", "XHCI"], ["bash", "Tools/XHCI/kc.sh", "disk", "hang"]):
            done = subprocess.run(command, cwd=THERE, capture_output=True, text=True)
            if done.returncode:
                sys.exit((done.stdout + done.stderr)[-3000:])
        os.makedirs(os.path.dirname(KC), exist_ok=True)     # a fresh clone has none yet
        os.replace(f"{THERE}/{KC}", KC)
    finally:
        subprocess.run(["git", "worktree", "remove", "--force", THERE], check=True)


def run(name):
    devices, args, cuts, comes, says = CASES[name]
    wrong = []
    with usb_machine.boot(KC, f"build/logs/hang-{name}.log", devices, f"hang-at=0x01500000 {args}", cpus=4, timeout=240, monitor=True) as m:
        if not m.wait_for(r"RP1XHCI: 01500000: the device there takes no address", 120):
            wrong.append("no word that the device hangs")
        elif comes:
            if not m.wait_for(r"Port@01500000: .*enumerated 0x0627", 60):
                wrong.append("the device did not come")
            elif name == "again":
                m.monitor("device_del hung")
                time.sleep(3)
                m.monitor("device_add " + HUNG.replace("id=hung", "id=next"))
                if not m.wait_for(r"persistent enumeration failures", 90):
                    wrong.append("macOS did not give up")
        elif not m.wait_for(r"Port@01500000: .*persistent enumeration failures", 90):
            wrong.append("macOS did not give up")
        time.sleep(3)
        pin = int(m.monitor(f"xp /1wx {usb_machine.RP1 + 0xD8044:#x}").split(":")[1], 16) if m.running() else None
        text = m.text().replace("\r", "")
    if pin != 2:
        wrong.append(f"pin 42 is {pin} at the end")
    if len(re.findall(CUT, text)) != cuts:
        wrong.append(f"{len(re.findall(CUT, text))} times without power, not {cuts}")
    if ("without power from now on" in text) != (name != "never"):
        wrong.append("the start is wrong")
    if says not in text:
        wrong.append(f"the log does not say: {says}")
    if text.count("takes no address") != (2 if name == "again" else 1):
        wrong.append(f"said {text.count('takes no address')} times")
    if MOUSE in devices and (len(re.findall("Port@00500000: .*enumerated 0x0627", text)) != 1 or "Port@00500000: AppleUSBHostPort::terminateDevice" in text):
        wrong.append("the mouse was not left alone")
    if re.search(r"(?m)^panic\(", text):
        wrong.append("panic")
    print(f"{name}:", "ok" if not wrong else f"FAILED: {wrong}", flush=True)
    return bool(wrong)


if __name__ == "__main__":
    if "KEEP" not in os.environ:
        build()
    sys.exit(sum([run(name) for name in os.environ.get("ONLY", " ".join(CASES)).split()]) > 0)
