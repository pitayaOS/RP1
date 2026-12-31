#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# plugin-linux.sh: builds cache-plugin.cpp for x86-64 Linux, as build/plugins/cache-plugin.so, for `cache-test.py --elsewhere`
set -e
cd "$(dirname "$0")/../.."
if [ "$(uname)" = Darwin ]; then
    mkdir -p build/plugins
    exec bash ../Shared/queued.sh lab --with Tools/XHCI/cache-plugin.cpp --with Tools/XHCI/plugin-linux.sh --back build/plugins/cache-plugin.so bash Tools/XHCI/plugin-linux.sh
fi
mkdir -p build/plugins
clang++ -std=gnu++20 -O2 -Wall -Werror -shared -fPIC $(pkg-config --cflags glib-2.0) -I/opt/qemu/include -o build/plugins/cache-plugin.so Tools/XHCI/cache-plugin.cpp
