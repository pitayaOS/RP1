# RP1

The base driver for RP1, the Raspberry Pi 5's I/O chip, for macOS: an IOKit kext in C++. It owns what RP1's devices share (the way to the chip over PCIe, its window to memory, its interrupts, clocks and pins) and publishes a nub for each device. Version 1.6.2.

Every other driver here needs it. If it is missing or fails there is no USB, network, fan control or NVRAM.

## For a device driver

Nothing of this kext is linked. A driver matches on a nub and uses IOKit's own interfaces:

| Need | Interface |
|---|---|
| Match | `IOProviderClass` IOService, `IONameMatch` = the node's `compatible` |
| Registers | `mapDeviceMemoryWithIndex(n, kIOMapInhibitCache)`: range n of the node's `reg` |
| Interrupts | `IOInterruptEventSource` with the nub as provider, or `registerInterrupt()`; index n of `interrupts`. A level may be left up: it comes again |
| DMA | the property `dma-window`, <base size>, 64 bits each: bus address = physical + base. There is no IOMMU, and RP1 does not look into the caches: use `kNonCoherent` or uncached memory |
| To know the nub | the property `rp1-nub` |
| Everything else in the node | properties |

Clocks and pins that the node names are set before the driver starts. The comment at the head of [RP1.hpp](../RP1/RP1.hpp) describes every property of the nodes.

## The device tree

RP1's node is in `DeviceTree/rp1.dtsi`; the other files there are the devices, to go below it. A shortened example:

```dts
rp1 {
    compatible = "raspberrypi,rp1";
    AAPL,phandle = <0x3>;
    registers = <0x0 0x1c 0x400000 0x0  /* ... */>;            // physical address, size: RP1, its MSI-X table, the PCIe bridge, the MIP
    interrupts = <0xa0 0x0 0x80 0x0  /* ... */>;               // all 61: RP1's line n is index n
    interrupt-controller = "rp1";
    #interrupt-cells = <0x2>;                                  // RP1's line; 0 edge, 1 level
    #address-cells = <0x1>;  #size-cells = <0x1>;              // below: offsets in RP1
    dma-devices = <0x200000 1  0x300000 1  0x100000 2>;        // what can write to memory: offset; 1 xHCI, 2 GEM

    ethernet {
        compatible = "raspberrypi,rp1-gem";
        replaces = "ethernet";                                 // no nub while a node of this name is beside RP1's
        reg = <0x100000 0x4000  0x104000 0x30  0xd4020 0x8>;   // GEM; its settings; GPIO32, the PHY's reset
        clocks = <0x68 1>;                                     // offset, value
        pins = <32 0xf09f 0x56>;                               // GPIO, control, pad
        interrupts = <6 1>;
        interrupt-parent = <0x3>;
        needs-dma;
    };
};
```

- Every physical address comes from this node; the kext has none of its own.
- **A node with `interrupts` needs an `interrupt-parent` that is a controller.** Without one the kernel hangs early in the boot, before any driver.
- **A node with a name that `replaces` lists must not stand beside RP1's:** two drivers would have the same hardware. The device gets no nub then, and the log says so.
- `uart0-free` in RP1's node promises that the kernel has no console on UART0. Only then may a device have it. Without it nobody gets UART0, its line 25, or GPIO 14 and 15.

`Tools/RP1/tree.py <tree.dts> <new.dts> usb ethernet spi fan --mac <address>` puts the devices below RP1's node and takes out what they replace.

## Boot arguments

| Argument | What |
|---|---|
| `rp1-usb-off=<ms>` | How long the USB ports are without power at the start, so that each device begins from nothing. 1000 without the argument; 0 is never. See [RP1XHCI](RP1XHCI.md) |
| `rp1-usb-ignore=<ports>` | Ports that do not count when the driver asks whether anything else is plugged in, before it cuts the power for a device that hangs |
| `rp1-test=1` | For tests: administrators may make a false over-current and cut the USB ports' power. Not with a USB disk mounted |

## What it does at the start

1. Maps RP1. If that fails or reads as all ones: a line in the log, and no nubs.
2. Logs what the firmware left, before it writes anything.
3. Registers RP1's interrupt controller.
4. Publishes the devices that need no memory (fan, SPI), after their clocks and pins are set.
5. Halts whatever still runs and could write to memory, opens the window to memory and reads it back. Then it publishes USB and Ethernet. **The firmware leaves both USB controllers running;** a kernel below them in memory would be overwritten. If one does not halt, the driver tries again after 500 ms, and then does without USB and Ethernet.
6. Publishes the header last, with a list of the pins that others have.

It does not unload, and switches nothing off at shutdown: the kernel still saves the NVRAM then.

**Interrupts:** all of RP1's lines are levels but those of the USB controllers. For a level RP1 waits for an acknowledge, which this driver writes when the device's driver is done. The way for messages (MSI-X, the MIP) opens with the first interrupt that a driver registers. `ioreg -rc RP1InterruptController` shows in `Interrupts` how often each line came since the start.

**Clocks and pins:** what is set once stands in the node. What a driver has to switch while it runs is in its `reg`, as single registers. The console's pins are refused to everybody, and so is every register that is not on a short list; the unit tests cover each refusal.

**The memory below the kernel** can be given to macOS with `lowmem=1` in a kernel that knows it, as the [kernel for the Raspberry Pi 5](https://github.com/pitayaOS/xnu), if RP1's node has `knows-low-memory`. That property says that somebody has checked, for this very board, that the PCIe bridge sends nothing down where RP1 expects memory; `tree.py --low-memory` adds it. The driver logs what is to be compared: "found: way ..." and "found: the port's ranges ...". Receiving from a USB device into that memory was shown on a Pi. Sending from it was not, so do not write to a USB disk in such a system.

## What was tested

This version has started once on a Pi 5, with all drivers. 1.6.1 has started, opened the way to memory and for interrupts, and run with all drivers on one board, for 18 minutes when this was written; 1.6.0, which differs only in two messages of the log, on two boards for three hours and more, mostly idle and without a panic. The count of interrupts, both steppings and the hours under load are from earlier versions; since then the part for the PCIe bridge is new.

| What | Unit tests | QEMU | On a Pi |
|---|---|---|---|
| Nubs, registers, clocks, pins | yes | yes | yes |
| Refusals | yes | yes | no |
| Levels and edges, a filter, switching off and on under load | yes | yes, with a stand-in for RP1 | yes: 750,000 in 20 s, none lost |
| The window to memory, halting what runs | yes | yes | yes, on boards with an RP1 of stepping C1 and D0 |
| All drivers together in macOS | - | yes | yes, for hours under load |

QEMU has no RP1. The nodes point at plain memory there, and the tests compare what was written. So it says nothing about PCIe, or whether a message arrives.

## Build and test

```sh
Tools/build.sh RP1              # this kext and RP1Test
Tools/build.sh test RP1         # the unit tests
Tools/RP1/qemu-test.py          # the kext in QEMU
Tools/RP1/qemu-siblings.py      # another driver of ours on a nub
Tools/RP1/pi/qemu-job.py all    # macOS in QEMU with all drivers under load
```

Run the QEMU suites one after another: each starts several machines, and on a busy computer replugs come too fast and TCP gives up. A kernel in QEMU on a busy computer can also panic with "Ticket spinlock timeout"; `slto_us=3000000 tlto_us=3000000` avoids that.

| File | What |
|---|---|
| `RP1/RP1Chip.hpp` | What a device may have, its clocks and pins, the state at the start. No kernel dependencies |
| `RP1/RP1Link.hpp` | The way to memory and of the interrupts. No kernel dependencies |
| `RP1/LineState.hpp` | When a level is acknowledged |
| `RP1/RP1.cpp` | Reads the node, checks the children, publishes the nubs |
| `RP1/RP1InterruptController.cpp` | RP1's interrupts for IOKit |
| `RP1Test/` | A driver for devices that do not exist, which uses a nub in every way. Never for a system in use |

## Sources

- Raspberry Pi's *RP1 Peripherals*: address map, set and clear aliases, GPIO, pads, PWM, MSIX_CFG and its acknowledge.
- OpenBSD, `sys/arch/arm64/dev` and `sys/dev/fdt` (ISC): `bcm2711_pcie.c` (windows, configuration index), `bcm2712_mip.c`, `rpone.c` (MSIX_CFG), `rpiclock.c` (clk_eth, clk_pwm0, clk_pwm1), `rpipwm.c`, `rpigpio.c`.
- The board's device tree: the messages' bus address and the window's, `dma-ranges` of pcie@1000120000.
- The MSI-X table at 0x41_0000: RP1's own configuration space. The driver looks for the capability as the PCI specification says, and compares the table's place there with the device tree's at each start.

`RP1Link.hpp`. Bridge, MIP, rpone: the three OpenBSD files above. xHCI: revision 1.2, Intel. RP1: *RP1 Peripherals*.

| What | From |
|---|---|
| The bridge's three windows, their sizes, and the remap | Bridge |
| Which window for what | The firmware has the second. The first for the memory and the third for messages is our choice; one that is open with other values is not overwritten |
| Remap, upper address, then the low word with the size, each read back | Our choice: the window opens with the last write |
| Configuration space at 0x8000, its index at 0x9000 | Bridge. As the firmware leaves it, the index is 0 and shows RP1 (read on several Pi 5s), so it is not written then |
| Command, capabilities, MSI-X, table entries | OpenBSD's `pcireg.h`; xHCI 5.2.8 |
| Line registers with ENABLE, TEST, IACK, IACK_EN | RP1, table 89; rpone |
| Set at +0x800 and clear at +0xc00 for these | rpone; works on a Pi 5. RP1 2.4 says +0x2000 and +0x3000 |
| The MIP's six registers and their values | MIP |
| A controller has 100 ms to halt, 500 ms to end a reset and to get ready | Our choice; the specification (5.4.1.1) has 16 ms for the first |
| 100 us after a GEM is switched off | Our choice. AMD's UG1087 says that it stops at once |
| All lines but the console's are silent before messages can go out | Our choice: what the firmware left in the table is not known |
