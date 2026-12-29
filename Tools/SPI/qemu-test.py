#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""qemu-test.py [case...]: boots the collections of kc.sh in QEMU and checks what the log says. Logs in build/logs.

QEMU has no RP1. `oldtree` boots the real kext on a node outside of RP1's: it must say so and leave it
alone. (On a nub without a controller behind it: ../RP1/qemu-siblings.py.) The other cases boot the driver on a model of the controller and of the flash chip, below Apple's unmodified flash and NVRAM drivers:

    saves       three saves, a client that reads, and two more whose threads ask for the status all the time
    latch       the chip starts with its write-enable latch set, and init-command clears it
    nolatch     the same without init-command: shows that the problem is real
    readonly    allowed-commands lets only reads through
    dead        the controller works, and no chip is there
    chip        as the Pi's chip is, blank but for a bank at 64 KiB: two saves go to 16 KiB and to 0, and that bank stays
    powercut    the power goes at every write of a save, in three ways; then a restart and another save

The kernel is the snapshot's (../Shared); PI_SNAPSHOT chooses another for kc.sh. `powercut` needs the change to IONVRAMCHRPHandler.cpp in github.com/pitayaOS/xnu."""
import os, re, sys

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__)); os.chdir(f"{HERE}/../..")
sys.path.insert(0, "../Shared"); import qemu

# The node below RP1's, moved beside it, where the model needs nothing of RP1
DEVICE = re.sub(r"(?m)^    ", "", re.sub(r"(?m)^ {16}(reg|pins|replaces) = .*\n", "", open("DeviceTree/spi-rp1.dtsi").read()))
READER = '''            reader%d {
                name = "reader%d";
                compatible = "test,spi-reader";
                reg = <0x0 0x64 0x08010000 0x0 0x0 0x0 0x0 0x0>;
                stress = <%d>;%s
            };
'''
ALLOWED, READ_ONLY = "allowed-commands = [9f 05 03 04 06 02 20];", "allowed-commands = [9f 05 03];"


def node(init=True, only_reads=False, stress=False, saves=0):
    text = DEVICE
    assert text.count(ALLOWED) == 1 and text.count("init-command = [04];") == 1
    if not init:                                    # Apple's driver may then write the status register, as it wants to
        text = text.replace("init-command = [04];", "").replace(ALLOWED, READ_ONLY if only_reads else ALLOWED.replace("20]", "20 01]"))
    place = "            // A W25Q128"
    assert text.count(place) == 1
    return text.replace(place, "".join(READER % (i, i, i, f" saves = <{saves}>;" if saves else "") for i in ([0, 1, 2] if stress else [0])) + place)


def oldtree(log):
    story = qemu.run("build/kc/driver.development", log, nodes=[DEVICE], cpus=2, args="cpus=2", timeout=20)
    return story, {"it says what is wrong": "RP1SPI: spi0: not on a nub of RP1" in story,
                   "Apple's drivers do not start": "JEDEC" not in story}


def model(log, args="", **options):
    story = qemu.run("build/kc/model.development", log, nodes=[node(**options)], cpus=4, args=f"cpus=4 {args}", timeout=40)
    tells = {m[1]: m[0] for m in re.finditer(r"SPIModel: (\w+): .*", story)}
    last = tells.get("saved", "")
    number = lambda what, text=last: int((re.search(rf"(\d+) {what}", text) or [0, -1])[1])
    return story, tells, number, {
        "the driver starts": "RP1SPI: SSI 402*, a FIFO of 64" in story or "RP1SPI: SSI 4.02" in story,
        "the driver tells the chip's number": "RP1SPI: spi-flash: chip ef4018\n" in story.replace("\r", ""),
        "Apple's driver knows the chip": "JEDEC ID: 0xef4018" in story,
        "the reader's three ways agree": len(re.findall(r"SPIReader: .* agree ", story)) == 3 and "DIFFER" not in story,
        "a command whose sender does not wait": re.search(r"SPIReader: without waiting: called 1 times, status (0[02]); the next one 0, status \1", story) is not None,
        "attaching writes nothing": " 0 erases, 0 programs, 0 status writes" in tells.get("attached", ""),
        "all three saves ran": "SPIModel: done" in story,
        "nothing forbidden by the documents": last.endswith("violation: none"),
    }


def saves(log):
    story, _, number, checks = model(log, stress=True)
    return story, checks | {
        "three saves, four sectors each": number("erases") == 12 and number("programs") == 192, "no status write": number("status writes") == 0,
        "nothing outside the banks": "touched 0 to 7fff," in story, "the threads had no errors": len(re.findall(r"stress \d: \d+ transfers, 0 errors", story)) == 2}


def latch(log):
    story, _, number, checks = model(log, "spisr=2")
    return story, checks | {"no status write": number("status writes") == 0, "the saves arrive": number("erases") == 12}


def nolatch(log):
    story, _, number, checks = model(log, "spisr=2", init=False)
    return story, checks | {"status writes, as expected": number("status writes") > 0}


def readonly(log):
    story, tells, number, checks = model(log, init=False, only_reads=True)
    crc = lambda when: re.search(r"crc .*?,", tells.get(when, "crc ?,"))[0]
    return story, checks | {
        "the saves fail with our error": "0xe00002e2" in story, "the driver says why": "spi-flash: the command is not allowed" in story,
        "the chip is as before": number("erases") == 0 and number("programs") == 0 and crc("made") == crc("saved")}


def chip(log):
    story = qemu.run("build/kc/model.development", log, nodes=[node(saves=2)], cpus=4, args="cpus=4 spichip=1", timeout=30)
    crcs = re.findall(r"SPIReader: ([0-9a-f]{6}): crc (\w+) \2 \2, agree", story)
    before, after = dict(crcs[:3]), dict(crcs[3:])
    return story, {"attaching writes nothing": before.get("000000") == before.get("004000") == "690b37d3",
                   "both saves arrive": len(re.findall(r"SPIReader: save \d: 0,", story)) == 2 and "SPIReader: saves done" in story,
                   "two new banks": len({"690b37d3", after.get("000000", "690b37d3"), after.get("004000", "690b37d3")}) == 3,
                   "the bank at 64 KiB stays": before.get("010000") == after.get("010000") not in (None, "690b37d3")}


def powercut(log):
    with qemu.boot("build/kc/model.development", log, nodes=[node()], cpus=4, args="cpus=4 spisweep=1", timeout=300) as machine:
        machine.wait_for(r"SWEEP: done.*bad|panic\(", 290)
        machine.quit()
    story = open(log, errors="replace").read()
    done = re.search(r"SWEEP: done, (\d+) cuts, (\d+) left a bank damaged, (\d+) of them without an error, (\d+) bad", story)
    cuts, damaged, silent, bad = map(int, done.groups()) if done else (0, 0, -1, -1)
    print(f"  {done[0] if done else 'the sweep did not end'}")
    return story, {"a cut at every write": cuts == 3 * 68, "they do damage": damaged > 150, "always a good bank, and the next save arrives": bad == 0,
                   "no damage without an error": silent == 0, "nothing forbidden by the documents": re.search(r"SPIModel: swept.*violation: none", story)}


def faults(log):
    with qemu.boot("build/kc/model.development", log, nodes=[node()], cpus=4, args="cpus=4 spisweep=2", timeout=600) as machine:
        machine.wait_for(r"FAIL: done.*bad|panic\(", 590)
        machine.quit()
    story = open(log, errors="replace").read()
    done = re.search(r"FAIL: done, (\d+) faults, (\d+) banks damaged without an error, (\d+) bad", story)
    count, silent, bad = map(int, done.groups()) if done else (0, -1, -1)
    told = [int(n) for n in re.findall(r"FAIL: [^:]*: (\d+) of \d+ saves with an error", story)]
    print(f"  {done[0] if done else 'the faults did not end'}; saves with an error: {told}")
    return story, {"three kinds, 40 places each": count == 120, "they are told as errors": len(told) == 3 and min(told) > 20, "no damage without an error": silent == 0,
                   "always a good bank, and the next save arrives": bad == 0, "nothing forbidden by the documents": re.search(r"SPIModel: failed.*violation: none", story)}


def dead(log):
    story = qemu.run("build/kc/model.development", log, nodes=[node()], cpus=4, args="cpus=4 spidead=1", timeout=30).replace("\r", "")
    return story, {"the driver says that the chip does not answer": "RP1SPI: spi-flash: the chip does not answer\n" in story, "and gives no number": "spi-flash: chip " not in story}


CASES = [oldtree, dead, saves, latch, nolatch, readonly, chip, powercut, faults]
if __name__ == "__main__":
    if unknown := set(sys.argv[1:]) - {c.__name__ for c in CASES}:
        sys.exit(f"no such case: {' '.join(unknown)}; there are {' '.join(c.__name__ for c in CASES)}")
    os.makedirs("build/logs", exist_ok=True); wrong = 0
    for case in [c for c in CASES if not sys.argv[1:] or c.__name__ in sys.argv[1:]]:
        story, checks = case(f"build/logs/{case.__name__}.log")
        checks["no panic"] = "panic(" not in story and "Kernel trap" not in story
        checks["the system came up"] = "hello from user space" in story
        print(f"{case.__name__}:", *(f"  {'ok  ' if good else 'FAIL'} {what}" for what, good in checks.items()), sep="\n")
        wrong += sum(not good for good in checks.values())
    sys.exit(f"{wrong} checks failed" if wrong else 0)
