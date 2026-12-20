#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# ipad-ifctrl-margin.sh - read-timing margin of apple_ppn.read_if_ctrl, cool and hot.
# READ-ONLY on the NAND. Runs on the iPad:
#   setsid sh /tmp/fsbench/ipad-ifctrl-margin.sh </dev/null >/dev/null 2>&1 &
# Golden: apple-nand-raw (cowftl's part) read twice at the stock timing, SHA-256 per
# MiB; both reads must agree. cowftl stays loaded but must be unmounted and idle (an
# rmmod would commit its delta, a NAND write): its program/erase counters are checked
# before every chunk, and any change aborts. Then each value in VALS reads the chunks
# holding data (not all-0xff) and is compared with the golden; after each value the
# timing goes back to stock at once; at the end, to the boot's value.
# VALS walks the rs=0,rh=2 eye outward from 0x20210 (dc=2): dc 3, 4, then dc 1, the
# edge closest to it. Round "cool" runs at idle; round "hot" after HEAT_MIN minutes of
# CPU load, with the load still running.
# A value applies to every NAND read while it is set, the root's too: the root has
# chk_data_crc, UBI headers have CRCs, and each value is set only for one pass.
# Results: /tmp/fsbench/margin.log; /tmp/fsbench/margin.done at the end.
set -u
B=/tmp/fsbench; LOG=$B/margin.log
P=/sys/module/apple_ppn/parameters; F=/sys/module/apple_ftl/parameters
VALS=${VALS:-"0x20210 0x30210 0x40210 0x10210"}
HEAT_MIN=${HEAT_MIN:-15}
( set -C; : > "$LOG" ) 2>/dev/null || { echo "REFUSED: $LOG exists" >&2; exit 2; }
exec >> "$LOG" 2>&1
die() { echo "ABORT: $*"; exit 1; }
RC0=$(cat $F/mtd_rcache_slots)
R0=$(cat $P/read_if_ctrl)	# the boot's value (cmdline): restored at the end
LOADPIDS=
cleanup() {
    echo "$R0" > $P/read_if_ctrl
    echo "$RC0" > $F/mtd_rcache_slots
    for p in $LOADPIDS; do kill "$p" 2>/dev/null; done
    c1=$(ftlio)
    if [ "$c1" = "${C0:-}" ]; then echo "cowftl idle: $c1"; else echo "COWFTL WROTE: start [${C0:-}] end [$c1]"; fi
    echo "end $(date +%T) $(env_now)"
    touch $B/margin.done
}
env_now() {
    t=$(cat /sys/class/thermal/thermal_zone0/temp 2>/dev/null)
    echo "zone0=${t:-?} battery_temp=$(cat /sys/class/power_supply/battery/temp) battery_mV=$(( $(cat /sys/class/power_supply/battery/voltage_now) / 1000 )) dma_fallbacks=$(cat $P/dma_fallbacks) dma_verify_unstable=$(cat $P/dma_verify_unstable) errs=$(errs)"
}
ftlio() { grep -E '^(prog|erases)' /sys/kernel/debug/cowftl/stats 2>/dev/null | tr '\n' ' '; }
errs() { dmesg | grep -ciE 'ubifs error|ubi0 error|ubi0 warning|apple[-_]ppn.*(error|timeout|mismatch|disagree|fail|disabling)|apple[-_]mtd.*(error|fail)|uncorrect' ; }
MTD=/dev/$(awk -F: '/"apple-nand-raw"/ {print $1}' /proc/mtd)
[ "$MTD" != /dev/ ] || die "no apple-nand-raw"
grep -q '^/dev/cowftl' /proc/mounts && die "cowftl is mounted"
C0=$(ftlio)
echo 0 > $P/read_if_ctrl			# golden at stock timing
NMIB=$(( $(cat /sys/class/mtd/${MTD#/dev/}/size) / 1048576 ))
trap cleanup EXIT
echo "start $(date +%T) $MTD ${NMIB} MiB; boot read_if_ctrl $R0; vals $VALS; heat ${HEAT_MIN} min; $(env_now)"
echo 0 > $F/mtd_rcache_slots			# every pass reads the NAND, not the cache
ffsum=$(head -c 1048576 /dev/zero | tr '\0' '\377' | sha256sum | cut -c1-64)
hashes() {  # hashes OUTFILE [CHUNKLIST]: sha256 of each 1 MiB chunk
    : > "$1"
    for i in ${2:-$(seq 0 $((NMIB - 1)))}; do
        [ "$(ftlio)" = "$C0" ] || die "cowftl wrote during the run"
        echo "$i $(dd if=$MTD bs=1048576 skip=$i count=1 2>/dev/null | sha256sum | cut -c1-64)" >> "$1"
    done
}
t0=$(date +%s); hashes $B/golden1; t1=$(date +%s); hashes $B/golden2
cmp -s $B/golden1 $B/golden2 || die "the two stock reads differ: $(diff $B/golden1 $B/golden2 | head -4)"
DATA=$(awk -v ff="$ffsum" '$2 != ff {print $1}' $B/golden1)
nd=$(echo $DATA | wc -w)
echo "golden: 2 stock reads agree, $((t1 - t0)) s per read; $nd of $NMIB MiB hold data (the rest all 0xff)"
[ "$nd" -ge 16 ] || die "too little data to test"
grep -E "^($(echo $DATA | tr ' ' '|')) " $B/golden1 > $B/golden-data
sweep() {  # sweep ROUND
    for v in $VALS; do
        e0=$(errs)
        echo $((v)) > $P/read_if_ctrl
        s=$(date +%s); hashes $B/try "$DATA"; s=$(( $(date +%s) - s ))
        echo 0 > $P/read_if_ctrl
        bad=$(diff $B/golden-data $B/try | grep -c '^>')
        ne=$(( $(errs) - e0 ))
        # The driver logs as "apple-ppn" (dev name): its CDMA/PIO cross-checks fail and
        # re-read bad transfers, so a pass can hash clean yet have had bad transfers.
        verdict=PASS; [ "$ne" = 0 ] || verdict=FLAGGED; [ "$bad" = 0 ] || verdict=FAIL
        echo "$1 $v $verdict: $bad of $nd MiB differ, ${s} s, new kernel error lines $ne; $(env_now)"
    done
}
sweep cool
echo "heating: CPU load for ${HEAT_MIN} min"
for c in 1 2; do (while :; do :; done) & LOADPIDS="$LOADPIDS $!"; done
for m in $(seq 1 "$HEAT_MIN"); do sleep 60; [ $((m % 5)) = 0 ] && echo "  +${m} min $(env_now)"; done
sweep hot