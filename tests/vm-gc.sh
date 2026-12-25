#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# vm-gc.sh - ipad-gc.py on a dump of the iPad's raw area, in the VM: before that test runs on the iPad, and afterwards on a dump
# taken with its files still there (what a power cut at that moment would have left).
#   ssh root@10.55.0.2 'dd if=/dev/mtd1 bs=2M' > DUMP                                     (reads only; mtd1 = apple-nand-raw)
#   GUEST=vm-gc.sh SEED=n KAPPEND="IMG=/full/path/DUMP" tests/vmtest.sh 150               run with 150 MB, attach again, verify
#   GUEST=vm-gc.sh SEED=n KAPPEND="IMG=/full/path/DUMP MODEL=/full/path/MODEL" tests/vmtest.sh    verify only
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run; mount -t tmpfs tmpfs /tmp; mkdir -p /out /tmp/m; ln -sf /proc/self/fd /dev/fd
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
mount -t debugfs none /sys/kernel/debug
exec > >(tee -a /out/guest.log) 2>&1
p=0; f=0
ok() { if eval "$2"; then p=$((p + 1)); echo "PASS $1"; else f=$((f + 1)); echo "FAIL $1"; fi; }
finish() { dmesg > /out/dmesg.txt; echo "SUMMARY pass=$p fail=$f"; sync; sleep 1; echo o > /proc/sysrq-trigger; sleep 5; }
D=/sys/kernel/debug/cowftl; GC="$(dirname "$0")/ipad-gc.py"; T=/tmp/m/.gc-test
attach() { insmod "$COWFTL_SRC/cowftl.ko" mtd=apple-nand-raw $KOPTS && mount -o noatime,discard /dev/cowftl0 /tmp/m; }
detach() { umount /tmp/m && rmmod cowftl; }
sums() { echo 3 > /proc/sys/vm/drop_caches; (cd /tmp/m && find . -xdev -type f ! -path './.gc-test/*' -exec sha256sum {} + | sort -k2); }
sound() { grep -q 'tree ok.*counts ok' <<< "$(tr '\n' ' ' < $D/check)"; }

for m in mtd lz4_compress lz4_decompress ext4; do modprobe $m 2> /dev/null; done
insmod "$COWFTL_SRC/cowftl_simmtd.ko" name=apple-nand-raw page_size=16384 ppb=128 nblocks=128 || finish
python3 - "$IMG" << 'E' || finish
import os, sys
P, fd = 16384, os.open('/dev/mtd0', os.O_RDWR)
with open(sys.argv[1], 'rb') as img:
    for i in range(128 * 128):          # pages that read as erased stay erased
        b = img.read(P)
        if b.count(0xff) != P:
            os.pwrite(fd, b, i * P)
E
echo "INFO kernel $(uname -r), cowftl.ko $(sha256sum "$COWFTL_SRC/cowftl.ko" | cut -c1-16)"
ok "attaches and mounts" attach
sums > /out/files.txt
image() { sync; echo 3 > /proc/sys/vm/drop_caches; dd if=/dev/cowftl0 of="$1" bs=1M 2> /dev/null; }
if [ -n "$MODEL" ]; then
    ok "verify" "python3 '$GC' verify $T '${SEED:-6}' '$MODEL'"
else
    image /tmp/before.img
    ok "run" "python3 '$GC' run $T '${SEED:-6}' '${CUTS:-150}' /out/model.json"
    cp $D/stats /out/stats.txt
    ok "detaches" detach
    ok "attaches again" attach
    ok "verify" "python3 '$GC' verify $T '${SEED:-6}' /out/model.json"
    ok "the files that were there" "[ \"\$(sums)\" = \"$(cat /out/files.txt)\" ]"
    rm -r $T
    image /tmp/after.img
    ok "gc_diff" "python3 '$(dirname "$0")/gc_diff.py' /tmp/before.img /tmp/after.img"
fi
ok "tree and accounting" sound
sums > /dev/null; umount /tmp/m
ok "e2fsck finds nothing" "e2fsck -fn /dev/cowftl0 > /out/fsck.txt 2>&1"
ok "detaches" "rmmod cowftl"
ok "NAND rules" "[ $(cat /sys/module/cowftl_simmtd/parameters/violations) = 0 ]"
ok "no kernel warnings" "! dmesg | grep -E 'WARNING:|BUG:|Oops|EXT4-fs.*error|cowftl: .*(fail|corrupt)'"
finish
