# RP1Header

The 40-pin header of the Raspberry Pi 5 for apps on macOS: an IOKit driver in C++ for GPIO, PWM, I2C, SPI, the serial ports, and sensors with exact times. Version 1.5.4.

Apps reach it through [HeaderCalls.h](../RP1Header/HeaderCalls.h), one file of plain C that is copied into the app's project and says exactly what each call does. It needs [RP1](RP1.md), which publishes the nub it runs on; the node is in `DeviceTree/header-rp1.dtsi`.

## What there is

| Service | Pins | What it can do |
|---|---|---|
| `RP1GPIO` | GPIO 0 to 27 | Look, read, write, pulls, edges with their time, waiting for them; DS18B20 (1-Wire) and HX711 |
| `RP1PWM`, "PWM0" | 12, 13, 14 or 18, 15 or 19 | Four signals with cycles of 1 us to 80 s, in steps of 20 ns, started together, either way round |
| `RP1I2C`, "I2C1" | 2 and 3 | 10 kHz to 1 MHz; up to 42 messages and 8 KiB in one transfer |
| `RP1SPIBus`, "SPI1" | 16 to 21 | 3 kHz to 50 MHz, modes 0 to 3, a chip select of either level or none, up to 64 KiB each way in one transfer |
| `RP1SPIBus`, "SPI0" | 7 to 11 | The same, only where no NVRAM flash is |
| `RP1Serial`, "Serial4" | 12 and 13; with RTS and CTS also 14 and 15 | `/dev/cu.Serial4`: 50 to 3,000,000 baud, for every program that uses a serial port |
| `RP1Serial`, "Serial0" | 14 and 15 | Only if the kernel has no console there |

Not there: I2S (sound boards), I2C0, 2 and 3, the other serial ports, SPI2 to 5, DMA, PIO, and RP1's own filter for short pulses. NeoPixel strips can be driven through SPI's data pin.

## The rules

- **Opening takes the pins, closing gives them back.** No bus has to be switched on first, and nothing is kept over a restart.
- **An app that ends or crashes leaves nothing behind:** its transfer is ended, and its pins are again what they were. Only a pin for which it has asked so (`kGPIOKeep`) stays as it is, a level or a PWM signal.
- **A pin has one owner.** The next one is refused, and can see who has it.
- **Who may:** everybody may look and read. To take a pin or a bus: root, and whoever is logged in at the Pi's screen, also when they come over ssh. On a Pi without a screen it needs `sudo`. With the boot argument `rp1header-root=1` root alone.
- **The board's own pins** (fan, Ethernet, USB power) cannot be named. Pins of another driver or of the console are never written.
- **A bus that is held back** is still to be seen: it refuses to open, and its property `HeldBack` says why.
- An app in the App Sandbox cannot open these services.
- **What it prints:** errors and one or two basic lines always; what each bus found, and who was refused, with the boot argument `log-rp1header=2`, which is how it starts anyway. `log-rp1header=1` stops that, `pilog=` does so for all drivers.

**The driver cannot know what is wired to a pin.** Two outputs joined by a wire can damage both, on every Pi.

## What to expect

| | Measured on a Pi 5 |
|---|---|
| A write, a read, setting up a pin | 4, 5 and 10 us |
| From an edge to the app | about 10 us; with all cores busy macOS can make it much longer |
| 1000 short I2C transfers | 0.43 s at 100 kHz, 0.13 s at 400 kHz |
| SPI, up to 64 KiB | what the wire needs, and 0.1 to 0.2 ms |
| PWM | right within the measurement (7 ns) for cycles of 1 us to 20 ms |

- **Edges:** RP1 keeps only a note for each edge, without a count or a time. If a pin rises and falls before the driver has looked, that is one event, marked `kEventMerged`. A pin that never rests pauses after 2,000 edges at once or 10,000 a second, with an event that says so.
- **SPI on a busy Pi** can have pauses of the clock in the middle: with a load average of 60 up to 32 in 64 KiB, of 6 to 14 ms each on average. The call tells how many. Every byte was right all the same, but an LED strip takes a pause for the end. On a quiet Pi there were none.
- **PWM on 14 and 18** is the same channel, and on 15 and 19 too: one pin of each pair at a time.
- **An open of a serial port within two seconds of its last close waits out those two seconds.** That is so on every Mac.
- **Without a serial cable's flow control** (`CRTSCTS`), what finds no room is dropped and counted. RTS and CTS are not available while the console is on 14 and 15.

### DS18B20 and HX711

An app names bits and never a time, so none can hold up a processor for longer than a sensor needs. A value that macOS has made late is never given out as a right one: the call says `kTimedLate`, and the app begins anew. That happens now and then, also on a quiet machine. On a Pi with all cores busy 1 of 200 temperature readings was late and none wrong.

- A DS18B20 needs its third wire and a pull-up; feeding it through the data line does not work.
- An HX711's word has to be read within one conversion. An app that comes later than 5 ms after its data pin fell waits for the next value.
- DHT sensors need nothing special: the edges of a pin carry their times.

## SPI0 and the NVRAM flash

Some boards have a flash chip for macOS's NVRAM variables on SPI0. The driver goes by the device tree and never by the board's model:

| In the device tree | The flash's driver | SPI0 for apps |
|---|---|---|
| no flash | - | yes, GPIO 7 to 11 |
| a flash below `spi0` | runs, and the chip has told its number | no: `HeldBack` is "NVRAM flash". GPIO 7 is free |
| a flash below `spi0` | does not run, or the chip does not answer | no: `HeldBack` says that it does not answer |

**The driver does not search for a chip.** Where one is connected without its node, apps can reach it and overwrite it.

## What was tested

This version has started once on a Pi 5, with all four controllers, and no pin or bus was tried with it. The last column is from earlier ones.

| What | Unit tests | macOS in QEMU | On a Pi |
|---|---|---|---|
| Pins and edges | yes | yes | yes |
| I2C | yes | yes, also 20,000 random calls | with a BME680 sensor |
| Serial4 | yes | yes, with RTS and CTS | through a wire back to itself, all speeds. RTS and CTS not |
| SPI1 | yes | yes | yes; with a Pico 2 at the other end up to 8.3 MHz |
| SPI0 | yes | yes | not tried |
| PWM | yes | yes | yes, measured by a Pico 2 |
| 1-Wire, HX711 | yes | yes | yes, with a Pico 2 that plays the sensors; no real sensor by this project's own tests |
| Killed programs, many callers at once | - | yes | yes |

## How it works

One kext and not one for each bus, as the table of who has which pin must be in one place, under one lock.

- **A transfer runs on its caller's thread**, and the others stand in line. Opening, closing and setting up never wait for somebody else's transfer.
- **A pin never has a level on the way that is neither the old nor the new one.** The output register is written before the pin drives; PWM runs before the pin gets it.
- **With `kIOReturnNotReady` nothing was sent**, so a program may repeat the call.
- **Every transfer has a time limit.** If a device holds I2C's clock line, the controller is switched off and the pins go back all the same; the next transfer says `kTransferBusStuck` until the line is free.
- **SPI's chip select is an ordinary pin that the driver switches,** since RP1's own goes up whenever the queue is empty. A device whose program has ended may be selected by a pull-down: with several devices on one bus keep a connection for each.
- **The serial ports' clock is measured at the start**, inside the chip and without a pin.
- **Interrupts are off for one bit of 1-Wire at most,** 15 us. While the driver holds the line low, at most 0.6 ms, its thread is not put aside.

| File, in `RP1Header/` | What |
|---|---|
| `Pins.hpp` | The table: who has a pin, and what it was before |
| `Edges.hpp` | Edges, from RP1's notes to a queue for each connection |
| `I2C.hpp`, `SPI.hpp`, `Serial.hpp`, `PWM.hpp` | The controllers: Synopsys DW_apb_i2c and DW_apb_ssi, Arm PL011, RP1's PWM |
| `Timed.hpp` | Signals with exact times |
| `AppleSerial.hpp` | What `RP1Serial` needs of Apple's IOSerialFamily: Apple's own two headers in `Apple/IOSerialFamily`, and our names for the few numbers that are not in them |
| `RP1*.cpp` | The services and their connections |

The `.hpp` files of the table, the edges, the controllers and the signals have no kernel dependencies and run in the unit tests.

## Build and test

```sh
Tools/build.sh Header                       # the kext
Tools/build.sh test Header                  # the unit tests, against models of the controllers and the pins
python3 -B Tools/Header/planted-bugs.py     # do these tests find mistakes?
python3 -B Tools/Header/qemu-test.py        # everything in macOS in QEMU
```

The programs `Tools/Header/*-test.c` use the driver as apps do, in QEMU and on a Pi. **Read the head of a program before you start it on a Pi:** it says which pins it drives. Each first looks with weak pulls which pins are joined or held (`wires.h`), and never drives two joined pins at once.

`Tools/Pico` has two programs for a Pico 2 as the partner on real wires: a device on I2C and SPI that also measures PWM, and one that plays the sensors. They drive no pin until they are told "on" over USB. **Take the Pico's USB cable out before you change a wire, and disconnect ground last.**

The last build phase compares our serial class with Apple's table of functions in the KDK of macOS 26.5 (25F71).

## Sources

*RP1 Peripherals* 2.4 and 3.1 to 3.5; Raspberry Pi's `utils` (BSD-3-Clause), `pinctrl/gpiochip_rp1.c`, for RIO's registers; OpenBSD's `rpiclock.c` (ISC) for PWM's clock; *RP2040 Datasheet* 4.3 and 4.10 (the same I2C and SPI controllers, one version older); Intel's public register pages for the bit with which that I2C controller sends an address alone; the I2C specification UM10204; Arm's manual of the PL011 (DDI 0183); Apple's published IOSerialFamily; the data sheets of DS18B20 (050400) and HX711.

The pads' setting (12 mA, pull-up, Schmitt trigger, slow edges) follows the Pi 5's device tree and the I2C specification.
