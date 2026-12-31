# RP1SPI

SPI0 of RP1, the Raspberry Pi 5's I/O chip, for macOS: an IOKit driver in C++. It is a subclass of Apple's AppleARMSPIController, so Apple's own drivers for SPI devices run on it, unmodified. Its use is a flash chip that keeps the NVRAM variables: a Winbond W25Q128 on the header's pins 19, 21, 23 and 24. Version 1.2.2.

**A Pi 5 has no such chip by itself.** On an NVMe drive [PitayaNOR](https://github.com/pitayaOS/PitayaNOR) can keep the settings in a partition instead. Without a chip leave the node out; SPI0 is then free for apps, see [RP1Header](RP1Header.md). It needs [RP1](RP1.md), which publishes the nub it runs on.

## What works

- Reads of 1 byte to 16 KiB, both directions at once, with the chip select held.
- Apple's flash and NVRAM drivers read and save, and a variable is kept over a restart.
- The chip's number is read once at the start.
- If the controller stops or loses bytes, or if RP1 does not answer, the driver is made to end the command with an error; the case that it cannot end is under "Known limits".

16 KiB take 13.4 ms at 10 MHz, and a save 0.31 s.

**A save that is cut short,** by a loss of power or by such an error, is meant to leave one whole bank, with the kernel that the next lines ask for. There is no promise that a real chip keeps the variables then, so do not take the power away during a save.

**Three things to know before you add a chip:**
- **The kernel** has to count a bank only if all of it checks out. Apple's driver writes a bank with its header first, and an unchanged XNU takes the bank with the newest header, so a power cut during a save could lose the variables.
- **Apple puts bank n at n x bank size,** so the second one at 16 KiB. Whatever reads the chip before macOS has to look there.
- **Give it its node.** The drivers go by the node and never search for a chip, so without it apps can reach the chip through SPI0.

## The node

`DeviceTree/spi-rp1.dtsi`, below RP1's node. Each child is one device. Its `reg` is not an address but 32 bytes of settings, as Apple's class reads them:

| Bytes | Meaning |
|---|---|
| 0-3 | Chip select |
| 4-7 | Clock period in ns (100: 10 MHz) |
| 8, 9 | Clock polarity, clock phase |
| 10 | 1: most significant bit first. **0 is least significant first**, which this controller refuses |
| 11 | Bits per word: 8, 16 or 32 |
| 12-15 | Pause between words, ns |
| 16-19, or 20-23 and 24-27 | Delay after select and before deselect, ns |

The controller can do: chip select 0, modes 0 to 3, 8-bit words, 3 kHz to 100 MHz. Our node asks for 10 MHz; there is no promise that a chip on the header's wires follows a faster clock. A device that asks for anything else gets no nub, and the log says why.

Three optional properties of ours:

- `allowed-commands`: the first bytes that a command may have. Any other fails with `kIOReturnNotPermitted`, with nothing sent. `[9f 05 03]` lets Apple's drivers read and not write.
- `limited-commands`: `<command first end>` each. That command may only have a 24-bit address from `first` to before `end`. Our node keeps program and erase below 32 KiB this way.
- `init-command`: sent once before the device's driver can start. Our node sends write-disable (04). A reset in the middle of a save can leave the write-enable latch set, and Apple's driver would then rewrite the status register again and again.

The NVRAM driver also needs `nvram-bank-size`, `nvram-bank-count` and `nvram-current-bank` in `/chosen`.

## How it works

Apple's class asks for five methods, and one of them, `executeSPICommand()`, is the transfer. It polls and ends the command before it returns, as Apple's own controllers do; there is no DMA and no interrupt. A command with a completion callback is carried out in the same way, and Apple's class makes the call. The chip select is an ordinary pin that the driver switches, as RP1's own goes up whenever the queue is empty. If RP1 did not answer in the middle of a transfer, the controller is set up again before the next one, as the chip may still be selected. `publishBelow()` looks for the devices in the device tree plane, below the nub's node.

| File | What |
|---|---|
| `RP1SPI/RP1SPI.cpp` | The class: what Apple's base class asks for |
| `RP1SPI/SSI.hpp` | The controller, a Synopsys DW_apb_ssi: registers, transfer, chip select, `allowed-commands`. No kernel dependencies |
| `RP1SPI/RP1Access.hpp` | How to reach RP1, from a nub |
| `RP1SPI/KernelClock.hpp` | Time, and short delays without `IODelay()`, which may put the thread to sleep |
| `RP1SPI/AppleARMSPI.hpp` | Declarations of Apple's classes. Made by `Tools/SPI/apple-classes.py`; do not edit |
| `Tests/SPI/SSIModel.hpp` | A strict model of the controller and the flash chip, for the Mac and QEMU |

## Build and test

```sh
Tools/build.sh SPI              # the kext
Tools/build.sh test SPI         # the unit tests
Tools/SPI/all.sh                # unit tests, kext, collections, and the cases in QEMU
```

The last build phase fails if the kext has instructions that the Pi cannot run, or if our vtable is not Apple's but for our overrides. **The kext fits macOS 26.5 (25F71), 26.7.5 (25G450) or 27.3.1 (26C91) only**, as Apple publishes no headers for these classes. For another version run `Tools/SPI/apple-classes.py`, and check the fields of `AppleARMSPICommand` by hand: no table in the KDK has them.

A copy of the flash chip holds that Pi's NVRAM variables. Do not publish one.

## Known limits

- The driver prints errors and two basic lines at the start, whatever is set. `log-rp1spi=` and `pilog=` are taken as by the other drivers, but there is nothing more to show.
- Apple's flash driver waits without a limit for a status register write to end. Should the controller die at that very moment, that thread hangs.
- After sleep the controller is not set up again.
- Programs with the entitlement `com.apple.driver.spi.device.user-access` can send the flash any command that the node allows.

## Sources

Raspberry Pi's *RP1 Peripherals* (addresses, pins, pads, the controller's version and clock) and *RP2040 Datasheet*, 4.10 (the registers of the same Synopsys block). The pads' and pins' values agree with the first document and work on a Pi. Apple's classes, and the meaning of a device's settings, were studied in the KDK's binaries and in a Mac's I/O registry; `AppleARMSPI.hpp` holds their method names and sizes.
