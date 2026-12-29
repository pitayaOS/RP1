#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""partner-test.py [<file>]: test/partner-test.c with partner.c, on the Mac. Both processors go on in steps, the second one faster or slower than the first, so what they do to each other shows.
ALSO=bugs: planted ones too. Not shown: the real chip's times. For these the program has the word "try".
<file>: a partner.c whose reader waits for the writer. Only the questions while SPI is on, and they have to hang, or this test sees nothing."""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "../../build/pico-test")


def build(source, *more):
    os.makedirs(OUT, exist_ok=True)
    text = open(source).read()
    loop = "        if (now != wanted) {\n"                     # the second processor's loop looks at nothing else while all is off: there it has to hand over
    assert text.count(loop) == 1
    aligned = " __attribute__((aligned(KEPT)))"               # a program on the Mac gets 16 KB at most, and the compiler would reckon with 32
    assert text.count(aligned) == 1
    source = f"{OUT}/partner.c"
    open(source, "w").write(text.replace(loop, "        step();\n" + loop).replace(aligned, ""))
    subprocess.run(["xcrun", "clang", "-std=gnu11", "-O1", "-g", "-fsanitize=address,undefined", "-Wall", "-Wextra", "-Wno-format", "-Wno-unused", "-Wl,-w", "-Wno-pointer-to-int-cast", f'-DPARTNER="{os.path.abspath(source)}"', *more,
                    "-I", f"{HERE}/test", "-o", f"{OUT}/partner-test", f"{HERE}/test/partner-test.c"], check=True)


def run(case, pace, *more):
    try:
        done = subprocess.run([f"{OUT}/partner-test", str(case), str(pace), *more], capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired as e:
        return None, (e.stderr or b"").decode() + "NO END within 60 s\n"
    return done.returncode, done.stderr


if len(sys.argv) > 1:
    build(sys.argv[1], "-DOLD")
    code, said = run(0, 1, "whole")
    print(said, end="")
    print("it hangs, as it has to" if code == 3 else f"FAILED: that program does not hang here ({code})")
    sys.exit(code != 3)


def all_cases(loud):
    """How many cases fail"""
    bad = 0
    for case, name in enumerate(("questions while SPI is on", "the Pi loses its power", "no orders for 10 s", "the second processor hangs", '"off" while it hangs', "try", "the second one overtakes", "an interrupt at the wrong moment", "the ends of transfers", "selected without a clock", "an order after a long time")):
        for pace in (-5, -3, -2, 1, 2, 3, 5, 12) if case in (0, 5) else (3000,) if case == 6 else (3,):
            for more in ([], ["whole"]) if case in (0, 5) else ([],):
                code, said = run(case, pace, *more)
                bad += code != 0
                if loud or code:
                    print(f"{'ok    ' if code == 0 else 'FAILED'} {name}, pace {pace}{' whole' if more else ''}" if loud else f"       found by: {name}, pace {pace}")
                if loud and code:
                    print(said, end="", flush=True)
                if code and not loud:
                    return bad
    return bad


BUGS = [("a reader waits until nothing was written", "if (edition - mine < EDITIONS - 1) return now;", "if (edition == mine) return now; i = 0;"),
        ("a copy is not looked at again", "if (edition - mine < EDITIONS - 1) return now;", "return now;"),
        ("the number before the numbers", "    Told *to = &told[next % EDITIONS];\n", "    Told *to = &told[next % EDITIONS];\n    edition = next;\n    __dmb();\n"),
        ("a Pi without power is not seen", "time - *since > 3000;", "false;"),
        ("one wire is enough", "if (gpio_get(SDA) || gpio_get(SCL))", "if (gpio_get(SDA) && gpio_get(SCL))"),
        ("an order turns it on again", "if (now & SPI && !cut) start = start_spi(now);", "if (now & SPI) start = start_spi(now);"),
        ("never on again", "        cut = 0;\n", ""),
        ("SPI stays on without orders", "time_us_32() - last > 10000000", "false"),
        ("USB's words count as the Pi's orders", "        asked = time_us_32();\n        if (!strcmp", "        asked = ordered = time_us_32();\n        if (!strcmp"),
        ("the watchdog is fed without a look", "if (time_us_32() - lived < 500000) watchdog_update();", "watchdog_update();"),
        ("off waits for a processor that hangs", "if (time_us_32() - since > 100000) {", "tight_loop_contents(); if (false) {"),
        ("the pins stay", "            cut = 1;\n            quiet();\n", "            cut = 1;\n"),
        ("the time before the last order", "const uint32_t question = asked, last = ordered; ", "const uint32_t early = time_us_32(), question = asked, last = ordered;", "time_us_32() - last > 10000000", "early - last > 10000000"),
        ("the end does not look for a last byte", "        take(i2c);                                          //", "        //"),
        ("a transfer goes on after off", "        placed = reading = false;\n        ordered", "        ordered"),
        ("the time of an order comes only with its end", "                ordered = time_us_32();                     // before SPI", "                // before SPI"),
        ("selected without a clock for ever", "time_us_32() - stirred > 100000", "false"),
        ("a pull stays after the start", "        gpio_disable_pulls(pin);\n        gpio_set_input_enabled(pin, false);\n    }\n    stdio", "        gpio_set_input_enabled(pin, false);\n    }\n    stdio")]


build(f"{HERE}/partner.c")
bad = all_cases(True)
if "bugs" in os.environ.get("ALSO", ""):
    text = open(f"{HERE}/partner.c").read()
    for name, *pairs in BUGS:
        bug = text
        for old, new in zip(pairs[::2], pairs[1::2]):
            assert bug.count(old) == 1, (name, bug.count(old))
            bug = bug.replace(old, new)
        open(f"{OUT}/bug.c", "w").write(bug)
        build(f"{OUT}/bug.c")
        print("planted:", name, flush=True)
        if not all_cases(False):
            print("FAILED: not found")
            bad += 1
print("ok" if not bad else "FAILED")
sys.exit(bad != 0)
