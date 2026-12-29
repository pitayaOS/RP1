#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""pull-test.py [rounds]: five USB devices on both controllers vanish at once while two of them, disks, are being written, in macOS in QEMU; 24 rounds. What must hold after each: every write that was under
way ends with an error soon, the disks' files go, the next round's devices come and work. At the end: nothing that belongs to a transfer or a device has become more, and the devices that stayed answer.

The disks have no contents (QEMU's null-co, each write takes 3 ms), so pulling one always hits writes under way. QEMU has no hub that works on its xHCI controller: this is what the controller's
driver sees of one that is pulled, not what AppleUSBHub does. Needs USBNET=1 Tools/XHCI/kc.sh mac <name>; COLLECTION names it. SEED=<n> repeats a run's delays.

If objects of devices are left that are gone, a program of macOS may hold them: the kernel keeps a device that it has told to a program until the program takes the message. Then the test ends the
programs that ask for USB devices, one after the other, says at which one the objects go, and fails if they stay. HOLDERS=1: it lists those programs in any case. FREEZE=UserEventAgent shows how that
looks: that program stands still during the rounds, and runs again before the count. SLEEP=1: macOS is told to go to sleep in each round, at about the time of the pull."""
import base64
import gzip
import os
import random
import re
import subprocess
import sys
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path[:0] = [os.path.join(HERE, "../RP1/pi")]
import guest

os.chdir(guest.ROOT)
OUT, ROUNDS = "build/pull-test", int(sys.argv[1]) if len(sys.argv) > 1 else 24
SEED = int(os.environ.get("SEED", time.time()))
CLASSES = """RP1XHCI RP1DMAMapper IODMACommand IOBufferMemoryDescriptor AppleUSBHostDMACommandPool IOUSBHostDevice IOUSBHostInterface IOUSBHostPipe IOUSBMassStorageDriver
IOUSBMassStorageInterfaceNub IOBlockStorageDriver IOMedia IOMediaBSDClient IOHIDInterface IOEthernetInterface AppleUSBECMData""".split()
LOOK = f"""#!/bin/sh
echo; echo "COUNT-$1 $(ioclasscount {' '.join(CLASSES)} 2>/dev/null | tr -d ' ' | tr '\\n' ' ')"
echo "DEVICES-$1 $(ioreg -r -c IOUSBHostDevice -d 1 -w0 | grep -c '+-o')"
echo "BUSY-$1 $(ioreg -w0 | grep -E 'busy [1-9]' | sed 's/^[ |]*//' | cut -c1-120 | head -5 | tr '\\n' ';')"
echo "LOOK-END-$1"
"""
# A whole spindump (every process and the kernel's threads) comes out over the console, twice, because kernel messages tear lines; whole() puts it together again
WHOLE = r"""
whole() { gzip -9 < $2 | base64 -b 100 > whole.b64; for pass in 1 2; do awk -v n="$1" -v all="$(wc -l < whole.b64 | tr -d ' ')" '{ printf "\nDUMP-%s %05d/%05d %s.\n", n, NR, all, $0 }' whole.b64; done; }
"""
# The kernel holds a device that has been told to a program (IOServiceUserNotification) until the program takes the message. So: which programs ask for USB devices, and how many objects are left when each has ended
HOLDERS = "#!/bin/sh" + WHOLE + r"""
count() { ioclasscount IOUSBHostDevice | tr -dc 0-9; }
echo; echo "HOLD: objects: $(count), devices: $(ioreg -r -c IOUSBHostDevice -d 1 -w0 | grep -c '+-o')"
if [ -n "$1" ]; then
    killall -CONT "$1"; sleep 10; echo "HOLD: $1 runs again: $(count) objects"
fi
lsmp -a > lsmp.txt 2>/dev/null
for pid in $(awk '/^Process \(/ { split($2, a, /[()]/); p = a[2] } /IOServiceUserNotification.*IOUSB/ { n[p]++ } END { for (p in n) print p }' lsmp.txt); do
    [ "$pid" -gt 1 ] || continue
    before=$(count); name=$(ps -o comm= -p $pid); state=$(ps -o stat= -p $pid); asks=$(awk -v w="($pid)" '/^Process \(/ { p = $2 } p == w && /IOServiceUserNotification.*IOUSB/ { n++ } END { print n }' lsmp.txt)
    [ "$before" -gt 6 ] || { echo "HOLD: $name ($state) asks $asks times for USB"; continue; }
    # where it waits, in the kernel too
    spindump $pid 1 100 -noProcessingWhileSampling -stdout 2>/dev/null > hold.txt; echo "HOLD: spindump $(wc -l < hold.txt) lines"
    whole $pid hold.txt
    kill -9 $pid; sleep 8; echo "HOLD: $name ($state) asks $asks times for USB; ended: $before objects before, $(count) after"
done
echo "HOLD: at last $(count) objects"
echo HOLD-END
"""
# For writes that do not come back: where they are in the kernel, what is busy, and what the power management waits for
STUCK = "#!/bin/sh" + WHOLE + r"""
echo; echo "STUCK: $(date +%T), pid $1"
ps -M -p $1 | sed 's/^/STUCK: /'
ioreg -w0 | grep -E 'busy [1-9]|!active|inactive' | sed 's/^[ |]*/STUCK: /' | cut -c1-160 | head -20
pmset -g assertions | head -30 | sed 's/^/STUCK: /'
spindump $1 1 100 -noProcessingWhileSampling -stdout 2>/dev/null > spin.txt; echo "STUCK: spindump $(wc -l < spin.txt) lines"
whole $1 spin.txt
echo STUCK-END
"""
KINDS = "all at once, writes under way", "all while the machine stands still", "all at once, and plugs that touch again", "one after the other"
problems = []


def wrong(what):
    problems.append(what)
    print("FAILED", what, flush=True)


def look(m, when):
    time.sleep(20)                      # what is let go later: IOKit's threads for that, and macOS's own look at the disks
    m.type(f"sh look.sh {when}\r")
    if not m.wait_for(f"\nLOOK-END-{when}", 120):
        wrong(f"no answer to look {when}")
        return {}, -1
    text = m.text()
    print(f"    {when}: {re.search(f'COUNT-{when} (.*)', text)[1]}; busy: {re.search(f'BUSY-{when}(.*)', text)[1].strip() or 'nobody'}", flush=True)
    return {name: int(n) for name, n in re.findall(r"(\w+)=(\d+)", re.search(f"\nCOUNT-{when} (.*)", text)[1])}, int(re.search(f"\nDEVICES-{when} (\\d+)", text)[1])


def tell(m, *commands):
    """To QEMU's monitor, one after the other, and what it has against them"""
    for command in commands:
        said = m.monitor(command).strip()
        if said and said != "OK":
            print(f"    QEMU: {command}: {said}", flush=True)


def at_once(m, commands):
    """All in one go, without waiting for an answer to each"""
    line = m._monitor.socket
    patience, said = line.gettimeout(), b""
    line.sendall("".join(c + "\n" for c in commands).encode())
    line.settimeout(2)                      # the answers are over when nothing comes for so long
    try:
        while got := line.recv(65536):
            said += got
    except TimeoutError:
        pass
    finally:
        line.settimeout(patience)
    for line in said.decode(errors="replace").split("\n"):
        if "rror" in line:
            print(f"    QEMU: {line}", flush=True)


def whole(text, log):
    dumps = {}
    for name, n, count, data in re.findall(r"\nDUMP-(\d+) (\d{5})/(\d{5}) ([\w+/=]+)\.(?=\n)", text):
        dumps.setdefault((name, int(count)), {})[int(n)] = data
    for (name, count), lines in dumps.items():
        missing = [n for n in range(1, count + 1) if n not in lines]
        try:
            data = b"" if missing else gzip.decompress(base64.b64decode("".join(lines[n] for n in sorted(lines))))
        except (OSError, ValueError, EOFError, zlib.error) as error:
            missing, data = [str(error)], b""
        if data:
            with open(f"{log[:-4]}.spin-{name}.txt", "wb") as f:
                f.write(data)
        print(f"    process {name}: " + (f"{log[:-4]}.spin-{name}.txt" if data else f"its spindump is torn: {missing[:5]}"), flush=True)


def one_round(m, n):
    kind = (n - 1) % len(KINDS)
    # Each controller has four ports; a keyboard and a mouse are on the first ones, and stay. Without a number for the port QEMU puts a hub into the last free one, which does not work
    disks = {f"a{n}": "xhci.0,port=3", f"b{n}": "second.0,port=2"}
    others = {f"n{n}": "usb-net,bus=xhci.0,port=4", f"k{n}": "usb-kbd,bus=second.0,port=3", f"m{n}": "usb-mouse,bus=second.0,port=4"}
    tell(m, *(f"drive_add 0 if=none,id=d{i},driver=null-co,size={256 << 20},latency-ns=3000000,read-zeroes=on" for i in disks),
         *(f"device_add usb-storage,drive=d{i},id={i},bus={bus}" for i, bus in disks.items()), *(f"device_add {what},id={i}" for i, what in others.items()))
    if "SLEEP" in os.environ:                   # it says so 1 to 4 s after the disks are there; the pull comes up to 1 s after the first writes
        m.type(f"(sleep {random.randint(1, 4)}; pmset sleepnow) > /dev/null 2>&1 &\r")
    m.type(f"./writers {n} 2\r")
    if not m.wait_for(f"\nPULL-{n} (writing|ended)", 200):
        return wrong(f"round {n}: nothing is written")
    delay = random.uniform(0, 1)
    time.sleep(delay)
    away = [f"device_del {i}" for i in random.sample([*disks, *others], 5)]
    if kind == 3:
        for command in away:
            tell(m, command)
            time.sleep(random.uniform(0, 0.15))
    else:
        again = [f"device_add usb-kbd,id=t{n},bus=xhci.0,port=3", f"device_add usb-mouse,id=u{n},bus=second.0,port=2"]
        at_once(m, ["stop", *away, "cont"] if kind == 1 else away)
        if kind == 2:                   # they are gone before anybody can have finished with them
            for touch in range(3):
                at_once(m, [command.replace("id=", f"id=x{touch}") for command in again])
                time.sleep(random.uniform(0, 0.2))
                at_once(m, [f"device_del x{touch}t{n}", f"device_del x{touch}u{n}"])
    ended = m.wait_for(rf"\nPULL-{n} ended((?:: \d+ MiB written, \d+ x ENXIO, \d+ x EIO, other \d+, the last call took [\d.]+ s, the disks were gone after [\d.]+ s| FAILED: \d of \d disks came| FAILED: \d+ of \d+ writes did not come back|: .*FAILED: a disk is still there after [\d.]+ s)\n)", 600)
    print(f"{'ok    ' if ended and 'FAILED' not in ended[1] else 'FAILED'} {n}, {KINDS[kind]}, {delay:.2f} s after the first writes{ended[1].strip() if ended else ': it did not end'}", flush=True)
    if not ended or "FAILED" in ended[1]:
        problems.append(f"round {n}{ended[1] if ended else ' did not come back'}")
    elif float(re.search(r"took ([\d.]+) s", ended[1])[1]) > 20:
        wrong(f"round {n}: a program waited too long for its error")


def main():
    if ROUNDS < len(KINDS):
        sys.exit(f"at least {len(KINDS)} rounds: what is counted at the end is held beside the count after each kind once")
    random.seed(SEED)
    os.makedirs(OUT, exist_ok=True)
    for source, name, more in ("Tools/XHCI/pull/writers.c", "writers", ["-std=gnu23"]), ("Tools/RP1/pi/rp1check.c", "rp1check", ["-framework", "IOKit", "-framework", "CoreFoundation"]):
        subprocess.run(["xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=26.0", "-O2", "-Wall", "-Wextra", "-Werror", source, *more, "-o", f"{OUT}/{name}"], check=True)
    with open(OUT + "/look.sh", "w") as f:
        f.write(LOOK)
    with open(OUT + "/holders.sh", "w") as f:
        f.write(HOLDERS)
    with open(OUT + "/stuck.sh", "w") as f:
        f.write(STUCK)
    subprocess.run(["tar", "-czf", OUT + "/job.tgz", "--no-xattrs", "-C", OUT, "look.sh", "holders.sh", "stuck.sh", "writers", "rp1check"], check=True, env={**os.environ, "COPYFILE_DISABLE": "1"})
    log = os.environ.get("LOG", "build/logs/pull-test.log")
    with guest.boot(os.environ.get("COLLECTION", "build/kc/usbnet.development"), log, os.path.basename(log)[:-4], timeout=7200) as m:
        guest.deliver(m, OUT + "/job.tgz", "/tmp/pull")
        if "SLEEP" not in os.environ:           # with nobody at it macOS goes to sleep, in the middle of a round
            m.type("(caffeinate -i -m -s > /dev/null 2>&1 &)\r")
        print(f"macOS runs, SEED={SEED}", flush=True)
        first, devices = look(m, "start")
        early = {}
        if "FREEZE" in os.environ:
            m.type(f"killall -STOP {os.environ['FREEZE']}; echo FROZEN=$?\r")
            m.wait_for("\nFROZEN=", 30)
        for n in range(1, ROUNDS + 1):
            one_round(m, n)
            if "did not come back" in (problems or [""])[-1]:
                m.wait_for("\nSTUCK-END", 300)
                break
            if not m.running() or re.search(r"(?m)^panic\(", m.text()):
                wrong("macOS has ended or panicked")
                break
            if n == len(KINDS):
                early, _ = look(m, "early")       # each kind once: by then the pools have what they keep
        else:
            late, left = look(m, "late")
            for name in CLASSES:
                if name != "IOUSBHostDevice" and late.get(name, 0) > early.get(name, 0) + (0 if ROUNDS <= len(KINDS) else 2):
                    wrong(f"{name}: {early.get(name)} after round {len(KINDS)}, {late.get(name)} after round {ROUNDS}")
            if left != devices:
                wrong(f"{left} USB devices at the end, {devices} at the start")
            many = late.get("IOUSBHostDevice", 0) > first.get("IOUSBHostDevice", 0) + 2
            if many or "HOLDERS" in os.environ or "FREEZE" in os.environ:
                m.type(f"sh holders.sh {os.environ.get('FREEZE', '')}\r")
                m.wait_for("\nHOLD-END", 1200)
                print("\n".join("    " + line for line in m.text().split("\n") if line.startswith("HOLD: ")), flush=True)
                last = re.search(r"\nHOLD: at last (\d+) objects", m.text())
                if not last or int(last[1]) > first.get("IOUSBHostDevice", 0) + 2:
                    wrong(f"IOUSBHostDevice: {first.get('IOUSBHostDevice')} at the start, {last and last[1]} at the end, and no program holds them")
            m.type("LATE=1.9 ./rp1check requests 5; echo CHECK=$?\r")
            done = m.wait_for(r"\nCHECK=(\d+)", 120)
            if not done or done[1] != "0":
                wrong("the devices that stayed do not answer all requests")
        text = m.text()
    whole(text.replace("\r", ""), log)
    for line in sorted(set(re.findall(r"(?m)^(RP1XHCI: .*|.*panic\(.*)$", text.split("PULL-1 writing", 1)[-1]))):
        print("    log:", line[:200])
    print("ok" if not problems else f"FAILED: {len(problems)} problems, SEED={SEED}")
    return bool(problems)


sys.exit(main())
