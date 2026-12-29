#!/usr/bin/env python3
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
"""planted-bugs.py: do the fan's unit tests find mistakes in the code for an app's curve and for quiet? Plants one bug after the other in a copy of FanControl.hpp, FanCurve.hpp or Fan.hpp and runs the tests: each has to be found, and the code
as it is has to pass. Needs no Pi and no QEMU."""
import concurrent.futures, pathlib, shutil, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
BUGS = [
    ("a fan that stands still is gone", "rpm == 0 && _presence == Presence::unknown", "rpm == 0"),
    ("a dead link is a fan", "if (rpm > 0 && rpm <= kFastest) {", "if (rpm > 0) {"),
    ("the fastest is none", "rpm > 0 && rpm <= kFastest", "rpm > 0 && rpm < kFastest"),
    ("a dead link is no fan", "} else if (rpm == 0 && _presence", "} else if (_presence"),
    ("a fan that starts late is not seen", "if (rpm > 0 && rpm <= kFastest) {", "if (rpm > 0 && rpm <= kFastest && _presence != Presence::no) {"),
    ("without a temperature nothing is said of the fan", "        if (rpm > 0 && rpm <= kFastest) {", "        if (temperature == kNoTemperature) {\n        } else if (rpm > 0 && rpm <= kFastest) {"),
    ("another order of the faults", "{ none, noTemperature, badTemperature, noRotation, badRotation }", "{ none, badTemperature, noTemperature, noRotation, badRotation }"),
    ("the app's speed counts alone", "app > lowest ? app : lowest;", "app;"),
    ("the lowest counts alone", "app > lowest ? app : lowest;", "lowest;"),
    ("the lower speed counts", "app > lowest ? app : lowest;", "app < lowest ? app : lowest;"),
    ("the fan is never slower than our own", "app > lowest ? app : lowest;", "app > own ? app : own;"),
    ("our own curve is the lowest too", "!hasCurve() ? own :", "!hasCurve() ? lowest :"),
    ("the lowest curve's step stands still without an app", "const uint32_t lowest = follow(kLowest, kLowestCount, _lowestStep, temperature);", "const uint32_t lowest = hasCurve() ? follow(kLowest, kLowestCount, _lowestStep, temperature) : 0;"),
    ("the lowest shares our own step", "_lowestStep, temperature)", "_step, temperature)"),
    ("only a faster speed is the app's doing", "_appAsked = loud != own;", "_appAsked = loud > own;"),
    ("our own speed is the app's doing", "_appAsked = loud != own;", "_appAsked = hasCurve();"),
    ("the lowest is full speed only at 80", "{ 75'000, kFull }", "{ 80'000, kFull }"),
    ("an app is told our own as the lowest", "write(look.lowest, FanControl::kLowest);", "write(look.lowest, FanControl::kSteps);"),
    ("our own step stands still beside an app's curve", "const uint32_t own = follow(kSteps, kStepCount, _step, temperature);", "const uint32_t own = hasCurve() ? kSteps[_step].speed : follow(kSteps, kStepCount, _step, temperature);"),
    ("the two share a step", "follow(_app.steps, _app.count, _appStep, temperature)", "follow(_app.steps, _app.count, _step, temperature)"),
    ("no upper limit for a speed", " || step.speed > kFull)", ")"),
    ("the limit is one too high", "step.speed > kFull)", "step.speed > kFull + 1)"),
    ("no lower limit for a speed", "step.speed < kSteps[0].speed || ", ""),
    ("a count of 0 is valid", "curve.count == 0 || curve.count > kMostSteps", "curve.count > kMostSteps"),
    ("a count of 9 is valid", "curve.count > kMostSteps", "curve.count > kMostSteps + 1"),
    ("the first step may be anywhere", " || curve.steps[0].from != 0)", ")"),
    ("places without a step are not looked at", "if (step.from != 0 || step.speed != 0) {", "if (false) {"),
    ("the temperature there is not looked at", "step.from != 0 || step.speed != 0", "step.speed != 0"),
    ("the speed there is not looked at", "step.from != 0 || step.speed != 0", "step.from != 0"),
    ("no last temperature", "step.from > kLatest || ", ""),
    ("as near as the hysteresis is allowed", ".from <= kHysteresis", ".from < kHysteresis"),
    ("the order of the temperatures is not looked at", "step.from <= curve.steps[i - 1].from || ", ""),
    ("slower when it is warmer is allowed", "\n                                 || step.speed < curve.steps[i - 1].speed", ""),
    ("the same speed twice is not allowed", "step.speed < curve.steps[i - 1].speed", "step.speed <= curve.steps[i - 1].speed"),
    ("a bad curve leaves the old one", "            _app.count = 0;\n            return curve == nullptr;", "            return curve == nullptr;"),
    ("a bad curve is reported as good", "return curve == nullptr;", "return true;"),
    ("the same curve begins anew", "if (!isSame(*curve)) {", "if (true) {"),
    ("another curve goes on where the old one was", "            _appStep = 0;\n", ""),
    ("another speed is not noticed", " && curve.steps[i].speed == _app.steps[i].speed", ""),
    ("another temperature is not noticed", "curve.steps[i].from == _app.steps[i].from && ", ""),
    ("another count is not noticed", "bool same = curve.count == _app.count;", "bool same = _app.count > 0;"),
    ("a curve with which the fan stalls stays", "                    _app.count = 0;                     // or it", "                    // or it"),
    ("nobody is told of it", "                    _stalled = true;\n", ""),
    ("every fault ends the curve", "_fault == Fault::noRotation && obeyed", "obeyed"),
    ("a stall at our own speed ends the curve", "} else if (_appAsked) {", "} else if (hasCurve()) {"),
    ("a stall at the full speed after a fault ends the curve", "            _appAsked = false;\n", ""),
    ("told for ever", "        _stalled = false;\n        if", "        if"),
    ("setting a curve ends the full speed after a fault", "        _stalled = false;\n        if", "        _stalled = false;\n        _recovery = 0;\n        if"),
    ("the hysteresis is gone", "temperature < steps[step].from - kHysteresis", "temperature < steps[step].from"),
    ("a step begins too late", "temperature >= steps[step + 1].from", "temperature > steps[step + 1].from"),
    # Quiet
    ("a wish changes nothing", "_quiet ? lowest : loud;", "loud;"),
    ("quiet for ever", "_quiet ? lowest : loud;", "lowest;"),
    ("quiet is our own curve", "_quiet ? lowest : loud;", "_quiet ? own : loud;"),
    ("quiet stops at the least speed", "_quiet ? lowest : loud;", "_quiet ? kLowest[0].speed : loud;"),
    ("an app's faster curve stays loud", "_quiet ? lowest : loud;", "_quiet && !hasCurve() ? lowest : loud;"),
    ("a stall never ends the wishes", "                    _quietEnded = true; ", "                    (void)0; "),
    ("every stall ends the wishes", "if (_quietLately > 0) {", "if (quiet) {"),
    ("every fault ends the wishes", "            _quiet = quiet && !_quietEnded;\n            _appAsked", "            _quietEnded = _quietEnded || _quietLately > 0;\n            _quiet = quiet && !_quietEnded;\n            _appAsked"),
    ("a stall at the full speed after a fault ends the wishes", "            _quietLately = 0;\n", ""),
    ("a standstill is blamed for one update only", "speed != loud ? kCoasting :", "speed != loud ? 1 :"),
    ("it is blamed one update too long", "kCoasting = 5;", "kCoasting = 6;"),
    ("it is blamed for ever", "_quietLately > 0 ? _quietLately - 1 : 0;", "_quietLately;"),
    ("the app is blamed for the wish", "                if (_quietLately > 0) {\n                    _quietEnded = true;                 // and not the app's curve, which had no part in it\n                } else if (_appAsked) {", "                _quietEnded = _quietEnded || _quietLately > 0;\n                if (_appAsked) {"),
    ("another speed than the one asked for is blamed", "_fault == Fault::noRotation && obeyed", "_fault == Fault::noRotation"),
    ("nobody says that the fan was at full speed", "state.before != FanControl::kFull && !state.restarted", "!state.restarted"),
    ("nobody says that the settings were wrong", "state.before != FanControl::kFull && !state.restarted", "state.before != FanControl::kFull"),
    ("a wish that has ended still counts", "        _quiet = quiet && !_quietEnded;\n        if", "        _quiet = quiet;\n        if"),
    ("it still says quiet after the stall", "            _quiet = quiet && !_quietEnded;\n            _appAsked", "            _quiet = quiet;\n            _appAsked"),
    ("with a fault it does not say quiet", "            _quiet = quiet && !_quietEnded;\n            _appAsked", "            _quiet = false;\n            _appAsked"),
    ("a wish holds twice as long", "kUpdates = 60;", "kUpdates = 120;"),
    ("one update too few", "        _left--;\n        return true;", "        return --_left > 0;"),
    ("a wish does not end", "        _left--;\n        return true;", "        return true;"),
    ("a second wish does not count", "            _left = asked == kQuiet ? kUpdates : 0;", "            _left = asked == kNoLonger ? 0 : _left > 0 ? _left : kUpdates;"),
    ("a wish adds to the last", "            _left = asked == kQuiet ? kUpdates : 0;", "            _left = asked == kQuiet ? _left + kUpdates : 0;"),
    ("it cannot be taken back", "            _left = asked == kQuiet ? kUpdates : 0;", "            _left = asked == kQuiet ? kUpdates : _left;"),
    ("one wish is seen again and again", "__atomic_exchange_n(&_asked, kNothing, __ATOMIC_RELAXED)", "__atomic_load_n(&_asked, __ATOMIC_RELAXED)"),
    ("the wish does not reach the control", "state.rpm, _wish.update(), ", "state.rpm, false, "),
    # Whose curve: FanCurve.hpp
    ("a closed connection still sets", "if (!client.open) {", "if (false) {"),
    ("a bad curve leaves the caller's old one", "            reset(client);\n            return Result::bad;", "            return Result::bad;"),
    ("a bad curve ends anybody's", "            reset(client);\n            return Result::bad;", "            drop();\n            return Result::bad;"),
    ("anybody ends the curve", "if (_owner == &client) {\n            drop();", "if (_owner != nullptr) {\n            drop();"),
    ("a close leaves the curve", "        reset(client);\n        client.open = false;", "        client.open = false;"),
    ("a close leaves the connection open", "        client.open = false;\n", ""),
    ("a close leaves the place taken", "place = place == &client ? nullptr : place;", "(void)place;"),
    ("the first one counts, not the last", "        _owner = &client;", "        _owner = _owner != nullptr ? _owner : &client;"),
    ("a new curve is not told to the timer", "        _stalled = false;\n        _number++;", "        _stalled = false;"),
    ("the end of a curve is not told to the timer", "        _owner = nullptr;\n        _number++;", "        _owner = nullptr;"),
    ("the stall outlasts the next curve", "        _stalled = false;\n        _number++;", "        _number++;"),
    ("a stall ends a curve that was not tried", "_owner != nullptr && number == _number", "_owner != nullptr"),
    ("a stall without a curve is told", "_owner != nullptr && number == _number", "number == _number"),
    ("a stall is not told", "            drop();\n            _stalled = true;", "            drop();"),
    ("`reserved` is not looked at", "curve.reserved == 0 && ", ""),
    ("one connection too many", "all < kMost ", "all <= kMost "),
    ("no limit for one task", " && own < kMostOfOne", ""),
    ("one too many for one task", "own < kMostOfOne", "own <= kMostOfOne"),
    ("the curve of another is shown as mine", "_owner == &client ? kFanMine", "_owner != nullptr ? kFanMine"),
    ("an old curve is shown", "        if (_owner != nullptr) {\n            look.set = _set;\n        }", "        look.set = _set;"),
    ("no lower limit is shown", "        write(look.lowest, FanControl::kLowest);\n", ""),
    ("the rest of the answer is not cleared", "        look = {};\n", ""),
]


def plant(number: int) -> tuple[int, bool, str]:
    developer = pathlib.Path(subprocess.run(["xcode-select", "-p"], capture_output=True, text=True, check=True).stdout.strip())
    platform = developer / "Platforms/MacOSX.platform/Developer"
    with tempfile.TemporaryDirectory() as name:
        folder = pathlib.Path(name)
        shutil.copytree(ROOT / "RP1Fan", folder / "RP1Fan")
        shutil.copytree(ROOT / "Tests/Fan", folder / "Tests/Fan")
        if number >= 0:
            _, old, new = BUGS[number]
            path = next((path for path in (folder / "RP1Fan" / file for file in ("FanControl.hpp", "FanCurve.hpp", "Fan.hpp")) if old in path.read_text()), folder / "RP1Fan/FanControl.hpp")
            text = path.read_text()
            if text.count(old) != 1:
                return number, False, f"cannot be planted: {text.count(old)} places"
            path.write_text(text.replace(old, new))
        contents = folder / "T.xctest/Contents"
        (contents / "MacOS").mkdir(parents=True)
        (contents / "Info.plist").write_text('<plist version="1.0"><dict><key>CFBundleExecutable</key><string>T</string><key>CFBundleIdentifier</key><string>t.fan</string></dict></plist>')
        built = subprocess.run(["clang++", "-std=gnu++23", "-O1", "-fobjc-arc", "-fsanitize=undefined,address", "-fno-sanitize-recover=undefined", "-Wno-sign-compare", "-bundle", "-F", platform / "Library/Frameworks",
                                "-L", platform / "usr/lib", "-framework", "XCTest", "-framework", "Foundation", f"-Wl,-rpath,{platform}/Library/Frameworks", f"-Wl,-rpath,{platform}/usr/lib",
                                "-o", contents / "MacOS/T", folder / "Tests/Fan/FanTests.mm"], capture_output=True, text=True)
        if built.returncode:
            return number, False, "does not build: " + built.stderr[:400]
        library = subprocess.run(["clang", "-print-file-name=libclang_rt.asan_osx_dynamic.dylib"], capture_output=True, text=True, check=True).stdout.strip()
        try:
            result = subprocess.run([developer / "usr/bin/xctest", folder / "T.xctest"], capture_output=True, text=True, errors="replace", timeout=120, env={"DYLD_INSERT_LIBRARIES": library})
        except subprocess.TimeoutExpired:
            return number, False, "never ends"
        output = result.stdout + result.stderr
        failed = sorted({line.split("]")[0].split(" ")[-1] for line in output.splitlines() if ": error: -[" in line})
        return number, result.returncode == 0 and "Executed" in output, ", ".join(failed) or f"exit {result.returncode}"


def main() -> int:
    _, passed, what = plant(-1)
    print(f"as it is: {'passes' if passed else 'FAILS: ' + what}", flush=True)
    bad = int(not passed)
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for number, passed, what in pool.map(plant, range(len(BUGS))):
            fault = passed or "cannot be planted" in what or "does not build" in what
            bad += fault
            print(f"{'NOT FOUND' if passed else 'FAULT' if fault else 'found'}: {BUGS[number][0]}{'' if passed else ' (' + what + ')'}", flush=True)
    print(f"{len(BUGS)} bugs planted, {bad} faults")
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
