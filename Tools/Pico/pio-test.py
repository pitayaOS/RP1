#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""pio-test.py: runs partner.pio against an SPI master, cycle by cycle, as RP2350's datasheet describes PIO (11.4): every mode, up to the clock at which it fails, the rests of the clock, the gate and the meter.
Only the instructions that partner.pio has. An input is seen two cycles late, an output one cycle after its instruction."""
import os
import random
import re
import sys

SYSTEM = 150_000_000
IN, SELECT, CLOCK = 0, 1, 2
ONES = 0xffffffff


def programs():
    found, name = {}, None
    for line in open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "partner.pio")):
        line = line.split(";")[0].strip()
        if m := re.match(r"\.program (\w+)", line):
            name = found[m[1]] = {"code": [], "labels": {}, "from": 0, "to": None}
        elif line == ".wrap_target":
            name["from"] = len(name["code"])
        elif line == ".wrap":
            name["to"] = len(name["code"]) - 1
        elif m := re.match(r"(\w+):$", line):
            name["labels"][m[1]] = len(name["code"])
        elif line:
            name["code"].append(line)
    return found


class Machine:
    def __init__(self, program, y=0, jump=CLOCK):
        self.jump = jump
        self.p, self.pc, self.x, self.y, self.isr, self.osr = program, 0, 0, y, 0, 0
        self.fifo, self.pushed, self.out, self.drives = [0xa5000000], [], 0, 0

    def step(self, pins):
        line, following = self.p["code"][self.pc], self.p["from"] if self.pc == (self.p["to"] if self.p["to"] is not None else len(self.p["code"]) - 1) else self.pc + 1
        word = line.replace(",", " ").split()
        if word[0] == "wait":
            if pins[int(word[3])] != int(word[1]):
                return
        elif word[0] == "pull":
            if not self.fifo:
                return
            self.osr = self.fifo.pop(0)
        elif word[0] == "push":
            self.pushed.append(self.isr)
            self.isr = 0
        elif word[0] == "set":
            if word[1] == "x":
                self.x = int(word[2])
            else:
                self.drives = int(word[2])
        elif word[0] == "out":
            self.out, self.osr = self.osr >> 31, self.osr << 1 & ONES
        elif word[0] == "in":
            n = int(word[2])
            self.isr = (self.isr << n | (pins[IN] if word[1] == "pins" else 0)) & ONES
        elif word[0] == "mov":
            value = {"isr": self.isr, "x": self.x, "y": self.y, "null": 0}[word[2].lstrip("~")] ^ (ONES if word[2][0] == "~" else 0)
            setattr(self, word[1], value)
        elif word[0] == "jmp":
            taken = True
            if word[1] == "x--":
                taken, self.x = self.x != 0, (self.x - 1) & ONES
            elif word[1] == "pin":
                taken = pins[self.jump] == 1
            following = self.p["labels"][word[-1]] if taken else following
        else:
            raise ValueError(line)
        self.pc = following


def transfer(program, gate, second, half, data, rests=None, pause=None, seed=0, wires=0):
    """A master with half a clock of `half` cycles (may be a fraction), after 1 us with the chip select. What came back, what the device got, and what the watch told. wires: cycles of delay outside"""
    phase = random.Random(seed).random()
    m, door, watch = Machine(program), Machine(gate), Machine(rests[0], rests[1]) if rests else None
    edges, time = [], 150 + phase               # (time, what, value)
    edges.append((phase, SELECT, 0))
    looks = []
    for i, byte in enumerate(data):
        if pause and i == pause[0]:
            time += pause[1]
        for bit in range(7, -1, -1):
            value = byte >> bit & 1
            if second:
                edges += [(time, CLOCK, 1), (time, IN, value), (time + half, CLOCK, 0)]
                looks.append(time + half)
            else:
                edges += [(time - half, IN, value), (time, CLOCK, 1), (time + half, CLOCK, 0)]
                looks.append(time)
            time += 2 * half
    over = time + 2 * half
    edges.append((over, SELECT, 1))
    edges.sort(key=lambda e: e[0])
    now, seen, back, history, driven = [0, 1, 0], [[0, 1, 0]] * 2, [], [], []
    e = k = 0
    for cycle in range(int(time) + 200):
        while e < len(edges) and edges[e][0] <= cycle:
            now = list(now)
            now[edges[e][1]] = edges[e][2]
            e += 1
        while k < len(looks) and looks[k] <= cycle:             # the master takes what was on the wire then
            back.append(history[int(looks[k]) - 1 - wires])
            k += 1
        m.step(seen[0])
        door.step(seen[0])
        if watch:
            watch.step(seen[0])
        seen = [seen[1], now]
        history.append(m.out if door.drives else 1)
        if door.drives:
            driven.append(cycle)
    if not driven or driven[0] > phase + 8 or driven[-1] > over + 8 or len(driven) != driven[-1] - driven[0] + 1:
        return b"driven while not selected", b"", []
    got = bytes(word >> 24 for word in m.pushed)
    return bytes(sum(bit << 7 - i for i, bit in enumerate(back[j:j + 8])) for j in range(0, len(back), 8)), got, watch.pushed if watch else []


def meter(program, cycle, high, seed):
    """A signal, in cycles of the Pico's clock (may be fractions). The mean of its cycle and of its pulse, and the largest error of one of them"""
    m, phase = Machine(program, jump=0), random.Random(seed).random() * cycle
    history = [0, 0]
    for now in range(int(60 * cycle)):
        history.append(int((now + phase) % cycle < high))
        m.step([history[-3]])
    pairs = [(2 * a + 3, 2 * b + 4) for a, b in zip(m.pushed[2::2], m.pushed[3::2])]
    return sum(a + b for a, b in pairs) / len(pairs), sum(a for a, _ in pairs) / len(pairs), max(max(abs(a - high), abs(a + b - cycle)) for a, b in pairs)


def main():
    all_, bad = programs(), 0
    for name in "first_edge", "second_edge":                    # what start_spi() loads into one PIO
        together = sum(len(all_[one]["code"]) for one in (name, "gate", "rests"))
        print(f"{'ok    ' if together <= 32 else 'FAILED'} {name}, gate and rests: {together} of 32 instructions")
        bad += together > 32
    for cycle, high in (150, 75), (150.004, 15), (150, 135), (1500.03, 14.2), (7500, 7400), (30000.6, 15000):
        whole, pulse, worst = meter(all_["meter"], cycle, high, cycle)
        right = abs(whole - cycle) < 0.1 and abs(pulse - high) < 2.5 and worst < 5
        print(f"{'ok    ' if right else 'FAILED'} meter: {cycle} and {high} cycles: {whole:.3f} and {pulse:.2f}, at most {worst:.2f} wrong")
        bad += not right
    for name, second in ("first_edge", False), ("second_edge", True):
        assert len(all_[name]["code"]) <= 32
        best = 0
        for speed in (100_000, 1_000_000, 2_380_952, 5_000_000, 8_333_333, 10_000_000, 12_500_000, 16_666_667, 20_000_000, 25_000_000):
            right = True
            for seed in range(12):
                data = random.Random(seed + speed).randbytes(4 if speed < 1_000_000 else 40)
                back, got, _ = transfer(all_[name], all_["gate"], second, SYSTEM / speed / 2, data, seed=seed, wires=1)
                right = right and got == data and back == bytes([0xa5]) + bytes(b ^ 0xff for b in data[:-1])
            if not right:
                break
            best = speed
        print(f"{name}: right up to {best / 1e6:.2f} MHz")
        bad += best < 8_333_333
    for second in False, True:
        name = "second_edge" if second else "first_edge"
        for pause in 0, 200, 1500, 30000:
            half, least = SYSTEM / 2_380_952 / 2, 75    # 1 us
            _, _, told = transfer(all_[name], all_["gate"], second, half, bytes(range(20)), (all_["rests"], least), (7, pause))
            real = pause + half
            right = len(told) == (real > 2 * least + 4) and (not told or abs(2 * told[0] + 2 * least - real) < 12)
            print(f"{'ok    ' if right else 'FAILED'} {name}: a pause of {pause} cycles: {told}")
            bad += not right
    print("ok" if not bad else "FAILED")
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
