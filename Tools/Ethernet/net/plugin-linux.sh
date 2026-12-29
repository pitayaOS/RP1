#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# plugin-linux.sh: builds gem-plugin.cpp for x86-64 Linux, on a computer with that, as build/plugins/gem-plugin.so. Then PLUGIN=build/plugins/gem-plugin.so python3 -B Tools/Ethernet/qemu-net.py
set -e
cd "$(dirname "$0")/../../.."
if [ "$(uname)" = Darwin ]; then
    mkdir -p build/plugins
    exec bash ../Shared/queued.sh lab --with Tools/Ethernet/net --with RP1Ethernet --with Tests/Ethernet --back build/plugins/gem-plugin.so bash Tools/Ethernet/net/plugin-linux.sh
fi
mkdir -p build/plugins
clang++ -std=gnu++20 -O2 -Wall -Werror -shared -fPIC $(pkg-config --cflags glib-2.0) -I/opt/qemu/include -o build/plugins/gem-plugin.so Tools/Ethernet/net/gem-plugin.cpp
