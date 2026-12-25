#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# vm-syncwrites.sh - power cuts under small synced writes of data that does not compress, straight to a nearly full
# volume: what a database would send.  Commits then fall due while GC copies, with more live in the log than the inline
# cache holds.  The ext4 rounds (vm-powerloss.sh) hardly ever get there: at their commits nearly all of it is in the cache.
#   make kmod && GUEST=vm-syncwrites.sh SEED=n tests/vmtest.sh ROUNDS           PID 1 in vmtest.sh's guest
#   KAPPEND="FILL=70 KOPTS=memdelta_max=4160": 70 instead of 85 percent full, and commits about four times as often
#   KAPPEND="LOGFAIL=1": in every round a log page fails while sectors are being mapped
# With v6 as deployed ("Commits inside GC" in the README) most rounds fail with that memdelta_max, and 3 of 30 without it.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run; mount -t tmpfs tmpfs /tmp; mkdir -p /out; ln -sf /proc/self/fd /dev/fd
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
mount -t debugfs none /sys/kernel/debug
exec > >(tee -a /out/guest.log) 2>&1
finish() { dmesg > /out/dmesg.txt; echo "SUMMARY $*"; sync; sleep 1; echo o > /proc/sysrq-trigger; sleep 5; }
for m in mtd lz4_compress lz4_decompress; do modprobe $m 2> /dev/null; done
insmod "$COWFTL_SRC/cowftl_simmtd.ko" name=sim page_size=16384 ppb=128 nblocks=128 seed="${SEED:-6}" || finish "pass=0 fail=1"
echo "INFO kernel $(uname -r), $(sha256sum "$COWFTL_SRC/cowftl.ko" | cut -c1-16), ${FILL:-85}% full, seed ${SEED:-6}"
python3 "$(dirname "$0")/vm_syncwriter.py" "${CUTS:-10}" "${SEED:-6}" "${FILL:-85}" "${LOGFAIL:-0}" > >(tee /tmp/rounds) 2>&1
rc=$?
echo "INFO NAND rules broken: $(cat /sys/module/cowftl_simmtd/parameters/violations)"
w=$(dmesg | grep -cE 'WARNING:|BUG:|Oops|INFO: task .* blocked')
[ "$w" = 0 ] || echo "FAIL $w kernel warnings"
p=$(grep -c '^PASS' /tmp/rounds); f=$(grep -c '^FAIL' /tmp/rounds)
[ $rc = 0 ] && [ "$w" = 0 ] || f=$((f > 0 ? f : 1))
finish "pass=$p fail=$f"
