#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""qemu-test.py: RP1Header in macOS in QEMU. header-test.c (I2C1), gpio-test.c (the pins), serial-test.c (the serial ports), spi-test.c (SPI), pwm-test.c (PWM) and timed-test.c (signals with exact times) call it as apps do; i2c-plugin.cpp
makes the controllers, their devices, the other end of the serial ports and the pins out of plain memory.

Four starts side by side: a short one with the flash on a node beside RP1's and a header node without the pins' interrupt, one with everything but the signals with exact times, one with those alone, and one in which the kernel has no console on UART0 and there is no flash at SPI0. It fails if a check in the guest fails, if the model saw something that hardware must not see, on a panic, or if a user client is left over.
Not tested this way: the real controller, its time and its wires, what the pads do, and a user who is logged in at the screen. Needs Tools/build.sh, a disk with macOS (guest.py)
and Homebrew's glib. COLLECTION: one that is built already. ONLY="gpio-test noise": one start with this call and no other; its log is build/logs/header-only.log, or with NAME=x build/logs/x.log, so that two can run side by side. SERIES=x: all files and logs of a whole run
have this in their names, so that two whole runs can go at once (24 and 54 MHz). PLUGIN=<path>: another build of the plugin for the starts without exact times, as the one for x86-64 Linux,
which plugin-linux.sh makes: then they can run there, and only the start with exact times needs a Mac.
JUDGE=1: starts nothing and judges the four logs of the SERIES that are there, after one start was repeated with ONLY and its log put in the place of the bad one."""
import multiprocessing
import os
import re
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path[:0] = [os.path.join(HERE, "../RP1/pi")]
import guest
import usb_machine

os.chdir(guest.ROOT)
SERIES = os.environ.get("SERIES", "")
OUT, LOG = f"build/header{SERIES}", f"build/logs/header{SERIES}.log"
PROGRAMS = ["header-test", "gpio-test", "serial-test", "spi-test", "pwm-test", "fan-test", "timed-test"]
KEXT = "build/xcode/Build/Products/Release/RP1Header.kext"


def code(collection, name):
    """Where the kext's code is once the collection runs: this kernel does not slide it"""
    with open(collection, "rb") as f:
        def commands(at):
            f.seek(at)
            head = f.read(32)
            data = f.read(struct.unpack_from("<I", head, 20)[0])
            place = 0
            while place < len(data):
                kind, size = struct.unpack_from("<2I", data, place)
                yield kind, data[place:place + size]
                place += size
        for kind, entry in commands(0):
            if kind == 0x80000035 and entry[struct.unpack_from("<I", entry, 24)[0]:].split(b"\0")[0].decode() == name:
                for inner, segment in commands(struct.unpack_from("<Q", entry, 16)[0]):
                    if inner == 0x19 and segment[8:24].rstrip(b"\0") == b"__TEXT_EXEC":
                        address, size = struct.unpack_from("<2Q", segment, 24)
                        return address, address + size
    raise SystemExit(f"{name} is not in {collection}")


def build():
    os.makedirs(OUT, exist_ok=True)
    glib = subprocess.run(["pkg-config", "--cflags", "--libs", "glib-2.0"], check=True, capture_output=True, text=True).stdout.split()
    subprocess.run(["clang++", "-std=gnu++20", "-O2", "-Wall", "-Werror", "-shared", "-undefined", "dynamic_lookup", "-I/opt/homebrew/include", *glib,
                    "-o", OUT + "/i2c-plugin.dylib", "Tools/Header/i2c-plugin.cpp"], check=True)
    for name in PROGRAMS:
        subprocess.run(["xcrun", "clang", "-arch", "arm64", "-O1", "-Wall", "-Wextra", "-Werror", "-mmacosx-version-min=26.0", "-framework", "IOKit", "-framework", "CoreFoundation",
                        "-o", f"{OUT}/{name}", f"Tools/{'Fan' if name == 'fan-test' else 'Header'}/{name}.c"], check=True)
        subprocess.run(["strip", f"{OUT}/{name}"], check=True, capture_output=True)
        subprocess.run(["codesign", "-f", "-s", "-", f"{OUT}/{name}"], check=True, capture_output=True)
    for job, programs in ("job", PROGRAMS), ("timed", ["timed-test"]):
        subprocess.run(["tar", "-czf", f"{OUT}/{job}.tgz", "--no-xattrs", "-C", OUT, *programs], check=True, env={**os.environ, "COPYFILE_DISABLE": "1"})
    if "COLLECTION" not in os.environ:
        built = os.path.getmtime(KEXT + "/Contents/MacOS/RP1Header")
        if any(os.path.getmtime(os.path.join("RP1Header", name)) > built for name in os.listdir("RP1Header")):
            sys.exit("the kext is older than its sources: run Tools/build.sh Header RP1")
        subprocess.run(["Tools/XHCI/kc.sh", "mac", "header", KEXT], check=True)


JUDGE = "JUDGE" in os.environ
if not JUDGE:
    build()
collection = os.environ.get("COLLECTION", "build/kc/header.development")
places = [code(collection, "io.xcr." + name) for name in ("RP1Header", "RP1")]
MAC_PLUGIN = f"{guest.ROOT}/{OUT}/i2c-plugin.dylib"
settings = f",rp1={usb_machine.RP1:#x},table={usb_machine.TABLE:#x},counter={usb_machine.qemu.counter()}" + "".join(f",from={a:#x},to={b:#x}" for a, b in places)
OLD_FLASH = '''        spi0 {
            name = "spi0";
            compatible = "xcr,nothing";
        };
'''


def signal_clock():
    library = os.path.abspath(OUT + "/signalclock.dylib")
    subprocess.run(["xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=14.0", "-O2", "-Wall", "-Wextra", "-Werror", "-dynamiclib", "-install_name", "steadyclock.dylib",
                    "-o", library, "Tools/Header/signalclock.c"], check=True)
    return library


def run(name, commands, header=True, signals=False, **options):
    """signals: with signalclock.c, as a QEMU beside others is late with one bit in ten when it has 15 us of real time for it. Only on a Mac"""
    if signals:
        os.environ["PI_STEADY"] = signal_clock()
    else:
        os.environ.pop("PI_STEADY", None)
    plugin = MAC_PLUGIN if signals else os.path.abspath(os.environ.get("PLUGIN", MAC_PLUGIN))
    usb_machine.FAN_PLUGIN = f"{guest.ROOT}/build/plugins/fan-plugin{os.path.splitext(plugin)[1]}"      # both for the same kind of machine, or it can run nowhere. This process has one start
    more = settings + (",free=1" if header == "free" else "")
    name += SERIES
    with guest.boot(collection, f"build/logs/{name}.log", name, header=header, qemu_args=["-plugin", f"file={plugin}{more}"], timeout=5400, **options) as m:
        guest.deliver(m, f"{OUT}/{'timed' if signals else 'job'}.tgz", "/tmp/header")
        m.type(f"({commands}) 2>&1 | sed 's/^/T: /'; echo; echo \"IT-IS-\"OVER\r")
        m.wait_for(r"IT-IS-OVER|panic\(", 3600)
        m.type("\rioclasscount RP1I2CUserClient RP1GPIOUserClient RP1SPIBusUserClient RP1PWMUserClient RP1FanUserClient | sed 's/^/COUNT: /'; echo \"COUNTS-\"OVER\r")
        m.wait_for("COUNTS-OVER", 60)
        return m.text().replace("\r", "")


if "ONLY" in os.environ:
    only = os.environ.get("NAME", "header-only")
    text = run(only, "./" + os.environ["ONLY"], header=os.environ.get("HEADER") or True, signals=os.environ["ONLY"].startswith("timed-test"), args="rp1header-edges=2000")
    print("\n".join(line[:260] for line in text.splitlines() if re.match(r"T: |COUNT: |I2C model|RP1Header|RP1GPIO|RP1Serial|RP1SPIBus|RP1PWM|RP1SPI", line)))
    good = re.search(r"T: [\w-]+: \d+ ok, 0 failed", text) and not re.search(r"report 77: (?!lost \d+, overflow 0 0, wrong 0, .*violations 0)", text) and "RP1GPIOUserClient = 0, RP1SPIBusUserClient = 0, RP1PWMUserClient = 0, RP1FanUserClient = 0\n" in text and "VIOLATION" not in text and not re.search(r"(?m)^T: FAILED", text) and "panic(" not in text
    print("ok" if good else f"FAILED, see build/logs/{only}.log")
    sys.exit(not good)

# With the flash on a node `spi0` beside RP1's, whose pins no device below RP1 names: so without RP1's own SPI, Ethernet and fan. The other name for it, nvram-flash, goes the same way
# in the driver, but the harness takes such a node out of the tree
STARTS = {
    "header-old": ("./header-test flash spi0; ./gpio-test noedges", dict(header="old", every=False, others=[OLD_FLASH])),
    # QEMU does not come up to 10,000 interrupts a second for sure: with a lower limit a noisy pin really pauses
    "header": ("./header-test; ./gpio-test; ./serial-test; ./spi-test; ./pwm-test joined; ./pwm-test; ./spi-test pico; ./pwm-test pico; ./fan-test", dict(args="rp1header-edges=2000")),
    "header-timed": ("./timed-test; ./timed-test pico played", dict(signals=True)),
    "header-free": ("./serial-test free; ./spi-test free; ./pwm-test; ./spi-test away 1; ./spi-test bus SPI1", dict(header="free")),
}


def one(name):
    commands, options = STARTS[name]
    return run(name, commands, **options)


# A process each, as run() sets PI_STEADY for one of them only
if JUDGE:
    old, text, timed, free = (open(f"build/logs/{name}{SERIES}.log", errors="replace").read().replace("\r", "") for name in STARTS)
else:
    with multiprocessing.get_context("fork").Pool(len(STARTS)) as pool:
        old, text, timed, free = pool.map(one, STARTS, chunksize=1)
said = [line for line in (old + text + timed + free).splitlines() if re.match(r"T: |COUNT: |I2C model|RP1Header|RP1I2C|RP1GPIO|RP1Serial|RP1SPIBus|RP1PWM|RP1SPI|RP1: (the console|found: ticks)", line)]
print("\n".join(line[:260] for line in said))
problems = [line for line in (old + text + timed + free).splitlines() if "panic(" in line or "VIOLATION" in line or re.match(r"T: FAILED", line)]
end = re.search(r"T: header-test: (\d+) ok, (\d+) failed", text)
# Lost: written after a refusal, while the queue was being filled. QEMU is slow enough for that, and the driver reckons with it
report = re.search(r"I2C model: report 77: lost \d+, overflow 0 0, wrong 0, by hand [1-9]\d*, interrupts [1-9]\d*, violations 0\n", text)
pins = re.search(r"T: gpio-test: (\d+) ok, (\d+) failed", text)
if not end or end[2] != "0" or not pins or pins[2] != "0":
    problems.append("a program did not get to a good end")
if not report:
    problems.append("the model's report is missing or not clean")
report = re.search(r"I2C model: report 78 of the pins: interrupts (\d+), edges of pin 22 (\d+)", text)
if not report or not 1000 < int(report[1]) < 200_000:
    problems.append("the pins' interrupts: " + (report[0] if report else "no report"))
if not re.search(r"T: header-test: 1 ok, 0 failed", old) or not re.search(r"T: gpio-test: 3 ok, 0 failed", old) or "panic(" in old:
    problems.append(f"the start with the flash beside RP1, see build/logs/header-old{SERIES}.log")
if "a pin pauses after 2000 edges a second" not in text:
    problems.append("the lower limit for edges did not arrive")
for name, start, reports in ("console", text, 1), ("free", free, 2):
    serial = re.search(r"T: serial-test: (\d+) ok, (\d+) failed", start)
    if not serial or serial[2] != "0" or len(re.findall(r"I2C model: report \d of UART[04]: interrupts [1-9]\d*, lost 0, violations 0\n", start)) != reports:
        problems.append(f"the serial ports, start {name}")
    if len(re.findall(r"T: spi-test: \d+ ok, 0 failed", start)) != 2 or not re.search(r"I2C model: report [12] of SPI[01]: interrupts [1-9]\d*, violations 0\n", start):
        problems.append(f"SPI, start {name}")
    if len(re.findall(r"T: pwm-test: \d+ ok, 0 failed", start)) != (3 if name == "console" else 1):
        problems.append(f"PWM, start {name}")
if not re.search(r"T: fan-test: \d+ ok, 0 failed", text):
    problems.append("the fan's curves")
late = [int(n) for n in re.findall(r"late (\d+) times until the report", timed)]                   # of all parts until then. The plugin's line may come before it or after it
wrong = [int(n) for n in re.findall(r"I2C model: report of the sensors: [^\n]* wrong (\d+), violations 0\n", timed)]     # of one part
if len(re.findall(r"T: timed-test: \d+ ok, 0 failed", timed)) != 2 or len(late) != 2 or len(wrong) != 2 or wrong[0] > 2 * late[0] or wrong[1] > 2 * (late[1] - late[0]):     # what a sensor noticed has to have been told as late; both sensors may notice the same
    problems.append("the signals with exact times")
for start in old, text, timed, free:
    if not re.search(r"COUNT: RP1I2CUserClient = 0, RP1GPIOUserClient = 0, RP1SPIBusUserClient = 0, RP1PWMUserClient = 0, RP1FanUserClient = " + ("<no such class>" if start is old else "0") + r"\n", start):      # no fan's driver there
        problems.append("user clients are left over")
print("ok" if not problems else "FAILED, see " + LOG, *problems, sep="\n    ")
sys.exit(bool(problems))
