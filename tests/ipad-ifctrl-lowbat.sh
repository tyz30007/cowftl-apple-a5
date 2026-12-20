#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# ipad-ifctrl-lowbat.sh - read-timing margin of apple_ppn.read_if_ctrl as the battery runs down.
# Runs ON the iPad, detached:
#   setsid sh /tmp/fsbench/ipad-ifctrl-lowbat.sh </dev/null >/dev/null 2>&1 &
# 1. Golden (stock timing, on USB): apple-nand-raw read twice, SHA-256 per MiB; both reads must
#    agree (as ipad-ifctrl-margin.sh). cowftl stays loaded, unmounted and idle: its program/erase
#    counters are checked before every chunk, and any change ends the run.
# 2. Waits up to WAIT_MIN minutes for USB power to go (the owner unplugs the iPad), then loads
#    both CPUs (CPU1 kept online: screen-blank standby takes it offline) and logs the battery
#    every TICK s. Between sweeps the NAND runs at the boot's read_if_ctrl (0x20210 on 51fi), so
#    the driver's cross-check counters cover the whole drain.
# 3. A sweep of VALS (each read of the data chunks compared with the golden; FLAGGED if the
#    driver logged cross-check events, FAIL if data differ) at every STEP % of capacity, and a
#    final one at FINAL % or below FINAL_MV.
# 4. End: load off; timing, rcache and the s2idle flag restored; log, golden and PPN events
#    copied to KEEP on the root. Then, only if still on battery after the drain started: rmmod
#    cowftl, sync and power off cleanly, so Linux is never up when the battery runs flat.
#    Back on USB for BACK_TICKS ticks during the drain = the owner brought it back: stop early,
#    stay up. Killed (TERM/INT/HUP) = same end.
# NAND: reads only, apart from the root's own logs, the KEEP copy and cowftl's rmmod commit.
# Dry run (no real battery, no power-off): BATDIR=<dir with capacity voltage_now current_now
# temp> USBFILE=<file holding 1/0> POWEROFF=true TICK=5 KEEP=/root/ifctrl-lowbat-dry.
set -u
B=/tmp/fsbench; LOG=${LOG:-$B/lowbat.log}; KEEP=${KEEP:-/root/ifctrl-lowbat}
P=/sys/module/apple_ppn/parameters; F=/sys/module/apple_ftl/parameters
BAT=${BATDIR:-/sys/class/power_supply/battery}
USBF=${USBFILE:-/sys/class/power_supply/apple-pmu-usb/online}
VALS=${VALS:-"0x20210 0x30210 0x10210"}
STEP=${STEP:-10}; FINAL=${FINAL:-10}; FINAL_MV=${FINAL_MV:-3600}
ABORT=${ABORT:-5}; ABORT_MV=${ABORT_MV:-3450}
WAIT_MIN=${WAIT_MIN:-60}; TICK=${TICK:-60}; BACK_TICKS=${BACK_TICKS:-3}
POWEROFF=${POWEROFF:-poweroff}
FLAG=/etc/cascadia/no-auto-s2idle
( set -C; : > "$LOG" ) 2>/dev/null || { echo "REFUSED: $LOG exists" >&2; exit 2; }
exec >> "$LOG" 2>&1
die() { echo "ABORT: $*"; exit 1; }
R0=$(cat $P/read_if_ctrl); RC0=$(cat $F/mtd_rcache_slots)
LOADPIDS=; FLAG_MADE=0; DRAIN=0; C0=
ftlio() { grep -E '^(prog|erases)' /sys/kernel/debug/cowftl/stats 2>/dev/null | tr '\n' ' '; }
# the driver logs as "apple-ppn" (device name), not "apple_ppn"
errs() { dmesg | grep -ciE 'ubifs error|ubi0 error|ubi0 warning|apple[-_]ppn.*(error|timeout|mismatch|disagree|fail|disabling)|apple[-_]mtd.*(error|fail)|uncorrect' ; }
usb_on() { [ "$(cat "$USBF" 2>/dev/null)" = 1 ]; }
cnt() { echo "$(cat $P/dma_verify_unstable) $(cat $P/dma_fallbacks)"; }
env_now() {
    echo "bat=$(cat $BAT/capacity)% $(( $(cat $BAT/voltage_now) / 1000 ))mV $(( $(cat $BAT/current_now) / 1000 ))mA temp=$(cat $BAT/temp) usb=$(cat "$USBF" 2>/dev/null) cpus=$(cat /sys/devices/system/cpu/online) bl_power=$(cat /sys/class/backlight/*/bl_power 2>/dev/null | head -1) if_ctrl=$(cat $P/read_if_ctrl) dma_verified=$(cat $P/dma_verified) dma_fallbacks=$(cat $P/dma_fallbacks) dma_verify_unstable=$(cat $P/dma_verify_unstable) errs=$(errs)"
}
keep() {
    mkdir -p "$KEEP" && cp "$LOG" "$KEEP/" 2>/dev/null
    dmesg | grep -E 'apple-ppn.*(mismatch|disagree|disabling|fail)' > "$KEEP/ppn-events-$(date +%H%M%S).txt"
    sync
}
cleanup() {
    for p in $LOADPIDS; do kill "$p" 2>/dev/null; done
    echo "$R0" > $P/read_if_ctrl
    echo "$RC0" > $F/mtd_rcache_slots
    [ "$FLAG_MADE" = 1 ] && rm -f "$FLAG"
    c1=$(ftlio)
    if [ "$c1" = "$C0" ]; then echo "cowftl idle: $c1"; else echo "COWFTL WROTE: start [$C0] end [$c1]"; fi
    echo "end $(date +%T) $(env_now)"
    mkdir -p "$KEEP"; cp $B/golden1 $B/golden-data "$KEEP/" 2>/dev/null; dmesg > "$KEEP/dmesg-end.txt"
    if [ "$DRAIN" = 1 ] && ! usb_on; then
        echo "on battery: rmmod cowftl, sync, $POWEROFF"
        rmmod cowftl 2>&1 || echo "rmmod cowftl failed (powering off anyway)"
        keep
        $POWEROFF
    else
        keep
    fi
    touch $B/lowbat.done
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
MTD=/dev/$(awk -F: '/"apple-nand-raw"/ {print $1}' /proc/mtd)
[ "$MTD" != /dev/ ] || die "no apple-nand-raw"
grep -q '^/dev/cowftl' /proc/mounts && die "cowftl is mounted"
C0=$(ftlio)
NMIB=$(( $(cat /sys/class/mtd/${MTD#/dev/}/size) / 1048576 ))
echo "start $(date +%T) $MTD ${NMIB} MiB; boot read_if_ctrl $R0; vals $VALS; step $STEP final $FINAL%/${FINAL_MV}mV abort $ABORT%/${ABORT_MV}mV tick ${TICK}s"
echo "  $(grep -E '^memdelta' /sys/kernel/debug/cowftl/stats 2>/dev/null)"
echo "  $(env_now)"
[ -e "$FLAG" ] || { touch "$FLAG" && FLAG_MADE=1; }
echo "s2idle flag $FLAG: $( [ "$FLAG_MADE" = 1 ] && echo created || echo 'already there (left as is)')"
ffsum=$(head -c 1048576 /dev/zero | tr '\0' '\377' | sha256sum | cut -c1-64)
hashes() {  # hashes OUTFILE [CHUNKLIST]: sha256 of each 1 MiB chunk
    : > "$1"
    for i in ${2:-$(seq 0 $((NMIB - 1)))}; do
        [ "$(ftlio)" = "$C0" ] || die "cowftl wrote during the run"
        echo "$i $(dd if=$MTD bs=1048576 skip=$i count=1 2>/dev/null | sha256sum | cut -c1-64)" >> "$1"
    done
}
echo 0 > $F/mtd_rcache_slots; echo 0 > $P/read_if_ctrl
t0=$(date +%s); hashes $B/golden1; t1=$(date +%s); hashes $B/golden2
echo "$R0" > $P/read_if_ctrl; echo "$RC0" > $F/mtd_rcache_slots
cmp -s $B/golden1 $B/golden2 || die "the two stock reads differ: $(diff $B/golden1 $B/golden2 | head -4)"
DATA=$(awk -v ff="$ffsum" '$2 != ff {print $1}' $B/golden1)
nd=$(echo $DATA | wc -w)
[ "$nd" -ge 16 ] || die "too little data to test ($nd MiB)"
grep -E "^($(echo $DATA | tr ' ' '|')) " $B/golden1 > $B/golden-data
echo "golden: 2 stock reads agree, $((t1 - t0)) s per read; $nd of $NMIB MiB hold data"
sweep() {  # sweep TAG
    echo 0 > $F/mtd_rcache_slots
    for v in $VALS; do
        e0=$(errs); k0=$(cnt)
        echo $((v)) > $P/read_if_ctrl
        s=$(date +%s); hashes $B/try "$DATA"; s=$(( $(date +%s) - s ))
        echo "$R0" > $P/read_if_ctrl
        bad=$(diff $B/golden-data $B/try | grep -c '^>')
        ne=$(( $(errs) - e0 )); k1=$(cnt)
        verdict=PASS; [ "$ne" = 0 ] && [ "$k1" = "$k0" ] || verdict=FLAGGED; [ "$bad" = 0 ] || verdict=FAIL
        echo "$1 $v $verdict: $bad of $nd MiB differ, ${s} s, new kernel error lines $ne, unstable/fallbacks $k0 -> $k1; $(env_now)"
    done
    echo "$RC0" > $F/mtd_rcache_slots
    keep
}
echo "READY $(date +%T): waiting up to $WAIT_MIN min for USB power to go (unplug the iPad)"
w=0
while usb_on; do
    sleep 10; w=$((w + 10))
    [ "$w" -ge $((WAIT_MIN * 60)) ] && die "still on USB after $WAIT_MIN min"
done
DRAIN=1
echo "unplugged $(date +%T): $(env_now)"
for c in 1 2; do (while :; do :; done) & LOADPIDS="$LOADPIDS $!"; done
cap=$(cat $BAT/capacity)
next=$(( (cap - 1) / STEP * STEP ))
back=0
while :; do
    sleep "$TICK"
    C1=/sys/devices/system/cpu/cpu1/online
    [ "$(cat $C1 2>/dev/null)" = 0 ] && echo 1 > $C1 2>/dev/null
    echo "$(date +%T) $(env_now)"
    if usb_on; then
        back=$((back + 1))
        [ "$back" -ge "$BACK_TICKS" ] && { echo "back on USB for $back ticks: stopping early"; exit 0; }
        continue
    fi
    back=0
    cap=$(cat $BAT/capacity); mv=$(( $(cat $BAT/voltage_now) / 1000 ))
    if [ "$cap" -le "$ABORT" ] || [ "$mv" -lt "$ABORT_MV" ]; then
        echo "battery $cap% ${mv}mV at or below the abort level: no more sweeps"; exit 0
    fi
    if [ "$cap" -le "$FINAL" ] || [ "$mv" -lt "$FINAL_MV" ]; then
        sweep "final-${cap}%-${mv}mV"; exit 0
    fi
    if [ "$cap" -le "$next" ]; then
        sweep "bat-${cap}%-${mv}mV"
        next=$(( (cap - 1) / STEP * STEP ))
    fi
done
