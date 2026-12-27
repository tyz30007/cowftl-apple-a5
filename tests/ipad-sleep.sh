#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# ipad-sleep.sh start | wait [SECONDS] | check | rehearse - real sleep (s2idle) with the root on cowftl, while files are being written.  The iPad only sleeps off the cable:
#   start   a writer on the iPad: a file every second, synced and renamed, its hash noted in RAM; ends by itself after two hours (800 MB at most)
#   wait    until the iPad has gone from this PC and is back, then check
#   check   ends the writer: did it sleep, is it the same boot, is every file as noted, Wi-Fi with an address again, no complaints?  Deletes the files if so
#   rehearse  all of it on the cable, with the kernel's own rehearsal of a sleep: everything stopped and started again, 5 s in between (pm_test=devices)
# In between, by hand: unplug, Power once (dark), a few minutes, Power again, use it, plug it in.
set -euo pipefail
KNOWN=$HOME/.local/state/ipad-transition/known_hosts; [ -s "$KNOWN" ] || KNOWN=$HOME/.ssh/known_hosts
S=(ssh -o BatchMode=yes -o ConnectTimeout=8 -o "UserKnownHostsFile=$KNOWN" "${IPAD:-root@10.55.0.2}")
start() {
    "${S[@]}" 'cat > /tmp/sleepw.sh' <<'E'
D=/root/.sleeptest; mkdir -p $D; i=0
while [ $i -lt 7200 ] && [ ! -e /tmp/sleepw.stop ]; do
    f=$((i % 200)); head -c $((20000 + i * 7919 % 180000)) /dev/urandom > /tmp/sleepw.new; h=$(sha256sum < /tmp/sleepw.new)
    cp /tmp/sleepw.new $D/$f.new && sync $D/$f.new && mv $D/$f.new $D/$f && sync $D || echo "ERR $f"
    echo "$f ${h%% *} $(cut -d. -f1 /proc/uptime)"; i=$((i + 1)); sleep 1
done
E
    "${S[@]}" 'grep -q "^/dev/cowftl0 / " /proc/mounts && [ ! -e /root/.sleeptest ] && sh -n /tmp/sleepw.sh && rm -f /tmp/sleepw.stop && dmesg > /tmp/sleepw.dmesg &&
        cat /proc/sys/kernel/random/boot_id > /tmp/sleepw.boot && { ip -4 addr show dev wlan0 | grep -c inet > /tmp/sleepw.wifi; true; } && { setsid sh /tmp/sleepw.sh > /tmp/sleepw.log 2>&1 < /dev/null & } && sleep 4 && echo "writing: $(grep -c . /tmp/sleepw.log) files"'
}
check() {
    "${S[@]}" "GAP=${1:-20} sh -s" <<'E'
P=0 F=0; D=/root/.sleeptest; C=/sys/kernel/debug/cowftl
ck() { n=$1; shift; if "$@"; then echo "PASS $n"; P=$((P + 1)); else echo "FAIL $n"; F=$((F + 1)); fi; }
touch /tmp/sleepw.stop; sleep 4
dmesg | awk 'NR == FNR { o[$0]; next } !($0 in o)' /tmp/sleepw.dmesg - > /tmp/sleepw.new-dmesg
in=$(grep -c 'PM: suspend entry' /tmp/sleepw.new-dmesg) out=$(grep -c 'PM: suspend exit' /tmp/sleepw.new-dmesg)
ck "same boot, it never went off" cmp -s /tmp/sleepw.boot /proc/sys/kernel/random/boot_id
ck "it slept: $in times into s2idle, $out out" [ $((in > 0 && in == out)) = 1 ]
gap=$(awk 'NF == 3 { if (p && $3 - p > g) g = $3 - p; p = $3 } END { print g + 0 }' /tmp/sleepw.log)
ck "with the writer at work: $(grep -c . /tmp/sleepw.log) files, longest pause between two $gap s, $(grep -c ^ERR /tmp/sleepw.log) errors" [ $((gap > GAP)) = 1 ]
n=0; while [ $n -lt 40 ] && ! ip -4 addr show dev wlan0 2>/dev/null | grep -q inet; do sleep 1; n=$((n + 1)); done
[ "$(cat /tmp/sleepw.wifi)" = 0 ] || ck "Wi-Fi has an address again (after $n s more); one wpa_supplicant ($(pidof wpa_supplicant | wc -w)), one udhcpc ($(pidof udhcpc | wc -w))" \
    [ "$((n < 40)) $(pidof wpa_supplicant | wc -w) $(pidof udhcpc | wc -w)" = "1 1 1" ]
sync; echo 3 > /proc/sys/vm/drop_caches
awk 'NF == 3 { h[$1] = $2 } END { for (f in h) print h[f] "  '$D'/" f }' /tmp/sleepw.log > /tmp/sleepw.sum
bad=$(sha256sum -c /tmp/sleepw.sum 2>/dev/null | grep -vc ': OK$')
ck "$(grep -c . /tmp/sleepw.sum) files read back from the flash, $bad wrong" [ "$bad" = 0 ]
ck "cowftl: $(tr '\n' ' ' < $C/check)" grep -q 'tree ok (0).*counts ok (0)' $C/check
ck "ext4: $(cat /sys/fs/ext4/cowftl0/errors_count) errors" [ "$(cat /sys/fs/ext4/cowftl0/errors_count)" = 0 ]
b=$(grep -cE 'BUG:|WARNING:|Oops|blocked for more|I/O error|EXT4-fs (error|warning)|apple-ppn .*([Ff]ail|timeout|[Ee]rror)|cowftl.*([Ff]ail|[Ee]rror)' /tmp/sleepw.new-dmesg)	# not -i: "suspend debug:"
ck "kernel log: $(grep -c . /tmp/sleepw.new-dmesg) new lines, $b of them bad" [ "$b" = 0 ]
grep -E 'PM: |s2idle|Freezing|OOM killer' /tmp/sleepw.new-dmesg | tail -n 8 | sed 's/^/INFO   /'
ck "awake again: $(for x in labwc waybar p105-keys; do echo "$x $(pidof $x)"; done | tr '\n' ' ')" [ -n "$(pidof labwc)" -a -n "$(pidof waybar)" ]
[ $F != 0 ] || rm -rf $D /tmp/sleepw.*; sync
echo "INFO battery $(cat /sys/class/power_supply/battery/capacity) %, uptime $(cut -d. -f1 /proc/uptime) s"; echo "SUMMARY pass=$P fail=$F"; [ $F = 0 ]
E
}
wait_back() {
    local end=$((SECONDS + ${1:-14400})) up='ping -c 1 -W 1 10.55.0.2'
    while $up > /dev/null 2>&1; do [ $SECONDS -lt $end ] || { echo "it never went away"; exit 1; }; sleep 1; done; echo "$(date +%T) off the cable"
    until "${S[@]}" true 2> /dev/null; do [ $SECONDS -lt $end ] || { echo "it didn't come back"; exit 1; }; sleep 3; done; echo "$(date +%T) back"
    check
}
rehearse() {
    start; sleep 5
    "${S[@]}" 'setsid sh -c "sleep 1; /usr/bin/p105-standby suspend-test" > /dev/null 2>&1 < /dev/null &'
    sleep 15; until "${S[@]}" true 2> /dev/null; do sleep 2; done
    check 4
}
case "${1:-}" in start) start ;; check) check ;; wait) wait_back "${2:-}" ;; rehearse) rehearse ;; *) sed -n '3,9s/^# \?//p' "$0"; exit 1 ;; esac
