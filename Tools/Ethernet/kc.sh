#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# kc.sh: build/kc/ethernet.development, a kernel collection with the built kext, the base driver's and the networking family (../Shared/kc.sh)
set -euo pipefail; cd "$(dirname "$0")/../.."
../Shared/kc.sh build/kc/ethernet --kext "build/xcode/Build/Products/${CONFIGURATION:-Release}/RP1Ethernet.kext" --kext "build/xcode/Build/Products/${CONFIGURATION:-Release}/RP1.kext" \
    com.apple.iokit.IONetworkingFamily com.apple.security.sandbox com.apple.driver.AppleMobileFileIntegrity com.apple.driver.watchdog com.apple.security.quarantine
