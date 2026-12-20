#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# ipad-fsdiag.sh - what one fsync costs cowftl: its counters around 200 new 4 KiB
# files with fsync each, and 200 4 KiB appends with fdatasync each, on ext4 on
# /dev/cowftl0 (mounted noatime here, unmounted again after). Runs on the iPad:
#   ssh ... 'sh -s' < tests/ipad-fsdiag.sh        (needs /tmp/fsbench/fsbench)
# Per-op averages of: flushes, data pages, log pages (and how many carried
# inline data), sectors written.
set -u
F=${F:-/tmp/fsbench/fsbench}; C=/mnt/cf; S=/sys/kernel/debug/cowftl/stats; N=${N:-200}
awk -v m="$C" '$5 == m {f=1} END {exit !f}' /proc/self/mountinfo && { echo "ABORT: $C mounted"; exit 1; }
[ -x "$F" ] || { echo "ABORT: $F missing"; exit 1; }
mount -t ext4 -o noatime /dev/cowftl0 $C || exit 1
[ -e $C/fsdiag ] && { umount $C; echo "ABORT: $C/fsdiag exists"; exit 1; }
mkdir $C/fsdiag $C/fsdiag/small || { umount $C; exit 1; }
# writes flushes data log inline
snap() {
    awk '/^user:/ {w = $5; f = $9} /^prog:/ {d = $3; l = $9} /^inline:/ {i = $4}
         END {print w, f, d, l, (i == "" ? 0 : i)}' $S
}
diff_per() {  # LABEL "before" "after"
    echo "$2 $3" | awk -v n=$N -v t="$1" '{
        printf "PEROP %s: flushes %.2f, data pages %.2f, log pages %.2f (inline %.2f), sectors written %.2f\n",
               t, ($7 - $2) / n, ($8 - $3) / n, ($9 - $4) / n, ($10 - $5) / n, ($6 - $1) / n }'
}
sync; sleep 6; sync
a=$(snap); r=$($F smallfiles $C/fsdiag/small $N 4096); b=$(snap)
echo "$r"; diff_per "new file + fsync" "$a" "$b"
sync; sleep 6; sync
a=$(snap); r=$($F appendsync $C/fsdiag/append.bin $N 4096); b=$(snap)
echo "$r"; diff_per "append + fdatasync" "$a" "$b"
rm -rf $C/fsdiag; sync; fstrim $C
umount $C && echo "unmounted"
grep -E '^inline' $S
echo "E2FSCK: $(e2fsck -fn /dev/cowftl0 2>&1 | tail -1)"
