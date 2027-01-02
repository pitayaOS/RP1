# RP1Fan

The fan of the Raspberry Pi 5 for macOS: an IOKit driver in C++. Every two seconds it sets the speed of the fan connector by the processor's temperature. Version 1.10.1.

It needs [RP1](RP1.md), which publishes the nub it runs on; the node is `DeviceTree/fan-rp1.dtsi`. **Without both, the fan probably stands still:** the firmware leaves it off, and nothing else cools the board. So after a change of the kernel collection or the device tree, look for this line within the first seconds of a start, and switch off if it is missing:

```
RP1Fan: started at ... degrees, on RP1's nub
```

## Speeds

| From | 0 | 50 | 57 | 64 | 70 degrees |
|---|---|---|---|---|---|
| Speed, of 255 | 64 | 102 | 153 | 204 | 255 |

A step ends 5 degrees below where it began. While macOS is awake the fan never stops, so that a broken one can be told from a resting one. The firmware begins to slow the processor down at 80 degrees.

**In sleep the fan stands still.** The driver goes on measuring every two seconds. From 65 degrees on the fan turns, by the lowest curve below, until it is colder than 55. Without a valid temperature, or if the fan does not start, it is at full speed. Only the processor is measured, not a drive or a board on top of it. After a wake the fan turns again within some seconds. All this needs a kernel that calls its drivers in sleep (`bcm2712-wake-check`); pitayaOS's has it, and with another one the fan keeps the speed it had. Tried with macOS 27.3.1 and a cool processor; that the fan starts when it gets warm in sleep is tested in a model only.

A Pi 5 with a cooler under this fan stayed at about 44 to 52 degrees under full load for hours. With another cooler or none, in a warm room or in a closed case, it can get much hotter.

**Full speed, whatever the temperature:**
- from the start of the driver to its first look, and from the moment it stops;
- from a halt, a restart or a panic on;
- if the sensor gives no valid value in ten attempts, or one outside 0 to 125 degrees;
- if the fan reports no rotation, or more than 20,000 rpm. With no fan plugged in, that is always;
- for 30 seconds after such a fault, and if the timer cannot be set.

**Not noticed:** a sensor or a rotation count that stays at a believable value, and a kernel that hangs without a panic, where the last speed stays.

**Do not rely on the driver alone.** There is no promise that the fan is at full speed after every fault or panic. If the Pi has panicked, or the log names a fault, listen to the fan: full speed is loud. Switch off if it stands still.

When the USB ports lose their power (an over-current), the rotation reads 0 rpm until macOS switches them on again. Probably the fan has its 5 V from the same switch.

## A curve of your own

An app can set another curve through [FanCalls.h](../RP1Fan/FanCalls.h), plain C, to be copied into the app's project.

- **It may be faster or quieter than the driver's own, but never slower than the lowest curve:** 64 from 0 degrees, 77 from 50, 128 from 60, 179 from 67.5, 255 from 75. But for a wish for quiet, below, the driver works out both every two seconds and takes the higher one, so no numbers of an app, and no app that hangs, can take the cooling away. Read the lowest curve with `kFanLook`; it may change.
- **It belongs to a connection.** When the app closes it, ends or is killed, the driver's own curve is back within two seconds. Nothing is kept over a restart.
- **The last one that is set counts.** When it ends, the driver's own curve comes back and not an earlier app's.
- **If the fan stands still** at another speed than the driver's own would be, that curve is given up, and the app sees `kFanStalled`.
- **Who may:** root, and the user at the screen. At most 8 connections, 2 of one process.

**How warm it gets on the lowest curve:** about 59 degrees on a Pi 5 with its cooler and all four cores busy, at full clock speed. The temperature of the room is not known for this number, so it is no promise for a warm one or a closed case. There the curve itself is the guard: full speed from 75 degrees on.

## Quiet while a microphone listens

Another driver that knows of a listening microphone can wish for quiet, as [PitayaSMC](https://github.com/pitayaOS/PitayaSMC) does for macOS. Then only the lowest curve counts, above, in place of the driver's own or an app's.

- It begins within two seconds and ends about two minutes after the last wish, or within two seconds when it is taken back.
- **Cooling comes first:** full speed comes from 75 degrees on, and after every fault, as ever.
- If the fan stands still at the slower speed, or within some seconds after it, there is no more quiet until the driver's next start. The same if the USB ports lose their power just then, as the rotation reads 0 rpm.
- An app's curve stays set, does not count for that time, and comes back by itself.
- The call is `callPlatformFunction("fan-quiet", false, 1 or 0 as a pointer, nullptr, nullptr, nullptr)`; `RP1Fan.hpp` has more. Success means that the wish is noted. Programs cannot call it themselves: PitayaSMC passes on what root, or a program with Apple's entitlement for it, asks for.

## What to look at

`ioreg -rc RP1Fan` shows the temperature, the speed, the rotation, and `FanCurve`: "app" or "own"; `FanQuiet`, true while a wish for quiet is granted (`FanLevel` says how fast the fan is: after a fault or from 75 degrees on it is at full speed all the same); `FanFault` and its number `FanFaultCode`, 0 for none; and `FanCount`, 1 if there is a fan and 0 if it has not turned since the start. Another kext finds these readings by the property `PitayaSensors`. The log has a line for each change of speed, "50.2 degrees, 2600 rpm at speed 64: now 102 of 255". With Raspberry Pi's Active Cooler expect 2000 to 3000 rpm at speed 64, 3500 to 4300 at 102, and 9000 to 9900 at 255; another fan differs.

## Build and test

```sh
Tools/build.sh Fan              # the kext
Tools/build.sh test Fan         # the unit tests
Tools/Fan/qemu-test.py          # the kext in QEMU, also a halt and a panic
Tools/Fan/planted-bugs.py       # do the unit tests find mistakes in the apps' curves and in quiet?
Tools/Fan/stop-test.py          # the driver ends while an app's curve is in force; after it a kernel collection
Tools/Fan/end-test.py           # a halt and a panic of macOS while an app's curve is in force; the same
```

| File, in `RP1Fan/` | What |
|---|---|
| `FanControl.hpp` | The speeds and the faults. Logic only |
| `FanCalls.h` | The calls for apps |
| `FanCurve.hpp` | Whose curve is in force. Logic only |
| `FanHardware.hpp` | The registers of the PWM, the pin and the sensor. No kernel dependencies |
| `Fan.hpp` | Holds the control and the registers together |
| `RP1Fan.cpp` | The IOKit driver: mapping, timer, registry, log, connections of apps |

**At the start** the driver holds the pin low, which is full speed, sets the PWM up behind it, and gives the pin to the PWM only when it has seen that the PWM holds it low too. If that is never seen, full speed stays: the log says "FULL SPEED STAYS", and `FanLevel` is 255. Each two seconds it looks whether its settings are still there, and starts the fan again if not.

**If RP1 does not answer** (every register reads as ones), nothing can be written and the fan stays as it was: slow, or standing still if that is at the first start. The log then says "THE FAN MAY STAY AS IT WAS", and the driver tries again every two seconds. When the driver ends it tries for a tenth of a second, and says "stopped; the fan stays at full speed" only if the registers show it.

**A new speed** is a new duty and then an update of the PWM (`SET_UPDATE`), with `FIFO_POP_MASK` on. By the document the duty needs no update; on a Pi 5 the fan stays at full speed if the driver does neither. Which of the two it needs is not known. If the fan turns with 7000 rpm or more for ten seconds though its speed is 128 or less, the log says "THE FAN DOES NOT FOLLOW".

## Sources

| What | From |
|---|---|
| PWM's registers; mode, inversion; when new values count | *RP1 Peripherals* 3.4.3 to 3.4.5 |
| An update after each new duty, FIFO_POP_MASK on | OpenBSD's `rpipwm.c` (ISC) does both; *RP1 Peripherals* asks for neither. On a Pi 5 the fan does not follow without them |
| Pin and pad registers, "what the peripheral puts out" | *RP1 Peripherals*, tables 7, 8 and 21. It describes the pins of bank 0; bank 2 has the same layout |
| GPIO45 is PWM1's channel 3 as function 0 | `pinctrl` in Raspberry Pi's `utils` (BSD-3-Clause); the tree |
| Inverted signal; rotation at 0x3c of PWM1 | `bcm2712-rpi-5-b.dts` (GPL-2.0 OR MIT, taken under MIT) |
| The sensor's address; 450 - 0.55 * code degrees | `bcm2712.dtsi` in Linux (GPL-2.0 OR MIT, taken under MIT) |
| The sensor's register, code and valid bit | OpenBSD's `bcm2711_tmon.c` (ISC) |
| 25 kHz | What PC fans with four wires use |
| The order at the start; 400 looks one after the other that find the signal low | Our choice: ten periods of the signal |
| Ten looks at the sensor, 1 ms apart; readings below -40 and above 150 degrees do not count | Our choice |
| 4 mA, slow edges | The chip's values after a reset |
| clk_pwm1's registers (0x84, 0x88, 0x8c); 0x840 is on (bit 11) and the crystal (source 2, from bit 5) | OpenBSD's `rpiclock.c` (ISC). Its `rpipwm.c` (ISC) confirms the PWM's registers |
| The lowest curve from 50 degrees on | Raspberry Pi's documentation, *Raspberry Pi computer hardware*, on the Pi 5's fan: 30, 50, 70 and 100 % |
