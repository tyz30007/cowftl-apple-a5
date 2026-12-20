#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# tests/ipad-powerloss.sh - REAL power loss on the iPad's raw NAND (busybox ash).
#
#   write ROUND [fresh]   load cowftl on apple-nand-raw (mkfs.ext4 if "fresh"),
#                         then write files until the power goes. Streams to
#                         stdout (the PC over ssh, so the record survives):
#                           SYNCED <sha256>  <name>   fsync of it + the dir returned: must survive
#                           DELETING <name>           about to be deleted: may or may not
#                           HB <files> <uptime>       heartbeat
#   verify LIST           after the reboot: attach (replay), e2fsck, and every
#                         file in LIST ("<sha256>  <name>") must be intact.
#
# The cut is the owner's DFU combo (Power + Home until the screen goes black:
# a hard reset of the SoC, the NAND may be mid-program). Nothing is written to
# the UBI root: scratch lives in /tmp, the record on the PC.
K=$(cd "$(dirname "$0")" && pwd)
D=${PL_DIR:-/tmp/pl}
DBG=/sys/kernel/debug/cowftl
MNT=$D/mnt
mkdir -p $D $MNT

load() {
    # KOPTS: extra module parameters for this run (e.g. KOPTS=wl_spread=8);
    # policy only, never the format, so verify loads without them.
    insmod $K/cowftl.ko "$@" $KOPTS || return 1
    i=0
    while [ $i -lt 100 ]; do [ -b /dev/cowftl0 ] && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
pct() { df -P $MNT | awk 'NR==2 {sub("%", "", $5); print $5}'; }
dead() { grep -q 'dead=1' /sys/module/cowftl/parameters/cut_after; }
st() { grep -E 'volume|memdelta|replayed' $DBG/stats | tr -s ' ' | tr '\n' ' '; }
wl() { awk '/^wear levelling:/ {m = $3; r = $NF} END {print "ec " r " wl " m}' $DBG/stats; }
# imghash FILE: sha256 (16 hex) of every MiB of /dev/cowftl0, read with O_DIRECT
imghash() {
    i=0
    : > "$1"
    while :; do
        h=$(dd if=/dev/cowftl0 bs=1M skip=$i count=1 iflag=direct 2>/dev/null | sha256sum | cut -c1-16)
        [ "$h" = e3b0c44298fc1c14 ] && break	# empty: past the end
        echo "$i $h" >> "$1"
        i=$((i + 1))
    done
}
# imgcmp A B: SAME, or CHANGED with the MiB that differ
imgcmp() {
    if cmp -s "$1" "$2"; then
        echo "SAME ($(wc -l < "$1") MiB)"
    else
        echo "CHANGED MiB: $(diff "$1" "$2" | grep '^+[0-9]' | cut -d' ' -f1 | tr -d + | tr '\n' ' ')"
    fi
}

case $1 in
write)
    R=$2
    # A round may only mount a volume this boot has verified: verify leaves
    # img.verify in tmpfs, which a reset empties. Round 6 (2026-12-15) was
    # restarted after a cut nobody had verified, and the restart erased the
    # cut round's record. To go on from a verify on an earlier boot, copy
    # that verify's img.verify, verify.count and verify.pct back into $D.
    if [ "$3" != fresh ] && [ ! -s $D/img.verify ]; then
        echo "REFUSED: no verify on this boot ($D/img.verify missing): run verify first"
        exit 6
    fi
    grep -q '"apple-nand-raw"$' /proc/mtd || { echo "ERR no apple-nand-raw"; exit 1; }
    grep -q '^cowftl ' /proc/modules || load mtd=apple-nand-raw || { echo "ERR load"; exit 1; }
    echo "LOADED $(st)"
    if [ -s $D/img.verify ] && [ "$3" != fresh ]; then
        imghash $D/img.start
        img=$(imgcmp $D/img.verify $D/img.start)
        echo "IMG since the last verify: $img"
        if [ "${img%% *}" != SAME ]; then
            rmmod cowftl
            echo "ABORT: the device changed between verify and this round; NAND left as found for a raw dump"
            exit 4
        fi
    fi
    [ "$3" = fresh ] && { mkfs.ext4 -q -F /dev/cowftl0 || { echo "ERR mkfs"; exit 1; }; }
    n0=$(dmesg | wc -l)
    mount -o "${MOUNTOPT:-defaults}" /dev/cowftl0 $MNT || { echo "ERR mount"; exit 1; }
    dmesg | tail -n +$((n0 + 1)) | grep EXT4 | sed 's/^/KMSG /'
    f0=$(ls $MNT | grep -c '^p')
    echo "FILES_AT_START $f0 first $(ls $MNT | grep '^p' | sed 's/^p//; s/_/ /' | sort -n -k1,1 -k2,2 | head -1)"
    echo "READY round $R, $(pct)% full, mount ${MOUNTOPT:-defaults}, uptime $(cut -d' ' -f1 /proc/uptime)"
    # Round 6 lost 600 verified files somewhere between verify-5 and its
    # first deletion. Stop at the first sign of that, volume still mounted
    # and cowftl loaded, so the state can be inspected before anything
    # else is written.
    if [ "$3" != fresh ] && [ -s $D/verify.count ]; then
        echo "AT_VERIFY $(cat $D/verify.count) files, $(cat $D/verify.pct)% full"
        if [ "$f0" != "$(cat $D/verify.count)" ]; then
            sync -f $MNT
            echo "VANISHED at mount: $f0 files, verify left $(cat $D/verify.count); stopped, mounted, cowftl loaded"
            exit 5
        fi
    fi
    ndel=0
    j=0
    nolink=
    : > $D/pending
    while :; do
        j=$((j + 1))
        head -c $(( (RANDOM % 256 + 1) * 1024 )) /dev/urandom > $D/w
        f=p${R}_$j
        cp $D/w $MNT/$f || { echo "ERR cp $f"; break; }
        echo "$(sha256sum < $D/w | cut -d' ' -f1)  $f" >> $D/pending
        if [ $((j % 4)) = 0 ]; then
            # fsync each new file, then the directory. Not "sync -f": busybox
            # calls syncfs() without looking at its result (it assumes only
            # EBADF can happen), so after an I/O error it still exits 0 and
            # unsynced files would be recorded as SYNCED (KVM, round 1).
            sync $(sed "s|^.*  |$MNT/|" $D/pending) $MNT || { echo "ERR fsync"; break; }
            sed 's/^/SYNCED /' $D/pending
            : > $D/pending
            if [ "$(pct)" -gt 70 ] && [ -z "$nolink" ]; then
                # churn: delete the oldest 200 by name (round, file number), not
                # by mtime: there is no RTC, the clock restarts at every boot.
                # Only once the PC has the DELETING record (ACK on stdin): a
                # record lost in flight must never hide a deletion.
                ls $MNT | grep '^p[0-9]*_[0-9]*$' | sed 's/^p//; s/_/ /' | sort -n -k1,1 -k2,2 | \
                    head -n 200 | sed 's/^\([0-9]*\) \([0-9]*\)$/p\1_\2/' > $D/del
                sed 's/^/DELETING /' $D/del
                echo "ACKREQ $j"
                if read -r -t 10 ack && [ "$ack" = "ACK $j" ]; then
                    (cd $MNT && xargs rm -f < $D/del)
                    ndel=$((ndel + $(wc -l < $D/del)))
                    sync $MNT || { echo "ERR fsync"; break; }
                    echo "DELETED $j"
                else
                    echo "NOACK $j: no more deletions this round"
                    nolink=1
                fi
            fi
            echo "HB $j $(cut -d' ' -f1 /proc/uptime)"
            if [ $((j % 40)) = 0 ]; then
                have=$(ls $MNT | grep -c '^p')
                echo "SCAN $j $have files, oldest $(ls $MNT | grep '^p' | sed 's/^p//; s/_/ /' | sort -n -k1,1 -k2,2 | head -1 | tr ' ' _), $(pct)%, $(wl)"
                if [ "$have" != $((f0 + j - ndel)) ]; then
                    sync -f $MNT
                    echo "VANISHED at file $j: $have on disk, expected $((f0 + j - ndel)); stopped, mounted, cowftl loaded"
                    exit 5
                fi
            fi
        fi
    done
    ;;
verify)
    L=$2
    grep -q " $MNT " /proc/mounts && umount $MNT
    if grep -q '^cowftl ' /proc/modules; then
        # attached before this verify: by cowftl-boot at boot (power-loss
        # rounds want /etc/cascadia/cowftl.off), or by the round itself
        [ -s /tmp/cowftl-boot.log ] && sed 's/^/BOOT_ATTACH /' /tmp/cowftl-boot.log
        echo "EARLIER_ATTACH $(st)"
        rmmod cowftl
    fi
    n0=$(dmesg | wc -l)
    t0=$(cut -d' ' -f1 /proc/uptime)
    if ! load mtd=apple-nand-raw; then
        echo "ERR attach failed"
        dmesg | tail -n +$((n0 + 1)) | tail -30
        exit 1
    fi
    t1=$(cut -d' ' -f1 /proc/uptime)
    echo "ATTACH_OK in $(echo "$t0 $t1" | awk '{printf "%.2f", $2 - $1}') s"
    sed 's/^/STATS /' $DBG/stats
    echo "CHECK $(cat $DBG/check)"
    mount /dev/cowftl0 $MNT && umount $MNT	# ext4 journal replay
    e2fsck -fn /dev/cowftl0 > $D/fsck.log 2>&1
    echo "FSCK rc=$? $(tail -1 $D/fsck.log)"
    mount -o ro /dev/cowftl0 $MNT
    (cd $MNT && sha256sum -c $L > $D/sum.out 2>&1)
    echo "FILES listed=$(wc -l < $L) ok=$(grep -c ': OK$' $D/sum.out) bad=$(grep -cv ': OK$' $D/sum.out)"
    grep -v ': OK$' $D/sum.out | head -10 | sed 's/^/BAD /'
    echo "ON_DISK $(ls $MNT | wc -l) files, $(pct)% full"
    ls $MNT | grep -c '^p' > $D/verify.count
    pct > $D/verify.pct
    umount $MNT
    echo "CHECK2 $(cat $DBG/check)"
    imghash $D/img.verify
    echo "IMG hashed ($(wc -l < $D/img.verify) MiB) for the next round's start"
    # end on a tree walk, as verify-5 did before the hash existed (leaves the
    # NAND read cache holding tree pages, not the last MiB of data)
    echo "CHECK3 $(cat $DBG/check)"
    dmesg | tail -n +$((n0 + 1)) | grep -E 'cowftl|apple_mtd|apple_ppn|EXT4' | sed 's/^/KMSG /' | tail -25
    rmmod cowftl && echo "RMMOD_OK"
    ;;
repro)
    # No power cut by hand: cowftl's cut_after at a random 2000..12000 NAND
    # ops (big replays, like real round 5's 14,262), recover, verify, then
    # hash the device, detach + attach, hash again: a clean reload after a big
    # recovery must change nothing. Local record (no reboot happens here).
    NIT=${2:-5}
    R=$D/repro.synced
    grep -q " $MNT " /proc/mounts && umount $MNT
    grep -q '^cowftl ' /proc/modules && rmmod cowftl
    load mtd=apple-nand-raw || { echo "ERR load"; exit 1; }
    if [ "$3" = fresh ] || [ ! -f $R ]; then
        mkfs.ext4 -q -F /dev/cowftl0 || { echo "ERR mkfs"; exit 1; }
        : > $R
    fi
    it=1
    while [ $it -le "$NIT" ]; do
        mount -o "${MOUNTOPT:-defaults}" /dev/cowftl0 $MNT || { echo "ERR mount it $it"; exit 1; }
        cut=$(( (RANDOM * 32768 + RANDOM) % 10000 + 2000 ))
        echo $cut > /sys/module/cowftl/parameters/cut_after
        : > $D/pending
        j=0
        while ! dead; do
            j=$((j + 1))
            head -c $(( (RANDOM % 256 + 1) * 1024 )) /dev/urandom > $D/w
            cp $D/w $MNT/r${it}_$j 2>/dev/null || break
            echo "$(sha256sum < $D/w | cut -d' ' -f1)  r${it}_$j" >> $D/pending
            if [ $((j % 4)) = 0 ] && sync -f $MNT 2>/dev/null && ! dead; then
                cat $D/pending >> $R
                : > $D/pending
                if [ "$(pct)" -gt 70 ]; then	# record first, then delete
                    head -n 200 $R | cut -d' ' -f3 > $D/del
                    tail -n +201 $R > $R.new && mv $R.new $R
                    (cd $MNT && xargs rm -f < $D/del 2>/dev/null)
                fi
            fi
        done
        umount $MNT 2>/dev/null || umount -l $MNT
        rmmod cowftl || { echo "ERR rmmod after cut, it $it"; exit 1; }
        load mtd=apple-nand-raw || { echo "ERR recover it $it"; dmesg | tail -20; exit 1; }
        rep=$(grep -o 'replayed [0-9]*' $DBG/stats | head -1)
        mount /dev/cowftl0 $MNT && umount $MNT
        e2fsck -fn /dev/cowftl0 > $D/fsck.log 2>&1
        fr=$?
        mount -o ro /dev/cowftl0 $MNT
        bad1=$(cd $MNT && sha256sum -c $R 2>/dev/null | grep -cv ': OK$')
        umount $MNT
        imghash $D/img.a
        rmmod cowftl && load mtd=apple-nand-raw || { echo "ERR reload it $it"; exit 1; }
        rep2=$(grep -o 'replayed [0-9]*' $DBG/stats | head -1)
        imghash $D/img.b
        img=$(imgcmp $D/img.a $D/img.b)
        mount -o ro /dev/cowftl0 $MNT
        bad2=$(cd $MNT && sha256sum -c $R 2>/dev/null | grep -cv ': OK$')
        umount $MNT
        echo "IT $it cut $cut files $j | recover: $rep fsck=$fr bad=$bad1 of $(wc -l < $R) | reload: $rep2 img $img bad=$bad2 | $(cat $DBG/check)"
        if [ "$bad1" != 0 ] || [ "$bad2" != 0 ] || [ "$fr" != 0 ] || [ "${img%% *}" != SAME ]; then
            echo "REPRO_FAIL it $it"; cp $D/img.a $D/img.a.fail; cp $D/img.b $D/img.b.fail
            rmmod cowftl
            exit 3
        fi
        it=$((it + 1))
    done
    rmmod cowftl && echo "REPRO_DONE $NIT iterations (mount ${MOUNTOPT:-defaults}), all clean"
    ;;
reload)
    # Is the visible state stable across clean unload/reload? (round 6 lost a
    # verified file range across verify-5's rmmod and the next insmod.)
    # N cycles of: insmod, snapshot (names + sha256), rw mount/umount, snapshot,
    # rmmod; every snapshot must equal the first.
    N=${2:-3}
    grep -q " $MNT " /proc/mounts && umount $MNT
    grep -q '^cowftl ' /proc/modules && rmmod cowftl
    c=1
    while [ $c -le "$N" ]; do
        load mtd=apple-nand-raw || { echo "ERR insmod cycle $c"; exit 1; }
        echo "CYCLE $c $(grep -E 'volume|memdelta|replayed' $DBG/stats | tr -s ' ' | tr '\n' ' ')"
        for s in a b; do
            if [ $s = b ]; then
                mount /dev/cowftl0 $MNT && sync && umount $MNT	# as verify does
            fi
            mount -o ro /dev/cowftl0 $MNT || { echo "ERR mount cycle $c"; exit 1; }
            (cd $MNT && ls | grep '^p' | sort | xargs sha256sum) > $D/snap.$c$s
            echo "SNAP $c$s $(wc -l < $D/snap.$c$s) files, $(pct)% full, $(sha256sum < $D/snap.$c$s | cut -c1-16)"
            umount $MNT
        done
        rmmod cowftl || { echo "ERR rmmod cycle $c"; exit 1; }
        c=$((c + 1))
    done
    for f in $D/snap.*; do
        cmp -s $D/snap.1a "$f" && echo "SAME ${f##*.}" || { echo "DIFFERS ${f##*.}"; diff $D/snap.1a "$f" | head -5; }
    done
    ;;
*)
    sed -n '3,16p' "$0"
    exit 2
    ;;
esac
