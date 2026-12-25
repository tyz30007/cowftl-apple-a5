#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# vm-cuts.sh - the rounds of cut_drive.py and ipad-cuts.py in the VM, before anybody holds down a button for them.  The
# simulated flash loses its power after 10 to 10,000 programs and erases, counted from when GC has started.
#   make kmod && GUEST=vm-cuts.sh SEED=n tests/vmtest.sh ROUNDS                                  on a new volume
#   GUEST=vm-cuts.sh SEED=n KAPPEND="IMG=/full/path/DUMP" tests/vmtest.sh ROUNDS                 on a dump of the iPad's raw area
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run; mount -t tmpfs tmpfs /tmp; mkdir -p /out; ln -sf /proc/self/fd /dev/fd
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
mount -t debugfs none /sys/kernel/debug
exec > >(tee -a /out/guest.log) 2>&1
finish() { dmesg > /out/dmesg.txt; echo "SUMMARY $*"; sync; sleep 1; echo o > /proc/sysrq-trigger; sleep 5; }
for m in mtd lz4_compress lz4_decompress ext4; do modprobe $m 2> /dev/null; done
insmod "$COWFTL_SRC/cowftl_simmtd.ko" name=apple-nand-raw page_size=16384 ppb=128 nblocks=128 seed="${SEED:-6}" || finish "pass=0 fail=1"
if [ -n "$IMG" ]; then
    python3 - "$IMG" << 'E' || finish "pass=0 fail=1"
import os, sys
P, fd = 16384, os.open('/dev/mtd0', os.O_RDWR)
with open(sys.argv[1], 'rb') as img:
    for i in range(128 * 128):          # pages that read as erased stay erased
        b = img.read(P)
        if b.count(0xff) != P:
            os.pwrite(fd, b, i * P)
E
else
    insmod "$COWFTL_SRC/cowftl.ko" mtd=apple-nand-raw format=apple-nand-raw && mkfs.ext4 -q -O fast_commit /dev/cowftl0 && rmmod cowftl
fi
export VM=1 KO="$COWFTL_SRC/cowftl.ko" SEED="${SEED:-6}" KOPTS
echo "INFO kernel $(uname -r), cowftl.ko $(sha256sum "$KO" | cut -c1-16), seed $SEED"
drive() { python3 "$(dirname "$0")/cut_drive.py" /tmp/cuts "$1"; }
h=$((${CUTS:-10} / 2))
{
    drive $h
    rm -f /tmp/cuts/{verify-$h.log,model-$h.json}   # as if the PC had died after that cut, before it could look
    drive "${CUTS:-10}" && drive "${CUTS:-10}"      # the third has nothing to do but to compare
} 2>&1 | sed -E 's/^([0-9:]+) (PASS|FAIL)/\2 \1/; s/^([0-9:]+ )/INFO \1/' | tee /tmp/said
cp /tmp/cuts/ledger.txt /out/; cp /tmp/cuts/round-[0-9]*.log /tmp/cuts/verify-[0-9]*.log /out/ 2> /dev/null
p=$(grep -c '^PASS' /tmp/said); f=$(grep -c '^FAIL' /tmp/said)
[ "$(grep -c 'DONE:' /tmp/said)" = 3 ] || { f=$((f > 0 ? f : 1)); dd if=/dev/mtd0 of=/out/medium.img bs=2M 2> /dev/null; }   # the flash, for a look
v=$(cat /sys/module/cowftl_simmtd/parameters/violations); w=$(dmesg | grep -cE 'WARNING:|BUG:|Oops|INFO: task .* blocked')
[ "$v$w" = 00 ] || { echo "FAIL $v NAND rules broken, $w kernel warnings"; f=$((f + 1)); }
finish "pass=$p fail=$f"
