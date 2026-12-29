#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# kc.sh driver|nub|model: build/kc/<which>.development, a kernel collection with Apple's AppleARMPlatform, the reader, and
#   driver   the driver, as Tools/build.sh made it, for Tools/SPI/qemu-test.py oldtree
#   nub      the same with RP1 and RP1Fan, for a Pi
#   model    the driver on a model of the hardware, for Tools/SPI/qemu-test.py. Both kexts have the same class, so never together
set -euo pipefail; cd "$(dirname "$0")/../.."
more=()
built="build/xcode/Build/Products/${CONFIGURATION:-Release}"; kext="$built/RP1SPI.kext"
case "${1:-}" in
    driver) ;;
    nub) more=(--kext "$built/RP1.kext" --kext "$built/RP1Fan.kext");;
    model) kext=build/kernel-tests/RP1SPIModel.kext;;
    *) sed -n 4,7p "$0"; exit 2;;
esac
../Shared/kc.sh "build/kc/$1" --kext "$kext" ${more[@]+"${more[@]}"} --kext build/kernel-tests/RP1SPIReader.kext com.apple.driver.AppleARMPlatform
