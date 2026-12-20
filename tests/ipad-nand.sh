#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# tests/ipad-nand.sh - cowftl on a REAL raw NAND partition (busybox ash).
#
# On the iPad: the last 128 SLC eraseblocks split off by apple_mtd's
# mtd_raw=128 ("apple-nand-raw", 256 MiB), beside the live UBI root on
# "apple-nand". Run detached from a tmpfs directory:
#   D=/tmp/cowftl setsid sh /tmp/cowftl/ipad-nand.sh </dev/null >/dev/null 2>&1 &
# Log: $D/run.log (PASS/FAIL/INFO lines, SUMMARY at the end).
# The same script runs in the KVM guest on nandsim's raw partition first.
#
# Power cuts here are cowftl's own test hook (cut_after on the MTD backend):
# the Nth program/erase and everything after it fail without reaching the
# flash, i.e. the power goes between two NAND operations. Torn pages are the
# simulator's job. Writes go only to $MTD; the script stops unless $MTD exists,
# is not the UBI root, and holds no UBI headers.
D=${D:-/tmp/cowftl}
MTD=${MTD:-apple-nand-raw}
KO=${KO:-$D/cowftl.ko}
CUTS=${CUTS:-20}
DBG=/sys/kernel/debug/cowftl
CP=/sys/module/cowftl/parameters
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
not() { ! "$@"; }
ftl_check() {
    r=$(cat $DBG/check)
    info "check: $r"
    case "$r" in "tree ok"*"counts ok"*) return 0 ;; esac
    return 1
}
load_ftl() {
    insmod $KO "$@" || return 1
    i=0
    while [ $i -lt 100 ]; do [ -b /dev/cowftl0 ] && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
stats() { sed 's/^/INFO   /' $DBG/stats; }
dead() { grep -q 'dead=1' $CP/cut_after; }
mib() { echo "$1 $2 $3" | awk '{printf "%.1f", $3 / ($2 - $1)}'; }
kmsg_reader() {
    while [ -e $D/kmsg.on ]; do
        cat /dev/kmsg &
        echo $! > $D/kmsg.pid
        wait $!
    done
}
klog() { awk -F'[,;]' -v t="$T0" '$3 >= t && !s[$2]++ { sub(/^[^;]*;/, ""); print }' $D/kmsg.raw; }
finish() {
    sleep 0.5
    rm -f $D/kmsg.on
    kill "$(cat $D/kmsg.pid)" 2>/dev/null
    klog > $D/dmesg-new.txt
    info "kernel log of this run: $(wc -l < $D/dmesg-new.txt) lines"
    check "no WARN/BUG/Oops/hung task in dmesg" \
        not grep -qE 'WARNING:|BUG:|Oops|Unable to handle|blocked for more' $D/dmesg-new.txt
    check "no UBI or UBIFS error on the root beside it" \
        not grep -qE 'ubi[0-9]* (error|warning)|UBIFS error' $D/dmesg-new.txt
    info "blocks the MTD driver marked bad during the run: $(grep -c 'marked bad' $D/dmesg-new.txt)"
    [ -r /proc/cpu/alignment ] && \
        info "alignment fixups: before [$AL0], after [$(grep -E '^(System|User):' /proc/cpu/alignment | tr -s '\t\n' '  ')]"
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
AL0=$( [ -r /proc/cpu/alignment ] && grep -E '^(System|User):' /proc/cpu/alignment | tr -s '\t\n' '  ')
sync

# ---- 1. the partition, and the guards around the live root ---------------------
line=$(grep "\"$MTD\"\$" /proc/mtd)
info "partition: $line"
dev=${line%%:*}
if [ -z "$dev" ] || [ "$MTD" = apple-nand ] || [ "$dev" = mtd0 ]; then
    fail "the raw partition $MTD exists and is not the root (mtd0)"
    finish
fi
pass "the raw partition $MTD is /dev/$dev, not the root"
ubi_hdr=$(dd if=/dev/$dev bs=4 count=1 2>/dev/null)
check "its first block holds no UBI header" test "$ubi_hdr" != "UBI#"
if grep -q '"apple-nand"$' /proc/mtd; then
    check "cowftl refuses apple-nand (the UBI root) even with format=apple-nand" \
        not insmod $KO mtd=apple-nand format=apple-nand
    check "  ... and said why" sh -c "dmesg | tail -20 | grep -q 'apple-nand is the iPad.s UBI root'"
    check "  ... and is not left loaded" not grep -q '^cowftl ' /proc/modules
fi

# ---- 2. format, raw block device: O_DIRECT write, read back, speed ------------
t0=$(up)
check "format $MTD" load_ftl mtd=$MTD format=$MTD
t1=$(up)
info "format + attach: $(echo "$t0 $t1" | awk '{printf "%.1f", $2 - $1}') s"
stats
SZ=$(( $(cat /sys/block/cowftl0/size) / 2048 ))	# MiB
info "exported: $SZ MiB"
RAW=$(( SZ / 3 )); [ $RAW -gt 64 ] && RAW=64
head -c $((RAW << 20)) /dev/urandom > $D/r
t0=$(up)
check "dd $RAW MiB O_DIRECT write + fsync" dd if=$D/r of=/dev/cowftl0 bs=256k oflag=direct conv=fsync
t1=$(up)
dd if=/dev/cowftl0 bs=256k count=$((RAW * 4)) iflag=direct 2>/dev/null | cmp -s - $D/r	# no 2nd copy: /tmp is small
rc=$?
t2=$(up)
check "$RAW MiB read back identical" test $rc = 0
info "speed on real NAND: write+fsync $(mib $t0 $t1 $RAW) MiB/s, read+compare $(mib $t1 $t2 $RAW) MiB/s"
rm -f $D/r
check "accounting after raw writes" ftl_check

# ---- 3. ext4: fill half, detach/attach, fsck --------------------------------------
check "mkfs.ext4" mkfs.ext4 -q -F /dev/cowftl0
mount /dev/cowftl0 $MNT
mkdir -p $D/src
nf=0; tot=0	# (not "n": check() keeps its label there)
: > $D/sums
while [ $tot -lt $(( SZ / 2 )) ]; do	# 1..4 MiB files, fresh data each
    nf=$((nf + 1)); sz=$((RANDOM % 4 + 1))
    head -c $((sz << 20)) /dev/urandom > $D/src/f
    sha=$(sha256sum < $D/src/f | cut -d' ' -f1)
    cp $D/src/f $MNT/f$nf && echo "$sha  f$nf" >> $D/sums
    tot=$((tot + sz))
done
rm -rf $D/src
t0=$(up); sync; t1=$(up)
info "ext4 fill: $nf files ($(wc -l < $D/sums) written), $tot MiB (final sync $(echo "$t0 $t1" | awk '{printf "%.1f", $2 - $1}') s)"
umount $MNT
check "tree + exact accounting after the fill" ftl_check
stats
check "detach (final commit)" rmmod cowftl
t0=$(up)
check "attach (mount, replay)" load_ftl mtd=$MTD
t1=$(up)
info "attach: $(echo "$t0 $t1" | awk '{printf "%.2f", $2 - $1}') s"
check "e2fsck clean after re-attach" e2fsck -fn /dev/cowftl0
mount /dev/cowftl0 $MNT
check "all $(wc -l < $D/sums) files intact after re-attach" sh -c "cd $MNT && sha256sum -c $D/sums >/dev/null 2>&1"
umount $MNT

# ---- 4. discard -------------------------------------------------------------------
# util-linux refuses a device with a filesystem signature unless -f; busybox has no -f
check "blkdiscard whole device" sh -c "blkdiscard -f /dev/cowftl0 2>/dev/null || blkdiscard /dev/cowftl0"
check "discarded device reads zero" \
    test "$(dd if=/dev/cowftl0 bs=1M count=16 2>/dev/null | tr -d '\000' | wc -c)" = 0
check "accounting after discard" ftl_check

# ---- 5. power cuts under ext4 -----------------------------------------------------
# A file counts as synced only once syncfs() returned and the power was still on.
# A round stops writing at 85% full; if the random cut point has not come by
# then, the cut is forced on the next write ("forced").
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
    echo $cut > $CP/cut_after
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
        echo 1 > $CP/cut_after
        head -c 65536 /dev/urandom > $MNT/force_$it 2>/dev/null
        sync -f $MNT 2>/dev/null
    fi
    check "power cut $it fired" dead
    umount $MNT 2>/dev/null || umount -l $MNT
    if ! rmmod cowftl; then fail "rmmod after cut $it"; break; fi
    t1=$(up)
    if ! load_ftl mtd=$MTD; then fail "recover after cut $it ($cut ops)"; break; fi
    t2=$(up)
    replayed=$(grep -o 'replayed [0-9]*' $DBG/stats | head -1)
    pass "recover after cut $it ($cut ops, $j files in $(echo "$t0 $t1" | awk '{printf "%.0f", $2 - $1}') s, $replayed, attach $(echo "$t1 $t2" | awk '{printf "%.2f", $2 - $1}') s)"
    check "accounting after cut $it" ftl_check
    mount /dev/cowftl0 $MNT && umount $MNT	# ext4 journal replay
    check "e2fsck clean after cut $it" e2fsck -fn /dev/cowftl0
    mount /dev/cowftl0 $MNT
    check "all $(wc -l < $D/synced) synced files intact after cut $it" \
        sh -c "[ ! -s $D/synced ] || (cd $MNT && sha256sum -c $D/synced >/dev/null 2>&1)"
    umount $MNT
    it=$((it + 1))
done
info "$FORCED of $CUTS cuts forced (random point not reached before 85% full)"
stats

# ---- 6. it stays: detach, attach once more, everything still there -------------
check "final detach" rmmod cowftl
check "final attach" load_ftl mtd=$MTD
check "final e2fsck clean" e2fsck -fn /dev/cowftl0
mount -o ro /dev/cowftl0 $MNT
check "final: all $(wc -l < $D/synced) synced files intact" \
    sh -c "[ ! -s $D/synced ] || (cd $MNT && sha256sum -c $D/synced >/dev/null 2>&1)"
umount $MNT
check "accounting at the end" ftl_check
stats
check "rmmod cowftl (the volume stays on $MTD)" rmmod cowftl
rm -rf $D/w $D/pending $MNT
finish
