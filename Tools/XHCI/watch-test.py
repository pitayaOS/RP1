#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""watch-test.py: do we see whether the devices lose their power when the ports do? QEMU's ports have no power, so its devices stay: that has to be said. Where they shall lose it, the test pulls
them while the power is off, and puts them back when it is on.
  start    the line of RP1 at each start (CutSeen): devices that stay, devices that are pulled in that second, one of two pulled, none at all
  watch    power/watch.c in a running macOS: the control, devices that stay, devices that are pulled, a USB disk. COLLECTION: one with macOS's own USB drivers and RP1.kext
Needs Tools/build.sh, Tools/XHCI/kc.sh disk, and COLLECTION for `watch`. ONLY=start or watch."""
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path[:0] = [HERE, os.path.join(HERE, "../RP1/pi")]
import guest
import usb_machine

os.chdir(guest.ROOT)
OUT, failed = "build/watch-test", []
KEYS, MOUSE = "usb-kbd,id=k0,bus=xhci.0,port=1", "usb-mouse,id=m0,bus=second.0,port=2"
STILL, GONE, NONE = "A DEVICE STILL SEEMS TO BE THERE", "every device lost its power", "nothing was plugged in"


def check(what, wrong, more=""):
    print("ok    " if not wrong else "FAILED", what, more or "", wrong or "", flush=True)
    failed.extend([what] * bool(wrong))


def start(name, devices, pull, verdicts):
    with usb_machine.boot("build/kc/disk.development", f"build/logs/watch-start-{name}.log", devices, "rp1-usb-off=4000", cpus=4, timeout=180, monitor=True) as m:
        m.monitor("info status")
        wrong = [] if m.wait_for("without power from now on", 90) else ["no cut"]
        for device in pull:
            m.monitor(f"device_del {device}")
        if not m.wait_for(r"USB controller 1 without the ports' power: .*\n", 60):
            wrong.append("no word on the devices")
        for device in devices:
            if any(f"id={p}," in device for p in pull):
                m.monitor("device_add " + device)
        if devices and not m.wait_for("(?s)" + "enumerated 0x.*" * len(devices), 60):
            wrong.append("not all came")
        text = m.text().replace("\r", "")
    said = re.findall(r"USB controller \d without the ports' power: (.*?) \(ports", text)
    ports = re.findall(r"USB controller \d, port (\d): ([0-9a-f]{8}) before, ([0-9a-f]{8}) at the end", text)
    if [(p, int(b, 16) & 1, int(e, 16) & 1) for p, b, e in ports] != [(p, 1, int(v == STILL)) for p, v in zip("56", verdicts) if v != NONE]:
        wrong.append(ports)
    check(f"start, {name}", wrong + ([] if said == verdicts else [said]))


def watch():
    os.makedirs(OUT, exist_ok=True)
    subprocess.run(["xcrun", "clang", "-arch", "arm64", "-std=gnu23", "-mmacosx-version-min=26.0", "-O2", "-Wall", "-Wextra", "-Werror", "Tools/XHCI/power/watch.c", "-framework", "IOKit", "-framework",
                    "CoreFoundation", "-o", OUT + "/watch"], check=True)
    subprocess.run(["tar", "-czf", OUT + "/job.tgz", "--no-xattrs", "-C", OUT, "watch"], check=True, env={**os.environ, "COPYFILE_DISABLE": "1"})
    with guest.boot(os.environ["COLLECTION"], "build/logs/watch-test.log", "watch-test", timeout=3600, args="rp1-test=1", usb=(KEYS, MOUSE)) as m:
        guest.deliver(m, OUT + "/job.tgz", "/tmp/watch")

        def ask(n, what, command, code, *patterns, during=None):
            m.type(f"echo; echo ASK-{n}; {command}; echo \"DONE-{n} $?\"\r")
            if during:
                during()
            done = m.wait_for(rf"\nDONE-{n} \d", 90)
            said = m.text().replace("\r", "").split(f"\nASK-{n}\n")[-1]
            wrong = [] if done else ["no answer"]
            wrong += [] if re.search(rf"\nDONE-{n} {code}\b", said) else [f"not exit {code}"]
            wrong += [p for p in patterns if not re.search(p, said)]
            check("watch, " + what, wrong, "| " + "; ".join(l for l in said.split("\n") if re.search(r" port \d:|cut:|refused|ALL|as it|all dev|nothing|stayed on", l))[:600])

        def pin():                              # 42, the ports' power switch
            return m.monitor(f"xp /1wx {usb_machine.RP1 + 0xD8044:#x}").split(":")[-1].strip()

        on = pin()

        def swap():
            """Pulls both once the switch is off, and plugs them in once it is on again: by the switch and not by the clock, as a busy Mac may take seconds to begin"""
            asked = time.monotonic()
            for off, commands in (True, ("device_del k0", "device_del m0")), (False, ("device_add " + KEYS, "device_add " + MOUSE)):
                while (pin() == on) == off and time.monotonic() - asked < 60:
                    time.sleep(0.05)
                for command in commands:
                    print(f"       {time.monotonic() - asked:.1f} s", command, "|", repr(m.monitor(command))[:200], flush=True)
        ask(1, "no cut", "./watch 0", 0, "nothing changed", r"(?s)all the time.*all the time")
        ask(2, "devices that stay", "./watch 1000", 1, "NOT AS IT SHOULD BE", r"(?s)all the time.*all the time")
        ask(3, "devices that are pulled", "./watch 5000", 0, "all devices lost their power and came back", r"(?s)gone after .*back after.*gone after .*back after", during=swap)
        ask(4, "nobody but root", "su -m nobody -c './watch 100'", 1, "the power stayed on: 0x")
        m.monitor("drive_add 0 if=none,id=d,driver=null-co,size=1048576,read-zeroes=on")
        m.monitor("device_add usb-storage,drive=d,id=disk,bus=second.0,port=3")
        time.sleep(15)
        ask(5, "a USB disk", "./watch 100", 3, "refused: there is a USB disk")
        check("watch, no panic", re.search(r"(?m)^panic\(", m.text()) and ["panic"])


only = os.environ.get("ONLY", "start watch").split()
if "start" in only:
    start("devices that stay", [KEYS, MOUSE], [], [STILL, STILL])
    start("devices that are pulled", [KEYS, MOUSE], ["k0", "m0"], [GONE, GONE])
    start("one of two pulled", [KEYS, MOUSE], ["m0"], [STILL, GONE])
    start("nothing plugged in", [], [], [NONE, NONE])
if "watch" in only:
    watch()
print("ok" if not failed else f"FAILED: {failed}")
sys.exit(bool(failed))
