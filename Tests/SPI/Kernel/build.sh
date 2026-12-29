#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# build.sh: the two test kexts, in build/kernel-tests:
#   RP1SPIModel.kext    the driver, on models of the controller and the chip (Model.cpp)
#   RP1SPIReader.kext   a client that only reads (Reader.cpp), for QEMU and for the Pi
set -euo pipefail; cd "$(dirname "$0")/../../.."; out="$PWD/build/kernel-tests"; mkdir -p "$out"; sdk=$(xcrun --sdk macosx --show-sdk-path)
flags=(-arch arm64e -mcpu=apple-a12 -mgeneral-regs-only -mmacosx-version-min=26.0 -isysroot "$sdk" -mkernel -nostdinc
       -I"$sdk/System/Library/Frameworks/Kernel.framework/Headers" -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
       -fno-builtin -fno-common -fno-jump-tables -O2 -g -Wall -Werror -Wno-inconsistent-missing-override -Wno-deprecated-declarations)
kext() {    # <name> <class> <compatible> <source>... ; then flags in EXTRA
    local name=$1 class=$2 compatible=$3; shift 3; local dir="$out/$name.kext/Contents" objects=(); rm -rf "$out/$name.kext"; mkdir -p "$dir/MacOS"
    cat > "$out/$name-info.c" <<C
#include <mach/mach_types.h>
extern kern_return_t _start(kmod_info_t *, void *); extern kern_return_t _stop(kmod_info_t *, void *);
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(io.xcr.test.$name, "1.0.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = 0; __private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
C
    xcrun clang "${flags[@]}" -c "$out/$name-info.c" -o "$out/$name-info.o"; objects+=("$out/$name-info.o")
    for source in "$@"; do
        local object; object="$out/$name-$(basename "$source" .cpp).o"; objects+=("$object")
        xcrun clang++ "${flags[@]}" -DRP1_ACCESS='"../Tests/SPI/Kernel/ModelAccess.hpp"' -std=gnu++20 -fapple-kext -fno-exceptions -fno-rtti -c "$source" -o "$object"
    done
    xcrun clang++ -arch arm64e -mmacosx-version-min=26.0 -isysroot "$sdk" -nostdlib -Xlinker -kext -Xlinker -export_dynamic -lkmodc++ -lkmod -lcc_kext \
        "${objects[@]}" -o "$dir/MacOS/$name" 2> >(grep -v 'was built for newer' >&2)
    cat > "$dir/Info.plist" <<P
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>io.xcr.test.$name</string><key>CFBundleExecutable</key><string>$name</string>
<key>CFBundleName</key><string>$name</string><key>CFBundlePackageType</key><string>KEXT</string>
<key>CFBundleVersion</key><string>1.0.0</string><key>CFBundleShortVersionString</key><string>1.0.0</string>
<key>OSBundleRequired</key><string>Root</string>
<key>IOKitPersonalities</key><dict><key>$name</key><dict>
<key>CFBundleIdentifier</key><string>io.xcr.test.$name</string><key>IOClass</key><string>$class</string>
<key>IOProviderClass</key><string>IOService</string><key>IONameMatch</key><string>$compatible</string></dict></dict>
<key>OSBundleLibraries</key><dict>
<key>com.apple.driver.AppleARMPlatform</key><string>1.0.0</string>
<key>com.apple.kpi.iokit</key><string>20.0</string><key>com.apple.kpi.libkern</key><string>20.0</string>
<key>com.apple.kpi.mach</key><string>20.0</string><key>com.apple.kpi.unsupported</key><string>20.0</string></dict>
</dict></plist>
P
    codesign -f -s - "$out/$name.kext" 2>/dev/null; python3 ../Shared/check_kext.py "$dir/MacOS/$name"
}
kext RP1SPIModel RP1SPI raspberrypi,rp1-spi RP1SPI/RP1SPI.cpp Tests/SPI/Kernel/Model.cpp
kext RP1SPIReader RP1SPIReader test,spi-reader Tests/SPI/Kernel/Reader.cpp
