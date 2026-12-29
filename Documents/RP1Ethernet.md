# RP1Ethernet

The network connector of the Raspberry Pi 5 for macOS: an IOKit driver in C++ for the Cadence GEM in RP1, the board's I/O chip, with the BCM54213PE PHY. Version 1.8.1. The numbers from a Pi, below, are of 1.7.0 where they do not say otherwise.

It needs [RP1](RP1.md), which publishes the nub it runs on. The node is `DeviceTree/ethernet-rp1.dtsi`; the board's address has to be filled in as `local-mac-address`, as the driver refuses one of zeros.

## What works

This version has run on one Pi 5, in one start, for half an hour when this was written, at 1000 Mbit/s, 15 minutes of them full of measurements: every stream came whole, and no packet was lost for want of room. What was measured is under "Fewer interrupts in a stream". 1.7.0 has run at 1000 Mbit/s on one board, in one start, for 18 minutes when this was written, seven of them full of the measurements below. 1.6.1, which differs only in how it sends, has run on two boards for three hours and more, mostly idle. The other lines of that column are from earlier versions, whose parts for the GEM and the PHY were others.

| | On a Pi | In QEMU |
|---|---|---|
| 1000 Mbit/s, IPv4, IPv6, TCP, UDP, DHCP | yes | yes, but for DHCP |
| 100 Mbit/s | yes | yes |
| 10 Mbit/s | not tried | yes |
| Half duplex | at 100 Mbit/s only, on a switch port that was forced to it | yes |
| Choosing a speed in System Settings | 100 Mbit/s | yes |
| Cable out and in, interface down and up | down and up, and short drops of the link; no long pull | yes |
| Multicast groups | yes: of 1,000 packets 0 before joining, 1,000 while joined, 0 after leaving | yes |
| Promiscuous mode | yes: of 200 frames for somebody else 0 without it, 200 with it | - |
| Hours of full load | 3 h 42 min with an earlier version: 1.64 TB, every byte right, no error counted | - |

## How fast it is

Measured on a Pi 5 with 1.7.0 at 1 Gbit/s, in one start, two rounds, 8 s for each stream; the other end was a computer with Linux on the same switch. 1000 Mbit/s carry 117.7 MB/s of TCP at most. Every byte was compared, and no packet came damaged. Beside it 1.6.1, on the same Pi a quarter of an hour earlier.

| | 1.7.0 | 1.6.1 |
|---|---|---|
| One stream in, MB/s | 117.3, 117.3 | 116.3, 117.5 |
| One stream out, MB/s | 117.7, 117.7 | 117.7, 117.7 |
| Both ways at once, in and out, MB/s | 116.9 and 115.9 | 117.2 and 116.3 |
| Processor time for each MB in, ms | 8.9, 10.0 | 10.5, 10.8 |
| The same out | 4.7, 4.9 | 4.6, 4.5 |
| The processor's work in the kernel, of one core: in, out, both | 93 to 101 %, 50 to 52 %, 148 % | 102 to 105 %, 49 %, 159 % |
| Small packets sent a second, all arrived | 253,100, 260,400 | 244,800, 242,600 |
| Short questions answered a second | 37,700, 37,500 | 33,300, 36,300 |
| **The same beside a stream out** | **12,100, 12,200** | 9,130, 9,130 |
| `ping` beside a stream in, mean, ms | 2.6, 2.5 | 0.4, 2.5 |

Of both ways at once only one round of each is shown; in the other one what the Pi sent nearly stood still, with either version, which the other end's card did: see below. Another board needed only 7.5 to 8.5 ms for each MB in, with 1.6.1; so compare numbers of one board only.

Measured with an earlier version and not again since, 10 s for each number:

| MB/s | In | Out |
|---|---|---|
| Four streams at once | 117 | 117 |
| One stream, all processor cores busy | 109 to 111 | 114 to 116 |
| 100 Mbit/s | 11.7 | 11.8 |

### The end of a burst

**Up to 1.6.1, the first public version, the last one to three packets of a burst could stay behind on the Pi until something else was sent.** When a program sent many packets and then nothing, that was so in 3 of 100 cases, and in 10 of 100 with a send queue of 48. No data was lost; TCP sends again by itself, so 6 of 140 streams ended 0.2 to 0.3 seconds late. In the middle of a stream it does not show.

This is how it must happen, by the data sheet and by a model of the chip that showed the same; the chip itself was not looked into. The GEM reads ahead in its ring. When it has found the end, it still sends what it has read, and takes no notice of a start that comes meanwhile. The driver had waited for an event that was over already. Since 1.7.0 it writes the start again with each interrupt for as long as packets wait.

It was found by a stream that had moved all its bytes and still ended late. A test then sent thousands of bursts with a pause after each, and asked the other end what had come: the packets came only with the next one sent, the kernel's queue was empty, and the other end's card held none back. So they lay in the driver's ring. A unit test and the simulator now have a GEM that misses starts; 1.6.1 fails there, and 1.7.0 does not. The same bursts on the same board:

| 1 to 400 packets of full size, then a pause | 1.6.1 | 1.7.0 |
|---|---|---|
| Stayed behind, send queue of 64 | 87 of 2,706 | 0 of 8,885 |
| Stayed behind, send queue of 48 | 102 of 971 | 0 of 8,727 |

No document says how soon after its last packet the GEM takes a start again. So the driver also looks a millisecond after it has sent something, for as long as anything waits. The property `Standstills` in `ioreg -rc RP1Ethernet` counts how often packets were found that had waited all that time while none went out. It counts only with a link at 1000 Mbit/s, where a millisecond is enough for 80 packets, and is not there while that is 0, as in all these measurements.

### Short answers beside a stream

What is sent waits behind the packets that are in the ring already. So the send queue is 48 packets since 1.7.0, and was 64 before. Both with 1.7.0, four rounds each in mixed order, 5 s for each stream:

| `net.rp1eth.queue` | 48 | 64 |
|---|---|---|
| Short questions answered a second, beside a stream out | 11,400 to 12,200 | 8,900 to 9,200 |
| Half within, ms | 0.65 to 0.67 | 0.87 to 0.88 |
| One stream out, MB/s | 116.8 to 117.6 | 116.9 to 117.7 |
| The same, all processor cores busy | 114.1 to 117.7 | 116.8 to 117.6 |
| Processor time for each MB out, ms | 4.7, 6.3, 6.4, 6.2 | 4.8, 6.8, 4.9, 4.9 |
| Small packets sent a second | 256,600 to 269,300 | 259,000 to 269,400 |

A third more answers, and a stream alone is as fast. With all cores busy one round of four with 48 came to 114.1 MB/s, the other three to 117.3 and more; with 64 all four had 116.8 or more. The processor's work for a stream out jumps between about 4.7 and 6.5 ms with both; whether 48 has the higher one more often cannot be told from so few rounds. A shorter time between two interrupts (`net.rp1eth.gap` 25 instead of 50) did not help the answers.

### The time between two interrupts

Measured with an earlier version on a Pi 5 at 1 Gbit/s, two rounds of each value of `net.rp1eth.gap`, in the order 50 20 100 0 0 100 20 50; 8 s for each stream. The other end, with a Realtek r8126 card under Linux, had other work to do meanwhile, so small differences say nothing.

| Between two interrupts | 0 | 20 us | 50 us | 100 us |
|---|---|---|---|---|
| Processor time for each MB received, ms | 17.7, 17.9 | 15.4, 15.4 | 12.2, 12.0 | 10.9, 10.9 |
| One stream in, MB/s | 117.5, 109.8 | 117.6, 117.4 | 95.8, 116.0 | 117.5, 117.5 |
| Short questions: half answered within, ms | 0.6, 1.2 | 0.6, 0.7 | 1.4, 1.6 | 1.7, 1.0 |
| `ping`, mean, ms | 2.0, 11.4 | 2.0, 1.8 | 2.0, 2.0 | 1.9, 2.3 |

50 is a middle way and not the best at everything: a third less work than without a gap, for answers that come about a millisecond later when many are asked for. For many short questions 20 may suit better, for long transfers 100; since 1.8.1 the driver itself takes 200 while a stream comes in, see below. In three of the eight rounds with both directions at once what the Pi sent nearly stood still; each time the other end's card had put its answers into its second queue, as below.

**If one direction nearly stands still when both run,** look at the other end first. With a Realtek r8126 card under Linux, which has two send queues, outgoing data dropped to a few MB/s in 12 of 36 rounds: each time that card had its own stream in its first queue and the answers in its second. With both in one queue, or the other way round, all was well. `ls /sys/class/net/<interface>/queues` shows how many a card has.

### Fewer interrupts in a stream

Since 1.8.1 the driver takes fewer interrupts while much is under way, and the processor has less to do for the same packets. Measured on a Pi 5 with a development kernel of macOS 26.5 on two days, in one start each, the first with 1.8.0 and the second with 1.8.1, which differ only in what is on by default. The three settings alternated within each start; the other end was a computer with a Realtek r8126 card under Linux. Every round of both days is in here.

Work is all the time that the processors were not idle, in per cent of one core, other programs included. So it is more than in the table above, which counts only work in the kernel, in another start: the columns here belong together, and not with that one. The middle of all rounds, and in brackets the lowest and the highest:

| | Neither | `sparing` | `sparing` and `streamgap`, the default |
|---|---|---|---|
| Stream in at 117.7 MB/s: work; eight rounds | 123 (111 to 142) | 90 (80 to 154) | 53 (49 to 144) |
| Its interrupts a second | 29,300 | 16,000 | 4,800 |
| Stream out at 117.6 MB/s: work; eight rounds | 76 (73 to 81) | 65 (59 to 74) | not measured; `streamgap` acts only on what comes in |

In one round of `sparing` and one of both another program was busy as well; it is not known which. Without these two the highest are 91 and 55.

The mean of all rounds:

| | Neither | `sparing` | Both |
|---|---|---|---|
| Reading 32 KB, then the next 32 KB, MB/s; 44 rounds | 71.6 | 70.4 | 69.7 |
| Reading 64 KB, then the next, MB/s; four rounds | 87.7 | 88.9 | 87.5 |
| Eight that ask at once, answers a second; four rounds | 37,900 | 36,600 | 37,200 |
| One that asks, beside a stream in: middle of the quick connections, ms | 0.19 | 0.23 | 0.21 |
| One that asks alone, answers a second; four rounds | 4,880 | not measured | 4,950 |
| Short bursts: 99 of 100 answered within, ms | 0.42 | 0.47 | 0.44 |
| Short bursts: 999 of 1000 answered within, ms; four rounds, two for both | 0.84 (0.54 to 1.25) | 1.41 | 1.43 |

It is not free:
- **Whoever reads 32 KB after 32 KB gets 2 to 3 % less:** in five of the six runs 1.6 to 3.0 %; in the first, of only two rounds, 7 %.
- **The slowest one in a thousand answers to short bursts takes 1.4 ms** and not 0.5 to 1.3.
- **One that asks beside a stream in waits some 0.02 ms longer** for half of its answers.
- Eight that ask at once got 2 % fewer answers. The rounds of one setting differ by more, so this may be chance.

No packet was lost for want of room with any setting.

If something over the network has got slower with 1.8.1, or stalls, try without both: `sudo sysctl -w net.rp1eth.sparing=0 net.rp1eth.streamgap=0` works at once and until the next start; the boot argument `rp1eth=4` keeps them off. With both off the driver takes its interrupts as 1.7.1 did.

**If a connection stands still beside a stream that comes in, or its answers take 2 to 3 ms and not 0.4,** look at the other end first. That Realtek card has two send queues, and which one a connection gets is chance. With the stream in its first queue about three connections in ten had no answer for a quarter of a second or more, with all three settings alike and also with Linux's own driver on the same Pi; with the stream in the second queue none of 768 did.

## Choosing a speed

In System Settings > Network > Ethernet > Details > Hardware, or

```sh
sudo ifconfig en0 media 100baseTX mediaopt full-duplex      # 10baseT/UTP, 1000baseT; half-duplex too, except at 1000
sudo ifconfig en0 media autoselect                          # back
```

- The driver still negotiates, but offers only the one speed. So nothing has to be set on the switch. The link is gone for a few seconds.
- If the other end cannot do that speed there is no link until another one is chosen, and the log says so. **Over the network there is then no way back**, so choose from the Pi's own screen.
- The choice made with `ifconfig` is gone after a restart.

## Options

| What | How | Default |
|---|---|---|
| Sum of the options below | boot argument `rp1eth=<sum>`; or `sudo sysctl -w net.rp1eth.options=<sum>`, then `ifconfig <interface> down` and `up`. The boot argument also takes 16 for `sparing` and 32 for `streamgap`; if it is there, what it does not name is off. **So whoever has `rp1eth=<sum>` already gets neither of the two before adding 48** | 4; without a boot argument 4 + 16 + 32 = 52 |
| Packets that may wait in the send ring | `sudo sysctl -w net.rp1eth.queue=<8 to 511>`, at once | 48 |
| Least time between two interrupts for received packets | `sudo sysctl -w net.rp1eth.gap=<0 to 200>` microseconds, within a second | 50 |
| The same while a stream comes in, if that is longer | `sudo sysctl -w net.rp1eth.streamgap=<0 to 200>` microseconds, at once; or 32 in the sum of the boot argument `rp1eth` for 200 | 200; 0: no difference |
| Fewer interrupts while many packets go out: 0 or 1 | `sudo sysctl -w net.rp1eth.sparing=1`, at once; or 16 in the sum of the boot argument `rp1eth` | 1 |
| How much the driver prints | boot argument `log-rp1eth=<1 to 3>`, or `pilog=` for all drivers | 2 |

| Option | What | On a Pi |
|---|---|---|
| 1 | The GEM checks the checksums of received packets and drops wrong ones | no visible gain |
| 2 | The GEM makes the checksums of sent TCP and UDP packets | no visible gain |
| 4 | Receive buffers in cached memory, refreshed once for each packet | faster |
| 8 | Energy Efficient Ethernet is not offered | not told apart: the switch did not offer it |

With `streamgap` the time between two interrupts gets longer while the wire is nearly full with what comes in, from 110 MB a second on until below 90. These count whole packets with their headers; of TCP's data, as in the tables, it is 105 and 86. With less it could be a program that asks for one block after the other, or for many short answers, and each would come later. Above 400,000 packets a second, or for a second after the receive ring was full, it stays short.

With `sparing` the driver is not interrupted for packets that have gone out while there are eight or more of them in a millisecond, as in a stream either way: it takes them back when something comes in, or after a millisecond. Only when the send ring is full does it want to be told, after 100 us instead of 40. A start that the GEM misses at the end of a burst is repeated after a millisecond at most, and not after 40 us. What it saves and costs: "Fewer interrupts in a stream", above. `sysctl net.rp1eth.counts` shows what the driver did since its start, `busyms` for how many milliseconds it kept quiet, `longms` for how many it had the longer gap.

A longer send queue makes incoming data slower when both directions run: the acknowledgements for it wait behind what is sent. With an earlier version and 511 waiting packets some rounds came in at 32 to 80 MB/s, with 32 to 128 at 103 to 113.

## The name of the port

The port counts as built in, as on a Mac: it is `en0` on a new system, also with an adapter on USB plugged in. A disk that moves to another Pi keeps `en0` for the port, once it has started one time.

## Packets dropped "due to no ARP entry"

`netstat -s -p arp` may count some under steady load. The cause is in the kernel and not in this driver, for any Ethernet interface of macOS 26.5: `ether_inet_input()` in `bsd/net/ether_inet_pr_module.c` has two arguments of a `memcpy` exchanged, so a neighbour that is heard all the time still counts as silent after one to three minutes. While the kernel asks again, packets wait in a queue of 16 and the rest is dropped; TCP sends them again.

`sudo sysctl -w net.link.ether.inet.maxhold=1024` avoided the loss in QEMU; so did exchanging the two arguments, as the [kernel for the Raspberry Pi 5](https://github.com/pitayaOS/xnu) has it. `Tools/Ethernet/arp-test.py` shows it.

## How it works

- **Memory:** the rings, 512 entries each way, and one 2 KiB buffer for each entry. PCIe is not cache coherent on this board, and each packet is copied once.
- **The end of a burst:** the start of the sender is written again while packets wait, and a timer looks after a millisecond; see above.
- **Interrupt:** RP1's line 6, a level. Each interrupt does one round of work and comes again if something is left. The usual events are cleared first and unseen, as they only say that the rings are worth a look; one read over PCIe then makes sure that this has arrived, and shows what is rare. A barrier keeps the processor from looking at the rings before that read has come back; up to 1.7.1 it was missing, and a packet that came in just then could have waited for the next one, or a second or two. That was found by reading, and never seen.
- **Sending:** the kernel keeps the packets and one thread fetches them through `outputStart()` of IONetworkingFamily, so a full ring makes TCP wait and throws nothing away. Apple's public headers do not name this way; `PullModel.hpp` declares it, as read in macOS 26.5's own family.
- **Once a second** the driver looks whether all is well:
  - After a second without an interrupt it does the interrupt's work and acknowledges it once more. RP1 sends no other before that, so a single lost one would leave the port deaf.
  - A GEM that stands still is started again: after RP1 did not answer or was reset, and after a bus error that came back more than eight times. How often an error made it start is the property `Restarts` in `ioreg -rc RP1Ethernet`; the log has only the first.
  - If the PHY has not answered three times in a row, macOS is told that there is no link, and hears of it again once packets can go through.
  - A speed or option that the PHY may have taken only half is written again until it is there.
- **The PHY's reset is proved:** a value that was written before must be gone afterwards, and the log says which it was.
- **The transmit clock** is divided by RP1 itself for 100 and 10 Mbit/s (`ETH_CFG.CLKGEN`).

| File, in `RP1Ethernet/` | What |
|---|---|
| `RP1Ethernet.cpp` | The IOEthernetController: packets, counters, media |
| `PullModel.hpp` | The family's way of sending, see above |
| `GEM.hpp` | The GEM: registers, rings, interrupts |
| `Checksum.hpp` | Which packets the GEM may make the checksums of |
| `PHY.hpp` | The PHY: reset, delays, negotiation, link |
| `PHYExtra.hpp` | Its reset pin, energy saving, what the other end offers |
| `RP1Chip.hpp` | Where RP1 sees the Pi's memory |

## Build and test

```sh
Tools/build.sh Ethernet         # the kext
Tools/build.sh test Ethernet    # the unit tests, on the Mac
Tools/Ethernet/kc.sh            # a kernel collection for QEMU
Tools/Ethernet/qemu-net.py      # real packets in QEMU, without and with options
Tools/Ethernet/queue-test.py    # how long the send queue may be
Tools/Ethernet/read-test.py     # what a program pays to read a packet, beside loopback
Tools/Ethernet/parts/check.sh ethernet-mac ethernet-phy         # a second, stricter model of the GEM and of the PHY
Tools/Ethernet/parts/mutate.sh ethernet-mac GEM.hpp             # do those tests notice mistakes?
```

The last build phase, `Tools/Ethernet/check-kext.py`, looks for instructions that the Pi's Cortex-A76 lacks, and compares the place of `outputStart()` with the KDK of macOS 26.5 (25F71). **For another macOS that place has to be looked at again.**

## Not done

A bus error and a long cable pull on a real Pi; no copy-free receiving or sending.

**Small packets that come in fast do not all reach a program.** Measured on a Pi 5 with 1.7.0, 16 bytes in each, one program that reads them:

| Packets a second | What the driver took | What the program got |
|---|---|---|
| 10,000 and 20,000 | all | all |
| 60,000 | all | about 14,500 a second |
| 60,000 over loopback, without the network | - | all |

Most of the others macOS counted as dropped at the program's full buffer; about 15,000 of 180,000 are in no count that was looked at. In QEMU a packet from the driver costs a program no more to read than one over loopback, when nothing comes in meanwhile (`Tools/Ethernet/read-test.py`). From both we conclude that receiving and reading hinder one another in macOS, and that the driver cannot help it; what holds them up has not been seen.

## Sources

| What | From |
|---|---|
| Registers, bits, descriptors, rules for their order | Microchip's SAMA7G5 data sheet DS60001765, chapter 68, the same Cadence core; AMD's UG1087, module GEM; FreeBSD `if_cgem_hw.h` (BSD-2-Clause) and OpenBSD `if_cad.c` (ISC) name the same |
| Long addresses, upper halves of the rings' addresses | UG1087, FreeBSD, OpenBSD |
| Width of the bus, further queues | The chip's design configuration 1 and 6; the meaning: FreeBSD, UG1087. On a Pi 5: 128 bits, none |
| Bursts of 16 | SAMA7G5, 68.6.3.5; *RP1 Peripherals*: no more than 16 beats |
| Pipeline 8 and 8, and that a write counts until its answer | The compiled device tree that the Pi 5's firmware hands to a kernel (`bcm2712-rpi-5-b.dtb`); the bits: SAMA7G5, 68.8.20 |
| Management clock divided by 128 | *RP1 Peripherals* 2.5.2: typically 200 MHz. 96 would be allowed up to 240 MHz; the margin is our choice |
| Interrupts for received packets 50 us apart, for sent ones 40, or 100 with `sparing` | Our choice; the first after a measurement, see "The time between two interrupts". The unit of 800 ns: SAMA7G5, 68.8.21; on a Pi 5 the settings 100 and 200 us were 98.4 us apart |
| 512 entries each way, one of them always ours; buffers of 2048 bytes; up to 16 packets between two barriers | The entry as an end for reading ahead: SAMA7G5, 68.7.1.2. The numbers are our choice |
| 2 ms until the sender has halted, 100 us after all is off, 1 ms for an access to the PHY | Our choice: the longest packet takes 1.3 ms at 10 Mbit/s, an access 41 us |
| A start while the sender is active does nothing, and it stops at an empty entry | SAMA7G5, 68.6.3.4. That it reads ahead and so misses a start: seen on a Pi 5. Writing the start again and the millisecond are our choice |
| Eight starts after errors within a second, three looks at the PHY without an answer | Our choice |
| Both speed bits for 1000 Mbit/s | FreeBSD, OpenBSD |
| Hash of a group's address | SAMA7G5, 68.6.10 |
| The pad of GPIO 32 (0x56) | *RP1 Peripherals*, table 21: 4 mA, Schmitt trigger and slow edges as after a reset, input on, output not disabled. The pull-down is our choice |
| The PHY's reset: GPIO 32, low, for 5 ms | The same device tree. The data sheet of Broadcom's B50610, a sibling, wants 2 us (table 76) |
| 1 ms until the first look, half a second at most | The B50610 wants 20 us; the rest is our margin. On a Pi 5 the PHY answered after 40 us. IEEE 802.3, 22.2.4.1.1 |
| Identification, negotiation, pause | IEEE 802.3, clauses 22, 28, 40 |
| The PHY's transmit delay (1Ch, shadow 3, bit 9) | B50610, table 57; FreeBSD's and OpenBSD's `brgphyreg.h` |
| Its receive delay (18h, shadow 7, bit 8) | The B50610's data sheet. The BSDs call bit 9 that; on a Pi 5 the chip has bit 8 and the transmit delay on by itself after its reset, bit 9 off, and works so |
| The link's state (19h) | B50610, table 50; FreeBSD |
| Blocks, GPIO, SYS_RIO, pads, MSIX_CFG, CLKGEN | *RP1 Peripherals*, Raspberry Pi |
| CLK_ETH_DIV_INT | OpenBSD `rpiclock.c` (ISC) |
| Bridge windows; MIP; interrupt lines | OpenBSD `bcm2711_pcie.c`, `bcm2712_mip.c`, `rpone.c` (ISC) |
