#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# ubi-ro-fastmap-repro.sh - read-only attach of a UBI device that has a fastmap
#
# Standard drivers only: a 64 MiB image on a loop device as block2mtd, written
# read-write with a fastmap, then the same image write-protected through an
# mtdparts "ro" partition and attached three ways. Without the fix
# ("ubi: fastmap: Don't erase outdated anchors on a read-only attach") the two
# attaches with fastmap off fail with -EROFS (error -30).
#
# Needs root, mtd-utils, and a kernel with CONFIG_MTD_UBI_FASTMAP=y, block2mtd
# and loop as modules, and cmdlinepart either as a module or built in and booted
# with mtdparts=rodisk:-(ubi-ro)ro. Run it on a test machine: it loads and
# unloads ubi and block2mtd and needs no other UBI device attached.
#
#   UBI_KO=/path/ubi.ko             insmod this ubi.ko instead of modprobe ubi
#   CMDLINEPART_KO=/path/cmdlinepart.ko   the same for cmdlinepart
#   IMG=/path/file.img              where the image goes (default /tmp)
#
# Output: one "RESULT" line per step.
set -u
IMG=${IMG:-/tmp/ubi-ro-fastmap.img}
DATA=${IMG%.img}.data
EB=131072
PEBS=512
PARTS='rodisk:-(ubi-ro)ro'
CP_LOADED=0
LOOP=

say() { echo "RESULT $*"; }
ubi_load() {
	if [ -n "${UBI_KO:-}" ]; then insmod "$UBI_KO" "$@"; else modprobe ubi "$@"; fi
}
ubi_unload() { rmmod ubifs 2>/dev/null; rmmod ubi 2>/dev/null; true; }
mtdnum() { sed -n "s/^mtd\([0-9]*\):.*\"$1\"\$/\1/p" /proc/mtd; }
mark() { N0=$(dmesg | wc -l); }
since() { dmesg | tail -n +$((N0 + 1)); }
detach() { [ -e /sys/class/ubi/ubi0 ] && ubidetach -d 0 > /dev/null 2>&1; true; }
cleanup() {
	detach
	ubi_unload
	rmmod block2mtd 2>/dev/null
	[ "$CP_LOADED" = 1 ] && rmmod cmdlinepart 2>/dev/null
	[ -n "$LOOP" ] && losetup -d "$LOOP"
	rm -f "$IMG" "$DATA"
}
die() { echo "ERROR $*"; cleanup; exit 1; }

# try NAME CMD...: run one attach and report how it went
try() {
	name=$1
	shift
	mark
	"$@" > /dev/null 2>&1
	rc=$?
	log=$(since)
	if [ $rc -eq 0 ] && [ -e /dev/ubi0_0 ]; then
		how=scan
		echo "$log" | grep -q 'attached by fastmap' && how=fastmap
		data=bad
		[ "$(sha256sum < /dev/ubi0_0)" = "$DATASHA" ] && data=ok
		say "$name attached ($how) data=$data"
	else
		err=$(echo "$log" | grep -o 'error -[0-9]*' | tail -n 1)
		say "$name FAILED rc=$rc ${err:-}"
		echo "$log" | grep -E 'ubi[0-9]* error|UBI error' | sed 's/^/    /'
	fi
}

for t in losetup ubiformat ubiattach ubidetach ubimkvol ubiupdatevol; do
	command -v $t > /dev/null || { echo "ERROR $t not found"; exit 1; }
done
modprobe loop 2>/dev/null
rm -f "$IMG"
truncate -s $((EB * PEBS)) "$IMG" || die "truncate"
LOOP=$(losetup -f --show "$IMG") || die "losetup"
if [ -n "${CMDLINEPART_KO:-}" ]; then
	insmod "$CMDLINEPART_KO" "mtdparts=$PARTS" || die "insmod cmdlinepart"
	CP_LOADED=1
elif modprobe cmdlinepart "mtdparts=$PARTS" 2>/dev/null; then
	CP_LOADED=1
fi

# 1. Read-write: label "rwdisk" has no mtdparts entry, so the device is writable.
modprobe block2mtd "block2mtd=$LOOP,128KiB,rwdisk" || die "block2mtd"
m=$(mtdnum rwdisk)
[ -n "$m" ] || die "no rwdisk in /proc/mtd"
ubiformat -y -q "/dev/mtd$m" || die "ubiformat"
ubi_load fm_autoconvert=1 || die "load ubi"
ubiattach -p "/dev/mtd$m" > /dev/null || die "ubiattach"
ubimkvol /dev/ubi0 -N repro -t static -s 2MiB > /dev/null || die "ubimkvol"
head -c 1048576 /dev/urandom > "$DATA"
ubiupdatevol /dev/ubi0_0 "$DATA" || die "ubiupdatevol"
DATASHA=$(sha256sum < "$DATA")
ubidetach -p "/dev/mtd$m" || die "ubidetach"	# writes the fastmap
ubi_unload
rmmod block2mtd
sync
IMGSHA=$(sha256sum < "$LOOP")
say "rw-setup done (mtd$m, $PEBS PEBs, static volume of 1 MiB, fastmap written at detach)"

# 2. Read-only: label "rodisk" gets mtdparts' "ro" partition, ubi-ro.
modprobe block2mtd "block2mtd=$LOOP,128KiB,rodisk" || die "block2mtd"
r=$(mtdnum ubi-ro)
[ -n "$r" ] || die "no ubi-ro partition: cmdlinepart needs mtdparts=$PARTS"
flags=$(cat "/sys/class/mtd/mtd$r/flags")
[ $((flags & 0x400)) -eq 0 ] || die "mtd$r is writable (flags $flags)"
say "ro-partition mtd$r flags=$flags (MTD_WRITEABLE clear)"
ubi_load || die "load ubi"
try "ro-ubiattach" ubiattach -p "/dev/mtd$r"
detach
try "ro-ubiattach-f" ubiattach -f -p "/dev/mtd$r"
detach
ubi_unload
try "ro-ubi.mtd=ubi-ro" ubi_load mtd=ubi-ro
detach
ubi_unload
rmmod block2mtd
sync
if [ "$(sha256sum < "$LOOP")" = "$IMGSHA" ]; then
	say "image unchanged by the read-only attaches"
else
	say "image CHANGED by the read-only attaches"
fi

# 3. Read-write again: the fastmap is still there and still used.
modprobe block2mtd "block2mtd=$LOOP,128KiB,rwdisk" || die "block2mtd"
m=$(mtdnum rwdisk)
ubi_load fm_autoconvert=1 || die "load ubi"
try "rw-reattach" ubiattach -p "/dev/mtd$m"
cleanup
