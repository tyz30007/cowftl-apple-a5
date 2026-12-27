#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# vm-gather.sh - cowftl collects the flash pages of all waiting reads into one batch (ftl_blk.c, "gather").  Is every sector right, whatever
# goes on beside it: writes, trims, flushes, GC, commits, the switch turned off and on, the volume detached under load, files through the page
# cache?  Up to 48 readers and 16 writers; gather_stress.c judges every sector that is read.  On simulated flash, in the VM:
#   make kmod && GUEST=vm-gather.sh tests/vmtest.sh [SECS]      SECS for each of its rounds (10)
#   KAPPEND="COWFTL_KO=/path/x.ko"                              another module; tests/gather-breaks.sh runs it on some with a mistake in them
# Not in here: bit flips and flash reads that fail.  `make test` has them for the part below the block driver (gather, batch_flips).
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run; mount -t tmpfs tmpfs /tmp; mkdir -p /out /mnt/c; ln -sf /proc/self/fd /dev/fd
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out; mount -t debugfs none /sys/kernel/debug
exec > >(tee -a /out/guest.log) 2>&1
P=0; F=0; SECS=${CUTS:-10}; SEED=${SEED:-6}; KO=${COWFTL_KO:-$COWFTL_SRC/cowftl.ko}; STRESS=/tmp/gather_stress
pass() { echo "PASS $*"; P=$((P + 1)); }; fail() { echo "FAIL $*"; F=$((F + 1)); }; info() { echo "INFO $*"; }
check() { local n=$1; shift; if "$@"; then pass "$n"; else fail "$n"; fi; }
S=/sys/kernel/debug/cowftl; G=/sys/module/cowftl/parameters/gather
ga() { sed -n "s/^gather:.* $1 \([0-9]*\).*/\1/p" $S/stats; }		# batches, pages, requests
st() { grep -o "\b$1 [0-9]*" $S/stats | head -1 | grep -o '[0-9]*$'; }
clean() { e2fsck -fn /dev/cowftl0 > /tmp/fsck 2>&1; }
own() { grep -q 'tree ok (0)' $S/check && grep -q 'counts ok (0)' $S/check; }
finish() { dmesg > /out/dmesg.txt; echo "SUMMARY gather pass=$P fail=$F"; sync; sleep 1; echo o > /proc/sysrq-trigger; sleep 5; }
trap finish EXIT
# a crash or a request that never comes back must end the test, not the patience of whoever waits for it
(w='still running: was a request lost?'
for _ in $(seq $((SECS * 10 + 150))); do
    sleep 1; ! k=$(dmesg | grep -m1 -oE 'BUG: .*|Oops: .*|general protection.*') || { w="the kernel crashed: $k"; break; }
done
echo "FAIL $w"; dmesg > /out/dmesg.txt; echo "SUMMARY gather pass=$P fail=1"; sync; echo o > /proc/sysrq-trigger) &
for m in mtd ext4 lz4_compress lz4_decompress; do modprobe $m 2> /dev/null; done
gcc -O2 -static -pthread -o $STRESS "$(dirname "$0")/gather_stress.c" || { fail "gather_stress doesn't build"; exit; }
insmod "$COWFTL_SRC/cowftl_simmtd.ko" name=apple-nand-raw page_size=16384 ppb=128 nblocks="${NB:-128}" seed="$SEED" || { fail simmtd; exit; }
attach() { insmod "$KO" mtd=apple-nand-raw "$@" || return 1; for _ in $(seq 50); do [ -b /dev/cowftl0 ] && return 0; sleep .1; done; return 1; }
attach format=apple-nand-raw || { fail attach; dmesg | tail -5; exit; }
[ -e $G ] || { fail "no gather in this module"; exit; }
size=$(($(cat /sys/block/cowftl0/size) / 8)); N=$((size * ${FULL:-95} / 100))
info "kernel $(uname -r), $(nproc) CPUs, $(basename "$KO") $(sha256sum "$KO" | cut -c1-16), $N sectors of $size, $(st 'up to') pages in a batch at most, seed $SEED"

round() {	# NAME READERS WRITERS [raw: data that doesn't compress, so that GC has to run]
    local b0=$(ga batches) p0=$(ga pages) q0=$(ga requests) r r2 k
    r=$($STRESS run /dev/cowftl0 $N $SECS $2 $3 "$(printf %u $((SEED++ | (${4:+1}0 << 62))))" /tmp/state 2> /tmp/err); k=$?
    [ -z "$AFTER" ] || $AFTER	# reading it back is judged without what the round had going on beside it
    B=$(($(ga batches) - b0)); PG=$(($(ga pages) - p0)); Q=$(($(ga requests) - q0))
    head -6 /tmp/err; info "$1: $r; $B batches, $((PG * 10 / (B ? B : 1)))/10 pages and $((Q * 10 / (B ? B : 1)))/10 requests each"
    check "$1: every sector read was right" [ $k = 0 ]
    check "$1: no read failed" [ "$(sed 's/.*failed \([0-9]*\).*/\1/' <<< "$r")" = 0 ]
    r2=$($STRESS verify /dev/cowftl0 /tmp/state 2>&1 | tail -1); check "$1: all of it read back ($r2)" [ "${r2##* }" = 0 ]
}
round "reads and writes" 24 4
check "batches were full enough to test anything" [ $((PG * 10 / (B ? B : 1))) -ge 30 -a $((Q * 10 / (B ? B : 1))) -ge 20 ]
round "reads, little beside them" 48 1
round "one reader" 1 2
c0=$(st commits); g0=$(st 'gc data'); round "mostly writes" 8 16 raw
check "GC ran ($(($(st 'gc data') - g0)) blocks), and so did commits ($(($(st commits) - c0)))" [ $(($(st 'gc data') - g0)) -gt 5 -a $(($(st commits) - c0)) -gt 2 ]
calm() { touch /tmp/enough; wait $BESIDE; }
(while [ ! -e /tmp/enough ]; do echo 0 > $G; sleep .0$((RANDOM % 9 + 1)); echo 1 > $G; sleep .0$((RANDOM % 9 + 1)); done; echo 1 > $G) & BESIDE=$!
AFTER=calm round "the switch turned off and on" 24 4 raw
info "reads answered without the lock while a commit ran: $(st mvcc_rd)"

$STRESS run /dev/cowftl0 $N 3 24 4 $((SEED++)) /tmp/state > /dev/null 2>&1; rmmod cowftl; check "detached right after a load" [ ! -b /dev/cowftl0 ]
check "attached again" attach; r=$($STRESS verify /dev/cowftl0 /tmp/state 2>&1 | tail -1); check "nothing lost ($r)" [ "${r##* }" = 0 ]

# files, through the page cache: read-ahead, and several readers at once
mkfs.ext4 -q -F /dev/cowftl0 && mount -o noatime,discard /dev/cowftl0 /mnt/c || { fail ext4; exit; }
mkdir /mnt/c/d; for i in $(seq 160); do if [ $((i % 3)) = 0 ]; then head -c $((RANDOM * 12)) /dev/urandom; else head -c $((RANDOM * 6)) /dev/urandom | base64; fi > /mnt/c/d/$i; done; sync
(cd /mnt/c/d && sha256sum * > /tmp/sums)
for i in $(seq 6); do
    echo 3 > /proc/sys/vm/drop_caches; echo $((4 << i % 6)) > /sys/block/cowftl0/queue/read_ahead_kb
    (cd /mnt/c/d && cut -c67- /tmp/sums | xargs -P 8 -n 5 cat > /dev/null; sha256sum -c --quiet /tmp/sums) >> /tmp/bad 2>&1 &
    w=$!; while kill -0 $w 2> /dev/null; do head -c $((RANDOM * 20)) /dev/urandom > /mnt/c/w$((RANDOM % 9)); sync -f /mnt/c; rm -f /mnt/c/w$((RANDOM % 9)); done; wait $w
done
check "160 files read back right, six times, beside a writer" [ ! -s /tmp/bad ]; head -3 /tmp/bad
umount /mnt/c; check "e2fsck finds nothing" clean
check "cowftl's own check" own; grep '^gather' $S/stats | sed 's/^/INFO /'
rmmod cowftl; check "module gone" [ ! -e /sys/module/cowftl ]
check "0 NAND rules broken" [ "$(cat /sys/module/cowftl_simmtd/parameters/violations)" = 0 ]
dmesg | grep -E 'BUG|WARNING|Oops|KASAN|deadlock|circular|EXT4-fs.*error|hung task|blocked for|INFO: ' | grep -vi 'command line' | head -5 > /tmp/k
if [ -s /tmp/k ]; then cat /tmp/k; fail "kernel log"; else pass "kernel log clean"; fi
