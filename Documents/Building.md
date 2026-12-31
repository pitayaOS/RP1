# Building and testing

## Folders

| Folder | What |
|---|---|
| `RP1*/` | One folder for each kext, with its `Info.plist`. `RP1Test` makes devices that do not exist, to test the nubs; it is never for a system in use |
| `Tests/<driver>/` | Unit tests, which run on the Mac |
| `DeviceTree/` | The nodes that the drivers match |
| `Tools/<driver>/` | Tests in QEMU and on a Pi, and checks that run during a build |
| `Tools/Pico/` | Programs for a Pico 2 as the partner on the header's pins |
| `Documents/` | One page for each driver |

No kext links to another: a device's driver matches on its node's `compatible`, and what it needs comes through its provider. Headers of the same name in two kexts' folders (`RP1Chip.hpp`) are different files, so the project does not use header maps.

## Building

An Xcode is needed that opens a `project.xcproj`, as Xcode 27.3 does. The scheme All RP1 Drivers builds every kext and runs every unit test; each driver also has its own. From the shell:

```sh
Tools/build.sh                  # every kext, into build/xcode/Build/Products/Release
Tools/build.sh Ethernet         # one driver: RP1, Ethernet, Fan, Header, SPI or XHCI
Tools/build.sh test             # every unit test; or of one driver: test Fan
KDK=/Library/Developer/KDKs/KDK_27.3.1_26C91.kdk Tools/build.sh    # every kext for macOS 27, into build/xcode27
```

- The unit tests need macOS 27.2 or later.
- The kexts are set to macOS 26.6 as the oldest. In a kernel collection macOS 26.5 takes them all the same.
- The drivers fit macOS 26.5 (25F71), 26.7.5 (25G450) and 27.3.1 (26C91). Of the USB driver macOS 27 needs a program of its own, from the same source: with `KDK` on a kit of macOS 27, `Tools/build.sh` makes it, in `build/xcode27`. In Xcode the setting `RP1_MACOS` of its target says which one it is.
- The USB, SPI and Ethernet drivers and the serial ports build on classes of Apple's that can change with each version, so another one has to be checked first: `KDK=/Library/Developer/KDKs/<its kit> Tools/<driver>/check-kext.py <the kext's binary>` compares them.

## The checks and the tests in QEMU

The last build phase looks whether a kext has instructions that the Pi's processor lacks, and whether our classes still fit Apple's. For that it wants Apple's Kernel Debug Kit for 26.5 (25F71), or the one that `KDK` names, and a folder `Shared` beside this one. **`Shared` is not in this repository and not public.** Without it everything builds, with a warning in place of the checks.

The tools that run QEMU need `Shared` too. Those that start a whole macOS (`Tools/XHCI/kc.sh mac`, `Tools/RP1/pi/guest.py` and what uses them) want a folder with the system for the Pi in `PLAYGROUND`: its kexts, its list of Apple's kexts, and an image of a disk with macOS. The `plugin-linux.sh` scripts need a computer with Linux.

## What the drivers say

```sh
/usr/bin/log show --last boot --style compact --predicate 'sender BEGINSWITH "RP1"'
```

The whole path is needed: in zsh, macOS's usual shell, `log` alone is a command of the shell's own. `dmesg` forgets a start's lines within minutes.

## Boot arguments for tests and for finding faults

**In everyday use no driver here needs a boot argument.** What each has to know is in the device tree, or it asks the chip.

| Argument | What |
|---|---|
| `pilog=<1 to 3>`, `log-rp1=`, `log-rp1eth=` and so on | How much the drivers print, all or one: 1 errors and basic lines, 2 details as well, 3 everything |
| `rp1fan-log=1` | A line for each look at the temperature, every two seconds |
| `<class>-debug=0x4000001b` | Messages of Apple's, for example `AppleUSBXHCI-debug` |
| `rp1-usb-off=<ms>` | How long the USB ports are without power at the start; 1000 without the argument, 0 is never |
| `rp1-usb-ignore=<ports>` | Ports that do not count when the driver asks whether anything else is plugged in, before it cuts the power for a device that hangs. **Never where something is in use:** it can lose its power |
| `rp1-test=1` | Administrators may make a false over-current and cut the USB ports' power. Not with a USB disk mounted |
| `rp1header-edges=<100 to 9999>` | After how many edges in a second a pin pauses; 10,000 without the argument |

`rp1eth=4` switches off what [RP1Ethernet](RP1Ethernet.md#fewer-interrupts-in-a-stream) does to save the processor work, and `rp1header-root=1` keeps [the header](RP1Header.md) for root.
