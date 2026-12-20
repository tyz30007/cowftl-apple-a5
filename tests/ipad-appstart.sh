#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# ipad-appstart.sh - cold start of a real app from each file system. waybar and the
# libraries its startup loads (ld-musl --list) are copied to the UBIFS root and to ext4
# on cowftl; `waybar --version` loads and relocates all of them, then exits. Each start
# runs after `fsbench cold`, then once more warm. pages= is the NAND pages apple_mtd
# read for that start (rcache misses). For each value in RAS, cowftl0's read_ahead_kb is
# set to it (restored at the end; the UBIFS root has no read-ahead: its bdi says 0).
#   RAS="128 16 0" REPS=5 setsid sh ipad-appstart.sh </dev/null >/dev/null 2>&1 &
# Log: $LOG (refuses to reuse one).
set -u
B=/tmp/fsbench; F=$B/fsbench; C=/mnt/cf; LOG=${LOG:-$B/appstart.log}; REPS=${REPS:-5}
RAS=${RAS:-128}
U=/root/fsbench-app; K=$C/fsbench-app
RAF=/sys/block/cowftl0/queue/read_ahead_kb
MISS=/sys/module/apple_ftl/parameters/rcache_misses
( set -C; : > "$LOG" ) 2>/dev/null || { echo "REFUSED: $LOG exists" >&2; exit 2; }
exec >> "$LOG" 2>&1
die() { echo "ABORT: $*"; exit 1; }
awk -v m="$C" '$5 == m {f=1} END {exit !f}' /proc/self/mountinfo && die "$C mounted"
[ -e "$U" ] && die "$U exists"
RA0=$(cat $RAF)
APP=/usr/bin/waybar
{ echo "$APP"; /lib/ld-musl-armhf.so.1 --list "$APP" 2>&1 | awk '$2 == "=>" && $3 !~ /ld-musl/ {print $3}'; } > $B/app.list
n=$(wc -l < $B/app.list); bytes=0
while read -r f; do bytes=$((bytes + $(stat -L -c %s "$f"))); done < $B/app.list
tar -chf $B/app.tar -T $B/app.list 2>/dev/null || die "tar"
echo "app: $APP + $((n - 1)) libraries, $bytes bytes; read_ahead_kb on cowftl0 was $RA0"
DIRS=$(sed 1d $B/app.list | while read -r f; do dirname "$f"; done | sort -u)
ldp() { for d in $DIRS; do printf '%s:' "$1$d"; done; }	# the copy's library directories
mount -t ext4 -o noatime /dev/cowftl0 $C || die mount
ENTRIES0=$(ls -A $C | wc -l)
trap 'echo $RA0 > $RAF; rm -rf $U $K; sync; umount $C' EXIT
for R in $U $K; do
    mkdir "$R" && tar -xf $B/app.tar -C "$R" && sync -f "$R" || die "unpack into $R"
    inside=$(LD_LIBRARY_PATH=$(ldp $R) /lib/ld-musl-armhf.so.1 --list $R$APP 2>&1 | grep -c "=> $R/")
    echo "$R: $inside of $((n - 1)) libraries resolve inside the copy"
    [ "$inside" = $((n - 1)) ] || die "libraries resolve outside $R"
done
start() {  # start FS ROOT REP cold|warm
    [ "$4" = cold ] && { "$F" cold > /dev/null || die "cold"; }
    m0=$(cat $MISS)
    o=$("$F" run start "LD_LIBRARY_PATH=$(ldp $2) $2$APP --version > /dev/null")
    m1=$(cat $MISS)
    echo "$o" | sed "s/^RESULT /RESULT fs=$1 ra=$ra rep=$3 w=start_$4 pages=$((m1 - m0)) /"
}
for ra in $RAS; do
    echo $ra > $RAF || die "read_ahead_kb $ra"
    rep=1
    while [ $rep -le "$REPS" ]; do
        if [ $((rep % 2)) = 1 ]; then
            start ubifs $U $rep cold; start ubifs $U $rep warm; start cowftl $K $rep cold; start cowftl $K $rep warm
        else
            start cowftl $K $rep cold; start cowftl $K $rep warm; start ubifs $U $rep cold; start ubifs $U $rep warm
        fi
        rep=$((rep + 1))
    done
done
echo $RA0 > $RAF
rm -rf $U $K; sync; fstrim $C
ENTRIES1=$(ls -A $C | wc -l)
umount $C && echo "unmounted; read_ahead_kb back to $(cat $RAF)"; trap - EXIT
rm -f $B/app.tar
echo "E2FSCK: $(e2fsck -fn /dev/cowftl0 2>&1 | tail -1)"
echo "DONE entries $ENTRIES0 -> $ENTRIES1"
