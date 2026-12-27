#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# vm-rootcuts.sh - cut_drive.py and ipad-cuts.py in ROOT mode, in the VM, before anybody holds down a button for them.  The "system" is a
# cowftl volume with some thousand files that stays mounted; the simulated flash loses its power after 10 to 10,000 programs and erases.
#   make kmod && GUEST=vm-rootcuts.sh MEM=3000 SEED=n tests/vmtest.sh ROUNDS       (and one round before them without a cut, as on the iPad)
#   KAPPEND="NB=3584" MEM=9200         as many blocks as on the iPad (its flash is in the guest's memory)
#   KAPPEND="BREAK=file"               damage that has to be noticed, one of: file (a byte of a system file), gone (one is deleted), mode (its rights),
#                                      fsck (an inode is cleared), whole (a file that is only ever replaced is half old), old (a block of an old test file),
#                                      ext4 (an error is noted)
#   KAPPEND="COWFTL_KO=/path/x.ko"     a module with a mistake in it: has to be noticed as well
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run; mount -t tmpfs tmpfs /tmp; mkdir -p /out; ln -sf /proc/self/fd /dev/fd
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
mount -t debugfs none /sys/kernel/debug
exec > >(tee -a /out/guest.log) 2>&1
finish() { dmesg | cat /tmp/cut/dmesg-before - > /out/dmesg.txt 2> /dev/null; echo "SUMMARY $*"; sync; sleep 1; echo o > /proc/sysrq-trigger; sleep 5; }
for m in mtd lz4_compress lz4_decompress ext4; do modprobe $m 2> /dev/null; done
export VM=1 KO="${COWFTL_KO:-$COWFTL_SRC/cowftl.ko}" SEED="${SEED:-6}" KOPTS ROOT=/tmp/sys HOOK=/tmp/hook MNT_OPTS="${MNT_OPTS:-noatime,discard}"
insmod "$COWFTL_SRC/cowftl_simmtd.ko" name=apple-nand-raw page_size=16384 ppb=128 nblocks="${NB:-512}" seed="$SEED" || finish "pass=0 fail=1"
insmod "$KO" mtd=apple-nand-raw format=apple-nand-raw && mkfs.ext4 -q -e remount-ro -m 1 /dev/cowftl0 || finish "pass=0 fail=1"
mkdir -p $ROOT /tmp/cut; echo 1 > /tmp/cut/vmboot; mount -o "$MNT_OPTS" /dev/cowftl0 $ROOT
mkdir -p $ROOT/{usr,etc/cascadia,var/lib,var/log,root}; mkdir $ROOT/usr/include; cp -a /usr/include/{linux,asm,bits,*.h} $ROOT/usr/include/; cp -a /usr/share/zoneinfo $ROOT/usr/
echo 1 > $ROOT/var/lib/p105-boots; echo old > $ROOT/etc/settings; sync
printf '#!/bin/sh\necho "round $1, $2, $3"\n' > /tmp/hook; chmod 755 /tmp/hook
echo "INFO kernel $(uname -r), $(basename "$KO") $(sha256sum "$KO" | cut -c1-16), seed $SEED, ${NB:-512} blocks, $(find $ROOT | wc -l) names, $(df -m $ROOT | awk 'END { print $3 " of " $2 " MiB" }')"
drive() { python3 "$(dirname "$0")/cut_drive.py" /tmp/cuts "$1"; }
n=$((${CUTS:-10} + 1)) h=$((${CUTS:-10} / 2 + 1)); T=$ROOT/root/.cut-test
{
    DRY=16 SLOW=6 drive 1; grep '^H ' /tmp/cuts/round-1.log | sed -n 's/.*writes=\([0-9]*\) .*/\1/p' | awk '{ d = $1 - o; o = $1; if (NR > 1) print d }' | tail -n 14 | tr '\n' ' ' | sed 's/^/INFO sectors written each second, slow at the end: /'; echo
    drive $h || echo "ENDED rc $?"
    if [ -n "$BREAK" ]; then
        case $BREAK in
        file) f=$(find $ROOT/usr/include -name '*.h' -size +8k | sort | sed -n 7p); printf X | dd of="$f" bs=1 seek=5000 conv=notrunc 2> /dev/null ;;
        gone) rm "$(find $ROOT/usr/include -name '*.h' | sort | sed -n 9p)" ;;
        mode) chmod 4777 $ROOT/usr/include/stdio.h ;;
        fsck) i=$(stat -c %i $ROOT/usr/include/stdio.h); umount $ROOT; debugfs -w -R "clri <$i>" /dev/cowftl0 2> /dev/null; mount -o noatime,discard /dev/cowftl0 $ROOT ;;
        whole) python3 - $T/9 "$SEED" "$(dirname "$0")/ipad-cuts.py" << 'E'
import struct, sys
d = {}
exec(open(sys.argv[3]).read().split('\ncmd, a = ')[0], d)       # its Data, without running anything
v = struct.unpack('<I', open(sys.argv[1], 'rb').read()[12:16])[0]
with open(sys.argv[1], 'r+b') as f:
    f.seek(8 * 4096)
    f.write(b''.join(d['Data'](int(sys.argv[2])).sector(9, i, v + 1, 1) for i in range(8, 16)))
E
            ;;
        old) f=$(find $T -name '1[0-9]*' -size +64k | sort | sed -n 11p); dd if=/dev/urandom of="$f" bs=4096 seek=9 count=1 conv=notrunc 2> /dev/null ;;
        ext4) echo test > /sys/fs/ext4/cowftl0/trigger_fs_error; mount -o remount,rw $ROOT ;;
        esac
        sync; echo "INFO broken on purpose: $BREAK"; drive end || echo "ENDED rc $?"
    else
        rm -f /tmp/cuts/{verify-$h.log,model-$h.json}   # as if the PC had died after that cut, before it could look
        drive "$n" && OF=$n drive 99 && drive end      # OF: one more cut, and then it has to end by itself
        echo "INFO left: $(find $T 2> /dev/null | wc -l) files of the test, $(cat $ROOT/etc/settings)"
    fi
} 2>&1 | sed -E 's/^([0-9:]+) (PASS|FAIL)/\2 \1/; s/^([0-9:]+ )/INFO \1/; s/^ENDED/INFO ended/' | tee /tmp/said
cp /tmp/cuts/ledger.txt /out/; cp /tmp/cuts/round-[0-9]*.log /tmp/cuts/verify-[0-9]*.log /out/ 2> /dev/null
p=$(grep -c '^PASS' /tmp/said); f=$(grep -c '^FAIL' /tmp/said)
grep '^blocks\|^wear\|^erases' /sys/kernel/debug/cowftl/stats | sed 's/^/INFO /'
v=$(cat /sys/module/cowftl_simmtd/parameters/violations); w=$(dmesg | cat /tmp/cut/dmesg-before - 2> /dev/null | grep -cE 'WARNING:|BUG:|Oops|INFO: task .* blocked')
[ "$v$w" = 00 ] || { echo "FAIL $v NAND rules broken, $w kernel warnings"; f=$((f + 1)); }
[ -n "$BREAK" ] || grep -q "DONE: 1 rounds with a cut, all passed; $n cuts since" /tmp/said || { echo "FAIL OF=$n didn't end it"; f=$((f + 1)); }
[ -n "$BREAK" ] || grep -q 'CLEAN .* 0 left' /tmp/said || { echo "FAIL it didn't get to its end"; f=$((f + 1)); }
finish "pass=$p fail=$f"
