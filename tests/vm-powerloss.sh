#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/vm-powerloss.sh - the iPad's real-power-loss rounds, many times, in KVM.
#
# Runs as the vmtest.sh guest (GUEST=vm-powerloss.sh). Everything the iPad
# runs runs here too: tests/ipad-powerloss.sh under the iPad's own userland
# (Alpine: the same busybox build and e2fsprogs, chrooted from
# build/alpine-root), cowftl on an MTD named apple-nand-raw with the iPad's
# geometry (16 KiB pages, 128 per block, 128 blocks). Differences: the kernel
# (the host's), and the cut: cowftl_simmtd stops every NAND operation after a
# random number of program/erase ops, tearing the one in flight, armed when
# the writer prints READY (the owner cuts while it writes).
#
# Histories: a fresh volume, then 1..6 rounds without discard (GC-heavy:
# deletions keep it at ~70%), then 1..3 rounds with -o discard, then fresh
# again. Each round: write until the cut, recover, the harness's own verify;
# the next round's start check (device image vs the last verify, file count)
# and its live SCAN checks stop the run at the first missing file.
#
#   make kmod && GUEST=vm-powerloss.sh tests/vmtest.sh ROUNDS
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp
mkdir -p /out
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
mount -t debugfs none /sys/kernel/debug
ln -sf /proc/self/fd /dev/fd
exec > >(tee -a /out/guest.log) 2>&1
S=$COWFTL_SRC
T=$(dirname "$GUEST_SCRIPT")
A=$ALPINE
ROUNDS=${CUTS:-20}
RANDOM=${SEED:-6}
SIMP=/sys/module/cowftl_simmtd/parameters
L=/out/rounds
P=0
F=0
pass() { echo "PASS $*"; P=$((P + 1)); }
fail() { echo "FAIL $*"; F=$((F + 1)); }
info() { echo "INFO $*"; }
in_a() { chroot "$A" /usr/bin/env PATH=/usr/sbin:/usr/bin:/sbin:/bin "$@"; }

finish() {
    dmesg > /out/dmesg.txt
    echo "SUMMARY pass=$P fail=$F"
    sync
    sleep 1
    echo o > /proc/sysrq-trigger
    sleep 30
}

# Keep the evidence: the whole medium (after power_on) and the logs.
evidence() {
    local m
    m=$(grep '"apple-nand-raw"' /proc/mtd | sed 's/^mtd\([0-9]*\):.*/\1/')
    echo 1 > $SIMP/power_on
    dd if=/dev/mtd$m of=/out/medium.img bs=1M status=none
    cp "$A"/tmp/pl/* /out/ 2>/dev/null
    info "evidence: /out/medium.img ($(du -m /out/medium.img | cut -f1) MiB), logs in $L"
}

info "kernel $(uname -r), $(nproc) cpus, rounds $ROUNDS, seed ${SEED:-6}"
info "userland $(in_a busybox | head -1), $(in_a e2fsck -V 2>&1 | head -1)"
for d in proc sys dev; do mount --rbind /$d "$A/$d"; done
mkdir -p "$A/root/cowftl-pl" "$L"
cp "$S/cowftl.ko" "$T/ipad-powerloss.sh" "$A/root/cowftl-pl/"
modprobe mtd
insmod "$S/cowftl_simmtd.ko" name=apple-nand-raw page_size=16384 ppb=128 nblocks=128 \
    seed=${SEED:-6} || { fail "cowftl_simmtd"; finish; }

new_volume() {
    rmmod cowftl 2>/dev/null
    in_a insmod /root/cowftl-pl/cowftl.ko mtd=apple-nand-raw format=apple-nand-raw &&
        sleep 1 && rmmod cowftl
}

r=0
hist=0
left=0
disc=0
while [ $r -lt "$ROUNDS" ]; do
    if [ $left = 0 ]; then
        # a new history: fresh volume, k plain rounds, then d discard rounds
        new_volume || { fail "format"; break; }
        left=$((RANDOM % 6 + 1))
        disc=$((RANDOM % 3 + 1))
        first=$((r + 1))
        hist=$((hist + 1))
        fresh=fresh
        info "history $hist: $left plain rounds, then $disc with discard"
    fi
    r=$((r + 1))
    if [ $left -gt 0 ]; then
        opt=defaults
        left=$((left - 1))
        [ $left = 0 ] && left=-$disc
    else
        opt=discard
        left=$((left + 1))
    fi
    # cut after 300..~80000 program/erase ops, log-uniform: 35 s .. 8 min on the iPad
    cut=$(awk -v u=$((RANDOM * 32768 + RANDOM)) 'BEGIN { printf "%d", 300 * exp(u / 1073741824 * log(270)) }')
    log=$L/round-$r.log
    : > "$log"
    coproc W { in_a env MOUNTOPT=$opt busybox sh /root/cowftl-pl/ipad-powerloss.sh write $r $fresh 2>&1; }
    wpid=$W_PID
    exec {wr}>&"${W[1]}" {rd}<&"${W[0]}"
    while IFS= read -r line <&$rd; do
        echo "$line" >> "$log"
        case $line in
        READY*) echo "$cut" > $SIMP/cut_after ;;
        ACKREQ*) echo "ACK ${line#ACKREQ }" >&$wr ;;
        esac
    done
    exec {wr}>&- {rd}<&-
    wait $wpid
    rc=$?
    fresh=
    hdr=$(grep -E '^(IMG|FILES_AT_START|AT_VERIFY|READY)' "$log" | tr '\n' ' ')
    if grep -qE '^(VANISHED|ABORT)' "$log"; then
        fail "round $r ($opt): $(grep -E '^(VANISHED|ABORT)' "$log") | $hdr"
        evidence
        break
    fi
    if ! grep -q 'dead=1' $SIMP/cut_after; then
        fail "round $r: writer ended (rc $rc) before the cut: $(grep -E '^ERR' "$log" | head -2)"
        evidence
        break
    fi
    in_a umount -l /tmp/pl/mnt 2>/dev/null
    rmmod cowftl 2>/dev/null || { sleep 2; rmmod cowftl; }
    echo 1 > $SIMP/power_on
    python3 "$T/pl_expect.py" $(seq -f "$L/round-%g.log" "$first" "$r") > "$A/tmp/pl/expect.txt"
    in_a busybox sh /root/cowftl-pl/ipad-powerloss.sh verify /tmp/pl/expect.txt > "$L/verify-$r.log" 2>&1
    v=$(grep -E '^(ATTACH_OK|FSCK|FILES|ON_DISK)' "$L/verify-$r.log" | tr '\n' ' ')
    synced=$(grep -c '^SYNCED' "$log")
    if grep -q '^FILES .* bad=0$' "$L/verify-$r.log" && grep -q '^FSCK rc=0 ' "$L/verify-$r.log" &&
       grep -q '^RMMOD_OK' "$L/verify-$r.log"; then
        pass "round $r ($opt, cut $cut ops, $synced synced): $v"
    else
        fail "round $r ($opt, cut $cut ops, $synced synced): $v"
        grep -E '^(BAD|ERR|KMSG)' "$L/verify-$r.log" | head -12 | sed 's/^/INFO   /'
        evidence
        break
    fi
    [ "$(cat $SIMP/violations)" = 0 ] || { fail "NAND rule violations: $(cat $SIMP/violations)"; break; }
done
dmesg | grep -E 'WARNING:|BUG:|Oops|INFO: task .* blocked' | head -5 | sed 's/^/INFO   /'
[ "$(dmesg | grep -cE 'WARNING:|BUG:|Oops|INFO: task .* blocked')" = 0 ] || fail "kernel warnings"
finish
