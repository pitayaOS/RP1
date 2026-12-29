#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""qemu-test.py: boots both built kexts in QEMU (../Shared) with RP1 made of memory, and looks at what was written there.

QEMU has no RP1. The node in the device tree says where RP1 is, so here it names spare memory that holds what matters of the registers;
QEMU's monitor reads it back. Not tested this way: PCIe, set and clear aliases, real clocks and pins. Needs Tools/build.sh."""
import os
import re
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(ROOT, "../Shared"))
import qemu

BASE, BRIDGE, TABLE, MIP = 0x42000000, 0x42400000, 0x42410000, 0x42420000  # RAM that neither the harness nor the kernel uses
# A busy Mac stops QEMU's cores for longer than the 48 ms after which the kernel takes a spinlock for dead. Three seconds are enough to
# tell the two apart: 37 of 200 boots under load panicked without this, none of 200 with it.
ARGS = "cpus=4 slto_us=3000000 tlto_us=3000000"
PRODUCTS = "build/xcode/Build/Products/Release/"
LOG, TEST = "RP1: ", "RP1Test: "


def device(name, properties, children=""):
    return f'rp1-{name} {{ name = "rp1-{name}"; compatible = "xcr,rp1-test"; {properties} {children} }};\n'


# Nodes as in DeviceTree/, but for the test driver
GOOD = (device("spi", "reg = <0x50000 0x4000 0xd0040 0x8>; pins = <8 0xf09f 0x73 9 0x80 0xca 10 0x80 0x73 11 0x80 0x73>; replaces = \"no-such-node\", \"nor-this\";"
               " test-write = <1 4 0xe09f>;", 'flash { name = "flash"; compatible = "xcr,nothing"; };')
        + device("fan", "reg = <0x9c000 0x4000 0xd8058 0x8 0xf8030 0x4>; clocks = <0x88 1 0x8c 0 0x84 0x840>; test-write = <0 0x50 0x5a5>;"))
BAD = {"console": ("reg = <0x30000 0x1000>;", "touches what is not a device's"),
       "console-pin": ("reg = <0x34000 0x4000>; pins = <14 0x80 0x56>;", "a pin of the console"),
       "second-spi": ("reg = <0x50000 0x4000>;", "another device has one of its registers"),
       "clock": ("reg = <0x38000 0x4000>; clocks = <0x54 1>;", "not on the list"),
       "old-one": ('reg = <0x3c000 0x4000>; replaces = "wdt";', "another driver's node `wdt` is there too"),
       "old-two": ('reg = <0x60000 0x4000>; replaces = "no-such-node", "wdt";', "rp1-old-two: refused: another driver's node `wdt` is there too"),
       "gic": ("reg = <0x40000 0x4000>; interrupts = <0xa6 0 0x80 0>; interrupt-parent = <2>;", "its `interrupt-parent` is not RP1"),
       "console-line": ("reg = <0x44000 0x4000>; interrupts = <25 1>; interrupt-parent = <3>;", "a line that is not a device's"),
       "memory": ("reg = <0x300000 0x1000>; needs-dma;", "it needs a way to memory"),
       "empty": ("", "it has no `reg`")}


def node(children):
    """DeviceTree/rp1.dtsi with the test's addresses, and its children or the test's."""
    text = open("DeviceTree/rp1.dtsi").read()
    cells = f"{BASE:#x} 0x0 0x400000 0x0  {TABLE:#x} 0x0 0x4000 0x0  {BRIDGE:#x} 0x0 0xc000 0x0  {MIP:#x} 0x0 0x4000 0x0"
    text, found = re.subn(r"\bregisters = <.*?>;", f"registers = <{cells}>;", text, flags=re.S)
    assert found == 1
    if children is None:
        text = text.replace('test-cooling = "RP1Fan";', "")  # no fan here: see qemu-siblings.py
        return text.replace("test-load = <10000>", "test-load = <5000>").replace("test-raise", f"test-fake = <{BASE:#x} 0x0>; test-raise")
    return text[:text.index("// A level, at PWM0")] + children + "        };\n"


def image(chip):
    memory = bytearray(0x424000)
    words = {0: chip, 0x200000: 0x01100020, 0x200020: 0, 0x200024: 1, 0x300000: 0x01100020, 0x300020: 1, 0x300024: 0, 0x100000: 0x10,
             0xD0044: 0x9F, 0xD005C: 0x9F, 0x9C050: 0x123, 0x98018: 0x77, 0x30030: 0x301,
             # the configuration space: BARs 0 and 1, one capability at 0xb0, MSI-X with 61 entries in BAR 0
             0x408000: 0x00011DE4, 0x408010: 0x80410000, 0x408014: 0x80000000, 0x408034: 0xB0, 0x4080B0: 0x003C0011, 0x4080B4: 0,
             0x408004: 0x00100146, 0x4040AC: 1, 0x404034: 0x15, 0x4040B4: 1,
             # the ways to devices, made up: bus 4 GiB times 4 for the CPU's 0x1c_0000_0000, and what the port lets down
             0x404010: 4, 0x404070: 0xFFF00000, 0x404080: 0x1C, 0x404084: 0x1E, 0x400020: 0xFFF00000, 0x400028: 4}
    for offset, value in words.items():
        struct.pack_into("<I", memory, offset, value)
    return memory


def read(machine, size):
    """The memory that stands for RP1, through QEMU's monitor: the machine may run on another computer, and a file that QEMU writes is there"""
    memory = bytearray()
    while len(memory) < size:
        count = min(4096, (size - len(memory)) // 4)
        lines = machine.monitor(f"xp /{count}wx {BASE + len(memory):#x}").splitlines()
        words = [int(word, 16) for line in lines for word in line.partition(":")[2].split()]
        if len(words) != count:
            raise RuntimeError(f"the monitor told {len(words)} words of {count} at {BASE + len(memory):#x}")
        memory += struct.pack(f"<{count}I", *words)
    return bytes(memory)


def run(name, children, chip, lines, changed, words=(), ignore=(), wrong="FAILED|WRONG|CANNOT|NOT ON", args="", never="(?!)"):
    before = image(chip)
    for offset, value in words:
        struct.pack_into("<I", before, offset, value)
    log = f"build/logs/{name}.log"
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "registers")
        open(path, "wb").write(before)
        with qemu.boot("build/kc/rp1.development", log, nodes=[node(children)], cpus=4, args=f"{ARGS} {args}", monitor=True, timeout=120,
                       qemu_args=["-device", f"loader,file={path},addr={BASE:#x},force-raw=on"]) as m:
            m.wait_for(re.escape(lines[-1]), 60)
            time.sleep(4)
            after = read(m, len(before))
            text = m.text()
    problems = [f"not in the log: {line}" for line in lines if line not in text]
    problems += [line for line in text.splitlines() if "panic(" in line or re.search(never, line) or ("RP1Test" in line and re.search(wrong, line))]
    got = {o: struct.unpack_from("<I", after, o)[0] for o in range(0, len(before), 4) if after[o:o + 4] != before[o:o + 4] and o not in ignore}
    if got != changed:
        problems.append("registers: " + ", ".join(f"{o:#x}: {got.get(o, 'unchanged')} not {changed.get(o, 'unchanged')}"
                                                  for o in sorted(set(got) ^ set(changed) | {o for o in got if changed.get(o) != got[o]})))
    print(f"{name}: {'ok' if not problems else 'FAILED, see ' + log}", *problems, sep="\n    " if problems else "", flush=True)
    return not problems


PINS = {0xD0044: 0xF09F, 0xF0024: 0x73, 0xD004C: 0x80, 0xF0028: 0xCA, 0xD0054: 0x80, 0xF002C: 0x73, 0xD005C: 0x80, 0xF0030: 0x73}
CLOCKS = {0x18088: 1, 0x18084: 0x840}
WINDOW = {0x40402C: 0x15, 0x404030: 0x10}
MESSAGES = {0x40403C: 0xFFFFF01C, 0x404040: 0xFF, 0x4040C0: MIP >> 32, 0x4040BC: MIP | 1, 0x4080B0: 0x803C0011,
            0x420020: 0xFFFFFFFF, 0x420030: 0xFFFFFFFF, 0x420060: 0xFFFFFFFF, 0x420070: 0xFFFFFFFF}
MESSAGES = {offset: value for offset, value in MESSAGES.items() if value}


def entry(line):
    return {0x410000 + 16 * line + 4 * i: value for i, value in enumerate((0xFFFFF000, 0xFF, line)) if value}


def aliases(*lines):
    """What is written to set and clear bits stays there in memory, unless the fake RP1 took it."""
    return {0x108008 + alias + 4 * line for alias in (0x800, 0xC00) for line in lines}


# Before the way opens every line but the console's is masked in the table, and so is each again that a driver gives back
SILENT = {0x410000 + 16 * line + 12: 1 for line in range(61) if line != 25}


def lines(*those):
    """The registers of these lines, which the fake RP1 does not read: what a driver has left there"""
    return {0x108008 + 4 * line for line in those}


FOUND = [LOG + "RP1 (20001927)", "found: index 0, command 00100146", "found: window 2 00000015 00000000 -> 00000001 00000000", "found: xHCI at 0x200000 is quiet",
         "found: way 0 to devices: bus 00000000 00000004, base and limit fff00000, 0000001c 0000001e",
         "found: the port's ranges fff00000, 00000000 00000004 00000000; RP1's BARs 80410000 80000000 00000000",
         "found: xHCI at 0x300000 RUNS", "found: GEM at 0x100000 is quiet"]
TESTED = ["line 5, a level", "line 4, an edge", "rp1-test-level: event source: 200 rounds", "rp1-test-level: a filter that says no: 200 rounds",
          "rp1-test-edge: a filter that says no: 200 rounds", "rp1-test-level: under load: ", "rp1-test-edge: under load: ", "rp1-test-level: passed", "rp1-test-edge: passed", "3 finished"]
# The load asks for the fan's driver, which is not in this collection
UNCOOLED = device("hot", "reg = <0x98000 0x4000>; interrupts = <5 1>; interrupt-parent = <3>; test-raise = <0 0x5c 1>; test-load = <5000>;"
                  f" test-cooling = \"RP1Fan\"; test-fake = <{BASE:#x} 0x0>;")
# An xHCI that halts as soon as it is told to, as memory does not: its status says so from the start
HALTS = [(0x300024, 1)]
DMA = device("usb", "reg = <0x300000 0x100000>; needs-dma;") + device("plain", "reg = <0x54000 0x4000>;")

os.chdir(ROOT)
os.makedirs("build/logs", exist_ok=True)
subprocess.run(["../Shared/kc.sh", "build/kc/rp1", "--kext", PRODUCTS + "RP1.kext", "--kext", PRODUCTS + "RP1Test.kext"], check=True)
results = [
    # The nodes that are meant for the Pi
    run("as-on-the-pi", None, 0x20001927, FOUND + ["the way for interrupts is open", LOG + "3 of 3 devices published", "rp1-test-read: passed", "0x4209c050 is 00000123"] + TESTED,
        MESSAGES | SILENT | entry(5) | entry(4), ignore=aliases(4, 5) | lines(4, 5)),
    run("devices", GOOD + "".join(device(n, p) for n, (p, _) in BAD.items()), 0x20001927,
        FOUND + [f"rp1-{n}: refused: " for n in BAD] + [why for _, why in BAD.values()]
        + ["100 ms after the halt: xHCI at 0x300000 RUNS", "500 ms later: xHCI at 0x300000 RUNS", "no way to memory: a device that the firmware left running does not stop", LOG + f"2 of {2 + len(BAD)} devices published", "rp1-spi: passed", "rp1-fan: passed"],
        PINS | CLOCKS | {0x300020: 0}),
    run("memory", DMA, 0x20001927, ["xHCI at 0x300000 RUNS", "the way to memory is open", LOG + "2 of 2 devices published",
                                    "rp1-usb: on a nub, 1 ranges, memory at 0x1000000000, 0x1000000000 bytes", "rp1-plain: passed", "rp1-usb: passed"],
        WINDOW | {0x300020: 0}, words=HALTS),
    # A loader that gives macOS the memory below the kernel halts both controllers first, and RP1 may not write until the driver says so
    run("halted-by-the-loader", DMA, 0x20001927, ["found: index 0, command 00100142", "xHCI at 0x200000 is quiet, control 0000000c", "xHCI at 0x300000 is quiet, control 0000000c",
                                                  "the way to memory is open", LOG + "2 of 2 devices published", "rp1-plain: passed", "rp1-usb: passed"],
        WINDOW | {0x408004: 0x146}, words=[(0x200020, 0xC), (0x300020, 0xC), (0x300024, 1), (0x408004, 0x00100142)]),
    # A USB controller that is refused after its ports have lost their power, and a log that tells little: the cut has to be made all the same, and be taken back
    run("cut-with-a-short-log", device("usb", "reg = <0x300000 0x100000>; clocks = <0x54 1>; needs-dma;"), 0x20001927,
        ["rp1-usb: refused: ", "no USB controller has the ports' power: it is as it was", LOG + "0 of 1 devices published"], WINDOW | {0x300020: 0}, words=HALTS, args="pilog=1"),
    # Another driver has the USB controller: its ports keep their power
    run("another-drivers-usb", device("usb", 'reg = <0x300000 0x100000>; replaces = "wdt"; needs-dma;'), 0x20001927,
        ["another driver's node `wdt` is there too", LOG + "0 of 1 devices published"], {}, never="without power|has the ports' power"),
    run("no-fan", UNCOOLED, 0x20001927, ["rp1-hot: no load: WRONG: the fan's driver does not run", "rp1-hot: FAILED"],
        MESSAGES | SILENT | entry(5), ignore=aliases(5) | lines(5), wrong=r"(?!)"),
    run("no-answer", GOOD, 0xFFFFFFFF, [LOG + "RP1 does not answer"], {}),
]
sys.exit(not all(results))
