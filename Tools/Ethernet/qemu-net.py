#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""qemu-net.py [options]...: sends real packets through the kext and macOS's network stack in QEMU.

QEMU has no RP1. A part of the guest's memory stands for it, and net/gem-plugin.cpp, a QEMU plugin, makes a GEM with a PHY, a cable and a host
out of it. net/init.c is pid 1: it takes 10.0.0.2 and talks to that host; net/Namer.cpp calls the interface en0. The driver is on a nub of RP1. Each run is a boot with the
boot-arg rp1eth=<options>; `default`: without the boot-arg, where the options are 4, and sparing (16) and streamgap (32) are on; 0 and 15 have both off. Without arguments: default, 0 and 15. Each boot then switches the options at run time, with the sysctl net.rp1eth.options, and sends again after each.

slto_us and tlto_us keep a busy Mac from causing false "spinlock timeout" panics. Not tested this way: what real time, real caches, PCIe and the real PHY do. Needs Tools/build.sh, Homebrew's qemu and glib.
The plugin is built for a Mac. PLUGIN=<path>: another build of it, as the one for x86-64 Linux, which net/plugin-linux.sh makes: then the machines can run there."""
import concurrent.futures
import glob
import os
import re
import shutil
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(ROOT, "../Shared"))
import qemu

os.chdir(ROOT)
OUT = "build/net"
os.makedirs(OUT + "/root", exist_ok=True)
PLUGIN = os.path.abspath(os.environ.get("PLUGIN", OUT + "/gem-plugin.dylib"))
MAC, SEEN = "[2c cf 67 01 02 03]", 24


def sh(*command, **options):
    return subprocess.run(command, check=True, capture_output=True, text=True, **options).stdout.strip()


def build(program="init.c"):
    sdk = sh("xcrun", "--sdk", "macosx", "--show-sdk-path")
    glib = sh("pkg-config", "--cflags", "--libs", "glib-2.0").split()
    sh("clang++", "-std=gnu++20", "-O2", "-Wall", "-Werror", "-shared", "-undefined", "dynamic_lookup", "-I/opt/homebrew/include", *glib,
       "-o", OUT + "/gem-plugin.dylib", "Tools/Ethernet/net/gem-plugin.cpp")
    kext = OUT + "/Namer.kext/Contents"
    os.makedirs(kext + "/MacOS", exist_ok=True)
    shutil.copy("Tools/Ethernet/net/Namer.kext/Contents/Info.plist", kext)
    common = ["-arch", "arm64e", "-mcpu=apple-a12", "-mgeneral-regs-only", "-mmacosx-version-min=26.0", "-isysroot", sdk]
    flags = [*common, "-mkernel", "-nostdinc", f"-I{sdk}/System/Library/Frameworks/Kernel.framework/Headers", "-DKERNEL", "-DAPPLE", "-DNeXT",
             "-fno-builtin", "-fno-common", "-O2", "-Wall", "-Wno-inconsistent-missing-override"]
    with open(OUT + "/info.c", "w") as f:
        f.write("""#include <mach/mach_types.h>
extern kern_return_t _start(kmod_info_t *, void *); extern kern_return_t _stop(kmod_info_t *, void *);
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(io.xcr.RP1EthernetTestNamer, "1.0.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = 0; __private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
""")
    sh("clang", *flags, "-c", OUT + "/info.c", "-o", OUT + "/info.o")
    sh("clang++", *flags, "-std=gnu++20", "-fapple-kext", "-fno-exceptions", "-fno-rtti", "-c", "Tools/Ethernet/net/Namer.cpp", "-o", OUT + "/Namer.o")
    sh("clang++", *common, "-nostdlib", "-Xlinker", "-kext", "-Xlinker", "-export_dynamic", "-lkmodc++", "-lkmod", "-lcc_kext", OUT + "/Namer.o",
       OUT + "/info.o", "-o", kext + "/MacOS/Namer")
    sh("codesign", "-f", "-s", "-", OUT + "/Namer.kext")
    for folder in ("dev", "sbin", "private/var"):
        os.makedirs(f"{OUT}/root/{folder}", exist_ok=True)
    sh("clang", "-arch", "arm64", "-isysroot", sdk, "-Os", "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-static", "-nostdlib",
       "-Wall", "-Werror", "-Wno-unused-function", "-Wl,-e,_start", "-o", OUT + "/root/sbin/launchd", "Tools/Ethernet/net/" + program)
    for old in glob.glob(OUT + "/ramdisk*"):
        os.remove(old)
    sh("hdiutil", "create", "-size", "8m", "-fs", "HFS+", "-layout", "NONE", "-volname", "hello", "-srcfolder", OUT + "/root", "-format", "UDRW",
       "-o", OUT + "/ramdisk.dmg")
    sh("python3", os.path.join(qemu.snapshot(), "hfsroot.py"), OUT + "/ramdisk.dmg")
    # KEXT: another build of the driver, to see that a test notices what an old one did wrong
    base = "build/xcode/Build/Products/Release/RP1.kext"
    print(sh("../Shared/kc.sh", OUT + "/kc", "--kext", os.environ.get("KEXT", "build/xcode/Build/Products/Release/RP1Ethernet.kext"), "--kext", base,
             "--kext", OUT + "/Namer.kext",
             "com.apple.iokit.IONetworkingFamily", "com.apple.security.sandbox", "com.apple.driver.AppleMobileFileIntegrity",
             "com.apple.driver.watchdog", "com.apple.security.quarantine"))


# In the guest's memory, below the kernel, as in Tools/RP1/qemu-test.py; net/gem-plugin.cpp has the first two as well
RP1, BRIDGE, MIP = 0x42000000, 0x42420000, 0x42430000


def node():
    lines = " ".join(f"{160 + n:#x} 0 0x80 0" for n in range(61))
    child = re.sub(r"\bethernet \{", "gem0 {", open("DeviceTree/ethernet-rp1.dtsi").read()).replace('name = "ethernet"', 'name = "gem0"').replace("[00 00 00 00 00 00]", MAC)
    return f"""        rp1 {{
            name = "rp1";
            compatible = "raspberrypi,rp1";
            AAPL,phandle = <0x3>;
            registers = <{RP1:#x} 0x0 0x400000 0x0  {RP1 + 0x410000:#x} 0x0 0x4000 0x0  {BRIDGE:#x} 0x0 0xc000 0x0  {MIP:#x} 0x0 0x4000 0x0>;
            dma-devices = <0x100000 2>;
            interrupt-parent = <0x2>;
            interrupts = <{lines}>;
            interrupt-controller = "rp1";
            #interrupt-cells = <0x2>;
{child}        }};
"""


def machine(name, args, kernel=OUT + "/kc.development", timeout=600):
    """Memory that stands for RP1, the plugin that makes the hardware out of it, and the kernel. To be used with `with`; returns the Machine and the file to remove.
    It names nothing that only this Mac has, so the machine may run on another one."""
    # RP1; its bridge's configuration space from BRIDGE + 0x8000 on: a bus master already, MSI-X at 0xb0 with its table in BAR 0
    words = {0: 0x20001927, 0x1000FC: 0x00070109, 0x100008: 4, 0x18068: 1, 0x104014: 0x80}
    words |= {BRIDGE - RP1 + 0x8000 + at: value for at, value in {0: 0x00011DE4, 4: 0x00100006, 0x10: 0x00410000, 0x34: 0xB0, 0xB0: 0x003C0011}.items()}
    memory = bytearray(MIP + 0x4000 - RP1)
    for at, value in words.items():
        struct.pack_into("<I", memory, at, value)
    with open(name + ".rp1", "wb") as f:
        f.write(memory)
    extra = ["-plugin", f"file={PLUGIN}", "-device", f"loader,file={ROOT}/{name}.rp1,addr={RP1:#x},force-raw=on"]
    return qemu.boot(kernel, name + ".log", nodes=[node()], cpus=4, args=f"{qemu.MAC_ARGS} cpus=4 slto_us=3000000 tlto_us=3000000 {args}",
                     ramdisk=OUT + "/ramdisk.dmg", qemu_args=extra, timeout=timeout), [name + ".rp1"]


def run(options):
    booted, files = machine(f"{OUT}/nub{options}", "" if options is None else f"rp1eth={options}")
    with booted as m:
        m.wait_for(r"net: done: .*failed|panic\(", 580)
        text = m.text()
    for path in files:
        os.remove(path)
    done = re.search(r"net: done: (\d+) ok, (\d+) failed", text)
    if options is None and not re.search(r"RP1Ethernet: .*; GEM .* options 4\n", text):
        text += "\nFAILED: without rp1eth the options are not 4, the default"
    if "Namer: watches the counters" not in text:
        text += "\nFAILED: nobody watched the counters"
    # The options switched at run time: each is in force after the next up, and the PHY then offers EEE or not
    for sum in (1, 2, 4, 8, 15, 0):
        after = text.split(f"net: options {sum}\n", 1)[-1]
        if f"RP1Ethernet: options now {sum:x}\n" not in after:
            text += f"\nFAILED: no \"options now {sum:x}\" after the switch to {sum}"
        link = re.search(r"RP1Ethernet: link up, .*EEE (on|off)", after)
        if not link or link[1] != ("off" if sum & 8 else "on"):
            text += f"\nFAILED: the link after the switch to {sum} is not with EEE {'off' if sum & 8 else 'on'}"
    for medium, link in (("100 full", "100 Mbit/s, full"), ("10 full", "10 Mbit/s, full"), ("100 half", "100 Mbit/s, half"), ("10 half", "10 Mbit/s, half"),
                         ("automatic", "1000 Mbit/s, full"), ("1000 full", "1000 Mbit/s, full"), ("automatic again", "1000 Mbit/s, full")):
        after = text.split(f"net: medium {medium}\n", 1)[-1].split("net: medium", 1)[0]
        if f"link up, {link} duplex" not in after:
            text += f"\nFAILED: no link of {link} duplex after the medium \"{medium}\" was selected"
        if ("offers every speed" if "automatic" in medium else "and nothing else") not in after:
            text += f"\nFAILED: the medium \"{medium}\" did not change what the driver offers"
    # What the other end offers is told once for each other end, and a speed that it does not have when that is selected, and only then
    told = re.findall(r"RP1Ethernet: the other end (.*)", text)
    if told != ["offers 10 half 10 full 100 half 100 full 1000 full (cde1, 7c00)", "offers 100 full 1000 full (cd01, 7800)",
                "did not offer 10 Mbit/s, full duplex: expect no link until another speed is selected"]:
        text += f"\nFAILED: of the other end the driver said {told}"
    if re.search("offers|link", text.split("net: nothing selected yet\n", 1)[-1].split("net: medium", 1)[0].replace("the link stays", "")):
        text += "\nFAILED: the link was touched though nothing changed"
    # RP1 is gone twice and the PHY alone once: each is told once, and only a GEM that was gone starts anew. Of errors that come again only the first is told
    for line, times in (("RP1 does not answer", 2), ("RP1 answers again, and the GEM has started anew", 2), ("the PHY does not answer: the link counts as down", 3),
                        ("the GEM had to start again", 1)):
        if text.count(f"RP1Ethernet: {line}") != times:
            text += f"\nFAILED: \"{line}\" is there {text.count(f'RP1Ethernet: {line}')} times and not {times}"
    bad = [line for line in text.splitlines() if "FAILED" in line or "VIOLATION" in line or "panic(" in line]
    driver = [line for line in text.splitlines() if "RP1" in line]
    ok = done is not None and done[2] == "0" and not bad
    lines = (bad if bad else []) + (driver if not ok else [line for line in driver if "; GEM" in line or "EEE" in line][:2])
    print("\n      ".join([f"rp1eth={options}: {'ok' if ok else 'FAILED'} {done[0] if done else 'it did not get to the end'}", *(line[:200] for line in lines)]), flush=True)
    return ok


if __name__ == "__main__":
    arguments = sys.argv[1:]
    options = [None if a == "default" else int(a) for a in arguments] or [None, 0, 15]
    build()
    with concurrent.futures.ThreadPoolExecutor(3) as pool:  # three machines at once, each with files of its own
        results = list(pool.map(run, options))
    sys.exit(not all(results))
