#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""queue-test.py: how long do the acknowledgements of an incoming TCP stream wait in the driver's ring while the wire is full in the other direction, and what does that cost the stream? In QEMU.

The other end (net/gem-plugin.cpp) sends with a fixed window, and the wire takes one packet each way in a tick of 400 us. Everything is counted in ticks, one packet's time on the wire, 12.3 us at
1 Gbit/s. net/queue.c is the program in the guest. So this shows the wait and what it does to a sender whose window does not grow; whether a real one's grows only a Pi can say.
ARGS="<boot arguments>" in the environment: for the guest, as rp1eth=4."""
import importlib.util
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("qemu_net", os.path.join(HERE, "qemu-net.py"))
net = importlib.util.module_from_spec(spec)
spec.loader.exec_module(net)

net.build("queue.c")
booted, files = net.machine(net.OUT + "/queue", os.environ.get("ARGS", ""), timeout=900)
try:
    with booted as m:
        m.wait_for(r"net: done: .*failed|panic\(", 850)
        text = m.text()
finally:
    for path in files:
        os.remove(path)
print("queue  programs  window |  in %  out %  idle %  sent again | an acknowledgement waits, in packets: half of them up to, longest")
for q, programs, window, *n in re.findall(r"queue: (\d+) programs (\d+) window (\d+): (\d+) (\d+) (\d+) (\d+) (\d+) (\d+) (\d+)", text):
    ticks, came, out, idle, again, half, longest = map(int, n)
    print(f"{q:>5}  {programs:>8}  {window:>6} | {100 * came / max(ticks, 1):5.1f}  {100 * out / max(ticks, 1):5.1f}  {100 * idle / max(ticks, 1):6.1f}  {again:>10} | {half:>5} {longest:>6}")
bad = [line for line in text.splitlines() if "FAILED" in line or "VIOLATION" in line or "panic(" in line or "NO ANSWER" in line]
done = re.search(r"net: done: \d+ ok, 0 failed", text)
print("\n".join(bad) if bad else "ok" if done else "it did not get to its end")
sys.exit(bool(bad) or not done)
