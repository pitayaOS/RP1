#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# build.sh [driver]...: builds the kexts with Xcode, outside the IDE, into build/xcode/Build/Products/<configuration>
# build.sh test [driver]...: runs the unit tests
# If ../Shared is there, it waits for its turn in the queue for builds, see ../Shared/README.md.
# A driver is RP1 (the base, with its test kext), Ethernet, Fan, Header, SPI or XHCI; without one, all. CONFIGURATION=Debug for a debug build.
cd "$(dirname "$0")/.." && mkdir -p build || exit 1
what=(-configuration "${CONFIGURATION:-Release}" build); name=build
[ "${1:-}" = test ] && { what=(-destination platform=macOS test); name=test; shift; }
[ $# -gt 0 ] || set -- all
r=0; queue=(../Shared/queued.sh build); [ -x "${queue[0]}" ] || queue=(env)
for driver in "$@"; do
    case "$driver" in all) scheme="All RP1 Drivers";; RP1) scheme=RP1;; Header) scheme=RP1Header;; Ethernet|Fan|SPI|XHCI) scheme="RP1$driver";; *) sed -n 4,7p "$0"; exit 2;; esac
    log="build/$name-$driver.log"
    "${queue[@]}" xcodebuild -project RP1.xcodeproj -scheme "$scheme" -derivedDataPath build/xcode "${what[@]}" > "$log" 2>&1 || r=$?
    grep -E '(error|warning): |^error|(BUILD|TEST) (SUCC|FAIL)|instructions, none|vtable slots|^Test Case.*failed|Executed ' "$log" | grep -v 'libkmod.a' | sort -u | cut -c1-300
    # The lines that scripts and people look for in a log: ../Shared/log/keep.tsv
    [ $name = build ] && [ $r = 0 ] && [ -f ../Shared/log/check.py ] && [ "$driver" != all ] && case "$driver" in RP1) kext=RP1;; Header) kext=RP1Header;; *) kext="RP1$driver";; esac &&
        { python3 -B ../Shared/log/check.py "build/xcode/Build/Products/${CONFIGURATION:-Release}/$kext.kext" || r=1; }
done
exit $r
