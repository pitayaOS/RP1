#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""arp-test.py [as-is] [no-aging] [hold] [corrected] | given: why the kernel drops packets "due to no ARP entry", in QEMU with our driver. Without arguments all four, at once.

    as-is       the kernel as it is
    no-aging    the same with net.link.ether.inet.arp_llreach_base=0
    hold        the same with net.link.ether.inet.maxhold=1024 instead: packets that wait for the answer, before one is dropped
    corrected   a copy of a kernel that has the fault, for this test only, in which four instructions of ether_inet_input() copy the packet's source address into the cache and
                not the empty cache over the packet's source address (bsd/net/ether_inet_pr_module.c, line 207)
    given       the kernel in KERNEL=<file>, which is to have that correction: alone, as it is the one in the collection then

Seven minutes of a stream both ways, in which each answer to ARP takes 20 ms; then the other end gets another hardware address with and without a word, and is gone. net/arp.c is
the program in the guest. It takes up to 20 minutes and prints numbers; what must be so is checked at the end."""
import concurrent.futures
import importlib.util
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("qemu_net", os.path.join(HERE, "qemu-net.py"))
net = importlib.util.module_from_spec(spec)
spec.loader.exec_module(net)
OUT = net.OUT


def fault(data):
    """Where that memcpy has its two arguments exchanged. The compiler made of it: ldr w, [sp, a]; str w, [x, 6]!; ldrh w, [sp, a + 4]; strh w, [x, 4]"""
    found = []
    words = memoryview(data)[:len(data) // 4 * 4].cast("I")
    for match in re.finditer(rb"[\x6c-\x6f]\x00\xb8", data):       # the upper bytes of str w, [x, 6]!, which is 0xb8006c00 | x << 5 | w
        at = match.start() - 5
        if at < 0 or at % 4 or at + 16 > len(data):
            continue
        a, b, c, d = words[at // 4:at // 4 + 4]
        w, x, place = a & 31, b >> 5 & 31, a >> 10 & 0xfff
        if (a & 0xffc003e0) == 0xb94003e0 and b == 0xb8006c00 | x << 5 | w and c & ~31 == 0x794003e0 | (2 * place + 2) << 10 and d == 0x79000800 | x << 5 | c & 31:
            found.append((at, w, c & 31, x, place))
    return found


def corrected(kernel):
    """A copy of the kernel with the two arguments as they should be"""
    data = bytearray(open(kernel, "rb").read())
    found = fault(data)
    if len(found) != 1:
        raise SystemExit(f"the place in ether_inet_input() is not there once but {len(found)} times")
    at, w, v, x, place = found[0]
    struct.pack_into("<4I", data, at, 0xb8406c00 | x << 5 | w, 0xb90003e0 | place << 10 | w, 0x79400800 | x << 5 | v, 0x790003e0 | (2 * place + 2) << 10 | v)
    copy = OUT + "/kc-corrected.development"
    with open(copy, "wb") as f:
        f.write(data)
    return copy


def run(kind):
    kernel = OUT + "/kc.development"
    booted, files = net.machine(f"{OUT}/arp-{kind}", {"no-aging": "arpbase=0", "hold": "arphold=1024"}.get(kind, ""), corrected(kernel) if kind == "corrected" else kernel, 1500)
    try:
        with booted as m:
            m.wait_for(r"net: done: .*failed|panic\(", 1450)
            return m.text()
    finally:
        for path in files:
            os.remove(path)


def judge(kind, text):
    bad = []
    value = lambda pattern: int(found[1]) if (found := re.search(pattern, text)) else None
    dropped = [int(n) for n in re.findall(r"arp: \d+ s: .*dropped (\d+)", text)]
    print(f"\n{kind}:")
    for line in re.findall(r"arp: .*", text):
        if not re.search(r" s: .*dropped 0 questions 0 ", line):
            print("   ", line.strip())
    if "panic(" in text or not re.search(r"net: done: \d+ ok, 0 failed", text) or len(dropped) != 42:
        bad.append("it did not run to its end")
    bursts = sum(n > 0 for n in dropped)
    if kind == "as-is" and bursts < 2:
        bad.append(f"the fault does not show: {bursts} bursts of drops")
    if kind != "as-is" and bursts != 0:
        bad.append(f"{bursts} bursts of drops")
    if (value(r"moved with a word: (-?\d+)") or -1) < 0 and "moved with a word: 0 ms" not in text:
        bad.append("a new address that was announced was not taken")
    if value(r"then with a word: (-?\d+)") == -1:
        bad.append("nor was it later, after one that was not announced")
    if value(r"moved without a word: (-?\d+)") == -1 and kind != "no-aging":
        bad.append("a new address that was not announced was never found")
    if (value(r"gone: (-?\d+)") == -1) != (kind == "no-aging"):
        bad.append("a host that is gone was noticed, or was not, other than expected")
    print("    " + ("FAILED: " + "; ".join(bad) if bad else "ok"))
    return not bad


if __name__ == "__main__":
    kinds = sys.argv[1:] or ["as-is", "no-aging", "hold", "corrected"]
    if ("given" in kinds) != ("KERNEL" in os.environ) or ("given" in kinds and len(kinds) > 1):
        raise SystemExit("KERNEL=<file> belongs to `given`, and that is alone")
    net.build("arp.c")
    if "given" not in kinds and not fault(bytearray(open(OUT + "/kc.development", "rb").read())):
        print("this kernel does not have the fault, as that of github.com/pitayaOS/xnu since December 2026: it is held to what is asked of a corrected one, as it is")
        kinds = list(dict.fromkeys("given" if kind in ("as-is", "corrected") else kind for kind in kinds))
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        texts = list(pool.map(run, kinds))
    sys.exit(not all([judge(kind, text) for kind, text in zip(kinds, texts)]))
