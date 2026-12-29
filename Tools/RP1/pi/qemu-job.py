#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""qemu-job.py [nub|all]: job/run.sh in macOS in QEMU, before it goes to the Pi, with the controllers as in smoke-test.py ("all" if
nothing is said), four cores, a keyboard on each controller and a mouse. The job is typed into macOS's shell, as base64. QEMU has no network or NVRAM chip here: those parts of the job say so. The fan is memory, with one temperature. Needs Tools/build.sh and Tools/XHCI/kc.sh mac
(Tools/XHCI/input-test.py). COLLECTION names another collection."""
import importlib.util
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
os.chdir(ROOT)
sys.dont_write_bytecode = True
sys.path[:0] = ["Tools/XHCI", HERE]
import guest
import usb_machine

spec = importlib.util.spec_from_file_location("make_job", f"{HERE}/make-job.py")
make_job = importlib.util.module_from_spec(spec)
spec.loader.exec_module(make_job)

mode = sys.argv[1] if len(sys.argv) > 1 else "all"
kernel = os.environ.get("COLLECTION", "build/kc/mac.development")
run = mode + (f"-{os.path.basename(kernel).split('.')[0]}" if "COLLECTION" in os.environ else "")  # names what this run writes
archive, log = f"build/pi-nubs/qemu-{run}.tgz", f"build/logs/job-{run}.log"
make_job.make(archive, requests=3, busy=15, replugs=5, burn=20, cool=10)
data = open(archive, "rb").read()
# Its own copy-on-write clone of macOS's disk, so that several of these can run at once
mac = f"build/mac/job-{run}.img"
os.makedirs("build/mac", exist_ok=True)
usb_machine.qemu.clone_disk(guest.IMAGE, mac, once=True)
def remove(path):
    if os.path.exists(path):        # gone already if the machine ran elsewhere
        os.remove(path)
# What really reaches a device: QEMU writes a line for each transfer that ended well
trace = f"build/logs/job-{run}.trace"
def reached():
    with open(trace, errors="replace") as f:
        return sum("usb_xhci_xfer_success" in line for line in f)
start = time.monotonic()
with usb_machine.boot(kernel, log, ["usb-kbd", "usb-mouse", "usb-kbd,bus=second.0"], "dk=0", cpus=4, every=mode == "all", ramdisk=None,
                      virtio=[mac], boot_uuid=usb_machine.qemu.MAC_UUID, timeout=1800, monitor=True, typed=True,
                      qemu_args=["-trace", "usb_xhci_xfer_success", "-D", os.path.abspath(trace)]) as m:
    if not m.wait_for("shell inside", 1200):
        m.quit()
        remove(mac)
        sys.exit(f"FAILED: no shell, see {log}")
    print(f"macOS's shell after {time.monotonic() - start:.0f} s", flush=True)
    time.sleep(15)
    try:
        guest.deliver(m, archive, "/tmp/j")
    except RuntimeError as e:
        m.quit()
        remove(mac)
        sys.exit(f"FAILED: {e}, see {log}")
    print(f"the job is there, {len(data)} bytes, after {time.monotonic() - start:.0f} s", flush=True)
    before = reached()
    m.type("sh rp1job/run.sh\r")
    m.wait_for(r"(?m)^RESULT done", 600)
    text = m.text()
    time.sleep(1); arrived = reached() - before
remove(mac)
print(*re.findall(r"(?m)^RESULT .*|^[0-9a-f]{8} [0-9a-f]{4}:.*", text), sep="\n")
want = ["usb-idle 3 devices, all right", "usb-busy 3 devices, all right", "usb-replug 3 devices, all right", "usb-after 3 devices, all right", "done "]
# QEMU has neither a GEM nor an SPI controller: those two drivers give up, and only the controllers' and the fan's run
want += ["nubs cooler gem spi0 xhci0 xhci1", "drivers 1 x RP1Fan, 2 x RP1XHCI, on nubs"] if mode == "all" else ["nubs xhci0 xhci1", "drivers 2 x RP1XHCI, on nubs"]
if mode == "all" and not re.search(r"RESULT fan-all \d+ looks, 45\.2 to 45\.2 degrees, levels 64, 0 with a fault", text):
    want.append("fan-all ... 45.2 to 45.2 degrees, levels 64, 0 with a fault")
missing = [line for line in want if f"RESULT {line}" not in text] + (["NO PANIC"] if re.search(r"(?m)^panic\(", text) else [])
answered = sum(int(n) for n in re.findall(r"(?m)^[0-9a-f]{8} [0-9a-f]{4}:[0-9a-f]{4}: (\d+) answered", text))
print(f"{answered} requests answered in the job, {arrived} transfers reached a device")
if not answered or arrived < answered:
    missing.append("the requests at the devices: macOS answered some itself")
print("ok" if not missing else f"FAILED, see {log}; not there: {missing}", f"after {time.monotonic() - start:.0f} s")
sys.exit(bool(missing))
