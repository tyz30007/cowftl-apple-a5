#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/build-ubi-fastmap.sh - ubi.ko WITH fastmap for the host kernel, for the
# KVM bench (tests/vm-fastmap.sh).
#
# The host's own ubi.ko is built without CONFIG_MTD_UBI_FASTMAP, so loading it
# with fm_autoconvert=1 silently runs without fastmap, unlike the iPad. This
# fetches drivers/mtd/ubi of the host's kernel version from kernel.org and
# builds two variants into build/ubi-km/:
#   stock/    as released, fastmap on
#   patched/  plus the read-only attach fix (cascadia-main
#             devices/a5/patches/tree/0016-ubi-wl-read-only-attach-keeps-stale-fastmap.patch)
#   cmdlinepart/  cmdlinepart.ko (the host has none), for tests/vm-ubi-ro-repro.sh
#   source.patch  a copy of PATCH (vm-ubi-ro-repro.sh runs the reproducer in its changelog)
# UBI_SRC=<kernel tree> takes drivers/mtd/ubi from a local tree instead (e.g. the
# mainline tree a patch for upstream is made in; PATCH= that patch).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
KREL=$(uname -r)
TAG=v${KREL%%-*}
KB=/usr/lib/modules/$KREL/build
OUT=$ROOT/build/ubi-km
PATCH=${PATCH:-$HOME/ipad-mini1/cascadia-main/devices/a5/patches/tree/0016-ubi-wl-read-only-attach-keeps-stale-fastmap.patch}
FILES="attach.c build.c cdev.c debug.c debug.h eba.c fastmap.c fastmap-wl.c io.c kapi.c misc.c
       ubi.h ubi-media.h upd.c vmt.c vtbl.c wl.c wl.h"
rm -rf "$OUT"
mkdir -p "$OUT/src"
for f in $FILES; do
    if [ -n "${UBI_SRC:-}" ]; then
        cp "$UBI_SRC/drivers/mtd/ubi/$f" "$OUT/src/$f"
        continue
    fi
    curl -sfL -o "$OUT/src/$f" \
        "https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/plain/drivers/mtd/ubi/$f?h=$TAG" ||
        { echo "fetch $f ($TAG) failed"; exit 1; }
done
[ -n "${UBI_SRC:-}" ] && TAG="$(git -C "$UBI_SRC" log -1 --format=%h 2>/dev/null || echo local) (local tree)"
for v in stock patched; do
    mkdir -p "$OUT/$v"
    cp "$OUT"/src/* "$OUT/$v/"
    cat > "$OUT/$v/Kbuild" <<'EOF'
obj-m := ubi.o
ubi-y := vtbl.o vmt.o upd.o build.o cdev.o kapi.o eba.o io.o wl.o attach.o misc.o debug.o fastmap.o
ccflags-y := -DCONFIG_MTD_UBI_FASTMAP=1
EOF
done
# the patch is against 6.12; its one hunk applies by content
(cd "$OUT/patched" && patch -s -p4 --no-backup-if-mismatch < "$PATCH")
grep -q 'UBI_FM_SB_VOLUME_ID && !ubi->ro_mode' "$OUT/patched/wl.c"
cp "$PATCH" "$OUT/source.patch"	# vm-ubi-ro-repro.sh runs the reproducer in its changelog
for v in stock patched; do
    make -s -C "$KB" M="$OUT/$v" modules
    echo "$v: $(sha256sum "$OUT/$v/ubi.ko" | cut -c1-16) ($TAG, fastmap on)"
done
# cmdlinepart.ko of the host's version, for the standard-driver reproducer
# (tests/vm-ubi-ro-repro.sh: block2mtd + an mtdparts "ro" partition). The host
# kernel is built with CONFIG_MTD_CMDLINE_PARTS off.
KTAG=v${KREL%%-*}
mkdir -p "$OUT/cmdlinepart"
curl -sfL -o "$OUT/cmdlinepart/cmdlinepart.c" \
    "https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/plain/drivers/mtd/parsers/cmdlinepart.c?h=$KTAG" ||
    { echo "fetch cmdlinepart.c ($KTAG) failed"; exit 1; }
echo 'obj-m := cmdlinepart.o' > "$OUT/cmdlinepart/Kbuild"
make -s -C "$KB" M="$OUT/cmdlinepart" modules
echo "cmdlinepart: $(sha256sum "$OUT/cmdlinepart/cmdlinepart.ko" | cut -c1-16) ($KTAG)"
