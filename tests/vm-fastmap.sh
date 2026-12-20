#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/vm-fastmap.sh - UBI fastmap against the Pico's backup loader, rehearsed
# in the KVM bench (runs as PID 1 in the vmtest.sh guest):
#
#   GUEST=vm-fastmap.sh OUT=build/vm-fastmap tests/vmtest.sh CUTS
#
# The host kernel is built without CONFIG_MTD_UBI_FASTMAP, so `modprobe ubi
# fm_autoconvert=1` silently runs WITHOUT fastmap (the reason an earlier
# rehearsal passed where the iPad failed). This script loads ubi.ko built from
# the host's kernel version with fastmap on: $UBIKM/stock/ubi.ko, and the same
# with the read-only fix in wl.c: $UBIKM/patched/ubi.ko.
#
# Medium: cowftl_simmtd, 16 KiB pages (the iPad's), 32 pages per block.
#   Part A, the iPad's layout: UBI part + raw tail. The main kernel attaches
#           the UBI part read-write with fastmap; the backup loader attaches
#           the WHOLE device with the MTD write-protected (mtd_write=0).
#   Part B, a loader that knows the split: UBI on the whole medium (= the UBI
#           part), attached write-protected after a power cut at every op of
#           a fastmap update (stale anchors on the flash).
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp
mkdir -p /out /mnt/u
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
exec > >(tee -a /out/guest.log) 2>&1
S=$COWFTL_SRC
MU=$MTDUTILS
UBIKM=${UBIKM:-$(dirname "$S")/ubi-km}	# tests/build-ubi-fastmap.sh
SIMP=/sys/module/cowftl_simmtd/parameters
CUTS=${CUTS:-40}
PS=16384; PPB=32; EB=$((PS * PPB)); NUBI=512; NRAW=32
P=0; F=0
pass() { echo "PASS $*"; P=$((P + 1)); }
fail() { echo "FAIL $*"; F=$((F + 1)); }
check() { local name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }
info() { echo "INFO $*"; }
mtdnum() { grep "\"$1\"" /proc/mtd | sed 's/^mtd\([0-9]*\):.*/\1/'; }
ubinum() { basename "$(dirname "$(grep -l "^$1\$" /sys/class/ubi/ubi*/mtd_num | head -1)")"; }
load_ubi() {	# stock|patched [module params]
    rmmod ubifs 2>/dev/null; rmmod ubi 2>/dev/null
    insmod "$UBIKM/$1/ubi.ko" "${@:2}" && modprobe ubifs
}
N0=0
mark() { N0=$(dmesg | wc -l); }
since() { dmesg | tail -n +$((N0 + 1)); }
attach() {	# MTDNUM: ubiattach, its kernel lines as INFO
    local rc
    mark
    "$MU/ubiattach" -p "/dev/mtd$1" > /dev/null 2>&1; rc=$?
    since | grep -E 'ubi[0-9]*( warning| error)?:' | grep -vE 'PEB size|min\./max|VID header|user volume|max/mean|available PEBs|background thread|good PEBs|default fastmap' | \
        sed 's/^\[[ 0-9.]*\] /INFO   /'
    return $rc
}
by_fastmap() { since | grep -q 'attached by fastmap'; }
churn() {	# write and delete enough to refill the fastmap pool a few times
    local i
    for i in $(seq 1 6); do
        head -c $((4 * 1024 * 1024)) /dev/urandom > /mnt/u/churn.$i; sync
    done
    rm -f /mnt/u/churn.*; sync
}
ops() { cat $SIMP/ops; }

info "kernel $(uname -r); ubi from $UBIKM"
for v in stock patched; do
    [ -f "$UBIKM/$v/ubi.ko" ] || { fail "missing $UBIKM/$v/ubi.ko"; echo "SUMMARY pass=$P fail=$F"; exit 1; }
done
modprobe mtd

# ---- A. the iPad's layout ------------------------------------------------------
insmod "$S/cowftl_simmtd.ko" name=fm-sim nblocks=$((NUBI + NRAW)) ppb=$PPB page_size=$PS || fail "simmtd"
m=$(mtdnum fm-sim)
"$MU/mtdpart" add /dev/mtd$m ubi-part 0 $((NUBI * EB))
"$MU/mtdpart" add /dev/mtd$m raw-part $((NUBI * EB)) $((NRAW * EB))
p0=$(mtdnum ubi-part); p1=$(mtdnum raw-part)
info "whole device mtd$m ($((NUBI + NRAW)) PEBs, the loader's view), UBI part mtd$p0 ($NUBI), raw mtd$p1 ($NRAW)"

# A0: today's iPad: the root made without fastmap, the volume using every PEB
load_ubi stock fm_autoconvert=0
"$MU/ubiformat" -y -q /dev/mtd$p0
check "A0 attach UBI part, fastmap off" attach $p0
u=$(ubinum $p0)
"$MU/ubimkvol" /dev/$u -N rootfs -m > /dev/null
mount -t ubifs -o noatime,compr=lzo $u:rootfs /mnt/u
mkdir -p /mnt/u/boot
head -c 9000000 /dev/urandom > /mnt/u/boot/zImage; echo "root=ubi0:rootfs" > /mnt/u/boot/cmdline
(cd /mnt/u && sha256sum boot/zImage boot/cmdline) > /tmp/boot.sha
churn
umount /mnt/u
info "A0 volume -m: avail $(cat /sys/class/ubi/$u/avail_eraseblocks), reserved for bad $(cat /sys/class/ubi/$u/reserved_for_bad)"
"$MU/ubidetach" -p /dev/mtd$p0

# A1: turn fastmap on for that root (ubi.fm_autoconvert=1 on the main kernel)
load_ubi stock fm_autoconvert=1
check "A1 fastmap turned on: the full volume still attaches" attach $p0
u=$(ubinum $p0)
info "A1 avail $(cat /sys/class/ubi/$u/avail_eraseblocks), reserved for bad $(cat /sys/class/ubi/$u/reserved_for_bad)"
mount -t ubifs -o noatime $u:rootfs /mnt/u && churn && umount /mnt/u
"$MU/ubidetach" -p /dev/mtd$p0
attach $p0 > /dev/null
check "A1 re-attach: attached by fastmap" by_fastmap
u=$(ubinum $p0)
mount -t ubifs -o ro $u:rootfs /mnt/u
check "A1 /boot intact under fastmap" bash -c "cd /mnt/u && sha256sum -c --quiet /tmp/boot.sha"
umount /mnt/u
"$MU/ubidetach" -p /dev/mtd$p0
# the raw tail holds another user's data (cowftl's, on the iPad)
"$MU/flash_erase" -q /dev/mtd$p1 0 0
dd if=/dev/urandom of=/dev/mtd$p1 bs=$EB count=8 status=none

# A2: the backup loader as it is: whole device, write-protected, stock UBI
"$MU/mtdpart" del /dev/mtd$m $p1; "$MU/mtdpart" del /dev/mtd$m $p0
echo 1 > $SIMP/write_protect
load_ubi stock
o=$(ops)
attach $m; rc=$?
check "A2 HAZARD reproduced: stock UBI, loader view, fastmap present -> attach fails" test $rc -ne 0
check "A2   ... with EROFS from the stale-anchor erase" bash -c "dmesg | tail -n 60 | grep -qE 'error -30|EROFS'"
check "A2   ... and nothing was written" test "$(ops)" = "$o"
[ $rc -eq 0 ] && "$MU/ubidetach" -p /dev/mtd$m

# A3: the same loader view with the read-only fix
load_ubi patched
o=$(ops)
check "A3 patched UBI, loader view: attaches (read-only, full scan)" attach $m
u=$(ubinum $m)
mount -t ubifs -o ro $u:rootfs /mnt/u
check "A3   ... /boot intact" bash -c "cd /mnt/u && sha256sum -c --quiet /tmp/boot.sha"
umount /mnt/u
"$MU/ubidetach" -p /dev/mtd$m
check "A3   ... and nothing was written" test "$(ops)" = "$o"

# A4: back to the main kernel: the fastmap the loader left alone still works
echo 0 > $SIMP/write_protect
"$MU/mtdpart" add /dev/mtd$m ubi-part 0 $((NUBI * EB))
p0=$(mtdnum ubi-part)
load_ubi stock fm_autoconvert=1
attach $p0 > /dev/null
check "A4 main kernel after the loader: attached by fastmap" by_fastmap
u=$(ubinum $p0)
mount -t ubifs -o ro $u:rootfs /mnt/u
check "A4   ... /boot intact" bash -c "cd /mnt/u && sha256sum -c --quiet /tmp/boot.sha"
umount /mnt/u
"$MU/ubidetach" -p /dev/mtd$p0
"$MU/mtdpart" del /dev/mtd$m $p0
rmmod ubifs ubi
check "A  no NAND rule violations" test "$(cat $SIMP/violations)" = 0
rmmod cowftl_simmtd

# ---- B. a loader that knows the split, after power cuts --------------------------
# UBI on a medium the size of the UBI part. Each round: read-write attach
# (recovers the last cut), add a file, then cut the power at op k of the
# fastmap update that ubidetach writes; restore power and attach read-only
# with stock and with patched UBI, as the loader would.
insmod "$S/cowftl_simmtd.ko" name=fm-b nblocks=$NUBI ppb=$PPB page_size=$PS seed=7 || fail "simmtd B"
mb=$(mtdnum fm-b)
load_ubi stock fm_autoconvert=1
"$MU/ubiformat" -y -q /dev/mtd$mb
attach $mb > /dev/null
u=$(ubinum $mb)
"$MU/ubimkvol" /dev/$u -N rootfs -m > /dev/null
mount -t ubifs -o noatime $u:rootfs /mnt/u
mkdir -p /mnt/u/boot
head -c 9000000 /dev/urandom > /mnt/u/boot/zImage; echo "root=ubi0:rootfs" > /mnt/u/boot/cmdline
(cd /mnt/u && sha256sum boot/zImage boot/cmdline) > /tmp/bootb.sha
churn; umount /mnt/u
o=$(ops); "$MU/ubidetach" -p /dev/mtd$mb; dops=$(( $(ops) - o ))
info "B a clean detach (fastmap write) takes $dops program/erase ops"
ro_ok_stock=0; ro_ok_patched=0; ro_fm_stock=0; ro_fm_patched=0; rounds=0; rw_bad=0; stale=0
for k in $(seq 0 $((CUTS - 1))); do
    load_ubi stock fm_autoconvert=1
    attach $mb > /dev/null || { rw_bad=$((rw_bad + 1)); info "B k=$k: read-write attach FAILED"; continue; }
    u=$(ubinum $mb)
    mount -t ubifs -o noatime $u:rootfs /mnt/u
    head -c $(( (k % 7 + 1) * 300000 )) /dev/urandom > /mnt/u/f.$k; sync
    rm -f /mnt/u/f.$((k - 3)); sync
    umount /mnt/u
    echo $(( k % (dops > 0 ? dops : 1) )) > $SIMP/cut_after
    "$MU/ubidetach" -p /dev/mtd$mb 2>/dev/null
    echo 1 > $SIMP/power_on
    rounds=$((rounds + 1))
    # how many fastmap anchors does the flash hold now? (VID vol_id 0x7ffff000, UBI_FM_SB_VOLUME_ID, in PEBs 0..63)
    a=0; for b in $(seq 0 63); do
        id=$(dd if=/dev/mtd$mb bs=$PS skip=$((b * PPB + 1)) count=1 status=none 2>/dev/null | od -An -tx1 -j8 -N4 | tr -d ' ')
        [ "$id" = 7ffff000 ] && a=$((a + 1))
    done
    [ $a -gt 1 ] && stale=$((stale + 1))
    echo 1 > $SIMP/write_protect
    o=$(ops)
    for v in stock patched; do
        load_ubi $v
        if attach $mb > /dev/null; then
            eval ro_ok_$v=\$\(\(ro_ok_$v + 1\)\)
            by_fastmap && eval ro_fm_$v=\$\(\(ro_fm_$v + 1\)\)
            uu=$(ubinum $mb)
            mount -t ubifs -o ro $uu:rootfs /mnt/u 2>/dev/null && {
                (cd /mnt/u && sha256sum -c --quiet /tmp/bootb.sha) || { fail "B k=$k $v: /boot differs"; }
                umount /mnt/u; }
            "$MU/ubidetach" -p /dev/mtd$mb
        else
            [ $v = patched ] && info "B k=$k anchors=$a: patched read-only attach FAILED"
        fi
    done
    [ "$(ops)" = "$o" ] || fail "B k=$k: a read-only attach wrote to the flash"
    echo 0 > $SIMP/write_protect
done
info "B $rounds rounds, $stale left more than one fastmap anchor in PEBs 0..63"
info "B read-only attach OK: stock $ro_ok_stock/$rounds (by fastmap $ro_fm_stock), patched $ro_ok_patched/$rounds (by fastmap $ro_fm_patched)"
check "B every read-write attach after a cut succeeded" test $rw_bad = 0
check "B patched read-only attach succeeded after every cut" test $ro_ok_patched = $rounds
check "B stock read-only attach fails after some cuts (the hazard exists without the split mismatch)" \
    test $ro_ok_stock -lt $rounds
load_ubi stock fm_autoconvert=1
attach $mb > /dev/null
u=$(ubinum $mb)
mount -t ubifs -o ro $u:rootfs /mnt/u
check "B final /boot intact" bash -c "cd /mnt/u && sha256sum -c --quiet /tmp/bootb.sha"
umount /mnt/u
"$MU/ubidetach" -p /dev/mtd$mb
check "B no NAND rule violations" test "$(cat $SIMP/violations)" = 0
dmesg | grep -E 'WARNING:|BUG:|Oops' | grep -v 'fastmap.c:790' | head -5 | sed 's/^/INFO   kernel: /'
check "no kernel warnings (besides fastmap.c's PEB-count WARN in A)" \
    bash -c "! dmesg | grep -E 'WARNING:|BUG:|Oops' | grep -qv 'fastmap.c:790'"
dmesg > /out/dmesg.txt
echo "SUMMARY pass=$P fail=$F"
sync
sleep 1
echo o > /proc/sysrq-trigger
sleep 30
