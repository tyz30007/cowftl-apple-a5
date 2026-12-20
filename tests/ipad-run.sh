#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# tests/ipad-run.sh - cowftl on the iPad itself, RAM only.
#
# Runs on the iPad (busybox ash) from /tmp/cowftl (tmpfs), detached:
#   setsid sh /tmp/cowftl/ipad-run.sh </dev/null >/dev/null 2>&1 &
# The NAND under test is cowftl_simmtd (vmalloc'd RAM) with the iPad's real
# SLC geometry: 16 KiB pages, 128 pages per block. cowftl opens only the MTD
# device named "cowftl-sim"; the script stops before loading cowftl unless that
# device exists and is not mtd0 (the UBI root). Nothing here writes the NAND.
# Log: /tmp/cowftl/run.log (PASS/FAIL/INFO lines, SUMMARY at the end).
D=/tmp/cowftl
CUTS=${CUTS:-10}
NBLK=${NBLK:-48}
SIMP=/sys/module/cowftl_simmtd/parameters
DBG=/sys/kernel/debug/cowftl
MNT=$D/mnt
P=0
F=0
# cowftl-boot (ipad/) may have attached the raw part at boot: this run loads
# its own module, so it needs cowftl unloaded first.
if grep -q '^cowftl ' /proc/modules; then
    echo "cowftl is loaded (cowftl-boot at boot?): rmmod cowftl first; touch /etc/cascadia/cowftl.off keeps it off across boots"
    exit 1
fi
exec >> $D/run.log 2>&1

pass() { echo "PASS $*"; P=$((P + 1)); }
fail() { echo "FAIL $*"; F=$((F + 1)); }
check() { n=$1; shift; if "$@"; then pass "$n"; else fail "$n"; fi; }
info() { echo "INFO $*"; }
up() { cut -d' ' -f1 /proc/uptime; }
ftl_check() {
    r=$(cat $DBG/check)
    info "check: $r"
    case "$r" in "tree ok"*"counts ok"*) return 0 ;; esac
    return 1
}
load_ftl() {
    insmod $D/cowftl.ko "$@" || return 1
    i=0
    while [ $i -lt 50 ]; do [ -b /dev/cowftl0 ] && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
stats() { sed 's/^/INFO   /' $DBG/stats; }
# Kernel messages of this run only. The ring buffer wraps during the run (the
# power cuts log a lot of I/O errors), so counting dmesg lines is not enough:
# follow /dev/kmsg from the start and keep records newer than T0, deduplicated
# by sequence number (the reader restarts if it ever falls behind).
kmsg_reader() {
    while [ -e $D/kmsg.on ]; do
        cat /dev/kmsg &
        echo $! > $D/kmsg.pid
        wait $!
    done
}
klog() { awk -F'[,;]' -v t="$T0" '$3 >= t && !s[$2]++ { sub(/^[^;]*;/, ""); print }' $D/kmsg.raw; }
klog_has() { klog | grep -q "$1"; }
not() { ! "$@"; }
dead() { grep -q 'dead=1' $SIMP/cut_after; }
finish() {
    sleep 0.5
    rm -f $D/kmsg.on
    kill "$(cat $D/kmsg.pid)" 2>/dev/null
    klog > $D/dmesg-new.txt
    info "kernel log of this run: $(wc -l < $D/dmesg-new.txt) lines"
    check "no WARN/BUG/Oops/hung task in dmesg" \
        not grep -qE 'WARNING:|BUG:|Oops|Unable to handle|blocked for more' $D/dmesg-new.txt
    info "kernel alignment fixups: before [$AL0], after [$(grep -E '^(System|User):' /proc/cpu/alignment | tr -s '\t\n' '  ')]"
    info "$(grep -E 'MemAvailable' /proc/meminfo | tr -s ' ')"
    echo "SUMMARY pass=$P fail=$F"
    exit 0
}

: > $D/run.log
mkdir -p $MNT
info "$(uname -a)"
info "start $(date -u '+%F %T') (device clock), uptime $(up) s, $(grep MemAvailable /proc/meminfo | tr -s ' ')"
T0=$(awk '{printf "%.0f", $1 * 1000000}' /proc/uptime)	# %d overflows: busybox awk on 32-bit ARM
touch $D/kmsg.on
kmsg_reader > $D/kmsg.raw 2>/dev/null &
AL0=$(grep -E '^(System|User):' /proc/cpu/alignment | tr -s '\t\n' '  ')
sync

# ---- 1. the simulated NAND, and the guard that keeps cowftl off mtd0 ---------
check "load cowftl_simmtd (16 KiB x 128 pages x $NBLK blocks, RAM)" \
    insmod $D/cowftl_simmtd.ko page_size=16384 ppb=128 nblocks=$NBLK
sed 's/^/INFO   /' /proc/mtd
SIMIDX=$(grep '"cowftl-sim"' /proc/mtd | sed 's/^mtd\([0-9]*\):.*/\1/')
if [ -z "$SIMIDX" ] || [ "$SIMIDX" = 0 ] || ! grep -q '^mtd0: .*"apple-nand"' /proc/mtd; then
    fail "cowftl-sim present and not mtd0 (got '$SIMIDX'): stopping before cowftl loads"
    rmmod cowftl_simmtd
    finish
fi
pass "cowftl-sim is mtd$SIMIDX, mtd0 is still apple-nand (UBI root)"
check "no volume: refuses to load without format=" not insmod $D/cowftl.ko mtd=cowftl-sim
check "format + attach" load_ftl mtd=cowftl-sim format=cowftl-sim
info "disk $(($(cat /sys/block/cowftl0/size) / 2048)) MiB, lbs $(cat /sys/block/cowftl0/queue/logical_block_size)," \
     "wc $(cat /sys/block/cowftl0/queue/write_cache), fua $(cat /sys/block/cowftl0/queue/fua)"

# ---- 2. raw block device: O_DIRECT write, read back, speed on the A5 ---------
head -c $((16 << 20)) /dev/urandom > $D/r
t0=$(up)
check "dd 16 MiB O_DIRECT write" dd if=$D/r of=/dev/cowftl0 bs=256k oflag=direct
sync
t1=$(up)
dd if=/dev/cowftl0 bs=256k count=64 iflag=direct 2>/dev/null > $D/rb
t2=$(up)
check "16 MiB reads back identical" cmp -s $D/r $D/rb
info "A5 speed: write+sync $(echo "$t0 $t1" | awk '{printf "%.1f", 16 / ($2 - $1)}') MiB/s," \
     "read $(echo "$t1 $t2" | awk '{printf "%.1f", 16 / ($2 - $1)}') MiB/s (sim NAND in RAM: FTL CPU cost)"
rm -f $D/rb
check "accounting after raw writes" ftl_check

# ---- 3. ext4 round trip, detach/attach, fsck -----------------------------------
check "mkfs.ext4" mkfs.ext4 -q -F /dev/cowftl0
mount /dev/cowftl0 $MNT
mkdir -p $D/src
for i in $(seq 1 24); do head -c $(( (RANDOM % 512 + 64) * 1024 )) /dev/urandom > $D/src/f$i; done
cp $D/src/* $MNT/
(cd $D/src && sha256sum f*) > $D/sums
sync
umount $MNT
check "tree + exact accounting after ext4 fill" ftl_check
stats
check "detach (final commit)" rmmod cowftl
check "attach (mount, replay)" load_ftl mtd=cowftl-sim
check "e2fsck clean after re-attach" e2fsck -fn /dev/cowftl0
mount /dev/cowftl0 $MNT
check "24 files intact after re-attach" sh -c "cd $MNT && sha256sum -c -s $D/sums"
umount $MNT

# ---- 4. discard -------------------------------------------------------------------
check "blkdiscard whole device" blkdiscard /dev/cowftl0
check "discarded device reads zero" \
    test "$(dd if=/dev/cowftl0 bs=1M count=16 2>/dev/null | tr -d '\000' | wc -c)" = 0
check "accounting after discard" ftl_check

# ---- 4b. wedged controller: erases fail, nothing may be marked bad ------------
# (conv=fsync: a plain sync sends no cache flush to an unmounted block device,
# and only flushed writes are promised to survive a failure)
head -c $((4 << 20)) $D/r > $D/a
check "write 4 MiB + fsync before the wedge" \
    dd if=$D/a of=/dev/cowftl0 bs=256k oflag=direct conv=fsync
echo 1 > $SIMP/fail_erase_all
check "writes fail once every erase fails" \
    not dd if=$D/r of=/dev/cowftl0 bs=256k seek=16 oflag=direct conv=fsync
check "wedged erases: FTL went read-only" klog_has 'going read-only after repeated erase'
check "wedged erases: no block marked bad" test "$(cat $SIMP/bad_blocks)" = 0
echo 0 > $SIMP/fail_erase_all
check "detach the read-only volume" rmmod cowftl
check "attach once erases work again" load_ftl mtd=cowftl-sim
check "data written before the wedge is intact" \
    sh -c "dd if=/dev/cowftl0 bs=256k count=16 iflag=direct 2>/dev/null | cmp -s - $D/a"
check "accounting after the wedge" ftl_check
check "still no block marked bad" test "$(cat $SIMP/bad_blocks)" = 0
rm -f $D/r $D/a

# ---- 5. power cuts under ext4 ------------------------------------------------------
# A file counts as synced only once syncfs() returned and the power was still on.
# The volume is small (31 MiB), so a round stops writing at 85% full; if the
# random cut point has not come by then, the cut is forced on the next write,
# so every round really loses power (counted as "forced").
pct() { df -P $MNT | awk 'NR==2 {sub("%", "", $5); print $5}'; }
mkfs.ext4 -q -F /dev/cowftl0
: > $D/synced
FORCED=0
it=1
while [ $it -le "$CUTS" ]; do
    mount /dev/cowftl0 $MNT || { fail "mount before cut $it"; break; }
    if [ "$(pct)" -gt 40 ]; then
        half=$(( $(wc -l < $D/synced) / 2 ))
        head -n "$half" $D/synced | while read -r _ f; do rm -f "$MNT/$f"; done
        tail -n +"$((half + 1))" $D/synced > $D/synced.new
        mv $D/synced.new $D/synced
        sync -f $MNT
        info "deleted $half old files before cut $it"
    fi
    cut=$(( (RANDOM * 32768 + RANDOM) % 1500 + 10 ))
    echo $cut > $SIMP/cut_after
    : > $D/pending
    j=0
    t0=$(up)
    while ! dead && [ $j -lt 3000 ]; do
        j=$((j + 1))
        head -c $(( (RANDOM % 128 + 1) * 1024 )) /dev/urandom > $D/w
        cp $D/w $MNT/c${it}_$j 2>/dev/null || break
        echo "$(sha256sum < $D/w | cut -d' ' -f1)  c${it}_$j" >> $D/pending
        if [ $((j % 5)) = 0 ] && sync -f $MNT 2>/dev/null && ! dead; then
            cat $D/pending >> $D/synced
            : > $D/pending
            [ "$(pct)" -gt 85 ] && break
        fi
    done
    if ! dead; then
        FORCED=$((FORCED + 1))
        info "cut $it forced after $j files ($(pct)% full before op $cut)"
        echo 1 > $SIMP/cut_after
        head -c 65536 /dev/urandom > $MNT/force_$it 2>/dev/null
        sync -f $MNT 2>/dev/null
    fi
    umount $MNT 2>/dev/null || umount -l $MNT
    if ! rmmod cowftl; then fail "rmmod after cut $it"; break; fi
    check "power cut $it fired" dead
    echo 1 > $SIMP/power_on
    t1=$(up)
    if ! load_ftl mtd=cowftl-sim; then fail "recover after cut $it ($cut ops)"; break; fi
    t2=$(up)
    replayed=$(grep -o 'replayed [0-9]*' $DBG/stats | head -1)
    pass "recover after cut $it ($cut ops, $j files in $(echo "$t0 $t1" | awk '{printf "%.0f", $2 - $1}') s, $replayed, attach $(echo "$t1 $t2" | awk '{printf "%.2f", $2 - $1}') s)"
    check "accounting after cut $it" ftl_check
    mount /dev/cowftl0 $MNT && umount $MNT	# ext4 journal replay
    check "e2fsck clean after cut $it" e2fsck -fn /dev/cowftl0
    mount /dev/cowftl0 $MNT
    check "all $(wc -l < $D/synced) synced files intact after cut $it" \
        sh -c "cd $MNT && sha256sum -c -s $D/synced"
    umount $MNT
    it=$((it + 1))
done
info "$FORCED of $CUTS cuts forced (random point not reached before 85% full)"
check "zero NAND rule violations" test "$(cat $SIMP/violations)" = 0
stats
check "rmmod cowftl" rmmod cowftl
check "rmmod cowftl_simmtd (96 MiB freed)" rmmod cowftl_simmtd
rm -rf $D/src $D/w $D/pending $MNT
finish
