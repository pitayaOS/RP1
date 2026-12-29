#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""isochronous-test.py [packets]: timed USB transfers, as sound devices and cameras have them, through our controller's driver. In macOS in QEMU isochronous.m sends
numbered packets, one each millisecond, to QEMU's USB sound device, and QEMU writes what arrived into a file, which is compared here byte by byte. Good is: every
packet that macOS calls whole is there once, whole and in order. Then packets of 176 bytes, as with 44.1 kHz: they begin anywhere in a cache line, and no request may be refused for that; QEMU throws them away. A few that are missing on both sides are the emulator's lateness, and are counted.
Not tested this way: the other direction (QEMU has no such device), RP1's own controller, and real time. Needs Tools/build.sh and Tools/XHCI/kc.sh"""
import os
import re
import struct
import subprocess
import sys
import tarfile
import tempfile
import time

os.chdir(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.dont_write_bytecode = True
sys.path.insert(0, "Tools/RP1/pi")
import guest

PACKET = 192
STEADY = os.path.join(os.environ.get("PLAYGROUND", ""), "playground-steady.sh")     # QEMU with a clock that never goes back


def packet(number):
    """The same in isochronous.m"""
    words = [0x4D52, number & 0xFFFF]
    x = (number * 2654435761 + 1) & 0xFFFFFFFF
    for _ in range(PACKET // 2 - 2):
        x = (x * 1664525 + 1013904223) & 0xFFFFFFFF
        words.append(x >> 16)
    return struct.pack(f"<{PACKET // 2}H", *words)


def compare(heard, packets):
    """What a recording has of them: numbers in the order in which they came, and what is neither a packet nor silence"""
    came, strange, at = [], [], 0
    while at + PACKET <= len(heard):
        number = struct.unpack_from("<H", heard, at + 2)[0]
        if heard[at:at + 2] == b"\x52\x4d" and number < packets and heard[at:at + PACKET] == packet(number):
            came.append(number)
            at += PACKET
        else:
            if any(heard[at:at + 4]):
                strange.append(at)
            at += 4                                     # one sample left and right
    return came, strange


def main():
    packets = int(sys.argv[1]) if len(sys.argv) > 1 else 9600
    assert packets % 32 == 0 and packets < 65536
    three = b"".join(map(packet, range(3)))             # does the comparison see a harmed byte, a lost packet and a changed order?
    assert compare(bytes(40) + three, 3) == ([0, 1, 2], []) and compare(three[:200] + b"\xff" + three[201:], 3)[1]
    assert compare(packet(0) + packet(2), 3)[0] == [0, 2] and compare(packet(1) + packet(0), 3)[0] == [1, 0]
    if os.path.exists(STEADY):
        os.environ.setdefault("QEMU", STEADY)
    os.makedirs("build/logs", exist_ok=True)
    with tempfile.TemporaryDirectory() as folder:
        sound, archive = f"{folder}/heard.wav", f"{folder}/a.tgz"
        subprocess.run(["xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=26.0", "-O2", "-fobjc-arc", "-Wall", "-Wextra", "-Werror", "Tools/XHCI/isochronous.m", "-framework",
                        "Foundation", "-framework", "IOKit", "-framework", "IOUSBHost", "-Wl,-x,-dead_strip", "-o", f"{folder}/isochronous"], check=True)
        with tarfile.open(archive, "w:gz") as tar:
            tar.add(f"{folder}/isochronous", "isochronous")
        with guest.boot(os.environ.get("COLLECTION", "build/kc/mac-usb.development"), "build/logs/isochronous.log", "isochronous", timeout=2400,
                        qemu_args=["-audiodev", f"wav,id=snd,path={sound},out.frequency=48000,out.channels=2,out.format=s16"]) as m:
            guest.deliver(m, archive, "/tmp/iso")
            if said := m.monitor(f"device_add usb-audio,audiodev=snd,bus=second.0,id=sound,buffer={PACKET * 1024}").strip():
                print("QEMU:", said)
            time.sleep(20)
            m.type(f"./isochronous {packets}; echo ISO-ENDED $?\r")
            ended = m.wait_for(r"\nISO-ENDED (\d+)", 120 + packets // 50)
            status = ended[1] if ended else "none: it did not end"
            told = re.search(r"ISOCHRONOUS.*", m.text())
            m.type("sleep 8; ./isochronous 960 176; echo SHORT-ENDED $?\r")
            m.wait_for(r"\nSHORT-ENDED (\d+)", 180)
            short = (re.findall(r"ISOCHRONOUS.*", m.text())[1:] or ["nothing"])[0]
            m.monitor("device_del sound")
            time.sleep(3)
        print(told[0] if told else "FAILED: it said nothing, see build/logs/isochronous.log")
        print("176 bytes:", short)
        heard = open(sound, "rb").read()[44:] if os.path.exists(sound) else b""
        if os.environ.get("KEEP"):
            with open(os.environ["KEEP"], "wb") as f:
                f.write(heard)
    came, strange = compare(heard, packets)
    numbers = re.search(r": (\d+) packets, (\d+) whole, (\d+) not", told[0]) if told else None
    whole = int(numbers[2]) if numbers else -1
    order = all(a < b for a, b in zip(came, came[1:]))
    print(f"arrived: {len(came)} packets whole, {'in order' if order else 'NOT IN ORDER'}, {len(strange)} places with something else, {packets - len(came)} missing")
    if status != "0":
        print("exit status", status)
    # Of the short ones none counts as whole, with any version of the driver: QEMU's sound device throws packets of another size away. That macOS and the driver take them is what can be seen here
    ok = re.search(r": 960 packets, .*, 0 requests failed", short) and status == "0" and len(came) == whole and order and not strange and whole >= packets * 0.95
    print("ok" if ok else "FAILED")
    sys.exit(not ok)


if __name__ == "__main__":
    main()
