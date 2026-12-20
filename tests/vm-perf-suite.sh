#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/vm-perf-suite.sh - Real-kernel KVM performance & verification suite
# for UBI fastmap (stock vs optimized) and cowftl + ext4 (v3 vs inline_defer
# + fast_commit + read coalescing + group-commit fsync + sparse trim).
#
# Run via:
#   GUEST=vm-perf-suite.sh OUT=build/perf-suite/vm ./tests/vmtest.sh
set -u
export PATH=$MTDUTILS:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
# Clear SUID bits on guest overlay copies of mount/umount so 9p userns UID
# mapping never drops EUID from root (0) to nobody (65534).
chmod u-s /usr/bin/mount /usr/bin/umount 2>/dev/null || true
ln -sf /proc/self/fd /dev/fd
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp
mount -t debugfs none /sys/kernel/debug
mkdir -p /mnt/out /mnt/fs /mnt/ubifs
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /mnt/out
LOG=/mnt/out/guest.log
exec > >(tee "$LOG") 2>&1

PASS=0; FAIL=0
ok()   { PASS=$((PASS + 1)); echo "PASS $*"; }
fail() { FAIL=$((FAIL + 1)); echo "FAIL $*"; }
chk()  { if "$@"; then ok "$*"; else fail "$*"; fi; }

ROOT_DIR=$(cd "$COWFTL_SRC/../.." && pwd)
UBI_STOCK=$ROOT_DIR/build/ubi-km/stock/ubi.ko
UBI_OPT=$ROOT_DIR/build/perf-suite/ubi-opt/ubi.ko
FSBENCH=$ROOT_DIR/build/fsbench.x86

read_sim_stats() {
    # outputs: reads progs erases
    sed -n 's/reads=\([0-9]*\) progs=\([0-9]*\) erases=\([0-9]*\)/\1 \2 \3/p' \
        /sys/module/cowftl_simmtd/parameters/io_stats
}

sim_delta() {
    local r0=$1 p0=$2 e0=$3
    local r1 p1 e1
    read -r r1 p1 e1 < <(read_sim_stats)
    echo "$((r1 - r0)) $((p1 - p0)) $((e1 - e0))"
}

echo "INFO === SUITE A: UBI Fastmap (Stock vs Optimized: sparse + pool + O(1) attach + GF(2) CRC + 0016) ==="

modprobe mtd || true
insmod "$COWFTL_SRC/cowftl_simmtd.ko" page_size=16384 ppb=128 nblocks=384 name=apple-nand-fm
MTD_DEV=/dev/mtd0
[ -c "$MTD_DEV" ] && ok "simmtd loaded (384 x 128 x 16KiB = 768 MiB, iPad LEB 2064384 B)" || fail "no mtd0"

# Format UBI + create UBIFS volume + populate with 160 MiB of incompressible + compressible data
ubiformat -q -y "$MTD_DEV"
insmod "$UBI_STOCK" fm_autoconvert=1
ubiattach -p "$MTD_DEV" >/dev/null
ubimkvol /dev/ubi0 -N rootfs -m >/dev/null
modprobe ubifs || true
mount -t ubifs -o compr=lzo,chk_data_crc /dev/ubi0_0 /mnt/ubifs
mkdir -p /mnt/ubifs/data
for i in $(seq 1 40); do
    dd if=/dev/urandom of="/mnt/ubifs/data/f${i}.bin" bs=1M count=2 status=none
done
for i in $(seq 1 80); do
    head -c 524288 /usr/bin/bash > "/mnt/ubifs/data/elf${i}.bin"
done
sync
(cd /mnt/ubifs/data && sha256sum *.bin) > /tmp/ubifs.sha256
umount /mnt/ubifs

# 1. Stock UBI: detach (writes stock fastmap) + attach (reads stock fastmap)
read -r r0 p0 e0 < <(read_sim_stats)
t0=$(date +%s%N)
ubidetach -p "$MTD_DEV"
t1=$(date +%s%N)
read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
echo "INFO UBI_STOCK_DETACH: reads=$dr progs=$dp erases=$de wall_ms=$(( (t1 - t0) / 1000000 ))"

dmesg -C
read -r r0 p0 e0 < <(read_sim_stats)
t0=$(date +%s%N)
ubiattach -p "$MTD_DEV" >/dev/null
t1=$(date +%s%N)
read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
dmesg | grep -q "attached by fastmap" && ok "stock UBI attached by fastmap" || fail "stock UBI fallback"
echo "INFO UBI_STOCK_ATTACH: reads=$dr progs=$dp erases=$de wall_ms=$(( (t1 - t0) / 1000000 )) est_ipad_ms=$(awk -v r="$dr" 'BEGIN{printf "%.1f", r*0.95}')"

# Detach & switch to optimized UBI (unload ubifs first so ubi can unload!)
ubidetach -p "$MTD_DEV"
rmmod ubifs 2>/dev/null || true
rmmod ubi || fail "rmmod stock ubi"

# 2. Optimized UBI attaching STOCK fastmap (forward compatibility check!)
insmod "$UBI_OPT" fm_autoconvert=1 fm_pool_size=16 || fail "insmod opt ubi"
dmesg -C
read -r r0 p0 e0 < <(read_sim_stats)
t0=$(date +%s%N)
ubiattach -p "$MTD_DEV" >/dev/null
t1=$(date +%s%N)
read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
dmesg | grep -q "attached by fastmap" && ok "opt UBI attached STOCK fastmap (forward compat)" || fail "opt UBI failed stock fastmap"
echo "INFO UBI_OPT_ON_STOCK_FM: reads=$dr progs=$dp erases=$de wall_ms=$(( (t1 - t0) / 1000000 ))"

# Detach writes SPARSE + GF(2)-CRC fastmap with pool_size=16
read -r r0 p0 e0 < <(read_sim_stats)
t0=$(date +%s%N)
ubidetach -p "$MTD_DEV"
t1=$(date +%s%N)
read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
echo "INFO UBI_OPT_DETACH: reads=$dr progs=$dp erases=$de wall_ms=$(( (t1 - t0) / 1000000 ))"
[ "$dp" -le 12 ] && ok "sparse fastmap detach wrote <=12 pages (actual=$dp)" || fail "sparse detach wrote $dp pages"

# Re-attach with optimized UBI (measures sparse + pool_size=16 + O(1) attach + GF(2) CRC!)
dmesg -C
read -r r0 p0 e0 < <(read_sim_stats)
t0=$(date +%s%N)
ubiattach -p "$MTD_DEV" >/dev/null
t1=$(date +%s%N)
read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
dmesg | grep -q "attached by fastmap" && ok "opt UBI attached sparse fastmap" || fail "opt UBI fallback on sparse"
echo "INFO UBI_OPT_ATTACH: reads=$dr progs=$dp erases=$de wall_ms=$(( (t1 - t0) / 1000000 )) est_ipad_ms=$(awk -v r="$dr" 'BEGIN{printf "%.1f", r*0.95}')"

# Verify UBIFS data SHA-256 intact
mount -t ubifs -o ro /dev/ubi0_0 /mnt/ubifs
(cd /mnt/ubifs/data && sha256sum -c --quiet /tmp/ubifs.sha256) && ok "UBIFS 120 files SHA-256 intact after opt fastmap" || fail "UBIFS SHA-256 mismatch"
umount /mnt/ubifs
ubidetach -p "$MTD_DEV"

# 3. Verify read-only attach with fastmap disabled (0016 fix intact!)
echo 1 > /sys/module/cowftl_simmtd/parameters/write_protect
read -r r0 p0 e0 < <(read_sim_stats)
if ubiattach -f -p "$MTD_DEV" >/dev/null 2>&1; then
    read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
    [ "$dp" -eq 0 ] && [ "$de" -eq 0 ] && ok "RO attach -f succeeded with 0 writes (0016 fix)" || fail "RO attach wrote dp=$dp de=$de"
    ubidetach -p "$MTD_DEV"
else
    fail "RO attach -f failed"
fi
echo 0 > /sys/module/cowftl_simmtd/parameters/write_protect
rmmod ubifs 2>/dev/null || true
rmmod ubi || fail "rmmod opt ubi"

# 4. Backward compatibility: STOCK UBI attaches our SPARSE + GF(2)-CRC fastmap!
insmod "$UBI_STOCK" fm_autoconvert=1 || fail "insmod stock ubi"
dmesg -C
ubiattach -p "$MTD_DEV" >/dev/null
dmesg | grep -q "attached by fastmap" && ok "STOCK UBI attached opt sparse+GF(2) fastmap (backward compat!)" || fail "stock UBI rejected opt fastmap"
mount -t ubifs -o ro /dev/ubi0_0 /mnt/ubifs
(cd /mnt/ubifs/data && sha256sum -c --quiet /tmp/ubifs.sha256) && ok "UBIFS SHA-256 intact under stock UBI" || fail "UBIFS SHA-256 fail under stock"
umount /mnt/ubifs
ubidetach -p "$MTD_DEV"
rmmod ubifs 2>/dev/null || true
rmmod ubi || fail "rmmod stock ubi end"
VIOL=$(cat /sys/module/cowftl_simmtd/parameters/violations)
[ "$VIOL" -eq 0 ] && ok "UBI suite: 0 NAND rule violations" || fail "UBI suite: $VIOL violations"
rmmod cowftl_simmtd

echo ""
echo "INFO === SUITE B: cowftl.ko + ext4 (v3_base vs v3_defer vs fc_base vs fc_defer) ==="

run_cowftl_case() {
    local label=$1 defer=$2 mkfs_opts=$3
    insmod "$COWFTL_SRC/cowftl_simmtd.ko" page_size=16384 ppb=128 nblocks=128 name=cowftl-raw
    insmod "$COWFTL_SRC/cowftl.ko" mtd=cowftl-raw format=cowftl-raw inline_defer="$defer"
    # shellcheck disable=SC2086
    mkfs.ext4 -q -F $mkfs_opts /dev/cowftl0 >/dev/null 2>&1
    mount -t ext4 -o noatime /dev/cowftl0 /mnt/fs

    # B1: 200x new 4 KiB file + fsync
    mkdir -p /mnt/fs/b1
    sync
    read -r r0 p0 e0 < <(read_sim_stats)
    "$FSBENCH" smallfiles /mnt/fs/b1 200 4096 >/dev/null
    read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
    echo "INFO COWFTL_${label}_CREATE200: reads=$dr progs=$dp erases=$de pr_per_op=$(awk -v p="$dp" 'BEGIN{printf "%.2f", p/200}')"

    # B2: 200x 4 KiB append + fdatasync
    sync
    read -r r0 p0 e0 < <(read_sim_stats)
    "$FSBENCH" appendsync /mnt/fs/app.bin 200 4096 >/dev/null
    read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
    echo "INFO COWFTL_${label}_APPEND200: reads=$dr progs=$dp erases=$de pr_per_op=$(awk -v p="$dp" 'BEGIN{printf "%.2f", p/200}')"

    # B3: 4 concurrent writers x 50 fsyncs = 200 ops (group-commit coalescing)
    mkdir -p /mnt/fs/b3/w1 /mnt/fs/b3/w2 /mnt/fs/b3/w3 /mnt/fs/b3/w4
    sync
    read -r r0 p0 e0 < <(read_sim_stats)
    for w in 1 2 3 4; do
        "$FSBENCH" smallfiles "/mnt/fs/b3/w${w}" 50 4096 >/dev/null &
    done
    wait
    read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
    echo "INFO COWFTL_${label}_CONC4x50: reads=$dr progs=$dp erases=$de pr_per_op=$(awk -v p="$dp" 'BEGIN{printf "%.2f", p/200}')"

    # B4: 16 MiB cold sequential read (coalesced multi-sector MTD reads!)
    dd if=/dev/urandom of=/mnt/fs/seq16.bin bs=1M count=16 status=none
    sync
    echo 3 > /proc/sys/vm/drop_caches
    read -r r0 p0 e0 < <(read_sim_stats)
    dd if=/mnt/fs/seq16.bin of=/dev/null bs=64K status=none
    read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
    echo "INFO COWFTL_${label}_READ16M: reads=$dr progs=$dp erases=$de ra=$(awk -v r="$dr" 'BEGIN{printf "%.2fx", r/1024}')"

    # B5: fstrim after deleting test dirs
    rm -rf /mnt/fs/b1 /mnt/fs/b3 /mnt/fs/app.bin
    sync
    t0=$(date +%s%N)
    fstrim /mnt/fs
    t1=$(date +%s%N)
    echo "INFO COWFTL_${label}_FSTRIM: wall_ms=$(( (t1 - t0) / 1000000 ))"

    # B6: Verify integrity, remount, e2fsck
    cat /sys/kernel/debug/cowftl/check | grep -q "tree ok .* counts ok" && ok "${label}: debugfs check ok" || fail "${label}: debugfs check bad"
    umount /mnt/fs
    rmmod cowftl

    read -r r0 p0 e0 < <(read_sim_stats)
    insmod "$COWFTL_SRC/cowftl.ko" mtd=cowftl-raw inline_defer="$defer"
    read -r dr dp de < <(sim_delta "$r0" "$p0" "$e0")
    echo "INFO COWFTL_${label}_REMOUNT: reads=$dr progs=$dp erases=$de"

    e2fsck -fn /dev/cowftl0 >/dev/null 2>&1 && ok "${label}: e2fsck clean after remount" || fail "${label}: e2fsck failed"
    cat /sys/kernel/debug/cowftl/check | grep -q "tree ok .* counts ok" && ok "${label}: post-remount check ok" || fail "${label}: post-remount check bad"
    rmmod cowftl
    VIOL=$(cat /sys/module/cowftl_simmtd/parameters/violations)
    [ "$VIOL" -eq 0 ] && ok "${label}: 0 NAND rule violations" || fail "${label}: $VIOL violations"
    rmmod cowftl_simmtd
}

run_cowftl_case "v3_base"  0 ""
run_cowftl_case "v3_defer" 1 ""
run_cowftl_case "fc_base"  0 "-O fast_commit"
run_cowftl_case "fc_defer" 1 "-O fast_commit"

echo "SUMMARY pass=$PASS fail=$FAIL"
sync
poweroff -f
