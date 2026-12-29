#!/bin/bash
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# kc.sh disk|mac [name [kext]...]: build/kc/<name, or which>.development, a kernel collection with the built kext, the base driver's and Apple's USB stack (../Shared/kc.sh).
#   disk   with Apple's USB disk driver, for smoke-test.py
#   mac    with what macOS itself needs, from the system in PLAYGROUND, for input-test.py and ../RP1/pi/qemu-job.py. As in the Pi's collections,
#          Apple's USB disk and sound drivers and RP1's Ethernet, SPI and fan drivers are in it, and PiStorage without PiEthernet and PiFan, which would start on those nubs too
# Kexts named after that go in as well.
# USBNET=1: with Apple's drivers for serial ports and network adapters over USB
# APPLE="id id": with these kexts of Apple's as well, by identifier
set -euo pipefail; cd "$(dirname "$0")/../.."
built="build/xcode/Build/Products/${CONFIGURATION:-Release}"; kexts=(--kext "$built/RP1XHCI.kext" --kext "$built/RP1.kext")
ids=(com.apple.iokit.IOUSBHostFamily com.apple.driver.usb.AppleUSBXHCI com.apple.driver.usb.AppleUSBHub com.apple.driver.usb.AppleUSBHostCompositeDevice
     com.apple.driver.usb.IOUSBHostHIDDevice com.apple.driver.usb.IOUSBHostHIDDeviceSafeBoot
     com.apple.iokit.IOHIDFamily com.apple.iokit.IOHIDEventDriver com.apple.iokit.IOHIDEventDriverSafeBoot
     com.apple.security.sandbox com.apple.driver.AppleMobileFileIntegrity com.apple.driver.watchdog com.apple.security.quarantine)
case "${1:-}" in
    disk) ids+=(com.apple.iokit.IOUSBMassStorageDriver com.apple.iokit.IOSCSIBlockCommandsDevice com.apple.iokit.SCSITaskUserClient);;
    mac) X="${PLAYGROUND:?is the folder of the system for the Pi, with kexts/ and build/}"
         rm -rf build/kc/PiStorage.kext; mkdir -p build/kc; cp -R "$X/kexts/PiStorage.kext" build/kc/; chmod -R u+w build/kc/PiStorage.kext
         for old in PiEthernet PiFan; do plutil -remove "IOKitPersonalities.$old" build/kc/PiStorage.kext/Contents/Info.plist; done; codesign -f -s - build/kc/PiStorage.kext 2>/dev/null
         kexts+=(--kext build/kc/PiStorage.kext --kext "$X/kexts/PiDisplay.kext" --kext "$built/RP1Ethernet.kext" --kext "$built/RP1SPI.kext" --kext "$built/RP1Fan.kext"); 
         ids+=(com.apple.driver.AppleARMPlatform com.apple.iokit.IOUSBMassStorageDriver com.apple.driver.AppleUSBMassStorageInterfaceNub com.apple.iokit.IOSCSIBlockCommandsDevice
               com.apple.iokit.IOSCSIReducedBlockCommandsDevice com.apple.driver.AppleUSBAudio com.apple.iokit.IOAudioFamily)
         while read -r id; do case "$id" in playground.*|"") ;; *) ids+=("$id");; esac; done < <(tr ' ' '\n' < "$X/build/kexts-gui3.txt" | grep -vFx "$(printf '%s\n' "${ids[@]}")");;
    *) sed -n 4,8p "$0"; exit 2;;
esac
[ -z "${USBNET:-}" ] || ids+=(com.apple.driver.usb.networking com.apple.driver.usb.cdc com.apple.driver.usb.cdc.acm com.apple.driver.usb.cdc.ecm com.apple.driver.usb.cdc.ncm com.apple.driver.usb.ethernet.asix com.apple.driver.usb.realtek8153patcher com.apple.iokit.IOSerialFamily)
[ -z "${APPLE:-}" ] || { read -r -a more <<< "$APPLE"; ids+=("${more[@]}"); }
for more in "${@:3}"; do kexts+=(--kext "$more"); done
../Shared/kc.sh "build/kc/${2:-$1}" "${kexts[@]}" "${ids[@]}"
