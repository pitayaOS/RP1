#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""qemu-test.py [kext]: boots the built kext in QEMU (../Shared) with registers made of memory, and looks at what it wrote there.

QEMU has neither RP1 nor the BCM2712's sensor. Memory that holds a temperature and a rotation stands for them, fan-plugin.cpp makes the PWM's few reactions
out of it, and QEMU's monitor reads back the speed. PLUGIN=<path>: another build of the plugin, as the one for x86-64 Linux, which plugin-linux.sh makes: then the machines can run there. The node is below RP1's, on the driver RP1. In two more boots pid 1 (last-init.s) ends the machine once
the fan has slowed down, by a halt and by a panic: then it must be at full speed. In the last the node is in arm-io, outside of RP1's: the driver
must say so and touch nothing. In one RP1Test.kext asks the driver for quiet. Not tested this way: the real PWM, clock, pin and fan. Needs Tools/build.sh."""
import concurrent.futures
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(ROOT, "../Shared"))
import qemu

BASE = 0x42000000  # RAM that neither the harness nor the kernel uses; laid out as RP1, with the sensor after it
PWM, CLOCKS, PINS, PADS, MONITOR = (BASE + n for n in (0x9C000, 0x18000, 0xD8000, 0xF8000, 0x400000))
TEST = os.environ.get("RP1TEST_KEXT", os.path.join(ROOT, "build/xcode/Build/Products/Release/RP1Test.kext"))
RP1 = os.environ.get("RP1_KEXT", os.path.join(ROOT, "build/xcode/Build/Products/Release/RP1.kext"))
LOG = "RP1Fan: "
ARGS = "cpus=4 slto_us=3000000 tlto_us=3000000 rp1fan-log=1"  # the latter two: a busy Mac stops QEMU's cores, and the kernel would call it a deadlock
WARM = 1 << 10 | 736  # 45.2 degrees

#        name: (monitor, rpm, duty of 2000, a line in the log)
CASES = {"45 degrees": (WARM, 2400, 502, "started at 45.2 degrees"),
         "61 degrees": (1 << 10 | 707, 2400, 1200, "started at 61.1 degrees"),
         "84 degrees": (1 << 10 | 665, 2400, 2000, "84 degrees, hot even at full speed"),
         "no temperature": (0, 2400, 2000, "the temperature cannot be read"),
         "no sensor": (None, 2400, 2000, "the temperature sensor cannot be mapped"),
         "no rotation": (WARM, 0, 2000, "the fan does not turn"),
         "wrong signal": (WARM, 2400, 2000, "FULL SPEED STAYS")}    # the plugin's output stays high: the pin must stay held low, and the duty be full
SPEEDS = {502: 64, 1200: 153, 2000: 255}  # duty: speed of 255, as the log has it
# pid 1's build option, and what the log says when it has ended the machine
ENDS = {"halt": (["-DHALT"], r"IOPlatformHaltRestartAction -> |CPU halted|halted"), "panic": ([], r"panic\(")}
PLUGIN = os.path.abspath(os.environ.get("PLUGIN", os.path.join(ROOT, "build/plugins/fan-plugin.dylib")))
UNTOUCHED = {"duty": 0, "range": 0, "enabled": 0, "control": 0, "clock": 0, "pin": 0x9F, "pad": 0x96}      # the last two: as RP1 has them after a reset
KEXT = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(ROOT, "build/xcode/Build/Products/Release/RP1Fan.kext")


OLD = """        test-fan {
            name = "test-fan";
            compatible = "raspberrypi,pi5-fan";
        };
"""


def node(sensor):
    """The driver's node with the test's addresses, and another name, as the harness drops nodes named "fan"."""
    text = open(os.path.join(ROOT, "DeviceTree/fan-rp1.dtsi")).read()
    cells = lambda *blocks: " ".join(f"{at:#x} 0x0 {size:#x} 0x0" for at, size in blocks)
    text, found = re.subn(r"temperature-registers = <.*?>;", f"temperature-registers = <{cells((MONITOR, sensor))}>;", text)
    assert found == 1
    text = text.replace("fan {", "test-fan {").replace('name = "fan"', 'name = "test-fan"')
    return f"""        rp1 {{
            name = "rp1";
            compatible = "raspberrypi,rp1";
            registers = <{cells((BASE, 0x400000), (0, 0), (0, 0), (0, 0))}>;
            #address-cells = <0x1>;
            #size-cells = <0x1>;
{text}        }};
"""


def ramdisk(name, options):
    """The snapshot's RAM disk with last-init.s as pid 1, written over the one that is there."""
    image, program = f"build/{name}.img", os.path.abspath(f"build/{name}-init")
    sdk = subprocess.run(["xcrun", "--show-sdk-path"], capture_output=True, text=True, check=True).stdout.strip()
    subprocess.run(["xcrun", "clang", "-arch", "arm64", "-x", "assembler-with-cpp", *options, "-nostdlib", "-static", "-Wl,-e,_start",
                    "-isysroot", sdk, "-o", program, "Tools/Fan/last-init.s"], check=True)
    subprocess.run(["codesign", "-f", "-s", "-", program], check=True, capture_output=True)
    shutil.copyfile(os.path.join(qemu.snapshot(), "hello-ramdisk.img"), image)
    with tempfile.TemporaryDirectory() as mount:
        subprocess.run(["hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage", "-nobrowse", "-mountpoint", mount, image],
                       check=True, capture_output=True)
        try:
            with open(program, "rb") as new, open(os.path.join(mount, "sbin/launchd"), "wb") as old:
                shutil.copyfileobj(new, old)
        finally:
            subprocess.run(["hdiutil", "detach", mount], check=True, capture_output=True)
    return image


TAKEN = 0xF0  # the duty that the channel works with, from fan-plugin.cpp: what is written at 0x50 counts only after an update


def boot(name, nodes, monitor, rpm, tmp, **options):
    image = bytearray(0x404000)
    struct.pack_into("<I", image, 0, 0x20001927)  # RP1's identity
    struct.pack_into("<I", image, PWM - BASE + 0x3C, rpm)
    struct.pack_into("<I", image, MONITOR - BASE + 0x200, monitor or 0)
    struct.pack_into("<I", image, PINS - BASE + 0x5C, UNTOUCHED["pin"])
    struct.pack_into("<I", image, PADS - BASE + 0x30, UNTOUCHED["pad"])
    path = os.path.join(tmp, "registers")
    open(path, "wb").write(image)
    # After a reset QEMU stays, with the memory as it was.
    return qemu.boot("build/kc/fan.development", log(name), nodes=nodes, cpus=4, args=ARGS, monitor=True, timeout=120,
                     qemu_args=["-device", f"loader,file={path},addr={BASE:#x},force-raw=on", "-action", "shutdown=pause",
                               "-plugin", f"file={PLUGIN},rp1={BASE:#x}" + (",stuck=on" if name == "wrong signal" else "")], **options)


def log(name):
    return f"build/logs/{name.replace(' ', '-')}.log"


def word(machine, at):
    return int(machine.monitor(f"xp /1wx {at:#x}").split()[-1], 16)


def registers(m):
    return {"duty": word(m, PWM + TAKEN), "range": word(m, PWM + 0x48), "enabled": word(m, PWM) & 8, "control": word(m, PWM + 0x44),
            "clock": word(m, CLOCKS + 0x84), "pin": word(m, PINS + 0x5C), "pad": word(m, PADS + 0x30)}


def run(name, monitor, rpm, duty, line):
    with tempfile.TemporaryDirectory() as tmp, boot(name, [node(0 if monitor is None else 0x1000)], monitor, rpm, tmp) as m:
        started = m.wait_for(re.escape(LOG + "started"), 60)
        time.sleep(6)  # two updates at least
        got, text = registers(m), m.text()
    want = {"duty": duty, "range": 1999, "enabled": 8, "control": 0x109, "clock": 0x840, "pin": 0xE080 if name == "wrong signal" else 0x80, "pad": 0x16}
    if name == "wrong signal":
        return bool(started) and got == want and LOG + "the fan's signal cannot" in text and line in text and "at speed 255: now 255 of 255" in text and "panic(" not in text, got
    speeds = re.findall(rf"{LOG}\d+\.\d degrees, {rpm} rpm at speed (\d+): now (\d+) of 255", text)
    good = speeds[:2] == [("255", str(SPEEDS[duty])), (str(SPEEDS[duty]),) * 2] and len(set(speeds[1:])) == 1
    return bool(started) and got == want and good and LOG + line in text and "degrees, on RP1's nub" in text and "panic(" not in text, got


ASKS = """        ask-the-fan {
            name = "ask-the-fan";
            compatible = "xcr,rp1-test";
            test-quiet = "RP1Fan";
        };
"""


def quiet(name):
    """61 degrees: 153 of 255 by the driver's own curve, 128 by the lowest one"""
    with tempfile.TemporaryDirectory() as tmp, boot(name, [node(0x1000), ASKS], CASES["61 degrees"][0], 2400, tmp) as m:
        ended = m.wait_for(r"RP1Test: quiet: \w+", 90)
        got, text = registers(m)["duty"], m.text()
    said = re.findall(r"RP1Test: (?:FanQuiet (yes|no) after (\d+) ms, level (\d+)|before: level (\d+))", text)
    levels = [(q or "before", int(level or before)) for q, _, level, before in said]
    good = levels == [("before", 153), ("no", 153), ("no", 153), ("yes", 128), ("no", 153), ("yes", 128)] and all(int(ms) <= 2500 for _, ms, _, _ in said if ms)
    return bool(ended) and good and got == 1004 and "quiet: passed" in text and "WRONG" not in text and "panic(" not in text, {"duty": got, "levels": levels, "ms": [ms for _, ms, _, _ in said if ms]}


def refuse(name):
    with tempfile.TemporaryDirectory() as tmp, boot(name, [OLD], WARM, 2400, tmp) as m:
        said = m.wait_for(re.escape(LOG + "test-fan: not on a nub of RP1") + ".*THE FAN STAYS AS THE FIRMWARE LEFT IT", 60)
        time.sleep(4)
        got, text = registers(m), m.text()
    return bool(said) and got == UNTOUCHED and "started at" not in text and "panic(" not in text, got


def end(name, options, sign):
    with tempfile.TemporaryDirectory() as tmp, boot(name, [node(0x1000)], WARM, 2400, tmp, ramdisk=ramdisk(name.replace(" ", "-"), options)) as m:
        started = m.wait_for(re.escape(LOG + "started"), 60)
        time.sleep(4)
        before, early = word(m, PWM + TAKEN), re.search(sign, m.text())
        ended = m.wait_for(sign, 60)
        time.sleep(6)  # time enough for the timer to come again
        after = word(m, PWM + TAKEN)
    return bool(started and ended) and not early and (before, after) == (502, 2000), {"before": before, "after": after, "ended": bool(ended)}


os.chdir(ROOT)
os.makedirs("build/logs", exist_ok=True)
if "PLUGIN" not in os.environ:
    glib = subprocess.run(["pkg-config", "--cflags", "--libs", "glib-2.0"], check=True, capture_output=True, text=True).stdout.split()
    os.makedirs("build/plugins", exist_ok=True)
    subprocess.run(["clang++", "-std=gnu++20", "-O2", "-Wall", "-Werror", "-shared", "-undefined", "dynamic_lookup", "-I/opt/homebrew/include", *glib, "-o", PLUGIN, "Tools/Fan/fan-plugin.cpp"], check=True)
if len(sys.argv) < 2:
    built = os.path.getmtime(os.path.join(KEXT, "Contents/MacOS/RP1Fan"))
    if any(os.path.getmtime(os.path.join("RP1Fan", name)) > built for name in os.listdir("RP1Fan")):
        sys.exit("the kext is older than its sources: run Tools/build.sh")
subprocess.run(["../Shared/kc.sh", "build/kc/fan", "--kext", KEXT, "--kext", RP1, "--kext", TEST], check=True)
failed = 0
all_cases = [(test, case, values) for test, cases in ((run, CASES), (end, ENDS), (refuse, {"old node": ()}), (quiet, {"quiet": ()})) for case, values in cases.items()]
with concurrent.futures.ThreadPoolExecutor(4) as pool:      # four machines at once, each with files of its own
    for (test, name, _), (ok, got) in zip(all_cases, pool.map(lambda c: c[0](c[1], *c[2]), all_cases)):
        failed += not ok
        print(f"{name}: {'ok' if ok else f'FAILED, see {log(name)}'}", "" if ok and test is run else got, flush=True)
sys.exit(failed > 0)
