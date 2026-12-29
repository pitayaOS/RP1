# RP1

macOS drivers (IOKit kernel extensions, C++) for RP1, the Raspberry Pi 5's I/O chip.

| Kext | What it drives | Document |
|---|---|---|
| `RP1` | The chip itself: registers, clocks, pins, interrupts, DMA window. Publishes a nub for each device | [RP1](Documents/RP1.md) |
| `RP1Ethernet` | Gigabit Ethernet | [RP1Ethernet](Documents/RP1Ethernet.md) |
| `RP1Fan` | The fan, by the processor's temperature | [RP1Fan](Documents/RP1Fan.md) |
| `RP1Header` | The 40-pin header for apps: GPIO, PWM, I2C, SPI, serial ports, 1-Wire and HX711 | [RP1Header](Documents/RP1Header.md) |
| `RP1SPI` | The SPI controller, for Apple's flash and NVRAM drivers | [RP1SPI](Documents/RP1SPI.md) |
| `RP1XHCI` | The two USB controllers, on Apple's AppleUSBXHCI | [RP1XHCI](Documents/RP1XHCI.md) |
| `RP1Test` | Devices that do not exist, to test the nubs. Never for a system in use | [RP1](Documents/RP1.md) |

No kext links to another: a device's driver matches on its node's `compatible`, and what it needs comes through its provider.

## What you need

- A Raspberry Pi 5 that already starts macOS 26.5 (25F71). The USB, SPI and Ethernet drivers and the serial ports fit this one version of macOS only.
- The [XNU kernel for the Raspberry Pi 5](https://github.com/pitayaOS/xnu), and with it a loader that starts it, and a device tree. **The loader is not public yet**, and without it nothing here can run on a Pi. What the drivers want from it beyond Apple's own is in the documents, above all in [RP1XHCI](Documents/RP1XHCI.md), "What it needs".
- The kexts in that system's kernel collection, `RP1` among them, and their nodes from `DeviceTree/` in its device tree.
- To build: a Mac with an Xcode that opens a `project.xcproj`; built here with Xcode 27.3 on macOS 27.2, which is also the oldest that the unit tests are set to. The kexts are set to 26.6 as the oldest; in a kernel collection macOS 26.5 takes them all the same, and that is how they run. The checks of the last build phase also want Apple's Kernel Debug Kit for 26.5 (25F71).

**Keep a way back:** if a driver here fails, the Pi may have no keyboard, network or fan control. Without `RP1Fan` nothing cools the board.

## How well it does

On a Raspberry Pi 5 with macOS 26.5. Each driver's page says how it was measured, and what does not work or was not tried.

| | |
|---|---|
| USB, an SSD at 5 Gbit/s | 283 to 286 MB/s written, 285 to 287 read, every byte compared; with `RP1XHCI` 1.4.0. Not measured again since: 1.5.0 gives the controller the same settings |
| Ethernet, 1 Gbit/s | 117 MB/s in and out, 116 to 117 each way at once, no damaged packet; with `RP1Ethernet` 1.7.0. What 1.8.1 changes is below |
| The fan | 2100 to 2300 rpm at rest and 3500 to 3800 at 50 degrees, on two boards. It is made to go to full speed by itself when a reading is wrong, when it does not turn, and when macOS halts or panics. On a Pi only the halt and a fan that stood still have been seen, with an earlier version; the rest only in QEMU |

**New in `RP1XHCI` 1.5.0:** the part that takes the USB controllers over from the firmware is written anew, with tests of its own. On a Pi it has started with a USB network adapter and a USB serial adapter; keyboard, mouse and disks were tried with this version only in QEMU. See [RP1XHCI](Documents/RP1XHCI.md).

**Mended with `RP1XHCI` 1.4.2:** up to 1.4.1 a program that reads a few bytes directly from a USB device could get old bytes instead, without an error, if something beside them in memory was written at that moment. Whoever has an earlier version should update; see [RP1XHCI](Documents/RP1XHCI.md).

**New in `RP1Ethernet` 1.8.1: less work for the processor, at a price.** While much is under way the driver takes fewer interrupts. A full stream is as fast as before, 117.7 MB/s in and 117.6 out, and costs much less; some other uses get slower:

| | Before | Now |
|---|---|---|
| Processor work while receiving at full speed, in % of one of the four cores | 123 | 53 |
| The same while sending at full speed | 76 | 65 |
| Reading 32 KB, then the next 32 KB | 71.6 MB/s | 69.7 MB/s, 2 to 3 % less |
| Eight programs that ask at once, answers a second | 37,900 | 37,200, which may be chance |
| One that asks beside a full stream: half of its answers come within | 0.19 ms | 0.21 ms |
| Short bursts: 999 of 1000 answers come within | 0.8 ms | 1.4 ms |

Measured on a Pi with a development kernel on two days, both ways alternating within one start. How much the rounds differ is on the driver's page.

This is on by default. To switch it off at once, until the next start:

```sh
sudo sysctl -w net.rp1eth.sparing=0 net.rp1eth.streamgap=0
```

The boot argument `rp1eth=4` keeps it off. Whoever has another `rp1eth=<sum>` already gets it only by adding 48. [More on this](Documents/RP1Ethernet.md#fewer-interrupts-in-a-stream).

**Mended with `RP1Ethernet` 1.8.1:** up to 1.7.1 a received packet could, rarely, have waited until the next one came, or for a second or two at most. This was found by reading the code, and never seen.

**Mended with `RP1Ethernet` 1.7.0:** up to 1.6.1 the last packets of a burst could stay on the Pi until something else was sent, so a transfer over Ethernet sometimes ended up to 0.3 seconds late; no data was lost. With 1.7.0 short answers beside a full stream come a quarter sooner: see [the end of a burst](Documents/RP1Ethernet.md#the-end-of-a-burst).

## Layout

| Folder | What |
|---|---|
| `RP1*/` | One folder for each kext, with its `Info.plist` |
| `Tests/<driver>/` | Unit tests, which run on the Mac |
| `DeviceTree/` | The nodes that the drivers match |
| `Tools/<driver>/` | Tests in QEMU and on a Pi, and checks that run during a build |
| `Tools/Pico/` | Programs for a Pico 2 as the partner on the header's pins |
| `Documents/` | One page for each driver: what works, how to use it, how it works, sources |

Headers of the same name in two kexts' folders (`RP1Chip.hpp`) are different files, so the project does not use header maps.

## Build

Open `RP1.xcodeproj`. The scheme All RP1 Drivers builds every kext and runs every unit test; each driver also has its own. From the shell:

```sh
Tools/build.sh                  # every kext, into build/xcode/Build/Products/Release
Tools/build.sh Ethernet         # one driver: RP1, Ethernet, Fan, Header, SPI or XHCI
Tools/build.sh test             # every unit test; or of one driver: test Fan
```

**Not public yet:** the repository `Shared`, which belongs beside this one. The tools that run QEMU need it, and so do the checks of the last build phase. Without it the kexts and the unit tests build all the same, with a warning in place of the checks: whether a kext has instructions that the Pi's processor lacks, and whether our classes still fit Apple's. Some tools need more of our own that is not here: `Tools/XHCI/kc.sh mac` and `Tools/RP1/pi/guest.py`, and what starts macOS with them, want a folder with the system for the Pi in `PLAYGROUND` (its kexts, its list of Apple's kexts, and an image of a disk with macOS), and the two `plugin-linux.sh` a computer with Linux.

## Licence

Apache 2.0, see [LICENSE](LICENSE). [CREDITS](CREDITS.md) says whose work this builds on. The folder [Apple/IOSerialFamily](Apple/IOSerialFamily) is Apple's, under the Apple Public Source License 1.1. `RP1Header.kext` is built with the two headers in it; whoever passes on that kext has to say so, and that [their source](https://github.com/apple-oss-distributions/IOSerialFamily) is available under that licence. Its `Info.plist` does.

Raspberry Pi is a trademark of Raspberry Pi Ltd. This project is not affiliated with or endorsed by Raspberry Pi Ltd.
