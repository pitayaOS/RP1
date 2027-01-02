# RP1XHCI

USB for macOS on the Raspberry Pi 5: an IOKit driver in C++ for the two USB controllers in RP1, the board's I/O chip. Each is a Synopsys DWC3 whose host side is a standard xHCI. Apple's own driver, AppleUSBXHCI, runs the controller, unpatched; this kext is what lies between that driver and RP1. Version 1.6.2.

There are two programs of it, as Apple's USB classes differ: one for macOS 26.5 (25F71) and 26.7.5 (25G450), one for macOS 27.3.1 (26C91). Neither loads in the other's macOS. [Building](Building.md#building) says how each is made. It also needs [RP1](RP1.md), which publishes the nubs it runs on. The nodes are in `DeviceTree/usb-rp1.dtsi`. The rest is under "What it needs".

## What works

With macOS 27.3.1 keyboards, mice and a stick at 5 Gbit/s are tried, the stick only for reading; not hubs, sound or cameras.

| What | |
|---|---|
| Keyboard, mouse | yes |
| An SSD at 5 Gbit/s | yes; about 285 MB/s, written and read, with a fast one |
| An SSD in a black port, 480 Mbit/s | yes, at 24 to 30 MB/s |
| A USB 3 hub, with an SSD and a keyboard on it | yes |
| Network adapters | one for Apple's ECM driver works, at 480 Mbit/s. An ASIX AX88179 does not work: macOS has no driver for it |
| Plugged in and pulled by hand | yes, but see below for disks |
| Sleep | with macOS 27.3.1: disks stay mounted, a key wakes the computer, and the keyboard goes on typing. See [Sleep](#sleep) |
| Over-current | macOS switches the ports off and on again |
| A controller that does not answer in time | macOS sets it back and looks for its devices again |
| Sound, cameras | no promise that they work |

## Good to know

- **Keep a copy of what is on a disk,** and another way in than USB, as ssh over Ethernet. There is no promise that these drivers never damage data, or that every device is there after every start.
- **Do not pull a USB disk while it is written.** Usually the program gets its error at once and the file system is whole. But about once in a hundred times, counted in QEMU, one write never comes back, and its program cannot be ended. By Apple's code the gap is in `IOSCSIProtocolServices`, so any Mac with such a disk should have it.
- **An SSD can be missing for minutes after a start.** Known from one Samsung T7, in about one start of eight: the drive answers simple questions but no read. macOS can get it going by itself after 10 to 16 minutes. Pulling the plug and putting it back may help. The cause is not known; it looks like the drive.
- **The fan's reading goes to 0 rpm while the USB ports have no power.** Probably the fan has its 5 V from the same switch, so it may stand still as long as macOS keeps the ports off after an over-current. Pull the device that caused it.
- **All four ports have one power switch.** An over-current at one switches off all of them.
- **With all cores busy, an ordinary program can wait 125 ms for an answer.** The controller and the device go on meanwhile; it is the scheduler. A program that cannot wait needs a higher quality of service.
- **For programmers: a buffer of a page or more should begin and end on a line of 64 bytes,** and so should every buffer for isochronous transfers (sound, cameras). Otherwise what a device sends into its first or last bytes can be lost without an error, if something beside them in memory is written meanwhile. Shorter transfers are safe; "How it works" says why.

## Sleep

While the computer sleeps the ports keep their power, and each device is suspended, not switched off. So a disk is the same disk afterwards and stays mounted, and a keyboard needs nothing to go on.

- **A key wakes the computer.** That needs a kernel that lets its drivers look at their devices in sleep; pitayaOS's has it. Without one the log says `NO KEY WAKES THE MACHINE` at each sleep, and only the alarm or another driver wakes it.
- **A device that is plugged in or pulled wakes nobody.**
- **If a controller loses its state in sleep,** the log says `save state failed` after the wake. macOS then sets it and all its devices up anew, and a mounted disk is gone as if it had been pulled.
- **Not tried:** a disk that is written to just before the sleep and after it, hubs, and sleep with macOS 26.

Two lines in the log tell each port's state: on the way down, `asleep, ports: 1 empty, 2 U3, 3 U3; a device can wake the machine`, and on the way up, `wakes after … looks`. U3 is suspended. `ports … are not suspended` is an error: those devices cannot wake the computer.

## A device that hangs

A device can come out of the firmware's hands in a state in which it takes no address; macOS resets it up to eight times but never takes its power away. So the drivers do:

1. **At every start** the ports have no power for one second before USB begins, while no disk is in use. A device can take 28 ms until it is gone; the rest of the second is margin.
2. **Later,** if a device takes no address three times in a row, the ports' power is cut once, **but only if nothing else is plugged in** and at most once in ten minutes. Otherwise the log names the port and says that the device has to be pulled and plugged in.

A device behind a hub with a supply of its own keeps its power. There is no promise that this cures every device that hangs.

In the log, "A DEVICE STILL SEEMS TO BE THERE" after the cut at the start means nothing for a device at 480 Mbit/s: the halted controller cannot see it go.

A USB 3 device can come back as a USB 2 one if the power returns while the controller runs. Plug it in again.

## A controller that does not answer in time

Apple's driver waits 16 ms for a controller to stop and 2 seconds for a command. If that is not enough, it sets the controller back and finds its devices anew. This is rare. It can happen if all processors keep the memory busy while macOS starts: a controller does not stop in time and then has "host controller error" in its status (bit 12 of USBSTS, 00001019). After it is set back, a command may get no answer either, and it is set back once more. After that the devices can be there again.

The log then has two lines for each time. The first is like this one:

```
RP1XHCI: usb0: exception 0x40, command failure; USBCMD 0000040d USBSTS 00000018
```

The second is read before the controller is set back, and says where to look:

| The second line | What it means |
|---|---|
| `no event waits` | The controller has not written its answer: look at the memory and at the controller |
| `an event waits that nobody has taken` | The answer is there: look at the interrupt's way, or at what held up macOS |
| `events are being taken` | macOS was at it just then |
| `no answer` | RP1 itself cannot be read |

## What the registry tells

```sh
ioreg -r -c RP1XHCI -d1 -w0
```

| Property | What |
|---|---|
| `Ports` | For each port `Link` (U0, U1, U2, U3, RxDetect, Inactive, Recovery and so on, or "no power", "no answer"), `Connected`, and the registers `PORTSC` and `PORTPMSC` |
| `Enumerations` | How often macOS began to enumerate a device at each location since the driver started. 1 is a device without trouble |
| `Failures` | How often in a row a device took no address, at each location. Empty if all is well |

They are read when somebody asks, so one reading is one moment. On a USB 2 port U2 is its short sleep, and U3 suspended.

After a start with a missing disk this tells what happened:

```sh
/usr/bin/log show --last boot --style compact --predicate 'eventMessage CONTAINS "will be reset!" OR eventMessage CONTAINS "I/O error"'
```

## How it works

- **Start:** halts and resets the controller, which the firmware leaves running, and gives the DWC3 the settings of the Pi's device tree, again after each reset by Apple's driver. A controller that comes out of its reset is used; what is odd about it is in the log, after "noticed:". RP1 has opened the window to memory before.
- **Interrupts:** three for each controller, one for each event ring. Apple's driver puts every transfer on ring 1.
- **Rings and contexts** are uncached and in one piece, since PCIe is not cache coherent on this board. `RP1DMAMapper` gives them their addresses and refuses anything else.
- **Transfers** use DMA commands of our own, in macOS 26 from a pool of the driver's, in macOS 27 from one of each endpoint's, made of Apple's (`RP1RequestPool.hpp`): the kernel looks after the caches, and our segment function adds RP1's offset. No piece is longer than 64 KiB, as one becomes one transfer block, which takes no more, and Apple's driver does not cut a longer piece. A transfer shorter than a page goes through a buffer of its own, which the pool provides (in macOS 27 one of a whole page as well): else a cache line that the data shares with something that a program writes meanwhile could be written back over what has just arrived. Isochronous transfers and the ends of longer ones have no such buffer, so their memory should begin and end on a line of 64 bytes. The kernel must clean and invalidate the caches of all cores, also for 2 MiB and more at once.
- **Registers:** a barrier that reaches RP1 before each write and after each read.
- **Names:** `bus-number` in the nodes keeps each controller's location IDs the same at every start.

| File | What |
|---|---|
| `RP1XHCI/RP1XHCI.cpp` | The controller, a subclass of `AppleUSBXHCI`. Its header says what it overrides, and what the node holds |
| `RP1XHCI/RP1DMAMapper.cpp` | The `IOMapper` for the controller's own memory |
| `RP1XHCI/USBController.hpp` | The registers: the way out of the firmware's hands, and the DWC3's settings. No kernel dependencies |
| `RP1XHCI/RP1Hardware.hpp` | The window to memory, the ports' state, devices that fail. No kernel dependencies |
| `RP1XHCI/RP1RequestPool.cpp` | macOS 27 only: the DMA commands of each endpoint |
| `RP1XHCI/AppleUSBXHCI.hpp`; `AppleUSBXHCI27.hpp`, `AppleUSBRequestPool27.hpp` | Declarations of Apple's classes, for macOS 26 and 27. Made by `Tools/XHCI/apple-classes.py`; do not edit |

## What it needs

- **macOS 26.5 (25F71), 26.7.5 (25G450) or 27.3.1 (26C91), and only these.** Apple publishes no headers for its USB controller classes. For another version, write the declarations anew from its kit (`KDK=<its kit> Tools/XHCI/apple-classes.py`), look for the place of the memory options in `prepareMemory()`, and build with `KDK=<its kit> Tools/build.sh XHCI`: the build fails if our class no longer fits Apple's.
- **From the kernel** `PMRegisterDevice` of the platform expert (a controller stays on only if its ports are its power children), and `kern_register_coredump_helper` and `kern_coredump_log`, for which stubs will do.
- **From Apple** the kexts that `Tools/XHCI/kc.sh` lists. Three of them hold only matching rules, without which a mouse does not become an input device.
- `-mcpu=apple-a12` and `-mgeneral-regs-only`: a newer processor lets the compiler use instructions that the Cortex-A76 lacks. The last build phase, `Tools/XHCI/check-kext.py`, looks for them, and compares our class's vtable with Apple's.

## Build and test

```sh
Tools/build.sh XHCI                 # the kext
Tools/build.sh test XHCI            # the unit tests
Tools/XHCI/kc.sh disk               # a kernel collection for QEMU, with Apple's USB kexts
Tools/XHCI/smoke-test.py 3          # both controllers, root on a USB disk, replugs
Tools/XHCI/enumeration-test.py 100 nub --usb3      # many short boots: does a request ever time out?
Tools/XHCI/kc.sh mac && Tools/XHCI/input-test.py   # macOS itself, with keys and a mouse
Tools/XHCI/ports-test.py            # what the registry tells
Tools/XHCI/pull-test.py             # disks that vanish while they are written
Tools/XHCI/hang-test.py             # a device that hangs
Tools/XHCI/held-test.py             # a controller that is held up, and its recovery
```

QEMU has an xHCI controller but no RP1, and its controller cannot do hubs. An SMMU shows it the RAM only where RP1 would see it, so an address without the window's offset faults. The way of the interrupts, the DWC3's registers and the caches can only be tested on a Pi. With USB 2 devices a request can time out at a start in QEMU, as its event ring overflows; that is QEMU's.

**An over-current without a short circuit:** with `rp1-test=1`, administrators can set RP1's property `TestOverCurrent` to 1 to 2000 ms. All four ports lose their power. Not while a USB disk is mounted.

## Not set

`usb3-lpm-capable` of the Pi's device tree, as no document that we know names a bit for it. USB 3 links never go to U1 or U2: macOS allows that only with the boot argument `usb3-lpm-policy=1`, and there is no promise that it works here.

## Sources

The PCI and USB 2.0 specifications, and *RP1 Peripherals* 3.1.4 for the pins. Apple's classes were studied in the KDK's binaries; `AppleUSBXHCI.hpp` holds their method names and sizes.

`USBController.hpp`. xHCI: *eXtensible Host Controller Interface for USB*, revision 1.2, Intel. UG1087 and AM012: AMD's register references for Zynq UltraScale+ and Versal, whose chips have a USB controller of the same family. `dwc3.h`, `dwc3.c`: FreeBSD (BSD-2-Clause), for facts. Tree: the compiled device tree that the Pi 5's firmware hands to a kernel. Apple: the binary of AppleUSBXHCI in the Kernel Debug Kit.

| What | From |
|---|---|
| Capabilities, their list, and which values are valid | xHCI 5.3.1 to 5.3.8, 7, 7.1, 7.2 |
| Refused: a version below 1.0, fewer than 3 interrupters, several page sizes | Apple's driver refuses them |
| The firmware is asked to let go, if the controller has a semaphore for that; after a second the work goes on | xHCI 4.22.1, 7.1.1 |
| No write before a reset that is under way has ended and the controller is ready; halted before a reset; ready and halted after it | xHCI 4.2, 5.4.1, 5.4.2 |
| "Run" is not cleared while a port is in reset, for 100 ms at most | xHCI 5.4.1.1; the limit is our choice |
| 50 ms to halt | xHCI 5.4.1 says 16 ms; the margin is our choice |
| 600 ms for the reset, 400 ms for one that was found under way | Our choice; the specification has no limit |
| A register that is not at its default after the reset is a line in the log ("noticed:") | xHCI 5.4, 5.5 for the defaults; that it is no reason to refuse is our choice |
| Host (GCTL); from another mode by the core's soft reset, the mode, and the controller's reset | Tree: `dr_mode`; UG1087, GCTL |
| 8 requests under way on the chip's bus (GSBUSCFG1, 7) | Tree: `snps,axi-pipe-limit`; UG1087 and AM012: the field holds one less |
| Sending begins with 2 packets, up to 8 in a burst (GTXTHRCFG) | Tree: `snps,tx-thr-num-pkt`, `snps,tx-max-burst`; UG1087 |
| `enhanced-nak-fs`, both `parkmode-disable` (GUCTL1, bits 19, 17, 15) | Tree; UG1087 |
| No receiver detection in P3 (GUSB3PIPECTL, bit 28) | Tree: `snps,dis_rxdet_inp3_quirk`; `dwc3.c`, UG1087 |
| Bursts of 4, 8 and 16 on that bus, none longer (GSBUSCFG0) | *RP1 Peripherals*: the controllers' bus is AXI3, with 16 beats at most; UG1087 for the bits. On the Pi 5s that we know the chip has them on by itself, and then nothing is written |

UG1087 describes release 2.90a of this controller, and RP1 has 3.30b, so it is not proven that every bit means the same there. On a Pi 5 it keeps all that is written. An SSD is written to about 9 % faster than with a threshold of 4 packets and without `enhanced-nak-fs`, as the chip has these two after a reset, and read as fast. The driver logs these registers at each start as it found them, after its reset, and as it set them. What it finds on a Pi 5: bursts of 4, 8 and 16 already on, 4 requests, a threshold of 4 packets, both `parkmode-disable` and the bit for P3 on, and `enhanced-nak-fs` off.
