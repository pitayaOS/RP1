#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""qemu-test.py [options]: boots the kext in QEMU, which has no RP1. A part of the guest's memory stands for RP1 and the PCIe bridge,
with the GEM's module number in it, so on RP1's nub the kext does all of its start that needs no answer: match, rings, registers,
the PHY's reset. Then no PHY answers, and it must give up cleanly. Afterwards QEMU's monitor tells what it and the base wrote. Three more nodes are
faulty on purpose; they are outside of RP1's node, which a good one of them must be refused for. `options` is for the boot-arg rp1eth. Needs Tools/build.sh and Tools/Ethernet/kc.sh. Not tested this way: packets, interrupts, the link."""
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.dont_write_bytecode = True
sys.path[:0] = [os.path.join(ROOT, "../Shared"), os.path.join(ROOT, "Tools/RP1")]
import qemu
import tree

OPTIONS = int(sys.argv[1]) if len(sys.argv) > 1 else 0
os.chdir(ROOT)
os.makedirs("build/qemu", exist_ok=True)
RP1, BRIDGE, MIP = 0x42000000, 0x42420000, 0x42430000  # below the kernel, as in qemu-net.py
NODE = open("DeviceTree/ethernet-rp1.dtsi").read()
BESIDE = re.sub(r"(?m)^    ", "", re.sub(r"(?m)^ {16}(reg|clocks|pins|interrupts|interrupt-parent|replaces|needs-dma)\b.*\n", "", NODE))


def node(name, address="", text=BESIDE):
    text = text.replace("ethernet {", f"{name} {{").replace('name = "ethernet"', f'name = "{name}"')
    text, found = re.subn(r"local-mac-address = .*", address and f"local-mac-address = [{address}];", text)
    assert found == 1
    return text


good, empty = "2c cf 67 01 02 03", "00 00 00 00 00 00"
rp1, found = re.subn(r"dma-devices = <.*?>;", "dma-devices = <0x100000 2>;", tree.rp1(node("gem0", good, NODE)))  # there are no xHCIs here
assert found == 1
rp1, found = re.subn(r"\bregisters = <.*?>;", f"registers = <{RP1:#x} 0x0 0x400000 0x0  {RP1 + 0x410000:#x} 0x0 0x4000 0x0  {BRIDGE:#x} 0x0 0xc000 0x0  {MIP:#x} 0x0 0x4000 0x0>;", rp1, flags=re.S)
assert found == 1
nodes = [rp1, node("gem1", good), node("gem2"), node("gem3", empty)]

# What must be there afterwards
LOOKS = {BRIDGE + 0x402C: ("window 1", 0x15), BRIDGE + 0x4030: ("its bus address", 0x10), BRIDGE + 0x40AC: ("its remap", 1),
         RP1 + 0x18068: ("the clock undivided", 1), RP1 + 0xD4024: ("GPIO32, the reset released", 0xF09F), RP1 + 0xF4014: ("its pad", 0x56),
         RP1 + 0x100000: ("only the PHY's way open after giving up", 0x10),
         RP1 + 0x100004: ("the configuration", 0x005A0543), RP1 + 0x10002C: ("no interrupts", 0xFFFFFFFF)}
words = {0: 0x20001927, 0x1000FC: 0x00070109, 0x100008: 4, 0x18068: 5, 0x104014: 0x80}  # RP1, module, PHY idle, divider, CLKGEN
words |= {BRIDGE - RP1 + 0x8000 + at: value for at, value in {0: 0x00011DE4, 4: 0x00100006, 0x10: 0x00410000, 0x34: 0xB0, 0xB0: 0x003C0011}.items()}  # its configuration space
memory = bytearray(MIP + 0x4000 - RP1)
for offset, value in words.items():
    struct.pack_into("<I", memory, offset, value)
with open("build/qemu/rp1", "wb") as f:
    f.write(memory)

with qemu.boot("build/kc/ethernet.development", "build/qemu/log", nodes=nodes, cpus=4, args=f"{qemu.MAC_ARGS} cpus=4 rp1eth={OPTIONS}", monitor=True,
               qemu_args=["-device", f"loader,file={ROOT}/build/qemu/rp1,addr={RP1:#x},force-raw=on"], timeout=120) as m:
    m.wait_for("hello from user space", 100)
    # gem0 may end its start after user space has begun: with no PHY in QEMU each of its looks at the PHY waits for its limit
    m.wait_for(r"RP1Ethernet: (no PHY|.*ready)", 60)
    m.wait_for(r"\Z.\A", 2)  # nothing: the moment for gem0 to end after the log line
    text = m.text()
    said = {at: m.monitor(f"xp /1wx {at:#x}") for at in LOOKS}

failed = 0


def check(what, ok):
    global failed
    failed += not ok
    print("ok    " if ok else "FAILED", what)


for line in re.findall(r".*RP1Ethernet: .*", text):
    print("      ", line)
check("user space runs", "hello from user space" in text)
check("no panic", "panic(" not in text)
check("gem0: GEM found, no PHY", "RP1Ethernet: no PHY (00000000)" in text)
check("gem1: a node outside of RP1's is refused", "RP1Ethernet: gem1: not on a nub of RP1: its node has to be below RP1's" in text)
check("gem2: no address is refused", "no local-mac-address" in text)
check("gem3: an address that nobody filled in is refused", "local-mac-address 00:00:00:00:00:00 is no station's" in text)
for at, (what, value) in LOOKS.items():
    got = re.search(r":\s*0x([0-9a-f]{8})\b", said[at])
    check(f"{what}: {got[1] if got else said[at]!r}", got is not None and int(got[1], 16) == value)
sys.exit(failed > 0)
