#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""ports-test.py: the properties Ports and Enumerations of RP1XHCI in macOS in QEMU, read with ioreg: at rest, after a keyboard was pulled and plugged in,
and without a pause while that goes on. Two starts, the second with usb3-lpm-policy=1, with which macOS lets the links of USB 3 devices rest: then the controllers must
have UsbHostControllerUSB3LPMPolicy and a USB 3 disk UsbLinkPowerManagement, and without it neither. Whether a link then rests QEMU cannot show: it has no links.

Needs Tools/build.sh and Tools/XHCI/kc.sh mac ports; COLLECTION for another one."""
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(HERE, "../RP1/pi"))
import guest

os.chdir(guest.ROOT)
COLLECTION = os.environ.get("COLLECTION", "build/kc/ports.development")
bad = 0
asked = 0


def check(good, text):
    global bad
    bad += not good
    print("ok    " if good else "FAILED", text, flush=True)


def ask(m, command, limit=60):
    """What a command in macOS says. Each line is marked, as the kernel writes on the same console; so is the command's own echo, but for the quotes in it"""
    global asked
    asked += 1
    m.type(f"\r({command}) 2>&1 | sed 's/^/IT-S''AYS-{asked} /'; echo; echo \"IT-HAS-\"SAID-{asked}\r")
    if not m.wait_for(f"IT-HAS-SAID-{asked}", limit):
        raise RuntimeError(f"no answer to {command}")
    return re.findall(rf"IT-SAYS-{asked} (.*)", m.text().replace("\r", ""))


def controllers(m):
    """For each controller its ports {number: (link, connected, PORTSC, PORTPMSC)} and its enumerations {location: times}"""
    out = []
    lines = ask(m, "ioreg -r -c RP1XHCI -d1 -w0 | grep -E '\"(Ports|Enumerations)\" = '")
    for line in lines:
        name, value = re.search(r'"(\w+)" = (.*)', line).groups()
        if name == "Ports":
            ports = {}
            for number, entry in re.findall(r'"(\d+)"=\{(.*?)\}', value):
                link, = re.findall(r'"Link"="(.*?)"', entry)
                ports[int(number)] = (link, '"Connected"=Yes' in entry, *(int(re.search(rf'"{key}"=(\d+)', entry)[1]) for key in ("PORTSC", "PORTPMSC")))
        else:
            enumerations = {int(at, 16): int(times) for at, times in re.findall(r'"([0-9a-f]{8})"=(\d+)', value)}
        if len(out) and len(out[-1]) == 1:
            out[-1].append(ports if name == "Ports" else enumerations)
            if name == "Ports":
                out[-1].reverse()
        else:
            out.append([ports if name == "Ports" else enumerations])
    return out


def start(number, policy):
    args = "usb3-lpm-policy=1" if policy else ""
    disk = f"build/ports-stick{number}.img"
    with open(disk, "wb") as f:
        f.truncate(16 << 20)
    print(f"start {number}: {args or 'as always'}", flush=True)
    try:
        with guest.boot(COLLECTION, f"build/logs/ports{number}.log", f"ports{number}", args=args, qemu_args=["-drive", f"if=none,id=stick,format=raw,file={disk}",
                                                                                                             "-device", "usb-storage,drive=stick,bus=second.0"]) as m:
            found = controllers(m)
            print("   ", found)
            check(len(found) == 2 and all(len(c) == 2 and len(c[0]) >= 2 for c in found), "both controllers have the two properties, with all ports")
            connected = [(link, status >> 10 & 15) for ports, _ in found for link, is_there, status, _ in ports.values() if is_there]
            check(len(connected) == 4 and all(link == "U0" for link, _ in connected), f"four devices, each with a link in U0: {connected}")
            check(sorted(speed >= 4 for _, speed in connected) == [False] * 3 + [True], "one of them is a USB 3 device")
            locations = [location for _, enumerations in found for location in enumerations]
            check(len(locations) == 4 and sum(e.get(x, 0) for _, e in found for x in locations) >= 4, f"four places were counted: {[f'{x:08x}' for x in locations]}")
            check(all((location >> 20 & 15) in ports and ports[location >> 20 & 15][1] for ports, e in found for location in e), "each is a port that has a device")

            policies = ask(m, "ioreg -r -c RP1XHCI -d1 -w0 | grep -o '\"UsbHostControllerUSB3LPMPolicy\" = .*'")
            rests = ask(m, "ioreg -r -c IOUSBHostDevice -d1 -w0 | grep -E 'class IOUSBHostDevice|UsbLinkPowerManagement'")
            check(policies == (['"UsbHostControllerUSB3LPMPolicy" = 1'] * 2 if policy else []), f"the policy: {policies}")
            check(sum("UsbLinkPowerManagement" in line for line in rests) == int(policy), f"devices with UsbLinkPowerManagement: {sum('UsbLinkPowerManagement' in line for line in rests)}")

            # Reading must not disturb what goes on, nor the other way round
            ask(m, "(for i in $(seq 400); do ioreg -r -c RP1XHCI -d1 -w0 | grep -c '\"Ports\" = '; done > /tmp/readings) > /dev/null 2>&1 &")
            for i in range(8):              # without a port QEMU would take the next free one
                m.monitor("device_del pulled"); time.sleep(1.5)
                m.monitor("device_add usb-kbd,bus=second.0,id=pulled,port=1"); time.sleep(2)
            done, since = 0, time.monotonic()   # as long as it goes on: how long 400 take depends on what else the Mac does
            while done < 400 and time.monotonic() - since < 120:
                time.sleep(5)
                now = int((ask(m, "wc -l < /tmp/readings") or ["0"])[-1])
                if now > done:
                    done, since = now, time.monotonic()
            readings = [line.split() for line in ask(m, "sort /tmp/readings | uniq -c")]
            check(readings == [["400", "2"]], f"400 readings while a keyboard came and went, each with both controllers: {readings}")
            time.sleep(3)
            after = controllers(m)
            grown = {x: after[c][1][x] - found[c][1].get(x, 0) for c in range(2) for x in after[c][1] if after[c][1][x] != found[c][1].get(x, 0)}
            check(list(grown) == [0x01500000] and 8 <= sum(grown.values()) <= 10, f"only the keyboard's place counts on, eight times, or a little more if QEMU made one fail: { {f'{x:08x}': n for x, n in grown.items()} }")
            check([sorted(p) for p, _ in after] == [sorted(p) for p, _ in found] and sum(p[1] for ports, _ in after for p in ports.values()) == 4, "the four devices are there again")
            text = m.text()
            check(not re.search(r"(?m)^panic\(", text) and "exception 0x" not in text, "no panic, no exception of the controller")
    finally:
        os.remove(disk)


for number, policy in enumerate((False, True), 1):
    if len(sys.argv) == 1 or str(number) in sys.argv[1:]:
        start(number, policy)
sys.exit(bad != 0)
