#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""end-test.py <collection>: macOS in QEMU halts, and in a second start panics, while an app's fan curve asks for half speed. The fan has to be at full speed afterwards, and stay there, although the
timer and the curve are still there. The collection has the kexts of Tools/Header/qemu-test.py and the fan's; ends without a curve are in qemu-test.py."""
import concurrent.futures
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path[:0] = [os.path.join(HERE, "../RP1/pi")]
import guest
import usb_machine

os.chdir(guest.ROOT)
OUT = "build/fan-end"
SIGNS = {"halt": r"IOPlatformHaltRestartAction -> |CPU halted|halted", "panic": r"panic\("}


def duty(m):
    return int(m.monitor(f"xp /1wx {usb_machine.RP1 + 0x9C050:#x}").split()[-1], 16)


def end(how):
    with guest.boot(sys.argv[1], f"build/logs/fan-{how}.log", f"fan-{how}", header=True, qemu_args=("-no-shutdown",)) as m:       # or it is gone before its registers are read
        guest.deliver(m, OUT + "/job.tgz", "/tmp/fan")
        m.type(f"./fan-test end {how}\r")
        half = m.wait_for("HALF SPEED", 60)
        before, early = duty(m), re.search(SIGNS[how], m.text())
        ended = m.wait_for(SIGNS[how], 180)
        time.sleep(10)                                          # time enough for the timer to come again
        after = duty(m)
        return bool(half and ended) and not early and (before, after) == (1004, 2000), f"duty {before} before and {after} after, of 2000{'' if ended else ', AND IT DID NOT END'}"


os.makedirs(OUT, exist_ok=True)
subprocess.run(["xcrun", "clang", "-arch", "arm64", "-O1", "-Wall", "-Wextra", "-Werror", "-mmacosx-version-min=26.0", "-framework", "IOKit", "-framework", "CoreFoundation", "-o", OUT + "/fan-test", "Tools/Fan/fan-test.c"], check=True)
subprocess.run(["strip", OUT + "/fan-test"], check=True, capture_output=True)
subprocess.run(["codesign", "-f", "-s", "-", OUT + "/fan-test"], check=True, capture_output=True)
subprocess.run(["tar", "-czf", OUT + "/job.tgz", "--no-xattrs", "-C", OUT, "fan-test"], check=True, env={**os.environ, "COPYFILE_DISABLE": "1"})
with concurrent.futures.ThreadPoolExecutor(2) as pool:
    results = list(pool.map(end, SIGNS))
for how, (ok, what) in zip(SIGNS, results):
    print(f"{how}: {'ok' if ok else 'FAILED'}, {what}")
sys.exit(not all(ok for ok, _ in results))
