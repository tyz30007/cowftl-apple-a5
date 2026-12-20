#!/bin/sh
# Erase the cowftl raw region (mtd1 "apple-nand-raw", 128 x 2 MiB SLC blocks)
# so a new cowftl format version can be created on it. Guards: exact /proc/mtd
# lines for the split, cowftl not loaded, no UBI header on mtd1. Then proves
# the whole partition reads back as 0xff.
set -e
grep -qx 'mtd0: 1fea00000 00200000 "apple-nand"' /proc/mtd || { echo "ABORT: mtd0 is not the split UBI root"; exit 2; }
grep -qx 'mtd1: 10000000 00200000 "apple-nand-raw"' /proc/mtd || { echo "ABORT: mtd1 is not apple-nand-raw (256 MiB)"; exit 2; }
grep -q '^cowftl ' /proc/modules && { echo "ABORT: cowftl is loaded"; exit 2; }
[ "$(dd if=/dev/mtd1 bs=4 count=1 2>/dev/null)" != "UBI#" ] || { echo "ABORT: UBI header on mtd1"; exit 2; }
echo "guards ok: $(grep '^mtd1:' /proc/mtd)"
echo "first bytes before: $(dd if=/dev/mtd1 bs=4 count=1 2>/dev/null)"
flash_erase /dev/mtd1 0 0 2>&1 | tail -2
nonff=$(dd if=/dev/mtd1 bs=1M 2>/dev/null | tr -d '\377' | wc -c)
echo "bytes not 0xff in the whole partition after erase: $nonff"
[ "$nonff" = 0 ] || exit 3
dmesg | grep -iE 'apple_mtd.*(erase|fail|error)|marked bad' | tail -5
echo ERASE_OK
