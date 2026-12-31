#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""cache-test.py [--elsewhere] [collection] | --planted: are the processor's caches looked after for each USB transfer? A Pi's PCIe does not see them, and QEMU has none, so a driver that forgets it is right here and
fails there. cache-plugin.cpp writes down what the kernel cleans and flushes, QEMU's trace which memory the controllers were given and when a transfer ended, both into one file. The rules:
  before    all of the memory has been cleaned since its last transfer ended, or what the processor wrote may still be in the cache
  after     what a device has sent is flushed before the same memory is used again, or before the end, or a program may read old bytes from the cache
The machine starts from a USB disk with a keyboard and a mouse beside it, as in smoke-test.py: descriptors, reports, commands, blocks and their status. --elsewhere: on another computer of the
queue's, with the plugin that plugin-linux.sh builds; the trace then comes with the log.
--planted, for macOS 26: the driver is built once more without the line that has Apple's small buffers prepared anew for each transfer; this must find it. For macOS 27 the same is a collection whose
RP1RequestPool.cpp says kMapped in place of kNonCoherent: the test has to fail. Not tested this way: isochronous transfers, and what lies in one cache line with the data (line.c does that on a Pi).
Needs Tools/build.sh, Tools/XHCI/kc.sh disk, and Homebrew's qemu and glib."""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)
sys.dont_write_bytecode = True
sys.path.insert(0, "Tools/XHCI")
import usb_machine

PLUGIN, WINDOW, LINE = "build/plugins/cache-plugin.dylib", 0x10_0000_0000, 64
THERE = ROOT + "-cache"
ANEW = "        command->complete(false, false);\n"
EVENTS = "usb_xhci_ep_kick", "usb_xhci_fetch_trb", "usb_xhci_queue_event"
KICK = re.compile(r"usb_xhci_ep_kick slotid (\d+), epid (\d+)")
FETCH = re.compile(r"usb_xhci_fetch_trb addr 0x([0-9a-f]+), (TR_NORMAL|TR_DATA|TR_ISOCH), p 0x([0-9a-f]+), s 0x([0-9a-f]+), c 0x([0-9a-f]+)")
DONE = re.compile(r"usb_xhci_queue_event .*ER_TRANSFER, .*p 0x([0-9a-f]+), s 0x([0-9a-f]+), c 0x([0-9a-f]+)")
CACHE = re.compile(r"CACHE ([CF]) 0x([0-9a-f]+) 0x([0-9a-f]+)")


def judge(lines):
    """What is wrong in such a file, and how much there was to look at"""
    cleaned, ended, owed = {}, {}, {}                       # each cache line: when it was cleaned last, when its last transfer ended, what still has to be flushed
    under_way, faults, counts = [], [], {"in": 0, "out": 0, "bytes": 0}
    key = None
    for now, text in enumerate(lines):
        if m := CACHE.search(text):
            for line in range(int(m[2], 16), int(m[2], 16) + int(m[3], 16), LINE):
                cleaned[line] = now
                if m[1] == "F":
                    owed.pop(line, None)
        elif m := KICK.search(text):
            key = int(m[1]), int(m[2])
        elif m := FETCH.search(text):
            at, kind, data, status, control = int(m[1], 16), m[2], int(m[3], 16) - WINDOW, int(m[4], 16), int(m[5], 16)
            length = status & 0x1FFFF
            if length == 0 or control >> 6 & 1:             # nothing, or the bytes are in the block itself
                continue
            inward = bool(control >> 16 & 1) if kind == "TR_DATA" else bool(key[1] & 1)
            touched = range(data & ~(LINE - 1), data + length, LINE)
            what = f"{'from' if inward else 'to'} slot {key[0]}, endpoint {key[1]}, {length} bytes at {data:#x}"
            if any(line in owed for line in touched):
                faults.append((now, f"used again before it was flushed: {what}"))
                for line in touched:
                    owed.pop(line, None)
            if any(cleaned.get(line, -1) <= ended.get(line, -1) for line in touched):
                faults.append((now, f"not cleaned: {what}"))
            counts["in" if inward else "out"] += 1
            counts["bytes"] += length
            under_way.append((key, at, inward, touched, what))
        elif m := DONE.search(text):
            block, control = int(m[1], 16), int(m[3], 16)
            whose = control >> 24, control >> 16 & 0x1F
            mine = [i for i, t in enumerate(under_way) if t[0] == whose and abs(t[1] - block) < 1 << 16]      # the two controllers count their slots alike, but their rings are apart
            last = max((i for i in mine if under_way[i][1] == block), default=None)
            for i in reversed([i for i in mine if last is not None and i <= last]):
                _, _, inward, touched, what = under_way.pop(i)
                for line in touched:
                    ended[line] = now
                    if inward:
                        owed[line] = now, what
    for since, what in sorted(set(owed.values())):
        if since < len(lines) - 5000:                       # what ended just now may be flushed in a moment
            faults.append((since, f"never flushed: {what}"))
    return faults, counts


def examples():
    """Does judge() see each fault, and nothing in what is right?"""
    kick, fetch = "usb_xhci_ep_kick slotid 1, epid 3, streamid 0", "usb_xhci_fetch_trb addr 0x1000001000, TR_NORMAL, p 0x1000002010, s 0x00000040, c 0x00000421"
    done, clean, flush = "usb_xhci_queue_event v 0, idx 1, ER_TRANSFER, CC_SUCCESS, p 0x0000001000001000, s 0x01000000, c 0x01038001", "CACHE C 0x2000 0x80", "CACHE F 0x2000 0x80"
    rest = ["-"] * 6000
    good = [clean, kick, fetch, done, flush]
    assert not judge(good + good + rest)[0]
    assert "not cleaned" in judge(good[1:] + rest)[0][0][1]
    assert "not cleaned" in judge([*good[:4], "CACHE C 0x2000 0x40", kick, fetch, done, flush] + rest)[0][-1][1]            # one of two lines
    assert "used again" in judge(good[:4] + good + rest)[0][0][1]
    assert "never flushed" in judge(good[:4] + rest)[0][0][1]
    assert not judge([clean, kick.replace("epid 3", "epid 2"), fetch, done.replace("c 0x0103", "c 0x0102")] + rest)[0]      # to a device: nothing to flush


def planted():
    """The disk's collection with a driver that lacks the line"""
    subprocess.run(["git", "worktree", "remove", "--force", THERE], capture_output=True)
    subprocess.run(["git", "worktree", "add", "-q", "--detach", THERE, "HEAD"], check=True)
    try:
        path = THERE + "/RP1XHCI/RP1XHCI.cpp"
        with open(path) as f:
            text = f.read()
        assert text.count(ANEW) == 1
        with open(path, "w") as f:
            f.write(text.replace(ANEW, ""))
        for command in (["Tools/build.sh", "RP1", "XHCI"], ["bash", "Tools/XHCI/kc.sh", "disk", "cacheless"]):
            done = subprocess.run(command, cwd=THERE, capture_output=True, text=True)
            if done.returncode:
                sys.exit((done.stdout + done.stderr)[-3000:])
        os.makedirs("build/kc", exist_ok=True)
        os.replace(f"{THERE}/build/kc/cacheless.development", "build/kc/cacheless.development")
    finally:
        subprocess.run(["git", "worktree", "remove", "--force", THERE], check=True)
    return "build/kc/cacheless.development"


def main():
    examples()
    elsewhere = "--elsewhere" in sys.argv[1:]
    words = [word for word in sys.argv[1:] if word != "--elsewhere"]
    if not elsewhere:
        glib = subprocess.run(["pkg-config", "--cflags", "--libs", "glib-2.0"], check=True, capture_output=True, text=True).stdout.split()
        os.makedirs("build/plugins", exist_ok=True)
        subprocess.run(["clang++", "-std=gnu++20", "-O2", "-Wall", "-Werror", "-shared", "-undefined", "dynamic_lookup", "-I/opt/homebrew/include", *glib, "-o", PLUGIN, "Tools/XHCI/cache-plugin.cpp"], check=True)
    word = words[0] if words else "build/kc/disk.development"
    kernel = planted() if word == "--planted" else word
    name = f"build/logs/cache-{os.path.basename(kernel).split('.')[0]}"
    disk, trace = name + ".img", os.path.abspath(name + ".trace")
    if elsewhere:                                           # no file of QEMU's there comes back, but its stderr does, into the log
        trace, notes = os.path.abspath(name + ".log"), ["-plugin", f"file={os.path.abspath(PLUGIN.replace('.dylib', '.so'))}", "-d", ",".join(["plugin", *[f"trace:{e}" for e in EVENTS]])]
    else:
        notes = ["-plugin", f"file={os.path.abspath(PLUGIN)}", *[a for e in EVENTS for a in ("-trace", e)], "-d", "plugin", "-D", trace]
    usb_machine.small_disk(disk)
    try:
        with usb_machine.boot(kernel, name + ".log", ["usb-storage,drive=stick", "usb-kbd", "usb-mouse,bus=second.0"], "rd=disk0",
                              ["-drive", f"if=none,id=stick,format=raw,file={disk}", *notes],
                              cpus=4, ramdisk=None, timeout=400) as m:
            there = m.wait_for("hello from user space", 380)
    finally:
        usb_machine.remove_disk(disk)
    with open(trace, errors="replace") as f:
        faults, counts = judge(f.read().splitlines())
    print(f"{counts['in']} pieces from devices, {counts['out']} to devices, {counts['bytes']} bytes; {len(faults)} faults", *[what for _, what in faults[:8]], sep="\n    ")
    if word == "--planted":
        found = len(faults) > 20
        print("ok: the planted fault is found" if found else "FAILED: the planted fault is not found")
        return not found
    ok = there and not faults and counts["in"] > 50 and counts["out"] > 20
    print("ok" if ok else "FAILED")
    if ok and not elsewhere:
        os.remove(trace)
    return not ok


if __name__ == "__main__":
    sys.exit(main())
