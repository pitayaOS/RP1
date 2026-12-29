#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# plugin-linux.sh: builds fan-plugin.cpp for x86-64 Linux, as build/plugins/fan-plugin.so. Then PLUGIN=build/plugins/fan-plugin.so python3 -B Tools/Fan/qemu-test.py
set -e
cd "$(dirname "$0")/../.."
if [ "$(uname)" = Darwin ]; then
    mkdir -p build/plugins
    exec bash ../Shared/queued.sh lab --with Tools/Fan --back build/plugins/fan-plugin.so bash Tools/Fan/plugin-linux.sh
fi
mkdir -p build/plugins
clang++ -std=gnu++20 -O2 -Wall -Werror -shared -fPIC $(pkg-config --cflags glib-2.0) -I/opt/qemu/include -o build/plugins/fan-plugin.so Tools/Fan/fan-plugin.cpp
