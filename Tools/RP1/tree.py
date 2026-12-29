#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""tree.py <the system's .dts> <new .dts> [--mac <address>] [--low-memory] <device>...: the same tree with those devices below RP1.

A device is ethernet, fan, header, spi or usb. What each replaces beside RP1's (`replaces` in DeviceTree/<device>-rp1.dtsi) is taken out, and so is
an `rp1` that is there already. ethernet needs --mac, the board's address.

--low-memory: RP1's node says knows-low-memory, by which the kernel lets macOS have the memory below 1 GB (lowmem=1). Only for a Pi whose log has
shown RP1's ranges to be right, and only with this RP1.kext: Documents/RP1.md.
Without it a new tree does not have the property, also if the old one had, and the kernel refuses the memory.

Also a module for boots with RP1: sys.path.insert(0, "<project>/Tools/RP1"); import tree"""
import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEVICES = ("ethernet", "fan", "header", "spi", "usb")
PLACE = "        interrupt-controller {"  # RP1's node goes before this one, under arm-io, as ../Shared/qemu.py puts nodes


def without(tree, name):
    """The tree without the node `name`, what is in it, and the comment right above it; None if it has no such node."""
    start = re.search(rf"^(?:[ \t]*//.*\n)*[ \t]*{re.escape(name)} \{{", tree, re.M)
    if not start:
        return None
    depth, at = 1, start.end()
    while depth:
        depth += {"{": 1, "}": -1}.get(tree[at], 0)
        at += 1
    return tree[:start.start()] + tree[tree.index(";", at) + 1:].lstrip("\n")


def rp1(*children, low_memory=False):
    """RP1's node of DeviceTree/rp1.dtsi with these nodes, as text, in place of the test devices; low_memory: see --low-memory above."""
    text, mark = open(os.path.join(ROOT, "DeviceTree/rp1.dtsi")).read(), "            // A level, at PWM0"
    assert text.count(mark) == 1 and "knows-low-memory =" not in text
    if low_memory:
        text, found = re.subn(r"(?m)^( *)// knows-low-memory is not here.*$", r"\1knows-low-memory = <0x1>;", text)
        assert found == 1
    return text[:text.index(mark)] + "\n\n".join(child.strip("\n") for child in children) + "\n        };\n"


def child(device, mac=None):
    """The device's node below RP1's; for ethernet with the board's address."""
    text = open(os.path.join(ROOT, f"DeviceTree/{device}-rp1.dtsi")).read()
    if device == "ethernet":
        if not re.fullmatch(r"[0-9a-f]{2}(:[0-9a-f]{2}){5}", (mac or "").lower()) or int(mac[:2], 16) & 1 or set(mac) <= set("0:"):
            raise ValueError(f"RP1's Ethernet needs the board's own address, not {mac!r}")
        text, found = re.subn(r"local-mac-address = \[00 00 00 00 00 00\];.*", f"local-mac-address = [{mac.lower().replace(':', ' ')}];", text)
        assert found == 1
    return text


def replaced(text):
    """The names beside RP1's that the nodes in `text` replace."""
    return [name for names in re.findall(r"\breplaces = ([^;]*);", text) for name in re.findall(r'"([^"]+)"', names)]


def moved(tree, devices, mac=None, low_memory=False):
    """The system's tree with these devices below RP1's node."""
    children = [child(device, mac) for device in devices]
    for name in ["rp1", *replaced("\n".join(children))]:
        tree = without(tree, name) or tree
    if tree.count(PLACE) != 1:
        raise ValueError("the device tree does not look as expected")
    # The comment of an rp1 that is taken out goes too
    before, after = re.sub(r"^[ \t]*// RP1, for \w+\.kext.*\n", "", tree, flags=re.M).split(PLACE)
    return before.rstrip("\n") + "\n\n" + rp1(*children, low_memory=low_memory) + "\n" + PLACE + after


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("tree")
    ap.add_argument("out")
    ap.add_argument("devices", nargs="+", choices=DEVICES)
    ap.add_argument("--mac")
    ap.add_argument("--low-memory", action="store_true", help="only for a Pi that was found right, see above")
    opt = ap.parse_args()
    try:
        new = moved(open(opt.tree).read(), dict.fromkeys(opt.devices), opt.mac, opt.low_memory)
    except ValueError as e:
        sys.exit(str(e))
    with open(opt.out, "w") as f:
        f.write(new)
