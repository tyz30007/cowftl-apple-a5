#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/vm-guest.sh - runs as PID 1 inside the vmtest.sh guest.
# Every line that matters starts with PASS/FAIL/INFO; SUMMARY ends the run.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp
mkdir -p /out /mnt/c
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
mount -t debugfs none /sys/kernel/debug
ln -sf /proc/self/fd /dev/fd
exec > >(tee -a /out/guest.log) 2>&1
RANDOM=4242
S=$COWFTL_SRC
CUTS=${CUTS:-10}
SIMP=/sys/module/cowftl_simmtd/parameters
DBG=/sys/kernel/debug/cowftl
P=0
F=0

pass() { echo "PASS $*"; P=$((P + 1)); }
fail() { echo "FAIL $*"; F=$((F + 1)); }
check() { local name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }
info() { echo "INFO $*"; }

ftl_check() {
    local r; r=$(cat $DBG/check)
    info "check: $r"
    [[ $r == "tree ok"*"counts ok"* ]]
}
load_ftl() {
    insmod "$S/cowftl.ko" "$@" || return 1
    for _ in $(seq 50); do [ -b /dev/cowftl0 ] && return 0; sleep 0.1; done
    return 1
}
stats() { sed 's/^/INFO   /' $DBG/stats; }
# One WARN is expected: UBI's fastmap describes the UBI part only, so the backup
# loader's whole-device attach hits WARN_ON(count_fastmap_pebs) and rescans.
no_kernel_warnings() {
    ! dmesg | grep -E 'WARNING:|BUG:|Oops|general protection|INFO: task .* blocked' | \
        grep -v 'drivers/mtd/ubi/fastmap.c'
}

info "kernel $(uname -r), $(nproc) cpus"
modprobe mtd || fail "modprobe mtd"

# ---- 1. iPad-shaped NAND: 16 KiB pages, 64 pages/block, 4 KiB sectors -------
check "load cowftl_simmtd (16K pages x 64 x 160 blocks)" \
    insmod "$S/cowftl_simmtd.ko" page_size=16384 ppb=64 nblocks=160
check "no volume: refuses to load without format=" \
    bash -c "! insmod $S/cowftl.ko mtd=cowftl-sim 2>/dev/null"
check "format + attach" load_ftl mtd=cowftl-sim format=cowftl-sim memdelta_max=4096
info "disk $(($(cat /sys/block/cowftl0/size) / 2048)) MiB, lbs $(cat /sys/block/cowftl0/queue/logical_block_size)," \
     "wc $(cat /sys/block/cowftl0/queue/write_cache), fua $(cat /sys/block/cowftl0/queue/fua)"

# ---- 2. ext4 round trip, clean detach/attach, fsck -------------------------------
check "mkfs.ext4" mkfs.ext4 -q -F /dev/cowftl0
mount /dev/cowftl0 /mnt/c
mkdir -p /tmp/src
for i in $(seq 1 24); do head -c $(( (RANDOM % 4096 + 64) * 1024 )) /dev/urandom > /tmp/src/f$i; done
cp /tmp/src/* /mnt/c/
(cd /tmp/src && sha256sum f*) > /tmp/sums
sync
umount /mnt/c
check "tree + exact accounting after ext4 fill" ftl_check
stats
check "detach (final commit)" rmmod cowftl
check "attach (mount)" load_ftl mtd=cowftl-sim
check "e2fsck clean after re-attach" e2fsck -fn /dev/cowftl0
mount /dev/cowftl0 /mnt/c
check "24 files intact after re-attach" bash -c "cd /mnt/c && sha256sum -c --quiet /tmp/sums"
umount /mnt/c

# ---- 3. fio: random 4K writes at QD16 with verification, again after re-attach --
FIO="fio --filename=/dev/cowftl0 --ioengine=libaio --direct=1 --bs=4k --verify=crc32c --verify_fatal=1 --randseed=1234"
check "fio randwrite QD16 + verify" $FIO --name=w --rw=randwrite --iodepth=16 \
    --offset=64M --size=48M --do_verify=1 --output=/out/fio-write.txt
info "$(grep -E 'WRITE:|READ:' /out/fio-write.txt | tr -s ' ')"
rmmod cowftl && load_ftl mtd=cowftl-sim
check "fio data verifies after re-attach" $FIO --name=w --rw=randwrite --iodepth=16 \
    --offset=64M --size=48M --verify_only --output=/out/fio-verify.txt
check "fio 4 jobs randrw + verify" $FIO --name=m --rw=randrw --iodepth=8 --numjobs=4 \
    --offset=0 --size=12M --offset_increment=12M --do_verify=1 --group_reporting \
    --output=/out/fio-mixed.txt
check "accounting after concurrent I/O" ftl_check

# ---- 4. discard ---------------------------------------------------------------------
check "blkdiscard whole device" blkdiscard /dev/cowftl0
check "discarded device reads zero" cmp -n $((32 << 20)) /dev/cowftl0 /dev/zero
check "accounting after discard" ftl_check
stats

# ---- 4b. wedged controller: every erase fails, nothing may be marked bad --------
# (conv=fsync: only flushed writes are promised to survive a failure)
head -c $((4 << 20)) /dev/urandom > /tmp/a
check "write 4 MiB + fsync before the wedge" \
    dd if=/tmp/a of=/dev/cowftl0 bs=256k oflag=direct conv=fsync status=none
n0=$(dmesg | wc -l)
echo 1 > $SIMP/fail_erase_all
check "writes fail once every erase fails" bash -c \
    "! dd if=/dev/urandom of=/dev/cowftl0 bs=256k seek=16 count=64 oflag=direct conv=fsync status=none 2>/dev/null"
check "wedged erases: FTL went read-only" \
    bash -c "dmesg | tail -n +$((n0 + 1)) | grep -q 'going read-only after repeated erase'"
check "wedged erases: no block marked bad" test "$(cat $SIMP/bad_blocks)" = 0
echo 0 > $SIMP/fail_erase_all
check "detach the read-only volume" rmmod cowftl
check "attach once erases work again" load_ftl mtd=cowftl-sim
check "data written before the wedge is intact" \
    bash -c "dd if=/dev/cowftl0 bs=256k count=16 iflag=direct status=none | cmp -s - /tmp/a"
check "accounting after the wedge" ftl_check
check "still no block marked bad" test "$(cat $SIMP/bad_blocks)" = 0

# ---- 5. power cuts under ext4 -----------------------------------------------------
# Files are recorded as "synced" only after syncfs() succeeded. After each cut
# the FTL must recover, ext4 must replay its journal and fsck clean, and every
# synced file from every earlier round must still match.
mkfs.ext4 -q -F /dev/cowftl0
: > /tmp/synced
for it in $(seq 1 "$CUTS"); do
    mount /dev/cowftl0 /mnt/c || { fail "mount before cut $it"; break; }
    # keep the file system below ~60% so every round really writes
    if [ "$(df --output=pcent /mnt/c | tail -1 | tr -dc 0-9)" -gt 60 ]; then
        half=$(( $(wc -l < /tmp/synced) / 2 ))
        head -n "$half" /tmp/synced | while read -r _ f; do rm -f "/mnt/c/$f"; done
        tail -n +"$((half + 1))" /tmp/synced > /tmp/synced.new
        mv /tmp/synced.new /tmp/synced
        sync -f /mnt/c
        info "deleted $half old files before cut $it"
    fi
    cut=$(( (RANDOM * 32768 + RANDOM) % 4000 + 10 ))
    echo $cut > $SIMP/cut_after
    : > /tmp/pending
    j=0
    while ! grep -q 'dead=1' $SIMP/cut_after && [ $j -lt 3000 ]; do
        j=$((j + 1))
        head -c $(( (RANDOM % 128 + 1) * 1024 )) /dev/urandom > /tmp/w
        cp /tmp/w /mnt/c/c${it}_$j 2>/dev/null || break
        echo "$(sha256sum < /tmp/w | cut -d' ' -f1)  c${it}_$j" >> /tmp/pending
        if (( j % 5 == 0 )) && sync -f /mnt/c 2>/dev/null &&
           ! grep -q 'dead=1' $SIMP/cut_after; then
            cat /tmp/pending >> /tmp/synced
            : > /tmp/pending
        fi
    done
    umount /mnt/c 2>/dev/null || umount -l /mnt/c
    rmmod cowftl
    # the cut may land while writing, during umount or in the final commit
    check "power cut $it fired" grep -q 'dead=1' $SIMP/cut_after
    echo 1 > $SIMP/power_on
    if ! load_ftl mtd=cowftl-sim; then fail "recover after cut $it ($cut ops)"; break; fi
    replayed=$(grep -o 'replayed [0-9]*' $DBG/stats | head -1)
    pass "recover after cut $it ($cut ops, $j files, $replayed)"
    check "accounting after cut $it" ftl_check
    mount /dev/cowftl0 /mnt/c && umount /mnt/c	# ext4 journal replay
    check "e2fsck clean after cut $it" e2fsck -fn /dev/cowftl0
    mount /dev/cowftl0 /mnt/c
    check "all $(wc -l < /tmp/synced) synced files intact after cut $it" \
        bash -c "cd /mnt/c && sha256sum -c --quiet /tmp/synced"
    umount /mnt/c
done
check "zero NAND rule violations (16K sim)" test "$(cat $SIMP/violations)" = 0
stats
rmmod cowftl
rmmod cowftl_simmtd

# ---- 6. the kernel's own NAND stack: nandsim (2 KiB pages, OOB, ECC) -------------
if modprobe nandsim first_id_byte=0x20 second_id_byte=0xaa third_id_byte=0x00 fourth_id_byte=0x15; then
    idx=$(grep -m1 NAND /proc/mtd | sed 's/^mtd\([0-9]*\):.*/\1/')
    name=$(sed -n "s/^mtd$idx: [0-9a-f]* [0-9a-f]* \"\(.*\)\"/\1/p" /proc/mtd)
    info "nandsim: mtd$idx \"$name\""
    check "format + attach on nandsim (2 KiB sectors)" \
        load_ftl mtd=$idx "format=\"$name\"" sec_size=2048
    check "mkfs.ext4 on nandsim" mkfs.ext4 -q -F -b 4096 /dev/cowftl0
    mount /dev/cowftl0 /mnt/c && cp /tmp/src/* /mnt/c/ && umount /mnt/c
    rmmod cowftl
    check "re-attach on nandsim picks the 2 KiB sector size up from the volume" \
        load_ftl mtd=$idx
    check "nandsim disk reports 2048-byte sectors" \
        test "$(cat /sys/block/cowftl0/queue/logical_block_size)" = 2048
    check "e2fsck clean on nandsim" e2fsck -fn /dev/cowftl0
    mount /dev/cowftl0 /mnt/c
    check "files intact on nandsim" bash -c "cd /mnt/c && sha256sum -c --quiet /tmp/sums"
    umount /mnt/c
    check "accounting on nandsim" ftl_check
    stats
    rmmod cowftl
    rmmod nandsim
else
    fail "modprobe nandsim"
fi

# ---- 7. the iPad runbook's raw-region steps, rehearsed ---------------------------
# nandsim (2048 x 128 KiB) split like apple_mtd's mtd_raw=128 on the iPad's
# 4213 eraseblocks: the same ~3% tail (64 blocks) as a dynamic partition, the
# rest for UBI (with fastmap, as ubi.fm_autoconvert=1 on the iPad), and the
# whole device stays visible as the backup loader's view. Same order as the
# runbook: the tail still holds the old UBI's headers, cowftl must refuse it,
# flash_erase it, re-create UBI and restore it from tar (stat + sha256
# manifest compared), format cowftl (free-block markers), put data on it,
# then attach UBI across the WHOLE device the way the Pico's backup loader does
# and read the restored files back.
MU=$MTDUTILS
if ! insmod "$S/cowftl_simmtd.ko" name=apple-nand nblocks=32 ppb=64 page_size=4096; then
    fail "load cowftl_simmtd as apple-nand"
else
    check "cowftl refuses the MTD named apple-nand (the iPad's UBI root)" \
        bash -c "! insmod $S/cowftl.ko mtd=apple-nand format=apple-nand 2>/dev/null"
    check "  ... and said why" bash -c "dmesg | grep -q 'apple-nand is the iPad.s UBI root or boot slot'"
    check "  ... and wrote nothing" test "$(cat $SIMP/ops)" = 0
    rmmod cowftl_simmtd
fi
manifest() {	# type|mode|uid|gid|size|links|mtime|target|path (+ rdev, + sha256)
    (cd "$1" && find . -printf '%y|%m|%U|%G|%s|%n|%Ts|%l|%p\n' | \
        awk -F'|' -v OFS='|' '$1 == "d" { $5 = "-"; $6 = "-" } $1 == "c" || $1 == "b" { $5 = "-" } 1' | \
        sort -t'|' -k9 > "$2.stat")
    (cd "$1" && find . \( -type b -o -type c \) -exec stat -c '%n %t:%T' {} + | sort >> "$2.stat")
    (cd "$1" && find . -type f -print0 | sort -z | xargs -0 sha256sum > "$2.sha")
}
mtdnum() { grep "\"$1\"" /proc/mtd | sed 's/^mtd\([0-9]*\):.*/\1/'; }
ubinum() { basename "$(dirname "$(grep -l "^$1\$" /sys/class/ubi/ubi*/mtd_num | head -1)")"; }
NAND_ID="first_id_byte=0x20 second_id_byte=0xaa third_id_byte=0x00 fourth_id_byte=0x15"
EB=131072
if [ ! -x "$MU/ubiformat" ]; then
    info "no mtd-utils at '$MU' (make mtd-utils): rehearsal skipped"
elif ! modprobe nandsim $NAND_ID || ! modprobe ubi fm_autoconvert=1 || ! modprobe ubifs; then
    fail "nandsim + ubi + ubifs"
else
    m0=$(mtdnum "NAND 256MiB 1,8V 8-bit")
    check "split: UBI part = eraseblocks 0..1983" "$MU/mtdpart" add /dev/mtd$m0 ubi-part 0 $((1984 * EB))
    check "split: raw part = eraseblocks 1984..2047" "$MU/mtdpart" add /dev/mtd$m0 raw-part $((1984 * EB)) $((64 * EB))
    p0=$(mtdnum ubi-part); p1=$(mtdnum raw-part)
    info "whole device mtd$m0 (the loader's view), UBI part mtd$p0, raw part mtd$p1"
    # the sample "root": man pages (symlinks, hardlinks) + special files + /boot
    rm -rf /tmp/sroot && mkdir -p /tmp/sroot/dev /tmp/sroot/etc /tmp/sroot/boot /tmp/sroot/usr/share/man
    cp -a /usr/share/man/man1 /usr/share/man/man5 /usr/share/man/man8 /tmp/sroot/usr/share/man/
    head -c 9000000 /dev/urandom > /tmp/sroot/boot/zImage && echo "root=ubi0:rootfs" > /tmp/sroot/boot/cmdline
    mknod /tmp/sroot/dev/console c 5 1 && mknod /tmp/sroot/dev/sda b 8 0 && mkfifo /tmp/sroot/dev/initctl
    echo secret > /tmp/sroot/etc/shadow && chmod 640 /tmp/sroot/etc/shadow && chown 0:42 /tmp/sroot/etc/shadow
    cp /bin/true /tmp/sroot/etc/suid && chmod 4755 /tmp/sroot/etc/suid
    echo h > /tmp/sroot/etc/a && ln /tmp/sroot/etc/a /tmp/sroot/etc/b && ln -s ../etc/a /tmp/sroot/dev/link
    chown -h 1000:1000 /tmp/sroot/dev/link && chmod 1777 /tmp/sroot/dev
    manifest /tmp/sroot /tmp/before
    info "sample root: $(wc -l < /tmp/before.stat) entries, $(du -sm /tmp/sroot | cut -f1) MiB"
    tar -C /tmp/sroot --numeric-owner -cpf /tmp/backup.tar .
    check "backup tar" test -s /tmp/backup.tar
    # the old UBI spanned the whole device, so the tail carries its headers
    check "ubiformat whole device (the old UBI, tail included)" "$MU/ubiformat" -y -q /dev/mtd$m0
    check "cowftl refuses to format over UBI headers" \
        bash -c "! insmod $S/cowftl.ko mtd=$p1 format=raw-part 2>/dev/null"
    check "  ... and said why" bash -c "dmesg | grep -q 'holds a UBI header: refusing to format over UBI'"
    # re-create the UBI part (ubiformat keeps the erase counters) and restore
    check "ubiformat UBI part" "$MU/ubiformat" -y -q /dev/mtd$p0
    check "ubiattach UBI part" "$MU/ubiattach" -p /dev/mtd$p0
    ubi=$(ubinum $p0)
    check "ubimkvol -m rootfs" "$MU/ubimkvol" /dev/$ubi -N rootfs -m
    mkdir -p /mnt/u
    check "mount ubifs (auto-format)" mount -t ubifs -o noatime,compr=lzo $ubi:rootfs /mnt/u
    check "restore from tar" tar -C /mnt/u --numeric-owner -xpf /tmp/backup.tar
    sync
    umount /mnt/u
    check "ubidetach (writes the fastmap)" "$MU/ubidetach" -p /dev/mtd$p0
    check "re-attach UBI part (from the fastmap)" "$MU/ubiattach" -p /dev/mtd$p0
    ubi=$(ubinum $p0)
    mount -t ubifs -o ro $ubi:rootfs /mnt/u
    manifest /mnt/u /tmp/after
    check "restored root: stat manifest identical (types, modes, owners, sizes, mtimes, links)" \
        cmp -s /tmp/before.stat /tmp/after.stat
    check "restored root: every file's sha256 identical" cmp -s /tmp/before.sha /tmp/after.sha
    diff /tmp/before.stat /tmp/after.stat | head -5 | sed 's/^/INFO   /'
    check "cowftl refuses the UBI part while UBI is attached" \
        bash -c "! insmod $S/cowftl.ko mtd=$p0 format=ubi-part 2>/dev/null"
    # the raw region, as the runbook does it
    check "flash_erase raw part" "$MU/flash_erase" -q /dev/mtd$p1 0 0
    check "cowftl formats the erased raw part" load_ftl mtd=$p1 format=raw-part
    nb=64; ppb=64; ws=$(cat /sys/class/mtd/mtd$p1/writesize)
    blank=0; for b in $(seq $((nb - 16)) $((nb - 1))); do
        m=$(dd if=/dev/mtd$p1 bs=$ws skip=$((b * ppb)) count=1 status=none | head -c 4)
        [ "$m" = CFFR ] || blank=$((blank + 1))
    done
    check "the raw part's last 16 blocks carry free-block markers (page 0 = CFFR)" test $blank = 0
    check "ext4 on the raw cowftl" mkfs.ext4 -q -F /dev/cowftl0
    mount /dev/cowftl0 /mnt/c && cp -a /tmp/sroot/usr/share/man/man8 /mnt/c/ 2>/dev/null; sync; umount /mnt/c
    rmmod cowftl
    check "re-attach raw cowftl" load_ftl mtd=$p1
    check "e2fsck clean on the raw cowftl" e2fsck -fn /dev/cowftl0
    stats
    rmmod cowftl
    check "UBI root still identical with cowftl beside it" \
        bash -c "cd /mnt/u && sha256sum -c --quiet /tmp/before.sha"
    umount /mnt/u
    "$MU/ubidetach" -p /dev/mtd$p0
    # A kernel that does not know the split (#47's cmdline, kexec'd from /boot)
    # attaching the whole device READ-WRITE: the cowftl blocks carry no UBI
    # headers, so UBI schedules them for erasure and takes them into its pool.
    n0=$(dmesg | wc -l)
    check "unaware kernel, rw: UBI attaches the whole device" "$MU/ubiattach" -p /dev/mtd$m0
    dmesg | tail -n +$((n0 + 1)) | grep -E 'ubi[0-9]*: (attached|available PEBs|good PEBs)' | sed 's/^/INFO   /'
    ubi=$(ubinum $m0)
    mount -t ubifs -o ro $ubi:rootfs /mnt/u && \
        check "  ... the root reads back intact" bash -c "cd /mnt/u && sha256sum -c --quiet /tmp/before.sha"
    umount /mnt/u 2>/dev/null
    sleep 2	# let ubi_bgt do its erases
    "$MU/ubidetach" -p /dev/mtd$m0
    ubihdr=0; for b in $(seq 0 63); do
        m=$(dd if=/dev/mtd$p1 bs=$EB skip=$b count=1 status=none | head -c 4)
        [ "$m" = "UBI#" ] && ubihdr=$((ubihdr + 1))
    done
    info "raw part after the rw attach: $ubihdr of 64 blocks now carry UBI headers"
    check "HAZARD reproduced: an rw attach without the split took cowftl's blocks" test "$ubihdr" -gt 0
    check "  ... and cowftl refuses what is left" bash -c "! insmod $S/cowftl.ko mtd=$p1 2>/dev/null"
    rmmod ubifs ubi nandsim 2>/dev/null
    # The Pico's backup loader sets apple_ftl.mtd_write=0 before ubiattach:
    # UBI on a write-protected MTD runs in ro_mode and its erase thread idles.
    # Same layout on cowftl_simmtd (it can drop MTD_WRITEABLE; nandsim can't).
    SEB=262144
    if insmod "$S/cowftl_simmtd.ko" name=loader-view nblocks=256 ppb=64 page_size=4096 && \
       modprobe ubi && modprobe ubifs; then
        w0=$(mtdnum loader-view)
        "$MU/ubiformat" -y -q /dev/mtd$w0
        "$MU/mtdpart" add /dev/mtd$w0 ubi-part2 0 $((192 * SEB))
        "$MU/mtdpart" add /dev/mtd$w0 raw-part2 $((192 * SEB)) $((64 * SEB))
        q0=$(mtdnum ubi-part2); q1=$(mtdnum raw-part2)
        "$MU/ubiformat" -y -q /dev/mtd$q0 && "$MU/ubiattach" -p /dev/mtd$q0
        ubi=$(ubinum $q0)
        "$MU/ubimkvol" /dev/$ubi -N rootfs -m >/dev/null
        mount -t ubifs $ubi:rootfs /mnt/u && cp -a /tmp/sroot/boot /mnt/u/ && sync && umount /mnt/u
        "$MU/ubidetach" -p /dev/mtd$q0
        "$MU/flash_erase" -q /dev/mtd$q1 0 0
        check "loader view: cowftl on the tail" load_ftl mtd=$q1 format=raw-part2
        mkfs.ext4 -q -F /dev/cowftl0 && mount /dev/cowftl0 /mnt/c && \
            cp -a /tmp/sroot/usr/share/man/man5 /mnt/c/ && (cd /mnt/c && find . -type f -print0 | \
            sort -z | xargs -0 sha256sum > /tmp/tail.sha) && umount /mnt/c
        rmmod cowftl
        echo 1 > /sys/module/cowftl_simmtd/parameters/write_protect
        ops0=$(cat /sys/module/cowftl_simmtd/parameters/ops)
        n0=$(dmesg | wc -l)
        check "loader view (mtd_write=0): UBI attaches the whole device" "$MU/ubiattach" -p /dev/mtd$w0
        check "  ... in read-only mode" bash -c "dmesg | tail -n +$((n0 + 1)) | grep -q 'attach in read-only mode'"
        ubi=$(ubinum $w0)
        mount -t ubifs -o ro $ubi:rootfs /mnt/u
        check "  ... reads /boot intact" bash -c "cmp -s /mnt/u/boot/zImage /tmp/sroot/boot/zImage && \
            cmp -s /mnt/u/boot/cmdline /tmp/sroot/boot/cmdline"
        umount /mnt/u
        sleep 2
        "$MU/ubidetach" -p /dev/mtd$w0
        check "  ... and programmed or erased nothing" test "$(cat /sys/module/cowftl_simmtd/parameters/ops)" = "$ops0"
        echo 0 > /sys/module/cowftl_simmtd/parameters/write_protect
        check "cowftl's tail survives the loader" load_ftl mtd=$q1
        check "  ... e2fsck clean" e2fsck -fn /dev/cowftl0
        mount -o ro /dev/cowftl0 /mnt/c
        check "  ... every file intact" bash -c "cd /mnt/c && sha256sum -c --quiet /tmp/tail.sha"
        umount /mnt/c
        rmmod cowftl
        "$MU/mtdpart" del /dev/mtd$w0 $q1; "$MU/mtdpart" del /dev/mtd$w0 $q0
        rmmod ubifs ubi cowftl_simmtd
    else
        fail "cowftl_simmtd + ubi for the loader view"
    fi
fi


# ---- 8. tests/ipad-nand.sh, the iPad's raw-NAND script, on a real MTD driver --
# The iPad layout in miniature: nandsim split into "apple-nand" (UBI + a
# mounted UBIFS that a background writer keeps busy, like the live root) and
# "apple-nand-raw" (64 MiB). The very script the iPad runs, with cowftl's
# cut_after hook for the power cuts; afterwards the UBIFS must be intact.
MU=$MTDUTILS
if [ -x "$MU/ubiformat" ] && modprobe nandsim $NAND_ID && modprobe ubi && modprobe ubifs; then
    m0=$(mtdnum "NAND 256MiB 1,8V 8-bit")
    "$MU/mtdpart" add /dev/mtd$m0 apple-nand 0 $((1536 * EB))
    "$MU/mtdpart" add /dev/mtd$m0 apple-nand-raw $((1536 * EB)) $((512 * EB))
    r0=$(mtdnum apple-nand)
    "$MU/ubiformat" -y -q /dev/mtd$r0 && "$MU/ubiattach" -p /dev/mtd$r0 >/dev/null
    ubi=$(ubinum $r0)
    "$MU/ubimkvol" /dev/$ubi -N rootfs -m >/dev/null
    mkdir -p /mnt/root8 && mount -t ubifs $ubi:rootfs /mnt/root8
    cp -a /usr/share/man/man5 /mnt/root8/ && sync
    (cd /mnt/root8 && find man5 -type f -print0 | sort -z | xargs -0 sha256sum > /tmp/root8.sha)
    touch /tmp/root8.busy
    ( k=0; while [ -e /tmp/root8.busy ]; do k=$((k + 1)); head -c 65536 /dev/urandom > /mnt/root8/log.$((k % 20));
        sync -f /mnt/root8; sleep 0.2; done ) &
    busy=$!
    rm -rf /tmp/nandrun && mkdir -p /tmp/nandrun
    D=/tmp/nandrun MTD=apple-nand-raw KO=$S/cowftl.ko CUTS=6 sh "$(dirname "$GUEST_SCRIPT")/ipad-nand.sh"
    rm -f /tmp/root8.busy; wait $busy
    sed -n 's/^\(PASS\|FAIL\|INFO\|SUMMARY\)/  ipad-nand: \1/p' /tmp/nandrun/run.log | grep -vE 'INFO   (geometry|volume|blocks|memdelta|user|prog|erases|replayed)'
    check "ipad-nand.sh on nandsim: SUMMARY fail=0" grep -qE '^SUMMARY pass=[0-9]+ fail=0$' /tmp/nandrun/run.log
    check "ipad-nand.sh: at least 40 checks ran" \
        test "$(sed -n 's/^SUMMARY pass=\([0-9]*\).*/\1/p' /tmp/nandrun/run.log)" -ge 40
    check "the busy UBIFS beside it is intact" bash -c "cd /mnt/root8 && sha256sum -c --quiet /tmp/root8.sha"
    umount /mnt/root8 && "$MU/ubidetach" -p /dev/mtd$r0
    check "UBI re-attaches the root part cleanly" "$MU/ubiattach" -p /dev/mtd$r0
    "$MU/ubidetach" -p /dev/mtd$r0
    rmmod ubifs ubi nandsim 2>/dev/null
elif [ ! -x "$MU/ubiformat" ]; then
    info "no mtd-utils: ipad-nand.sh on nandsim skipped"
else
    fail "nandsim + ubi for ipad-nand.sh"
fi

check "kernel log complete (ring buffer did not wrap)" \
    bash -c "dmesg | head -1 | grep -qE '^\[ *0\.000000\]'"
check "no WARN/BUG/hung task in dmesg" no_kernel_warnings
dmesg > /out/dmesg.txt
echo "SUMMARY pass=$P fail=$F"
sync
sleep 1
echo o > /proc/sysrq-trigger
sleep 30
