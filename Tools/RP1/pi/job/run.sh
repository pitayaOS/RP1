#!/bin/sh
# Copyright 2026 Alex Garcia
# SPDX-License-Identifier: Apache-2.0
# run.sh: RP1's drivers on RP1's nubs, in macOS on the Pi. config has PEER and PORT (a web server
# that gives /data and its MD5 at /md5, and takes PUT /upload and answers "<MD5> whole"; empty: no network), REQUESTS (seconds of USB requests, before and after), BUSY (the same
# while all cores are busy), REPLUGS (for each USB device), BURN (seconds with all cores busy), COOL (seconds to wait for the fan
# to slow down again) and NVRAM (yes: sets the variable rp1-nubs-test, which must be there after the next start).
# Each result is a line "RESULT <name> <value>", also on the console. It writes in /tmp and, with NVRAM, that one variable.
cd "$(dirname "$0")" || exit 1; . ./config
T=/tmp/rp1job; rm -rf $T; mkdir -p $T; START=$(date +%s)
say() { echo "RESULT $1 $2"; echo "RP1 job: $1 $2" > /dev/console 2>/dev/null; }
since() { echo "$(($(date +%s) - START)) s"; }
# The kernel's log runs messages into each other: parts of a line are found with -o
seen() { dmesg 2>/dev/null | grep -aoE "$1"; }
# Temperature in degrees, level, rpm, fault; nothing without the driver
fan() { ioreg -r -c RP1Fan -d1 -w0 2>/dev/null | awk -F'= ' '/"Temperature"/ { t = $2 } /"FanLevel"/ { l = $2 } /"FanRPM"/ { r = $2 }
    /"FanFault"/ { f = $2 } END { if (l != "") printf "%.1f %d %d %s\n", t / 1000, l, r, f }'; }
# "app": somebody has set a curve of their own, and the fan need not come back to 64. "own": the driver's
curve() { ioreg -r -c RP1Fan -d1 -w0 2>/dev/null | grep -q '"FanCurve" = "app"' && echo app || echo own; }
watch() {
    last=
    while [ -e $T/watching ]; do
        now=$(fan); level=$(echo "$now" | cut -d' ' -f2); echo "$now" >> $T/fan
        [ "$level" != "$last" ] && say fan "$(echo "$now" | awk '{ print $1 " degrees: level " $2 ", " $3 " rpm, fault " $4 }') after $(since)"
        last=$level; sleep 2
    done
}

# The kernel's log forgets its start: what runs where is read from the registry, and errors are collected while the job runs
ERRORS='RP1[A-Za-z]*: .*(exception|refused|cannot|failed|THE PHY)|did not generate an event|timed out after [0-9]+ms|enumeration failed'
collect() { while [ -e $T/collecting ]; do dmesg 2>/dev/null | grep -aE "$ERRORS" >> $T/errors; sleep 5; done; }
touch $T/collecting; collect & COLLECT=$!
nubs() { ioreg -r -c RP1Nub -d "$1" -w0 2>/dev/null; }
say nubs "$(nubs 1 | sed -nE 's/^\+-o ([^ @]+).*/\1/p' | sort | tr '\n' ' ')"
say drivers "$(nubs 2 | grep -oE 'class RP1(XHCI|Ethernet|SPI|Fan)' | cut -c7- | sort | uniq -c | awk '{ printf "%s x %s, ", $1, $2 }')on nubs"
seen 'RP1: (found: (window|xHCI|GEM)[^R]*|the way [^R]*|no [^R]*|[a-z0-9]+: (refused|[0-9]+ ranges)[^R]*)' | sort -u
seen 'RP1(XHCI|SPI|Ethernet|Fan): [^R]*(nub|FIFO|ready|started)[^R]*(RP1; [^R]*|RP1.s nub)?' | sort -u
say usb-idle "$(./rp1check requests "$REQUESTS" | tee $T/idle | tail -1)"; cat $T/idle

[ -n "$(fan)" ] && { touch $T/watching; watch & }
./rp1check burn "$BURN" > /dev/null & BURNS=$!
# USB while all cores are busy and the network runs
./rp1check requests "$BUSY" > $T/busy & USB=$!
IF=$(ioreg -r -c RP1Ethernet -l -w0 2>/dev/null | grep -m1 '"BSD Name"' | cut -d'"' -f4)
if [ -n "$PEER" ] && [ -n "$IF" ]; then
    say network "$IF $(ipconfig getifaddr "$IF"), $(ioreg -r -c RP1Ethernet -w0 -l | grep -m1 '"Options"' | tr -d ' |')"
    # Through RP1's port, whatever else is on the same network
    MD5=$(curl -sf --interface "$IF" -m 10 "http://$PEER:$PORT/md5")
    ( for n in 1 2 3; do
        got=$(curl -sS --interface "$IF" -m 40 -o $T/data -w '%{speed_download}' "http://$PEER:$PORT/data" 2>&1)
        say "in-$n" "$got bytes/s, md5 $([ -n "$MD5" ] && [ "$(md5 -q $T/data)" = "$MD5" ] && echo right || echo WRONG)"
        got=$(curl -sS --interface "$IF" -m 40 -T $T/data -w ' %{speed_upload} bytes/s' "http://$PEER:$PORT/upload" 2>&1 | tr '\n' ' ')
        say "out-$n" "$got md5 $(echo "$got" | grep -q "^$MD5 whole" && echo right || echo WRONG)"
      done ) & NET=$!
else
    say network none; NET=
fi
wait $USB; say usb-busy "$(tail -1 $T/busy)"; cat $T/busy
say usb-replug "$(./rp1check replug "$REPLUGS" | tee $T/replug | tail -1)"; cat $T/replug
say usb-after "$(./rp1check requests "$REQUESTS" | tee $T/after | tail -1)"; cat $T/after
[ -n "$NET" ] && wait $NET

if [ "$NVRAM" = yes ]; then
    value="set-$(date +%Y%m%d-%H%M%S)"
    nvram rp1-nubs-test="$value"; sync; sleep 20
    say nvram "wrote $value, reads $(nvram rp1-nubs-test | cut -f2); $(seen 'Event: sync. (completed with ret=[0-9a-f]+)' | tail -1); not permitted: $(seen 'RP1SPI: [^R]*(not allowed|refused)' | wc -l | tr -d ' ')"
fi

wait $BURNS; say burned "$BURN s, until $(since)"
if [ -e $T/watching ]; then
    t=0; while [ $t -lt "$COOL" ] && [ "$(curve)" = own ] && [ "$(fan | cut -d' ' -f2)" != 64 ]; do sleep 2; t=$((t + 2)); done
    sleep 3; rm $T/watching; sleep 3                    # the watcher has to see the last change too
    say fan-all "$(awk 'NF == 4 { if (n++ == 0 || $1 < a) a = $1; if ($1 > b) b = $1; l[$2] = 1; bad += $4 != "\"none\"" }
        END { s = ""; for (x in l) s = s " " x; printf "%d looks, %.1f to %.1f degrees, levels%s, %d with a fault", n, a, b, s, bad }' $T/fan), curve: $(curve)"
fi
sleep 6; rm $T/collecting; wait $COLLECT
say errors "$(sort -u $T/errors | wc -l | tr -d ' ') messages"; sort -u $T/errors | cut -c1-200 | head -20
rm -rf $T
[ -n "$PEER" ] && [ -n "$IF" ] && for i in $(seq 15); do curl -sf -m 3 -o /dev/null "http://$PEER:$PORT/md5" && break; sleep 1; done
say done "$(since)"
