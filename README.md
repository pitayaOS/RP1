# RP1

macOS drivers for RP1, the chip in the Raspberry Pi 5 that has its USB ports, Ethernet, fan connector and header pins. They are IOKit kernel extensions in C++.

| Kext | What it drives |
|---|---|
| [`RP1`](Documents/RP1.md) | The chip itself: registers, clocks, pins, interrupts and the way to memory. All others need it |
| [`RP1Ethernet`](Documents/RP1Ethernet.md) | Gigabit Ethernet |
| [`RP1Fan`](Documents/RP1Fan.md) | The fan, by the processor's temperature |
| [`RP1Header`](Documents/RP1Header.md) | The 40-pin header for apps: GPIO, PWM, I2C, SPI, serial ports, 1-Wire and HX711 |
| [`RP1SPI`](Documents/RP1SPI.md) | A flash chip on the header, for the settings that a Mac keeps in such a chip |
| [`RP1XHCI`](Documents/RP1XHCI.md) | The two USB controllers |

Each driver's page says what it can do, its options and its limits.

## What you need

- a Raspberry Pi 5 that starts macOS 26.5 (25F71), 26.7.5 (25G450) or 27.3.1 (26C91): [planckBoot](https://github.com/pitayaOS/planckBoot) and [XNU for the Raspberry Pi 5](https://github.com/pitayaOS/xnu)
- the kexts in its kernel collection, and their nodes from `DeviceTree/` in its [device tree](https://github.com/pitayaOS/DeviceTrees)
- a way to start the Pi without them: if a driver fails, there may be no keyboard, network or fan control

**Without `RP1Fan` nothing cools the board.**

With macOS 27.3.1, Gigabit Ethernet, keyboards, mice and the fan work. A USB stick is tried for reading only; sound over USB and cameras are not tried there.

## Building

You need a Mac with Xcode 27.3. Open `RP1.xcodeproj`, or:

```sh
# every kext for macOS 26, into build/xcode/Build/Products/Release
Tools/build.sh
# every kext for macOS 27, into build/xcode27/Build/Products/Release
KDK=/Library/Developer/KDKs/KDK_27.3.1_26C91.kdk Tools/build.sh
# the unit tests
Tools/build.sh test
```

`RP1XHCI` is a program of its own for each of the two; the others are the same for both. macOS 27 needs Apple's Kernel Debug Kit for 27.3.1 for the build.

[Building](Documents/Building.md) has the folders, single drivers, and the tests in QEMU.

## Licence

Apache-2.0, see [LICENSE](LICENSE), [NOTICE](NOTICE) and [CREDITS.md](CREDITS.md). `RP1Header.kext` is built with two headers of Apple's in [Apple/IOSerialFamily](Apple/IOSerialFamily), which are under the Apple Public Source License 1.1; whoever passes on that kext has to say so, and that [their source](https://github.com/apple-oss-distributions/IOSerialFamily) is available under that licence.

This project is not affiliated with or endorsed by Apple Inc. or Raspberry Pi Ltd. macOS and Mac are trademarks of Apple Inc. Raspberry Pi is a trademark of Raspberry Pi Ltd.
