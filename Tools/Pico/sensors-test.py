#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""sensors-test.py: test/sensors-test.cpp with sensors.cpp, on the Mac. ALSO=bugs: planted ones too. That the sensors themselves are right, and right with the driver's own timing, is in
Tests/Header/TimedTests.mm. Not shown: how fast the real chip is; the program says it at "how"."""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "../../build/pico-test")
CASES = ["a whole conversation", "what is against the sheets", "USB goes", "300 s without a movement", "the second processor hangs", "levels", "the Pi without power"]


def build(text):
    """sensors.cpp without the SDK's files, which the test plays itself"""
    os.makedirs(OUT, exist_ok=True)
    lines = [line for line in text.splitlines() if not (line.startswith('#include "hardware/') or line.startswith('#include "pico/'))]
    with open(f"{OUT}/sensors.cpp", "w") as f:
        f.write("\n".join(lines) + "\n")
    subprocess.run(["xcrun", "clang++", "-std=gnu++20", "-O1", "-g", "-fsanitize=address,undefined", "-Wall", "-Wextra", "-Wno-unused-function", f"-I{HERE}", f'-DPROGRAM="{os.path.abspath(OUT)}/sensors.cpp"',
                    "-o", f"{OUT}/sensors-test", f"{HERE}/test/sensors-test.cpp"], check=True)


def failing(loud):
    bad = []
    for number, name in enumerate(CASES):
        try:
            done = subprocess.run([f"{OUT}/sensors-test", str(number)], capture_output=True, text=True, timeout=120)
            code, said = done.returncode, done.stderr
        except subprocess.TimeoutExpired:
            code, said = 3, "NO END within 120 s\n"
        if code:
            bad.append(name)
        if loud:
            print("FAILED" if code else "ok    ", name)
            print(said if code else "", end="", flush=True)
    return bad


BUGS = [("the pins stay after off", "        now = wanted;\n        quiet();\n", "        now = wanted;\n"),
        ("on without USB", "if (wanted != 0 && !stdio_usb_connected()) { answer(false); }", ""),
        ("on for ever", "time_us_32() - last > 300000000", "false"),
        ("a movement does not count", "                moved = time_us_32();\n", ""),
        ("the watchdog is fed without a look", "if (time_us_32() - lived < 500000) { watchdog_update(); }", "watchdog_update();"),
        ("off waits for ever", "if (time_us_32() - since > 200000) {", "if (false) {"),
        ("levels while it is on", 'strcmp(line, "levels") == 0 && wanted == 0', 'strcmp(line, "levels") == 0'),
        ("data and wire exchanged", "gpio_set_dir(WIRE, lines.pullsWire);\n        gpio_set_dir(DATA, lines.pullsData);", "gpio_set_dir(WIRE, lines.pullsData);\n        gpio_set_dir(DATA, lines.pullsWire);"),
        ("the clock is not looked at", "gpio_set_input_enabled(CLOCK, true);", ""),
        ("the numbers of the time before stay", "            lines = Lines(cycles_a_us);\n", ""),
        ("wrong nanoseconds", "cycles * 1000 / cycles_a_us", "cycles * 7"),
        ("how does not wait for a rest", "lines.isCalm(m33_hw->dwt_cyccnt) ||", "true ||"),
        ("the data comes a look later", "gpio_set_dir(DATA, lines.pullsNext);", "gpio_set_dir(DATA, !lines.pullsNext);"),
        ("a value is not shown", "            gpio_set_dir(DATA, lines.pullsData);            // there may be a value\n", ""),
        ("an input stays on", "        mask |= gpio_get(pin) ? 1u << pin : 0;\n        gpio_set_input_enabled(pin, false);", "        mask |= gpio_get(pin) ? 1u << pin : 0;"),
        ("the counter does not run", "        m33_hw->dwt_ctrl = m33_hw->dwt_ctrl | M33_DWT_CTRL_CYCCNTENA_BITS;\n", ""),
        ("a word that is too long", "if (length < sizeof(line) - 1) { line", "{ line")]

source = open(f"{HERE}/sensors.cpp").read()
build(source)
bad = len(failing(True))
if "bugs" in os.environ.get("ALSO", ""):
    for name, old, new in BUGS:
        assert source.count(old) == 1, (name, source.count(old))
        build(source.replace(old, new))
        found = failing(False)
        print(f"found: {name} ({', '.join(found)})" if found else f"NOT FOUND: {name}", flush=True)
        bad += not found
print("ok" if not bad else "FAILED")
sys.exit(bad != 0)
