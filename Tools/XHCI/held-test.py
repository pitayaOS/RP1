#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""held-test.py: what happens when a USB controller is held up for longer than Apple's driver waits, as on a Pi 5 whose memory was kept busy? QEMU's controller is always quick, so this builds the
driver once more, in a folder of its own beside this one, whose way to the first controller's registers shows a slow one, once (boot argument held=1 to 3). A keyboard is plugged in there and a mouse at the second.
  command     2: it does not hear of the third command, nor of what follows until it is reset. Apple waits 2 seconds
  halt        1: the same, and when it is told to stop then, it says for 100 ms that it still runs. Apple waits 16. So the recovery itself fails at first
  event       3: it carries the third command out, but its interrupt does not come
  dead        4: with the third command all of RP1 falls silent: every register reads as ones. Here nothing comes back; it only must not end in a panic
In the first three Apple's driver has to say so, set the controller back and find the keyboard anew; ours has to say whether an event was waiting; and the mouse at the other controller is left alone.
KEEP=1: the kernel collection of the last time. ONLY="halt event": only these."""
import os
import re
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)
sys.dont_write_bytecode = True
sys.path.insert(0, "Tools/XHCI")
import usb_machine

THERE, KC = ROOT + "-held", "build/kc/held.development"
READ = """    const UInt32 value = super::regRead32(base, offset);
    barrier();
    return value;
"""
SLOW_READ = """    UInt32 value = super::regRead32(base, offset);
    barrier();
    uint64_t now;
    clock_get_uptime(&now);
    if (gHeld.until != 0 && now < gHeld.until && this == gHeld.controller && base + offset == _registers->getVirtualAddress() + gHeld.operational + 4) {
        value &= ~1u;                           // not halted yet
    }
    return DeviceRegisters::dead ? ~0u : value;
"""
DEAD = """    uint32_t read(uint32_t offset) const { return *reinterpret_cast<volatile uint32_t *>(_base + offset); }
"""
IS_DEAD = """    uint32_t read(uint32_t offset) const
    {
        const uint32_t value = *reinterpret_cast<volatile uint32_t *>(_base + offset);      // read in any case: an odd address is one here too
        return dead ? ~0u : value;
    }
    static inline bool dead = false;
"""
READ64 = """    const UInt64 value = super::regRead64(base, offset);
    barrier();
    return value;
"""
# QEMU never shows bit 3 of the command ring's register, "it runs", which Apple's driver looks at before it aborts a command
SLOW_READ64 = """    UInt64 value = super::regRead64(base, offset);
    barrier();
    if (this == gHeld.controller && base + offset == _registers->getVirtualAddress() + gHeld.operational + 0x18) {
        value |= 1 << 3;
    }
    return DeviceRegisters::dead ? ~0ull : value;
"""
WRITE64 = """    barrier();
    super::regWrite64(base, offset, value);
"""
SLOW_WRITE64 = """    barrier();
    if (this == gHeld.controller && gHeld.kind != 3 && gHeld.deaf && !gHeld.done && base + offset == _registers->getVirtualAddress() + gHeld.operational + 0x18) {
        return;                                 // nor of the abort
    }
    super::regWrite64(base, offset, value);
"""
WRITE = """    barrier();
    super::regWrite32(base, offset, value);
"""
SLOW_WRITE = """    barrier();
    if (this == gHeld.controller && !gHeld.done) {
        const DeviceRegisters registers(_registers.get());
        const uint64_t at = base + offset - _registers->getVirtualAddress();
        gHeld.operational = registers.read(0) & 0xff;
        if (at == gHeld.operational) {
            IOLog("held: USBCMD %08x\\n", value);
            if (gHeld.kind == 1 && gHeld.deaf && gHeld.until == 0 && gHeld.ran && (value & 3) == 0) {
                uint64_t now, wait;
                clock_get_uptime(&now);
                nanoseconds_to_absolutetime(100'000'000, &wait);
                gHeld.until = now + wait;
                IOLog("held: xhci0 is told to stop, and is slow\\n");
            }
            gHeld.ran = value & 1;
            gHeld.done = gHeld.done || (gHeld.deaf && (value & 2) != 0);
        }
        if (at == (registers.read(0x14) & ~3u) && !gHeld.done && (gHeld.deaf || ++gHeld.commands == 3)) {
            if (!gHeld.deaf) {
                IOLog("held: xhci0 %s\\n", gHeld.kind != 3 ? "does not hear of a command" : "will not interrupt");
            }
            gHeld.deaf = true;
            DeviceRegisters::dead = gHeld.kind == 4;
            if (gHeld.kind != 3) {
                return;
            }
            registers.write((registers.read(0x18) & ~31u) + 0x20, 0);
        }
    }
    super::regWrite32(base, offset, value);
"""
STATE = """static struct { IOService *controller; uint32_t kind, operational, commands; bool ran, deaf, done; uint64_t until; } gHeld;

"""
KNOWS = """    PiBasic("%s: xHCI %x.%02x"""       # once, in start(): registers are written with interrupts off too, where no name may be looked up
KNOWN = """    if (strcmp(provider->getName(), "xhci0") == 0 && PE_parse_boot_argn("held", &gHeld.kind, sizeof(gHeld.kind))) {
        gHeld.controller = this;
    }
""" + KNOWS
CLASS = "OSDefineMetaClassAndStructors(RP1XHCI, "
DEVICES = ["usb-kbd,id=kbd,bus=xhci.0,port=1", "usb-mouse,id=mouse,bus=second.0,port=1"]
# the exception; what Apple's driver says; what ours says of the event
CASES = {"halt": (1, "0x2, halt failed", "timed out halting", "no event waits"), "command": (2, "0x40, command failure", "did not generate an event", "no event waits"),
         "event": (3, "0x40, command failure", "did not generate an event", "an event waits that nobody has taken"),
         "dead": (4, "0x[0-9a-f]+, ", "attempting recovery", "no answer")}


def build():
    subprocess.run(["git", "worktree", "remove", "--force", THERE], capture_output=True)
    subprocess.run(["git", "worktree", "add", "-q", "--detach", THERE, "HEAD"], check=True)
    try:
        path = THERE + "/RP1XHCI/RP1XHCI.cpp"
        text = open(path).read()
        for old, new in (DEAD, IS_DEAD), (READ, SLOW_READ), (READ64, SLOW_READ64), (WRITE64, SLOW_WRITE64), (WRITE, SLOW_WRITE), (CLASS, STATE + CLASS), (KNOWS, KNOWN), ("#include <IOKit/IOLocks.h>\n", "#include <IOKit/IOLocks.h>\n#include <kern/clock.h>\n#include <pexpert/pexpert.h>\n"):
            assert text.count(old) == 1, old
            text = text.replace(old, new)
        open(path, "w").write(text)
        for command in (["Tools/build.sh", "RP1", "XHCI"], ["bash", "Tools/XHCI/kc.sh", "disk", "held"]):
            done = subprocess.run(command, cwd=THERE, capture_output=True, text=True)
            if done.returncode:
                sys.exit((done.stdout + done.stderr)[-3000:])
        os.makedirs(os.path.dirname(KC), exist_ok=True)     # a fresh clone has none yet
        os.replace(f"{THERE}/{KC}", KC)
    finally:
        subprocess.run(["git", "worktree", "remove", "--force", THERE], check=True)


def run(name):
    kind, exception, apple, waiting = CASES[name]
    wrong = []
    with usb_machine.boot(KC, f"build/logs/held-{name}.log", DEVICES, f"held={kind}", cpus=4, timeout=240) as m:
        if not m.wait_for("held: xhci0", 120):
            wrong.append("the fault never came")
        elif not m.wait_for(r"RP1XHCI: xhci0: exception " + exception, 60):
            wrong.append("no exception")
        elif name != "dead" and not m.wait_for(r"(?s)RP1XHCI: xhci0: exception .*Port@00500000: [^\n]*enumerated 0x0627", 90):
            wrong.append("the keyboard did not come back")
        time.sleep(30 if name == "dead" else 5)
        text = m.text().replace("\r", "")
    after = text.split("held: xhci0", 1)[-1]
    if apple not in after:
        wrong.append(f"Apple's driver does not say: {apple}")
    if f"RP1XHCI: xhci0: {waiting} (" not in after:
        wrong.append(f"ours does not say: {waiting}")
    if name == "dead":
        print("dead:", "ok" if not wrong and "panic(" not in text else f"FAILED: {wrong}, " + ("panic" if "panic(" in text else "no panic"), flush=True)
        return bool(wrong) or "panic(" in text
    if "attempting recovery" not in after:
        wrong.append("no recovery")
    many = 2 if name == "halt" else 1
    if len(re.findall("RP1XHCI: xhci0: exception", text)) != many or "RP1XHCI: xhci1: exception" in text:
        wrong.append(f"not {many} exceptions, all at xhci0")
    if len(re.findall("Port@01500000: .*enumerated 0x0627", text)) != 1 or "Port@01500000: AppleUSBHostPort::terminateDevice" in text:
        wrong.append("the mouse was not left alone")
    if re.search(r"(?m)^panic\(", text):
        wrong.append("panic")
    said = re.findall(r"RP1XHCI: xhci0: (?!exception|bus|xHCI)[^\n]*\([0-9a-f]{8} [0-9a-f]{8}\)", after)
    print(f"{name}:", "ok" if not wrong else f"FAILED: {wrong}", "|", *said, flush=True)
    return bool(wrong)


if __name__ == "__main__":
    if "KEEP" not in os.environ:
        build()
    sys.exit(sum([run(name) for name in os.environ.get("ONLY", " ".join(CASES)).split()]) > 0)
