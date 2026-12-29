#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0

# check.sh ethernet-mac|ethernet-phy...: a second, stricter model of the GEM and one of the PHY. Builds a part's test with the sanitizers and runs it, then compiles its header alone as kernel code.
set -eu
[ $# -gt 0 ] || { echo "check.sh ethernet-mac|ethernet-phy..."; exit 64; }
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
warnings=(-Wall -Wextra -Wshadow -Wconversion -Werror)
includes=()
for dir in "${HEADERS:-$here/../../../RP1Ethernet}" "$here"/ethernet-*/tests; do includes+=(-I "$dir"); done       # GEM.hpp and PHY.hpp
for part in "$@"; do
    echo "== $part"
    xcrun clang++ -std=c++20 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Wshadow -Werror \
        "${includes[@]}" "$here/$part/tests/test.cpp" -o "$out/test"
    if grep -q '"count"' "$here/$part/tests/test.cpp"; then      # a test in groups: side by side, and every one has to pass
        groups=()
        for ((i = 0, n = $("$out/test" count); i < n; ++i)); do
            { "$out/test" "$i" > "$out/$i.log" 2>&1 || { touch "$out/failed"; exit 1; }; } & groups+=($!)
        done
        [ "${#groups[@]}" -gt 0 ]
        if [ -n "${STOP_AT_FIRST:-}" ]; then                    # for mutate.sh: one group that fails is enough
            while [ -n "$(jobs -r)" ] && [ ! -e "$out/failed" ]; do sleep 0.1; done
            if [ -e "$out/failed" ]; then cat "$out"/*.log; for i in "${groups[@]}"; do pkill -P "$i" || true; done; exit 1; fi
        fi
        result=0
        for i in "${!groups[@]}"; do wait "${groups[$i]}" || result=1; cat "$out/$i.log"; done
        [ $result = 0 ]
    else
        "$out/test"
    fi
    for kernel in "$here/$part"/tests/kernel.cpp; do
        xcrun clang++ -std=c++20 -target arm64e-apple-macos26.0 -mkernel -DKERNEL -fno-exceptions -fno-rtti -Os \
            "${warnings[@]}" "${includes[@]}" -c "$kernel" -o "$out/kernel.o"
        echo "kernel build: ok; undefined: $(nm -u "$out/kernel.o" | tr '\n' ' ')"
    done
done
