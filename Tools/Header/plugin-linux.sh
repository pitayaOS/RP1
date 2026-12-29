#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# plugin-linux.sh: builds i2c-plugin.cpp for x86-64 Linux, on a computer with that, as build/plugins/i2c-plugin.so. Then PLUGIN=build/plugins/i2c-plugin.so python3 -B Tools/Header/qemu-test.py
set -e
cd "$(dirname "$0")/../.."
if [ "$(uname)" = Darwin ]; then
    mkdir -p build/plugins
    exec bash ../Shared/queued.sh lab --with Tools/Header --with Tests/Header --with RP1Header --with RP1 --back build/plugins/i2c-plugin.so bash Tools/Header/plugin-linux.sh
fi
mkdir -p build/plugins
clang++ -std=gnu++20 -O2 -Wall -Werror -shared -fPIC $(pkg-config --cflags glib-2.0) -I/opt/qemu/include -o build/plugins/i2c-plugin.so Tools/Header/i2c-plugin.cpp
