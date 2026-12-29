#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# build.sh: the Pico's programs, build/pico-out/partner.uf2 and sensors.uf2. PICO_TOOLS=<folder> has Raspberry Pi's SDK in sdk/, Arm's compiler in arm/ and picotool in picotool/.
set -euo pipefail; cd "$(dirname "$0")/../.."
tools="${PICO_TOOLS:?is the folder with sdk/, arm/ and picotool/}"
[ -d "$tools/sdk" ] || { echo "build.sh: no $tools/sdk" >&2; exit 1; }
export PATH="$PATH:/opt/homebrew/bin:/usr/local/bin:/Applications/CMake.app/Contents/bin" PICO_SDK_PATH=$tools/sdk PICO_TOOLCHAIN_PATH=$tools/arm
cmake -S Tools/Pico -B build/pico -G Ninja -DPICO_BOARD=pico2_w -Dpicotool_DIR="$tools/picotool/lib/cmake/picotool" -DCMAKE_BUILD_TYPE=Release
cmake --build build/pico
mkdir -p build/pico-out; for name in partner sensors; do cp build/pico/$name.uf2 build/pico/$name.elf build/pico/$name.dis build/pico-out/; done
