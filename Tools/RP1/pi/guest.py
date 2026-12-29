# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""guest.py: macOS in QEMU with RP1's drivers on nubs, to try a job there before it goes to the Pi. The controllers are QEMU's, with a keyboard on each and a
mouse; the fan is memory, with one temperature; there is no GEM and no flash chip. The job is typed into macOS's shell, as base64.

    with guest.boot("build/kc/mac.development", "build/logs/x.log", "x") as m:
        guest.deliver(m, "job.tgz", "/tmp/j")

Needs Tools/build.sh, Tools/XHCI/kc.sh mac, and in PLAYGROUND, the folder of the system for the Pi, disk/macos-layout12.img: a disk with macOS 26.5."""
import base64
import contextlib
import hashlib
import itertools
import os
import re
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path[:0] = [os.path.join(ROOT, "Tools/XHCI")]
import usb_machine

IMAGE = os.path.join(os.environ.get("PLAYGROUND", ""), "disk/macos-layout12.img")


USB = "usb-kbd", "usb-mouse", "usb-kbd,bus=second.0,id=pulled"


@contextlib.contextmanager
def boot(kernel, log, name, every=True, timeout=1800, qemu_args=(), args="", usb=USB, **options):
    """The machine once macOS's shell answers. `name` is that of its own copy of macOS's disk, so that several can run at once"""
    mac = f"{ROOT}/build/mac/job-{name}.img"
    usb_machine.qemu.clone_disk(IMAGE, mac, once=True)
    try:
        with usb_machine.boot(kernel, log, list(usb), f"dk=0 {args}", cpus=4, every=every, ramdisk=None, virtio=[mac],
                              boot_uuid=usb_machine.qemu.MAC_UUID, timeout=timeout, monitor=True, typed=True, qemu_args=qemu_args, **options) as m:
            if not m.wait_for("shell inside", 1200):
                raise RuntimeError(f"no shell, see {log}")
            time.sleep(15)
            yield m
    finally:
        with contextlib.suppress(FileNotFoundError):        # gone already if the machine ran elsewhere
            os.remove(mac)


DELIVERIES = itertools.count(1)


def deliver(m, archive, folder):
    """Unpacks the archive in a new folder there, and makes it the shell's"""
    lines = base64.encodebytes(open(archive, "rb").read()).decode().splitlines()
    d = next(DELIVERIES)                            # wait_for looks in the whole log, and an earlier archive may have had the same piece
    m.type("\x03")                                  # whatever still runs there
    time.sleep(1)
    for attempt in range(1, 6):                     # this line can lose characters too, and the archive then lay in another folder
        m.type(f"stty -echo; rm -rf {folder}; mkdir {folder}; cd {folder}; echo FOLDER-{d}-{attempt}-$(pwd -P)\r")
        if m.wait_for(rf"FOLDER-{d}-{attempt}-(/private)?{re.escape(folder)}\s", 6 * 2 ** attempt):
            break
        m.type("\x03")
        time.sleep(1)
    else:
        raise RuntimeError(f"{folder} could not be made there")
    pieces = ["\n".join(lines[i:i + 8]) + "\n" for i in range(0, len(lines), 8)]     # less than the terminal's queue at a time
    sums = [hashlib.md5(piece.encode()).hexdigest() for piece in pieces]

    def send(i, attempts):
        piece = pieces[i]
        for n, attempt in enumerate(attempts):      # the console loses characters while macOS is busy; and on a busy Mac the answer takes longer than 6 s
            m.type(f"cat > p{i:03} <<E\r" + piece.replace("\n", "\r") + f"E\rP=$(md5 -q p{i:03}); echo PIECE-{d}-{i}-{attempt}-$P\r")
            if m.wait_for(f"PIECE-{d}-{i}-{attempt}-{sums[i]}", 6 * 2 ** min(n, 4)):
                return
            m.type("\x03")                          # out of a here-document whose end was lost
            time.sleep(1)
        raise RuntimeError(f"the job did not arrive, piece {i}")

    for i in range(len(pieces)):
        send(i, range(6))
    # A piece that came late was sent again, and the second one may have been harmed after the first was found right. So all are looked at once more
    for again in range(1, 6):
        m.type(f"echo; echo SUMS-{d}-{again}; md5 -q p???; echo SUMS-END-{d}-{again}\r")
        told = m.wait_for(rf"(?s)\nSUMS-{d}-{again}\n(.*?)SUMS-END-{d}-{again}", 30)
        there = re.findall(r"(?m)^[0-9a-f]{32}$", told[1]) if told else []
        if len(there) != len(sums):                 # a message of the kernel's in between
            wrong = "not known"
            continue
        wrong = [i for i, right in enumerate(sums) if there[i] != right]
        if not wrong:
            break
        for i in wrong:
            send(i, range(10 * again, 10 * again + 6))
    else:
        raise RuntimeError(f"the job arrived, but not whole: pieces {wrong}")
    m.type("cat p??? | base64 -d > a.tgz; tar -xzf a.tgz\r")
    time.sleep(2)
