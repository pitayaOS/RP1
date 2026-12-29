#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""read-test.py: what does it cost a program to read a small packet that came through the driver, beside one over loopback? In QEMU, in the same guest, in turns (net/read.c).
Only the relation counts: QEMU's processor has other costs than a Pi's. Nothing comes in while the program reads, so this is not about what happens under load.
ARGS="<boot arguments>" in the environment: for the guest, as rp1eth=4."""
import importlib.util
import os
import re
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("qemu_net", os.path.join(HERE, "qemu-net.py"))
net = importlib.util.module_from_spec(spec)
spec.loader.exec_module(net)

net.build("read.c")
booted, files = net.machine(net.OUT + "/read", os.environ.get("ARGS", ""), timeout=900)
try:
    with booted as m:
        m.wait_for(r"net: done: .*failed|panic\(", 850)
        text = m.text()
finally:
    for path in files:
        os.remove(path)
found = {}
for size, wired, wire, looped, loops in re.findall(r"read: (\d+) bytes: wire (\d+) packets (\d+) us, loopback (\d+) packets (\d+) us", text):
    found.setdefault(int(size), []).append((int(wire) / max(int(wired), 1), int(loops) / max(int(looped), 1)))
print("bytes  us for each packet: wire (rounds)                 loopback (rounds)               wire / loopback")
for size, rounds in found.items():
    w, l = zip(*rounds)
    print(f"{size:>5}  {statistics.median(w):6.2f}  ({' '.join(f'{x:.2f}' for x in w)})   {statistics.median(l):6.2f}  ({' '.join(f'{x:.2f}' for x in l)})   {statistics.median(w) / statistics.median(l):.2f}")
bad = [line for line in text.splitlines() if "FAILED" in line or "VIOLATION" in line or "panic(" in line]
done = re.search(r"net: done: \d+ ok, 0 failed", text)
print("\n".join(bad) if bad else "ok" if done else "it did not get to its end")
sys.exit(bool(bad) or not done)
