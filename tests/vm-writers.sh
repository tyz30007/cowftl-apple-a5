#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# vm-writers.sh - files that say in every 4 KiB what they are, written, synced and read back cold by two programs on ext4 on
# cowftl, long enough to go round the flash several times.  In v6 as deployed, writes failed with ENOSPC there, and some of
# those failures were never reported: fsync said the data was safe.
#   make kmod && GUEST=vm-writers.sh tests/vmtest.sh SECONDS      PID 1 in vmtest.sh's guest
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run; mount -t tmpfs tmpfs /tmp; mkdir -p /out /mnt/c; ln -sf /proc/self/fd /dev/fd
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
exec > >(tee -a /out/guest.log) 2>&1
D=$(cd "$(dirname "$0")" && pwd); C=$COWFTL_SRC; SECS=${CUTS:-60}
finish() { dmesg > /out/dmesg.log; echo "SUMMARY $*"; sync; sleep 1; echo o > /proc/sysrq-trigger; sleep 5; }
for m in mtd ext4 lz4_compress lz4_decompress; do modprobe $m 2> /dev/null; done
insmod "$C/cowftl_simmtd.ko" name=sim page_size=16384 ppb=128 nblocks=128 && insmod "$C/cowftl.ko" mtd=sim format=sim || { dmesg | tail; finish load; }
for _ in $(seq 50); do [ -b /dev/cowftl0 ] && break; sleep .1; done; mkfs.ext4 -q -F /dev/cowftl0 && mount -o noatime,discard /dev/cowftl0 /mnt/c || finish mount
grep . /sys/module/cowftl/parameters/* 2> /dev/null | sed 's/.*parameters.//' | tr '\n' ' '; echo
touch /tmp/run; : > /tmp/err; mkdir /mnt/c/c; for i in $(seq 40); do head -c $((RANDOM * 6)) /dev/urandom > /mnt/c/c/$i; done; sync; (cd /mnt/c/c && sha256sum * > /tmp/sums)
for w in 2 3; do python3 "$D/vm_writer.py" $w /mnt/c & done
while [ -e /tmp/run ]; do (cd /mnt/c/c && sha256sum -c --quiet /tmp/sums) >> /tmp/err 2>&1; done &
sleep "$SECS"; rm /tmp/run; wait; mount -t debugfs none /sys/kernel/debug; cat /sys/kernel/debug/cowftl/stats
echo "INFO written $(cat /tmp/n?), wrong or failed: $(wc -l < /tmp/err)"; cut -c1-300 /tmp/err | head -12
dmesg | grep -i 'cowftl\|journal' | grep -v 'GUEST\|COWFTL_SRC\|Buffer I/O' | tail -8
echo "INFO NAND rules broken: $(cat /sys/module/cowftl_simmtd/parameters/violations)"
if [ -s /tmp/err ] || ! cat /tmp/n2 /tmp/n3 > /dev/null; then finish "pass=0 fail=1"; else finish "pass=1 fail=0"; fi
