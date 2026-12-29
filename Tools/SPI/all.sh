#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# all.sh: builds and tests everything that needs no Pi
set -euo pipefail; cd "$(dirname "$0")/../.."
Tools/build.sh test SPI; Tools/build.sh SPI; Tests/SPI/Kernel/build.sh; Tools/SPI/kc.sh driver; Tools/SPI/kc.sh model; Tools/SPI/qemu-test.py
