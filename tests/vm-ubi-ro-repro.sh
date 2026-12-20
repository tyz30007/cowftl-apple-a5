#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/vm-ubi-ro-repro.sh - the standard-driver reproducer for UBI's read-only
# attach failure (tests/ubi-ro-fastmap-repro.sh: block2mtd + an mtdparts "ro"
# partition), run with stock and with patched ubi.ko in the KVM bench (PID 1 of
# the vmtest.sh guest):
#
#   tests/build-ubi-fastmap.sh      (ubi.ko stock/patched + cmdlinepart.ko)
#   GUEST=vm-ubi-ro-repro.sh OUT=build/vm-ubi-ro-repro tests/vmtest.sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp
mkdir -p /out
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
exec > >(tee -a /out/guest.log) 2>&1
HERE=$(dirname "$0")
S=$COWFTL_SRC
UBIKM=${UBIKM:-$(dirname "$S")/ubi-km}
export PATH=$MTDUTILS:$PATH
P=0; F=0
pass() { echo "PASS $*"; P=$((P + 1)); }
fail() { echo "FAIL $*"; F=$((F + 1)); }
expect() {	# VARIANT PATTERN DESCRIPTION: a RESULT line of that run matches
    if grep -qE "^RESULT $2" "/tmp/out.$1"; then pass "$1: $3"; else fail "$1: $3"; fi
}

echo "INFO kernel $(uname -r); ubi from $UBIKM"
modprobe mtd
for v in stock patched; do
    [ -f "$UBIKM/$v/ubi.ko" ] || fail "missing $UBIKM/$v/ubi.ko"
    UBI_KO=$UBIKM/$v/ubi.ko CMDLINEPART_KO=$UBIKM/cmdlinepart/cmdlinepart.ko IMG=/tmp/repro-$v.img \
        sh "$HERE/ubi-ro-fastmap-repro.sh" > "/tmp/out.$v" 2>&1
    sed "s/^/INFO $v: /" "/tmp/out.$v"
done

expect stock 'rw-setup done' 'read-write setup with a fastmap'
expect stock 'ro-partition .* \(MTD_WRITEABLE clear\)' 'the mtdparts "ro" partition is write-protected'
expect stock 'ro-ubiattach attached \(fastmap\) data=ok' 'read-only attach with fastmap allowed: attached by fastmap'
expect stock 'ro-ubiattach-f FAILED .*error -30' 'HAZARD: read-only ubiattach -f fails with -EROFS'
expect stock 'ro-ubi.mtd=ubi-ro FAILED .*error -30' 'HAZARD: read-only ubi.mtd= fails with -EROFS'
expect stock 'image unchanged' 'nothing written'
expect stock 'rw-reattach attached \(fastmap\) data=ok' 'read-write re-attach by fastmap'
expect patched 'ro-ubiattach attached \(fastmap\) data=ok' 'read-only attach with fastmap allowed: attached by fastmap'
expect patched 'ro-ubiattach-f attached \(scan\) data=ok' 'read-only ubiattach -f attaches (full scan), data intact'
expect patched 'ro-ubi.mtd=ubi-ro attached \(scan\) data=ok' 'read-only ubi.mtd= attaches (full scan), data intact'
expect patched 'image unchanged' 'nothing written'
expect patched 'rw-reattach attached \(fastmap\) data=ok' 'read-write re-attach still by fastmap'
grep -h '^ERROR' /tmp/out.* && fail "a reproducer step failed"

# The reproducer in the patch's changelog, run literally with modprobe: the
# built ubi.ko and cmdlinepart.ko replace the host's in the guest's overlay
# (the host's ubi.ko has no fastmap, and it has no cmdlinepart).
SNIP=/tmp/snippet.sh
awk '/^Reproducer with stock drivers/ {f = 1; next}
     f == 1 && /^$/ {f = 2; next}
     f == 2 && /^$/ {exit}
     f == 2 {sub(/^  /, ""); print}' "$UBIKM/source.patch" > $SNIP
if [ "$(wc -l < $SNIP)" -ge 8 ] && tail -n 1 $SNIP | grep -q 'modprobe ubi mtd=ubi-ro'; then
    pass "changelog reproducer found ($(wc -l < $SNIP) lines)"
else
    fail "changelog reproducer not found in $UBIKM/source.patch"
fi
sed 's/^/INFO snippet| /' $SNIP
MD=/lib/modules/$(uname -r)
rm -f "$MD"/kernel/drivers/mtd/ubi/ubi.ko*
mkdir -p "$MD/extra"
modprobe loop
for v in stock patched; do
    cp "$UBIKM/$v/ubi.ko" "$UBIKM/cmdlinepart/cmdlinepart.ko" "$MD/extra/"
    depmod -a
    head -n -1 $SNIP > /tmp/snip-setup.sh
    tail -n 1 $SNIP > /tmp/snip-last.sh
    if bash -e /tmp/snip-setup.sh > /tmp/snip-$v.log 2>&1; then
        pass "$v: changelog reproducer setup lines all succeed"
    else
        fail "$v: changelog reproducer setup failed"; sed 's/^/INFO   /' /tmp/snip-$v.log
    fi
    grep -q '^mtd1: .*"ubi-ro"' /proc/mtd && [ $(( $(cat /sys/class/mtd/mtd1/flags) & 0x400 )) -eq 0 ] &&
        pass "$v: mtd1 is ubi-ro, write-protected" || fail "$v: mtd1 is not the read-only ubi-ro"
    n0=$(dmesg | wc -l)
    bash /tmp/snip-last.sh > /tmp/snip-last-$v.log 2>&1; rc=$?
    dmesg | tail -n +$((n0 + 1)) | grep -E 'ubi[0-9]*( error)?:|UBI error' | sed "s/^/INFO $v kernel: /"
    sed "s/^/INFO $v: /" /tmp/snip-last-$v.log
    if [ $v = stock ]; then
        [ $rc -ne 0 ] && dmesg | tail -n +$((n0 + 1)) | grep -q 'error -30' &&
            pass "stock: changelog reproducer's last line fails with -EROFS" ||
            fail "stock: changelog reproducer's last line did not fail with -EROFS (rc $rc)"
    else
        [ $rc -eq 0 ] && [ -e /sys/class/ubi/ubi0 ] &&
            pass "patched: changelog reproducer's last line attaches ubi0" ||
            fail "patched: changelog reproducer's last line failed (rc $rc)"
    fi
    rmmod ubi block2mtd cmdlinepart 2>/dev/null
    losetup -d /dev/loop0
    rm -f /tmp/ubi.img
done
if dmesg | grep -qE 'WARNING:|BUG:|Oops'; then
    dmesg | grep -E 'WARNING:|BUG:|Oops' | head -5 | sed 's/^/INFO   kernel: /'
    fail "kernel warnings"
else
    pass "no kernel warnings"
fi
dmesg > /out/dmesg.txt
echo "SUMMARY pass=$P fail=$F"
sync
sleep 1
echo o > /proc/sysrq-trigger
sleep 30
