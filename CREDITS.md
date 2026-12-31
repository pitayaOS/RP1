# Credits

What the drivers know about the hardware comes from the documents and sources below, and from measurements on a Pi. Some values first came from earlier drivers for this board and were then checked against these sources. The values in the drivers agree with them. Where none of them has a value, the driver's page says that it is measured on the board or our own choice. Each driver's page in `Documents/` says which fact is from where, under "Sources".

## Hardware

| Source | Licence | For |
|---|---|---|
| Raspberry Pi: *RP1 Peripherals*, *RP2040 Datasheet* (4.10: the SPI controller; 4.3: I2C), and the [documentation of its computers](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html) | documents | Addresses, pins, clocks, PWM, the I2C and SPI controllers, the fan's lowest curve |
| [raspberrypi/utils](https://github.com/raspberrypi/utils), `pinctrl` | BSD-3-Clause, Copyright (c) 2023 Raspberry Pi Ltd. | Functions of the pins, RIO's registers |
| The Raspberry Pi 5's device tree: `bcm2712-rpi-5-b.dts`, `bcm2712.dtsi` | GPL-2.0 OR MIT, used under MIT, facts only | The fan's signal, the temperature sensor |
| The same tree compiled, as the Pi's firmware hands it to a kernel | read as a description of the board | Which devices RP1 has, and their settings |
| [OpenBSD](https://www.openbsd.org): `bcm2711_pcie.c`, `bcm2712_mip.c`, `rpone.c`, `rpiclock.c`, `rpipwm.c`, `rpigpio.c`, `bcm2711_tmon.c`, `if_cad.c` | ISC | The PCIe bridge, interrupts, clocks, the PWM, the temperature sensor, the network controller |
| OpenBSD: `pcireg.h` | BSD-4-Clause, facts only | PCI's registers |
| [FreeBSD](https://www.freebsd.org): `if_cgem.c`, `if_cgem_hw.h`, `dwc3.h`, `dwc3.c` | BSD-2-Clause | The network controller, the USB controllers |
| FreeBSD and OpenBSD: `brgphy.c`, `brgphyreg.h` | BSD-4-Clause, facts only | The network chip (PHY) |
| Microchip SAMA7G5, Broadcom B50610, AMD UG1087 and AM012, Arm DDI 0183 (PL011), Intel's public register pages (I2C), Winbond W25Q128JV, Dallas/Maxim DS18B20, Avia HX711 | data sheets | Parts of the same or a related kind |
| The xHCI, USB 2.0, PCI, IEEE 802.3 and I2C specifications | documents | |

Which file here has facts from which of these projects' files. What each fact is stands on the driver's page.

| File | From |
|---|---|
| `RP1/RP1Link.hpp` | OpenBSD: `bcm2711_pcie.c`, `bcm2712_mip.c`, `rpone.c`, `pcireg.h` |
| `RP1/RP1Chip.hpp` | OpenBSD: `rpiclock.c`, `rpigpio.c`, `rpone.c` |
| `RP1XHCI/USBController.hpp` | FreeBSD: `dwc3.h`, `dwc3.c`; the device tree |
| `RP1Ethernet/GEM.hpp`, `RP1Ethernet.cpp`, `Checksum.hpp`, `Tests/Ethernet/GEMMap.hpp` | FreeBSD: `if_cgem.c`, `if_cgem_hw.h`; OpenBSD: `if_cad.c`; the device tree |
| `RP1Ethernet/PHY.hpp`, `PHYExtra.hpp` | FreeBSD and OpenBSD: `brgphy.c`, `brgphyreg.h`; the device tree |
| `RP1Ethernet/RP1Chip.hpp` | OpenBSD: `rpiclock.c` |
| `RP1Fan/FanHardware.hpp` | OpenBSD: `rpipwm.c`, `bcm2711_tmon.c`; `utils`: `pinctrl/gpiochip_rp1.c`; the device tree |
| `RP1Header/Pins.hpp`, `PWM.hpp` | `utils`: `pinctrl/gpiochip_rp1.c`; OpenBSD: `rpiclock.c` |

## macOS

Apple publishes no headers for some classes that these drivers build on. Their names, the order of their methods and their sizes were read in the binaries of Apple's Kernel Debug Kits for macOS 26.5 and 27.3.1, or in Apple's published sources, and written down as declarations.

| File | Classes | From |
|---|---|---|
| `RP1XHCI/AppleUSBXHCI.hpp`, `AppleUSBXHCI27.hpp`, `AppleUSBRequestPool27.hpp` | IOUSBHostFamily, AppleUSBXHCI, AppleUSBCommon | the Kernel Debug Kit's binaries, by `Tools/XHCI/apple-classes.py` |
| `RP1SPI/AppleARMSPI.hpp` | AppleARMPlatform's SPI classes | the Kernel Debug Kit's binaries, by `Tools/SPI/apple-classes.py` |
| `RP1Ethernet/PullModel.hpp` | IONetworkingFamily's way of sending | the names that the family exports |

Two headers of Apple's are here as they are, in [Apple/IOSerialFamily](Apple/IOSerialFamily), under the Apple Public Source License 1.1: `IOSerialDriverSync.h` and `IOSerialStreamSync.h` from [IOSerialFamily](https://github.com/apple-oss-distributions/IOSerialFamily) 93.200.2. The driver `RP1Header.kext` is built with them, and their source is available there under that licence; the kext's `Info.plist` says so too. `RP1Header/AppleSerial.hpp` has names of our own for the few numbers of the family that these two do not have; they were read in its published source.

## Trademarks

Raspberry Pi is a trademark of Raspberry Pi Ltd. macOS and Mac are trademarks of Apple Inc. This project is not affiliated with or endorsed by either.
