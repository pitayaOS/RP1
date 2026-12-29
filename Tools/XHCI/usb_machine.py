# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""usb_machine.py: QEMU with two xHCI controllers (xhci.0 and second.0), on top of ../Shared/qemu.py.

    with usb_machine.boot("build/kc/disk.development", "build/logs/x.log", usb=["usb-kbd,id=k0"], monitor=True) as m: ...

**Requests that time out at the start.** Apple's driver repeats the reset of a USB 2 port until 50 ms are over. A real port needs 10 ms for
each; QEMU ends each at once, so there are thousands, each an event. They fill the event ring, and QEMU drops what comes then, which can
be a command's answer: one device fails and is enumerated anew, in about 5 of 100 boots on a busy Mac. USB 3 ports have no such reset;
enumeration-test.py --usb3 shows none in 200 boots.

QEMU's controller is a PCIe device, which our kernel knows nothing about. So code in front of the boot stub does what the Pi's firmware
does for RP1: it gives each controller its address and lets it send its interrupts as messages, edges at the GIC as on the board. Not
tested this way: the interrupts' route, caches (QEMU's DMA is coherent), and hubs (QEMU drops the hub bit of the slot context).

The controllers are devices of RP1's, whose kext has to be in the collection. So there is an RP1 to look at:
  its registers     the 4 MiB of memory of a bochs-display at 0x1000_0000, with the controllers' registers on top at 0x20_0000 and 0x30_0000.
                    What QEMU's controllers lack there is memory too, so the DWC3's registers can be written and read back
  its window        an SMMU shows the controllers the RAM from 0x10_0000_0000, where RP1 sees it, and nowhere else: an address without
                    the window's offset faults
  the firmware      both controllers run when the kernel starts
  the interrupts    QEMU's controllers send them to the GIC themselves. The base registers its lines 31 to 33 and 36 to 38 there, and what it
                    writes to RP1's MSI-X table, the bridge and the MIP is only memory

With every=True RP1's Ethernet, its SPI and the fan are below RP1 too, as on the Pi. There is no GEM and no SPI controller: their
drivers, if they are in the collection, have to say so and give up. The fan's registers and a sensor are memory, with 45.2 degrees and 2400
rotations a minute in it, which is enough for its driver to run.

Beside RP1's node there is `usb-old`, a controller as in a tree from before RP1. The driver has to say so and leave it alone."""
import os
import re
import shutil
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(ROOT, "../Shared"))
sys.path.insert(0, os.path.join(ROOT, "Tools/RP1"))
import qemu
import tree

ECAM, V2M, MSIX = 0x3F000000, 0x08020000, 0x90  # with highmem-ecam=off; the MSI-X capability of qemu-xhci, whose table is in the BAR
RP1, BAR, LINES = 0x10000000, (0x10200000, 0x10300000), (31, 36)  # of the two controllers, PCI devices 1 and 2
INTID = 112, 115  # GICv2m's first SPI is 80
OLD = '''        usb-old {
            name = "usb-old";
            compatible = "raspberrypi,rp1-usb";
        };
'''
BRIDGE, TABLE, MIP, TABLES = 0x42400000, 0x42410000, 0x42420000, 0x42440000  # RAM below the kernel; TABLES: the SMMU's
SMMU = 0x09050000
SENSOR = RP1 + 0x3F0000  # for the fan's driver: the temperature, in a part of RP1's memory that nothing uses


def pci_writes(n):
    """(address, value): BAR 0, memory and bus master on, three MSI-X entries, MSI-X on"""
    config = ECAM + (n + 1 << 15)
    out = [(config + 0x10, BAR[n]), (config + 0x14, 0), (config + 0x04, 0x0406)]
    for i in range(3):
        entry = BAR[n] + 0x3000 + 16 * i
        out += [(entry, V2M + 0x40), (entry + 4, 0), (entry + 8, INTID[n] + i), (entry + 12, 0)]
    return out + [(config + MSIX, 0x8000_0000)]


def smmu_writes():
    """The SMMU (v3) translates for the controllers, stage 1 with 4 KiB granules: 1 GiB at 0 one to one, for their messages to the GIC, and
    at 0x10_0000_0000 + n the RAM at n."""
    streams, context, table = TABLES, TABLES + 0x4000, TABLES + 0x5000
    words = []  # 64 bits each
    for n in (0, 1):  # a stream is a PCI function
        words.append((streams + 64 * (n + 1 << 3), context | 5 << 1 | 1))  # stage 1, valid
    # 39 bits of addresses, the lower half only, 40 bits out, AArch64, faults are reported and end the access
    words += [(context, 25 | 1 << 30 | 1 << 31 | 2 << 32 | 1 << 41 | 1 << 45 | 1 << 46), (context + 8, table)]
    for at, physical in ((0, 0), (65, 1 << 30), (66, 2 << 30)):
        words.append((table + 8 * at, physical | 1 << 10 | 1 << 6 | 1))  # a block of 1 GiB, read and write
    words.append((SMMU + 0x80, streams))
    return [w for at, value in words for w in ((at, value & 0xFFFFFFFF), (at + 4, value >> 32))] + [(SMMU + 0x88, 8), (SMMU + 0x20, 1)]


def rp1_writes():
    """RP1 as RP1 finds it on the Pi, with both controllers left running."""
    screen = ECAM + (3 << 15)
    out = [(screen + 0x10, RP1), (screen + 0x04, 2), (RP1, 0x20001927), (RP1 + 0x9C03C, 2400), (SENSOR + 0x200, 1 << 10 | 736)]
    out += pci_writes(0) + pci_writes(1)
    out += [(BRIDGE + at, value) for at, value in {0x8000: 0x00011DE4, 0x8004: 0x00100146, 0x8010: 0x80000000 + TABLE - RP1, 0x8014: 0x80000000, 0x8034: 0xB0,
                                                 0x80B0: 0x003C0011}.items()]
    for bar in BAR:
        out += [(bar + 0xC120, 0x5533330B), (bar + 0xC110, 0x30C12004), (bar + 0x40, 1)]  # the DWC3's number and control; USBCMD: run
    out += [(RP1 + 0xD8044, 0x85), (RP1 + 0xF8024, 0x56), (RP1 + 0xD804C, 0x85), (RP1 + 0xF8028, 0x56)]    # GPIO 42 and 43: with no function
    return out + smmu_writes()


def stub_prefix(more=()):
    """Does the writes, then falls through. Loads and stores are aligned: the MMU is off."""
    writes = rp1_writes() + list(more)
    end = 8 + 4 * (len(writes) + 1)
    code = [0x10000009 | 8 << 5,            # adr  x9, table
            0xA8C12D2A,                     # 1: ldp x10, x11, [x9], #16
            0xB400000A | 4 << 5,            # cbz  x10, 2f
            0xB900014B,                     # str  w11, [x10]
            0xD5033F9F,                     # dsb  sy
            0x14000000 | (-4 & 0x3FFFFFF),  # b    1b
            0x14000000 | (end - 6),         # 2: b past the table
            0xD503201F]
    return struct.pack("<8I", *code) + b"".join(struct.pack("<2Q", *w) for w in writes) + bytes(16)


def rp1_node(every=False, swapped=False, header=False, mac="02:00:00:00:00:01"):
    """RP1's node with the two controllers of DeviceTree/usb-rp1.dtsi in it, and no test devices. every: Ethernet, SPI
    and the fan too. Two have other names, as the harness drops nodes named ethernet and fan. swapped: the controllers' bus-numbers exchanged. header: RP1Header's node too; "old": as it was
    before the pins had their interrupt and there was a serial port; "free": UART0 and SPI0 are RP1Header's too, as the tree has no flash and says that the kernel has no console there."""
    children = re.sub(r'\busb(\d)( \{|";)', r"xhci\1\2", open(f"{ROOT}/DeviceTree/usb-rp1.dtsi").read())  # the harness refuses usb0 and usb1
    children, found = re.subn(r"bus-number = <([01])>", lambda m: f"bus-number = <{1 - int(m[1])}>" if swapped else m[0], children)
    assert found == 2
    gem = tree.child("ethernet", mac).replace("ethernet {", "gem {").replace('name = "ethernet"', 'name = "gem"')
    fan = tree.child("fan").replace("fan {", "cooler {").replace('name = "fan"', 'name = "cooler"')
    fan, found = re.subn(r"temperature-registers = <.*?>;", f"temperature-registers = <{SENSOR:#x} 0x0 0x1000 0x0>;", fan)
    assert found == 1
    own = tree.child("header") if header else ""
    if header == "old":
        assert own.count("interrupts = <8 1  45 1  20 1  5 1  0 1>;") == own.count("  0x40000 0x4000  0x54000 0x4000  0x98000 0x4000>;") == own.count("clocks = <0x78 1  0x7c 0  0x74 0x840>;") == 1
        own = own.replace("interrupts = <8 1  45 1  20 1  5 1  0 1>;", "interrupts = <8 1>;").replace("  0x40000 0x4000  0x54000 0x4000  0x98000 0x4000>;", ">;").replace("clocks = <0x78 1  0x7c 0  0x74 0x840>;", "")
    if header == "free":
        assert own.count("5 1  0 1>;") == own.count("0x98000 0x4000>;") == 1
        own = own.replace("5 1  0 1>;", "5 1  25 1  19 1  0 1>;").replace("0x98000 0x4000>;", "0x98000 0x4000  0x30000 0x4000  0x50000 0x4000>;")
    nodes = [children, *([gem, *([] if header == "free" else [tree.child("spi")]), fan] if every else []), *([own] if header else [])]
    text = tree.rp1(*nodes)
    if header == "free":
        assert text.count('compatible = "raspberrypi,rp1";') == 1
        text = text.replace('compatible = "raspberrypi,rp1";', 'compatible = "raspberrypi,rp1";\n            uart0-free;')
    ranges = " ".join(f"{at:#x} 0x0 {size:#x} 0x0" for at, size in ((RP1, 0x400000), (TABLE, 0x4000), (BRIDGE, 0xC000), (MIP, 0x4000)))
    text, found = re.subn(r"(?<![\w-])registers = <.*?>;", f"registers = <{ranges}>;", text)
    assert found == 1
    for n in (0, 1):
        for i in range(3):
            line = f"{160 + LINES[n] + i:#x} 0 0x80 0"
            assert text.count(line) == 1
            text = text.replace(line, f"{INTID[n] + i:#x} 0 0x80 0")
    return text


FAN_PLUGIN = os.path.abspath(os.environ.get("FAN_PLUGIN", f"{ROOT}/build/plugins/fan-plugin.dylib"))      # Tools/Fan/qemu-test.py builds it, plugin-linux.sh the one for Linux


def small_disk(path):
    """Shared's hello-ramdisk.img, one test program of ours in a small file system, as a disk for one boot(). Nobody looks at it afterwards, so that machine may run on another computer"""
    shutil.copyfile(os.path.join(qemu.snapshot(), "hello-ramdisk.img"), path)
    qemu.send_disk(path, None, holds="Shared's hello-ramdisk.img: a small file system with one test program of ours")


def remove_disk(path):
    """It is gone already if the machine ran elsewhere"""
    for name in path, path + ".from":
        if os.path.lexists(name):
            os.unlink(name)


def boot(kernel, log, usb=(), args="", qemu_args=(), every=False, swapped=False, header=False, others=(), writes=(), mac="02:00:00:00:00:01", **options):
    """qemu.boot() with the controllers, and devices on them: on xhci.0 unless they say bus=second.0. others: nodes beside RP1's. writes: more (address, value) for before the kernel. mac: the Ethernet port's address"""
    os.makedirs(os.path.dirname(os.path.abspath(log)), exist_ok=True)
    if every and os.path.exists(FAN_PLUGIN):                         # else the fan's driver sees no right signal, and keeps full speed
        qemu_args = [*qemu_args, "-plugin", f"file={FAN_PLUGIN},rp1={RP1:#x}"]
    devices = [a for d in usb for a in ("-device", d if "bus=" in d else f"{d},bus=xhci.0")]
    return qemu.boot(kernel, log, nodes=[rp1_node(every, swapped, header, mac), OLD, *others], stub_prefix=stub_prefix(writes), args=f"{qemu.MAC_ARGS} {args}",
                     qemu_args=["-nic", "none", "-machine", "highmem-ecam=off,iommu=smmuv3", "-device", "bochs-display,addr=3,vgamem=4M,romfile=", "-device", "qemu-xhci,id=xhci,addr=1",
                                "-device", "qemu-xhci,id=second,addr=2", *devices, *qemu_args], **options)
