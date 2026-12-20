#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# ipad-fsbench.sh - the UBIFS root against ext4 on cowftl, the same operations on
# both, interleaved (odd reps UBIFS first, even reps cowftl first). Runs on the
# iPad from tmpfs:
#   B=/tmp/fsbench REPS=5 setsid sh /tmp/fsbench/ipad-fsbench.sh </dev/null >/dev/null 2>&1 &
# and writes $LOG (default $B/run.log; refuses to reuse one). Needs $B/fsbench
# (tests/fsbench.c, static ARMv7), cowftl loaded and /mnt/cf free.
#
# Per rep and file system, every read after `fsbench cold` (page cache, slab
# caches and apple_mtd's read caches emptied):
#   rand_*  MIB MiB of data that does not compress: write+fsync, read, RN random 4 KiB reads
#   elf_*   the first MIB MiB of $SRC (a real shared library, compresses): the same three
#   small_fsync  N new 4 KiB files, fsync each     append_sync  N 4 KiB appends, fdatasync each
#   lib_*   the files one running app maps ($LIBSET_OF, default waybar): unpack from
#           tmpfs + syncfs, read every file, stat every file
# Only files under $U (UBIFS) and $C/fsbench (cowftl) are created, and removed after
# each rep; cowftl gets an fstrim after each of its passes. The volume's own files are
# not touched: their count is compared at the end, then e2fsck -fn.
set -u
B=${B:-/tmp/fsbench}
LOG=${LOG:-$B/run.log}
REPS=${REPS:-5}
MIB=${MIB:-16}
N=${N:-200}
RN=${RN:-512}
SRC=${SRC:-/usr/local/lib/sgx-mesa/lib/libgallium-26.1.8.so}
LIBSET_OF=${LIBSET_OF:-waybar}
U=/root/fsbench-ubifs
C=/mnt/cf
F=$B/fsbench
FAILS=0

( set -C; : > "$LOG" ) 2>/dev/null || { echo "REFUSED: $LOG exists" >&2; exit 2; }
exec >> "$LOG" 2>&1
say() { echo "$(cut -d' ' -f1 /proc/uptime) $*"; }
die() { say "ABORT: $*"; exit 1; }

[ -x "$F" ] || die "$F missing"
grep -q '^cowftl ' /proc/modules || die "cowftl not loaded"
[ -b /dev/cowftl0 ] || die "/dev/cowftl0 missing"
awk -v m="$C" '$5 == m {f=1} END {exit !f}' /proc/self/mountinfo && die "$C is already mounted"
[ -e "$U" ] && die "$U exists (an earlier run's leftovers?)"
[ -f "$SRC" ] || die "$SRC missing"

MOUNTED=0
cleanup() {
    rm -rf "$U" "$C/fsbench" 2>/dev/null
    [ $MOUNTED = 1 ] && { sync; umount "$C" && say "unmounted $C"; }
}
trap cleanup EXIT

# the app library set, packed in tmpfs
pid=$(pidof "$LIBSET_OF" | cut -d' ' -f1)
[ -n "$pid" ] || die "$LIBSET_OF is not running"
awk '$6 ~ /^\// {print $6}' /proc/$pid/maps | sort -u | while read -r f; do [ -f "$f" ] && echo "$f"; done > $B/libset.list
LIBN=$(wc -l < $B/libset.list)
LIBBYTES=0; while read -r f; do LIBBYTES=$((LIBBYTES + $(stat -c %s "$f"))); done < $B/libset.list
tar -cf $B/libset.tar -T $B/libset.list 2>/dev/null || die "tar of the library set"
say "libset: $LIBSET_OF (pid $pid) maps $LIBN files, $LIBBYTES bytes"

mount -t ext4 -o noatime /dev/cowftl0 "$C" || die "mount /dev/cowftl0"	# noatime, as the root
MOUNTED=1
ENTRIES0=$(ls -A "$C" | wc -l)
[ -e "$C/fsbench" ] && die "$C/fsbench exists"
free_kb=$(df -k "$C" | awk 'NR==2 {print $4}')
[ $((free_kb * 1024)) -gt $((LIBBYTES + 8 * 1048576)) ] || die "only $free_kb KiB free on $C"
fstrim "$C" 2>&1 | sed 's/^/fstrim: /'

say "ENV $(uname -v); $(uptime)"
say "ENV governor $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null) freq $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq 2>/dev/null)"
say "ENV $(grep ' / ' /proc/mounts)"
say "ENV $(grep " $C " /proc/mounts); entries $ENTRIES0; free ${free_kb} KiB"
say "ENV rcache slots $(cat /sys/module/apple_ftl/parameters/mtd_rcache_slots 2>/dev/null); $(free -k | sed -n 2p)"
say "ENV REPS=$REPS MIB=$MIB N=$N RN=$RN SRC=$SRC"
grep -E '^(volume|blocks|prog|erases|wear)' /sys/kernel/debug/cowftl/stats | sed 's/^/COWFTL start: /'

cold() {
    o=$("$F" cold 2>&1) || { say "FAIL cold: $o"; FAILS=$((FAILS + 1)); }
}
one() {  # one LABEL CMD...: run, tag its RESULT line with fs/rep/label
    label=$1; shift
    o=$("$@" 2>&1); rc=$?
    echo "$o" | sed "s/^RESULT /RESULT fs=$fs rep=$rep w=$label /"
    [ $rc = 0 ] || { say "FAIL fs=$fs rep=$rep w=$label rc=$rc"; FAILS=$((FAILS + 1)); }
}

bench_fs() {
    fs=$1; D=$2; rep=$3
    mkdir "$D" || { say "FAIL mkdir $D"; FAILS=$((FAILS + 1)); return; }
    sync
    one rand_write "$F" seqwrite "$D/rand.bin" "$MIB"
    cold; one rand_read "$F" seqread "$D/rand.bin"
    cold; one rand_4k "$F" randread "$D/rand.bin" "$RN" "$rep"
    rm -f "$D/rand.bin"; sync
    one elf_write "$F" seqwrite "$D/elf.bin" "$MIB" "$SRC"
    cold; one elf_read "$F" seqread "$D/elf.bin"
    cold; one elf_4k "$F" randread "$D/elf.bin" "$RN" "$rep"
    rm -f "$D/elf.bin"; sync
    mkdir "$D/small"; one small_fsync "$F" smallfiles "$D/small" "$N" 4096
    rm -rf "$D/small"; sync
    one append_sync "$F" appendsync "$D/append.bin" "$N" 4096
    rm -f "$D/append.bin"; sync
    mkdir "$D/lib"; sync
    one lib_write "$F" run unpack "tar -xf $B/libset.tar -C $D/lib && sync -f $D/lib"
    cold; one lib_read "$F" run readall "find $D/lib -type f -exec cat {} + | wc -c > $B/lib_bytes"
    got=$(cat $B/lib_bytes 2>/dev/null)
    [ "$got" = "$LIBBYTES" ] || { say "FAIL fs=$fs rep=$rep lib_read: $got bytes, expected $LIBBYTES"; FAILS=$((FAILS + 1)); }
    cold; one lib_stat "$F" run statall "find $D/lib -exec stat -c %s {} + > /dev/null"
    rm -rf "$D"; sync
    if [ "$fs" = cowftl ]; then
        fstrim "$C" >/dev/null 2>&1
        grep -E '^(blocks|prog|erases|inline)' /sys/kernel/debug/cowftl/stats | sed "s/^/COWFTL rep $rep: /"
    fi
}

rep=1
while [ $rep -le "$REPS" ]; do
    if [ $((rep % 2)) = 1 ]; then
        bench_fs ubifs "$U" $rep; bench_fs cowftl "$C/fsbench" $rep
    else
        bench_fs cowftl "$C/fsbench" $rep; bench_fs ubifs "$U" $rep
    fi
    say "rep $rep done, fails so far $FAILS"
    rep=$((rep + 1))
done

grep -E '^(volume|blocks|prog|erases|wear|replayed|inline)' /sys/kernel/debug/cowftl/stats | sed 's/^/COWFTL end: /'
ENTRIES1=$(ls -A "$C" | wc -l)
[ "$ENTRIES1" = "$ENTRIES0" ] || { say "FAIL entries on $C: $ENTRIES0 before, $ENTRIES1 after"; FAILS=$((FAILS + 1)); }
cleanup; MOUNTED=0; trap - EXIT
awk -v m="$C" '$5 == m {f=1} END {exit !f}' /proc/self/mountinfo && die "$C still mounted: no e2fsck"
fsck=$(e2fsck -fn /dev/cowftl0 2>&1); rc=$?
echo "$fsck" | tail -1 | sed 's/^/E2FSCK: /'
[ $rc = 0 ] || { say "FAIL e2fsck rc=$rc"; FAILS=$((FAILS + 1)); }
rm -f $B/libset.tar
say "DONE fails=$FAILS entries=$ENTRIES1"
