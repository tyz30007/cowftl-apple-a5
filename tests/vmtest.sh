#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/vmtest.sh - root-free kernel test bench for cowftl.
#
# Boots the host's own kernel in a KVM guest whose root is the host's / over
# 9p (read-only, tmpfs overlay), loads build/kmod-host/*.ko and runs
# tests/vm-guest.sh as PID 1. Nothing on the host is modified; a module bug
# can only take down the guest. Results: build/vm-results/.
#
#   make kmod && tests/vmtest.sh [ITERATIONS]
#   GUEST=vm-powerloss.sh SEED=n TIMEOUT=s tests/vmtest.sh ROUNDS
#       (the iPad power-loss rounds; needs build/alpine-root, see that script)
#   MEM=MiB (2048) and KAPPEND="kernel parameters" change the guest.
#   KERNEL=bzImage boots that instead of the host's; virtio-9p, overlayfs and
#   whatever the test needs have to be built in.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
KVER=${KVER:-$(uname -r)}
KDIR=/usr/lib/modules/$KVER
GUEST=${GUEST:-vm-guest.sh}
OUT=${OUT:-$ROOT/build/vm-results}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/cowftl-vm.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$OUT"
rm -rf "${OUT:?}"/*
[ -f "$ROOT/build/kmod-host/cowftl.ko" ] || { echo "run make kmod first"; exit 1; }

R=$WORK/initramfs
mkdir -p "$R"/{bin,dev,proc,sys,newroot,lower,upper,mods,usr/lib}
ln -s usr/lib "$R/lib"; ln -s usr/lib "$R/lib64"
copy_bin() {
    local p; p=$(command -v "$1")
    install -D "$p" "$R/bin/$1"
    { ldd "$p" | grep -o '/[^ ]*'; readelf -l "$p" | sed -n 's/.*interpreter: \(.*\)]/\1/p'; } |
    while read -r lib; do
        real=$(readlink -f "$lib"); install -D "$real" "$R/usr/lib/$(basename "$lib")"
    done
}
for b in bash mount kmod mkdir chroot; do copy_bin "$b"; done
ln -s kmod "$R/bin/insmod"
n=0
for m in fs/netfs/netfs net/9p/9pnet net/9p/9pnet_virtio fs/9p/9p fs/overlayfs/overlay; do
    [ -z "${KERNEL:-}" ] || break
    n=$((n + 1))
    zstd -qdc "$KDIR/kernel/$m.ko.zst" > "$R/mods/$(printf %02d $n)-$(basename $m).ko"
done
cat > "$R/init" <<'EOF'
#!/bin/bash
export PATH=/bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
for m in /mods/*.ko; do [ ! -e "$m" ] || insmod "$m" || echo "insmod $m failed"; done
mount -t 9p -o trans=virtio,version=9p2000.L,ro,msize=262144,cache=loose hostroot /lower
mount -t tmpfs tmpfs /upper; mkdir -p /upper/u /upper/w
mount -t overlay overlay -o lowerdir=/lower,upperdir=/upper/u,workdir=/upper/w /newroot
for d in proc sys dev; do mount --move /$d /newroot/$d; done
exec chroot /newroot /bin/bash "$GUEST_SCRIPT"
EOF
chmod +x "$R/init"
(cd "$R" && find . | cpio -o -H newc --quiet) | gzip -1 > "$WORK/initramfs.gz"

timeout "${TIMEOUT:-2400}" qemu-system-x86_64 \
    -enable-kvm -cpu host -smp 2 -m "${MEM:-2048}" -nographic -no-reboot \
    -kernel "${KERNEL:-$KDIR/vmlinuz}" -initrd "$WORK/initramfs.gz" \
    -append "console=ttyS0 rdinit=/init panic=-1 loglevel=4 log_buf_len=16M GUEST_SCRIPT=$HERE/$GUEST COWFTL_SRC=$ROOT/build/kmod-host MTDUTILS=$ROOT/build/mtd-utils/usr/bin ALPINE=$ROOT/build/alpine-root SEED=${SEED:-6} CUTS=${1:-10} ${KAPPEND:-}" \
    -virtfs local,path=/,mount_tag=hostroot,security_model=none,readonly=on,multidevs=remap \
    -virtfs local,path="$OUT",mount_tag=out,security_model=none,multidevs=remap \
    > "$OUT/console.log" 2>&1 || true
G=$OUT/guest.log
if [ ! -s "$G" ]; then	# the guest's tee to 9p wrote nothing (seen with vm-fastmap.sh): use the console
    G=$OUT/guest-console.log
    tr -d '\r' < "$OUT/console.log" | grep -aE '^(PASS|FAIL|SUMMARY|INFO)' > "$G" || true
fi
grep -E '^(PASS|FAIL|SUMMARY|INFO)' "$G" || { echo "no guest log"; tail -30 "$OUT/console.log"; exit 1; }
grep -q '^SUMMARY .* fail=0' "$G"
