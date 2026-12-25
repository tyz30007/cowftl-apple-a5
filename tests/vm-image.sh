#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# vm-image.sh - before an install: does the new module open the iPad's own volume?  Attaches a dump of the raw area in the
# VM, lists the files with their hashes, then writes until GC has run over that volume, and attaches it once more.
#   ssh root@10.55.0.2 'dd if=/dev/mtd1 bs=2M' > DUMP                                     (reads only; mtd1 = apple-nand-raw)
#   make kmod && GUEST=vm-image.sh KAPPEND="IMG=/full/path/to/DUMP" tests/vmtest.sh      PID 1 in vmtest.sh's guest
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run; mount -t tmpfs tmpfs /tmp; mkdir -p /out /tmp/m; ln -sf /proc/self/fd /dev/fd
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
mount -t debugfs none /sys/kernel/debug
exec > >(tee -a /out/guest.log) 2>&1
p=0; f=0
ok() { if eval "$2"; then p=$((p + 1)); echo "PASS $1"; else f=$((f + 1)); echo "FAIL $1"; fi; }
finish() { dmesg > /out/dmesg.txt; echo "SUMMARY pass=$p fail=$f"; sync; sleep 1; echo o > /proc/sysrq-trigger; sleep 5; }
D=/sys/kernel/debug/cowftl
attach() { insmod "$COWFTL_SRC/cowftl.ko" mtd=apple-nand-raw $KOPTS && mount -o noatime,discard /dev/cowftl0 /tmp/m; }
detach() { umount /tmp/m && rmmod cowftl; }
sums() { echo 3 > /proc/sys/vm/drop_caches; (cd /tmp/m && find . -xdev -type f ! -path './vmtest/*' -exec sha256sum {} + | sort -k2); }
sound() { grep -q 'tree ok.*counts ok' <<< "$(tr '\n' ' ' < $D/check)"; }

for m in mtd lz4_compress lz4_decompress ext4; do modprobe $m 2> /dev/null; done
insmod "$COWFTL_SRC/cowftl_simmtd.ko" name=apple-nand-raw page_size=16384 ppb=128 nblocks=128 || finish
python3 - "$IMG" << 'E' || finish
import os, sys
P, fd, n = 16384, os.open('/dev/mtd0', os.O_RDWR), 0
with open(sys.argv[1], 'rb') as img:
    for i in range(128 * 128):          # pages that read as erased stay erased
        b = img.read(P)
        if b.count(0xff) != P:
            n += os.pwrite(fd, b, i * P) == P
print(f'INFO {n} of {128 * 128} pages programmed')
E
echo "INFO kernel $(uname -r), cowftl.ko $(sha256sum "$COWFTL_SRC/cowftl.ko" | cut -c1-16)"
ok "attaches and mounts" attach
ok "tree and accounting" sound
grep -E '^(volume|blocks|memdelta)' $D/stats | sed 's/^/INFO /'
sums | tee /out/files.txt | sed 's/^/INFO /'
dmesg | grep -q 'EXT4-fs.*recovery' && echo "INFO ext4 replayed its journal: right for a dump of a mounted volume, wrong after a clean detach"
ok "no complaints" "! dmesg | grep -E 'EXT4-fs.*(error|warning)|cowftl: .*(fail|corrupt)|replay needs'"

mkdir /tmp/m/vmtest
for r in $(seq 1 "${CUTS:-6}"); do        # 60 MB at a time, half of it does not compress
    rm -f /tmp/m/vmtest/*
    for i in $(seq 1 60); do
        { head -c 512K /dev/urandom; seq -f "%.0f round $r file $i" 1 22000 | head -c 512K; } > "/tmp/m/vmtest/$i"
        [ $((i % 7)) -gt 0 ] || sync "/tmp/m/vmtest/$i"
    done
    (cd /tmp/m/vmtest && sha256sum -- * > /tmp/want) && sync -f /tmp/m
    echo 3 > /proc/sys/vm/drop_caches
    ok "round $r: 60 files read back" "(cd /tmp/m/vmtest && sha256sum --quiet -c /tmp/want)"
done
grep -E '^(blocks|erases)' $D/stats | sed 's/^/INFO /'
[ "${CUTS:-6}" -lt 6 ] || ok "GC has run" "[ \"$(sed -n 's/.* gc data \([0-9]*\).*/\1/p' $D/stats)\" -gt 0 ]"
ok "the files that were there" "[ \"\$(sums)\" = \"$(cat /out/files.txt)\" ]"
ok "tree and accounting" sound
ok "detaches" detach
ok "attaches again" attach
ok "the files that were there" "[ \"\$(sums)\" = \"$(cat /out/files.txt)\" ]"
ok "60 files read back" "(cd /tmp/m/vmtest && sha256sum --quiet -c /tmp/want)"
ok "tree and accounting" sound
ok "NAND rules" "[ $(cat /sys/module/cowftl_simmtd/parameters/violations) = 0 ]"
ok "no kernel warnings" "! dmesg | grep -E 'WARNING:|BUG:|Oops'"
finish
