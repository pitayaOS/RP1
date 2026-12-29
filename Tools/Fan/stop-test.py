#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""stop-test.py <collection>: the fan's driver is ended in macOS in QEMU, with an app's curve in force and its connection open. `kmutil unload -c` says 0 and does nothing; IOCatalogueTerminate ends it. The fan has to be at full speed afterwards, and stay there.
The collection has the kexts of Tools/Header/qemu-test.py and the fan's."""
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


def duty(m):
    return int(m.monitor(f"xp /1wx {usb_machine.RP1 + 0x9C050:#x}").split()[-1], 16)


os.makedirs(OUT, exist_ok=True)
subprocess.run(["xcrun", "clang", "-arch", "arm64", "-O1", "-Wall", "-Wextra", "-Werror", "-mmacosx-version-min=26.0", "-framework", "IOKit", "-framework", "CoreFoundation", "-o", OUT + "/fan-test", "Tools/Fan/fan-test.c"], check=True)
subprocess.run(["codesign", "-f", "-s", "-", OUT + "/fan-test"], check=True, capture_output=True)
with open(OUT + "/end-class.c", "w") as f:
    f.write('#include <IOKit/IOKitLib.h>\n#include <IOKit/IOKitServer.h>\n#include <stdio.h>\nint main(int n, char **a) { (void)n; printf("CATALOGUE=%x\\n", IOCatalogueTerminate(kIOMainPortDefault, kIOCatalogServiceTerminate, a[1])); return 0; }\n')
subprocess.run(["xcrun", "clang", "-arch", "arm64", "-Wall", "-Werror", "-mmacosx-version-min=26.0", "-framework", "IOKit", "-o", OUT + "/end-class", OUT + "/end-class.c"], check=True)
subprocess.run(["codesign", "-f", "-s", "-", OUT + "/end-class"], check=True, capture_output=True)
subprocess.run(["tar", "-czf", OUT + "/stop.tgz", "--no-xattrs", "-C", OUT, "fan-test", "end-class"], check=True, env={**os.environ, "COPYFILE_DISABLE": "1"})
STATE = r"echo; echo STATE-%s: $(ioreg -w0 -r -c RP1Fan -d 1 | grep -o 'class RP1Fan.*' | head -1); echo AT-%s"


def state(m, when):
    m.type(STATE % (when, when) + "\r")
    m.wait_for(rf"\nAT-{when}", 30)
    said = re.search(rf"\nSTATE-{when}:(.*)", m.text().replace("\r", ""))
    print(f"{when}: duty {duty(m)} of 2000; {(said[1].strip() or 'no driver') if said else '?'}", flush=True)
    return duty(m), said[1].strip() if said else "?"


with guest.boot(sys.argv[1], "build/logs/fan-stop.log", "fan-stop", header=True) as m:
    guest.deliver(m, OUT + "/stop.tgz", "/tmp/fan")
    m.type("./fan-test hold 128 & sleep 8\r")
    curve = m.wait_for("an app's curve counts now", 60)
    time.sleep(8)
    before = state(m, "curve")
    m.type("kmutil unload -v -c RP1Fan; echo UNLOAD=$?\r")
    m.wait_for(r"\nUNLOAD=\d+", 120)
    state(m, "kmutil")
    m.type("./end-class RP1Fan\r")               # what kextunload does: IOCatalogueTerminate
    m.wait_for(r"\nCATALOGUE=\w+", 120)
    time.sleep(6)
    held = state(m, "catalogue")
    m.type("kill -9 %1\r")
    stopped = m.wait_for("stopped; the fan stays at full speed", 60)
    time.sleep(6)
    after = state(m, "killed")
    text = m.text().replace("\r", "")
    print("\n".join(line for line in text.split("\n") if re.search(r"RP1Fan: |^UNLOAD|^CATALOGUE|panic\(", line))[-3000:])
ok = bool(curve and stopped) and before[0] == 1004 and after == (2000, "")
print("ok" if ok else "FAILED")
sys.exit(not ok)
