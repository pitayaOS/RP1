#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0

# mutate.sh <part> <header>: does the part's test notice a mistake? tests/mutations has one on each line: text => what to put in its place.
set -eu
[ $# = 2 ] || { echo "mutate.sh <part> <header>"; exit 64; }
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
try() {
    local line=$1 dir
    dir=$(mktemp -d "$work/XXXXXX")
    cp -R "$here" "$dir/parts"; cp -R "$here/../../../RP1Ethernet" "$dir/headers"
    if ! LINE=$line python3 -c '
import os, sys
line = os.environ["LINE"]
old, new = line.split(" => ") if " => " in line else (line.removesuffix(" =>"), "")
text = open(sys.argv[1]).read()
assert text.count(old) == 1, (old, text.count(old))
open(sys.argv[1], "w").write(text.replace(old, new))' "$dir/headers/$3" 2> "$dir/log"; then echo "NOT A MUTATION: $line: $(tail -1 "$dir/log")"; return; fi
    local result=0
    HEADERS="$dir/headers" STOP_AT_FIRST=1 timeout 45 "$dir/parts/check.sh" "$2" > "$dir/log" 2>&1 || result=$?
    if [ $result = 0 ]; then echo "NOT NOTICED: $line"
    elif grep -q 'FAILED line\|runtime error\|AddressSanitizer' "$dir/log"; then echo "noticed: $line"
    elif [ $result = 124 ]; then echo "noticed, it never ends: $line"
    else echo "ONLY THE COMPILER: $line: $(grep -m1 error "$dir/log")"; fi
}
export -f try; export here work
tr '\n' '\0' < "$here/$1/tests/mutations" | xargs -0 -P 8 -I '{}' bash -c 'try "$@"' - '{}' "$1" "$2" | tee "$work/all"
! grep -q '^[NO]' "$work/all"
