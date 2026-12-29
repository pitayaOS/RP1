#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""qemu-siblings.py: boots the siblings' own drivers on our nubs in QEMU, as Tools/build.sh built them, with RP1 made of memory.

RP1SPI, with Apple's AppleARMPlatform: there is no SPI controller in memory, so it has to say that and give up.
RP1Fan: memory is enough for it. It has to set the speed for the temperature that it finds, on the clock that we set.
RP1Ethernet has its own test with our kext."""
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

BASE, BRIDGE, TABLE, MIP, SENSOR = 0x42000000, 0x42400000, 0x42410000, 0x42420000, 0x42430000
PRODUCTS = "build/xcode/Build/Products/Release/"
NODE = f"""@RP1@
            spi0 {{
                name = "spi0";
                compatible = "raspberrypi,rp1-spi";
                reg = <0x50000 0x4000  0xd0040 0x8>;
                pins = <8 0xf09f 0x73  9 0x80 0xca  10 0x80 0x73  11 0x80 0x73>;
                replaces = "nvram-flash", "spi0";
                dma-capable = <0x0>;
                #address-cells = <0x1>;
                #size-cells = <0x1>;
                spi-flash {{ name = "spi-flash"; compatible = "nor-flash,spi"; reg = <0x0 0x64 0x08010000 0x0 0x0 0x0 0x0 0x0>; }};
            }};
            @FAN@
            // Our test driver under load, which asks the fan's driver whether the board is cooled
            rp1-hot {{
                name = "rp1-hot";
                compatible = "xcr,rp1-test";
                reg = <0x98000 0x4000>;
                interrupts = <5 1>;
                interrupt-parent = <3>;
                test-raise = <0 0x5c 1>;
                test-load = <5000>;
                test-compute = <4000>;
                test-cooling = "RP1Fan";
                test-fake = <{BASE:#x} 0x0>;
            }};
        }};
"""
EXPECTED = ["RP1: spi0: 2 ranges, 0 clock registers, 4 pins", "RP1: fan-on-nub: 3 ranges, 3 clock registers, 0 pins",
            "RP1: 3 of 3 devices published", "RP1Fan: started at 45.2 degrees, on RP1's nub",
            "RP1SPI: no SPI controller there", "rp1-hot: 45.2 degrees, fan at 2400 rpm, level ", "rp1-hot: under load: ", "rp1-hot: computed for 4 s", "fan-on-nub: clock register 0x84 is 00000840", "rp1-hot: passed", "hello from user space"]

# The duty is the one that the channel works with, from Tools/Fan/fan-plugin.cpp
FAN_REGISTERS = {"clock": 0x18084, "divider": 0x18088, "duty": 0x9C0F0, "range": 0x9C048, "enabled": 0x9C000, "pin": 0xD805C, "pad": 0xF8030}
FAN_VALUES = {"clock": 0x840, "divider": 1, "duty": 502, "range": 1999, "pin": 0x80, "pad": 0x16}
FAN_PLUGIN = os.path.abspath(os.environ.get("FAN_PLUGIN", ROOT + "/build/plugins/fan-plugin.dylib"))          # Tools/Fan/qemu-test.py builds it

os.chdir(ROOT)
os.makedirs("build/logs", exist_ok=True)
subprocess.run(["../Shared/kc.sh", "build/kc/siblings", "--kext", PRODUCTS + "RP1.kext", "--kext", PRODUCTS + "RP1Test.kext", "--kext", PRODUCTS + "RP1SPI.kext",
                "--kext", PRODUCTS + "RP1Fan.kext", "com.apple.driver.AppleARMPlatform"], check=True)
fan = open("DeviceTree/fan-rp1.dtsi").read().replace("fan {", "fan-on-nub {").replace('name = "fan"', 'name = "fan-on-nub"')  # QEMU's harness drops "fan"
fan, found = re.subn(r"temperature-registers = <.*?>;", f"temperature-registers = <{SENSOR:#x} 0x0 0x1000 0x0>;", fan)
assert found == 1
head = open("DeviceTree/rp1.dtsi").read()
head = head[:head.index("// A level, at PWM0")]
head, found = re.subn(r"\bregisters = <.*?>;", "registers = <" + "  ".join(f"{at:#x} 0x0 {size:#x} 0x0" for at, size in (
    (BASE, 0x400000), (TABLE, 0x4000), (BRIDGE, 0xC000), (MIP, 0x4000))) + ">;", head, flags=re.S)
assert found == 1
NODE = NODE.replace("@FAN@", fan).replace("@RP1@", head)
with tempfile.TemporaryDirectory() as tmp:
    path = os.path.join(tmp, "registers")
    with open(path, "wb") as f:
        memory = bytearray(0x431000)
        for offset, value in {0: 0x20001927, 0x9C03C: 2400, 0xD805C: 0x9F, 0xF8030: 0x96, SENSOR - BASE + 0x200: 1 << 10 | 736,
                              0x408000: 0x00011DE4, 0x408004: 0x00100146, 0x408010: 0x80410000, 0x408014: 0x80000000, 0x408034: 0xB0, 0x4080B0: 0x003C0011}.items():  # 2400 rpm, 45.2 degrees
            struct.pack_into("<I", memory, offset, value)
        f.write(memory)
    with qemu.boot("build/kc/siblings.development", "build/logs/siblings.log", nodes=[NODE], cpus=4, monitor=True, args="cpus=4 slto_us=3000000 tlto_us=3000000", timeout=90,
                   qemu_args=["-device", f"loader,file={path},addr={BASE:#x},force-raw=on", "-plugin", f"file={FAN_PLUGIN},rp1={BASE:#x}"]) as m:
        m.wait_for("hello from user space", 50)
        m.wait_for("no SPI controller there", 5)
        m.wait_for(r"rp1-hot: (passed|FAILED)", 40)
        time.sleep(5)  # two rounds of the fan's
        word = lambda offset: int(m.monitor(f"xp /1wx {BASE + offset:#x}").split()[-1], 16)
        got = {name: word(offset) for name, offset in FAN_REGISTERS.items()}
        story = m.text()
missing = [line for line in EXPECTED if line not in story]
missing += [f"{name}: {got[name]:#x}, not {value:#x}" for name, value in FAN_VALUES.items() if got[name] != value]
if "panic(" in story:
    missing.append("NO PANIC")
print("ok" if not missing else "FAILED, see build/logs/siblings.log; not there:", *missing, sep="\n    " if missing else "")
sys.exit(bool(missing))
