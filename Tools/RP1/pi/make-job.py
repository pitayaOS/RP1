#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""make-job.py [--requests s] [--busy s] [--replugs n] [--burn s] [--cool s] [--nvram] [--peer address]: build/pi-nubs/job.tgz, for a Pi or qemu-job.py:
job/run.sh, rp1check built from rp1check.c, and the settings. The peer is the other end for the network, see job/run.sh; without one that part is left out."""
import argparse
import io
import os
import re
import subprocess
import tarfile
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))


def make(out, requests=5, busy=60, replugs=10, burn=240, cool=180, nvram=False, peer="", port=8399):
    os.makedirs(os.path.dirname(out), exist_ok=True)
    config = (f"PEER={peer}\nPORT={port}\nREQUESTS={requests}\nBUSY={busy}\nREPLUGS={replugs}\nBURN={burn}\nCOOL={cool}\nNVRAM={'yes' if nvram else 'no'}\n").encode()
    with tempfile.TemporaryDirectory() as folder, tarfile.open(out, "w:gz") as tar:       # its own folder: several may be made at once
        tool = os.path.join(folder, "rp1check")
        subprocess.run(["xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=26.0", "-O2", "-Wall", "-Wextra", "-Werror", f"{HERE}/rp1check.c",
                        "-framework", "IOKit", "-framework", "CoreFoundation", "-Wl,-x,-dead_strip", "-o", tool], check=True)
        # Without --nvram the part that sets the variable is not in the archive at all: nobody runs it by mistake
        script = open(f"{HERE}/job/run.sh").read()
        if not nvram:
            script, cut = re.subn(r'(?ms)^if \[ "\$NVRAM" = yes \]; then\n.*?^fi\n', "", script)
            assert cut == 1 and "nvram " not in re.sub(r"(?m)^#.*", "", script), "job/run.sh: the NVRAM part is not where it was"
        info = tarfile.TarInfo("rp1job/run.sh")
        info.size = len(script.encode())
        tar.addfile(info, io.BytesIO(script.encode()))
        tar.add(tool, "rp1job/rp1check")
        info = tarfile.TarInfo("rp1job/config")
        info.size = len(config)
        tar.addfile(info, io.BytesIO(config))
    return config.decode()


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    for name, default in (("requests", 5), ("busy", 60), ("replugs", 10), ("burn", 240), ("cool", 180)):
        ap.add_argument(f"--{name}", type=int, default=default)
    ap.add_argument("--nvram", action="store_true", help="also set one NVRAM variable, rp1-nubs-test")
    ap.add_argument("--peer", default="")
    opt = ap.parse_args()
    out = os.path.join(ROOT, "build/pi-nubs/job.tgz")
    print(out, make(out, opt.requests, opt.busy, opt.replugs, opt.burn, opt.cool, opt.nvram, opt.peer).replace("\n", " "))
