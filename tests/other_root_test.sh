#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/other_root_test.sh - ipad/other-root on the PC: a fake root, fake mount, ubiattach, insmod, e2fsck.
# SH= another shell (the iPad's BusyBox under qemu-arm).
set -u
T=$(cd "$(dirname "$0")/.." && pwd)
W=$(mktemp -d "${TMPDIR:-/tmp}/ort.XXXXXX")
trap 'rm -rf "$W"' EXIT
pass=0 fail=0
ok() { pass=$((pass + 1)); echo "PASS $1"; }
bad() { fail=$((fail + 1)); echo "FAIL $1"; }
mkdir -p "$W/bin"
prog() { { echo '#!/bin/bash'; echo "R=$W/r W=$W"; echo 'echo "${0##*/} $*" >> $W/calls'; cat; } > "$W/bin/$1"; chmod +x "$W/bin/$1"; }
prog mount <<'E'
[ ! -e $W/nomount ] || exit 1
for d; do :; done
case "$*" in *ubifs*) echo "ubi0:rootfs $d ubifs ro 0 0" ;; *) echo "/dev/cowftl0 $d ext4 ro 0 0"; cp -a $W/vol/. "$d/" ;; esac >> $R/proc/mounts
E
prog umount <<'E'
[ ! -e $W/busy ] || exit 1
if grep -q "/dev/cowftl0 $1 " $R/proc/mounts; then rm -rf $W/vol; cp -a "$1" $W/vol; rm -rf "$1"/*; fi
grep -v " $1 " $R/proc/mounts > $W/m; cat $W/m > $R/proc/mounts
E
prog ubiattach <<'E'
mkdir -p $R/sys/class/ubi/ubi0
E
prog ubidetach <<'E'
rm -r $R/sys/class/ubi/ubi0
E
prog insmod <<'E'
mkdir -p $R/sys/block/cowftl0
E
prog rmmod <<'E'
rm -r $R/sys/block/cowftl0
E
prog e2fsck <<'E'
[ ! -e $W/broken ] || exit 4
E
prog sync <<'E'
E
root() {    # main|spare|old
    rm -rf "$W/r" "$W/vol" "$W/calls" "$W/nomount" "$W/busy" "$W/broken"; R=$W/r
    mkdir -p "$R"/{proc,dev,mnt,etc/cascadia,sys/class/ubi,sys/block,sys/kernel/debug/cowftl,sys/fs/ext4/cowftl0} "$W/vol/etc/cascadia"
    printf 'dev:    size   erasesize  name\nmtd0: 4ea00000 00200000 "apple-nand"\nmtd1: 1c0000000 00200000 "apple-nand-raw"\n' > "$R/proc/mtd"
    echo "tree ok (0), 5 keys" > "$R/sys/kernel/debug/cowftl/check"; echo 0 > "$R/sys/fs/ext4/cowftl0/errors_count"
    case $1 in
    main) echo '/dev/cowftl0 / ext4 rw 0 0' > "$R/proc/mounts"; mkdir "$R/sys/block/cowftl0" ;;
    spare) echo 'ubi0:rootfs / ubifs rw 0 0' > "$R/proc/mounts"; mkdir "$R/sys/class/ubi/ubi0"; : > "$R/etc/cascadia/spare-root" ;;
    old) echo 'ubi0:rootfs / ubifs rw 0 0' > "$R/proc/mounts" ;;
    esac
}
# the script sets PATH itself
sed "s|^export PATH=|export PATH=$W/bin:|" "$T/ipad/other-root" > "$W/other-root"
run() { rm -f "$W/calls"; out=$(OTHER_ROOT=$R ${SH:-sh} "$W/other-root" "$@" 2>&1); rc=$?; }
calls() { cut -d' ' -f1 "$W/calls" 2>/dev/null | tr '\n' ' '; }
want() {    # NAME RC CALLS PATTERN
    [ "$rc" = "$2" ] && [ "$(calls)" = "$3" ] && echo "$out" | grep -qE -- "$4" && ok "$1" || bad "$1: rc $rc (want $2), calls '$(calls)' (want '$3'), out: $out"
}
root main; run; want "main: says so" 0 "" 'The main system runs.*'
echo "$out" | grep -q 'Next start: the main system' && ok "main: and what comes next" || bad "main next: $out"
echo x > "$R/etc/cascadia/root.tries"; run; want "main: a start that isn't good yet is shown" 0 "" 'did.*n.t reach the desktop.*: 1$'
run spare; want "main: the spare one next time" 0 "sync " 'spare system, once'
[ -e "$R/etc/cascadia/root.spare" ] && ok "main: as a file stage 1 looks for" || bad "no root.spare"
run; want "main: status shows it" 0 "" 'Next start: the spare system, once'
run main; want "main: taken back" 0 "sync " 'Next start: the main system'
[ ! -e "$R/etc/cascadia/root.spare" ] && [ ! -e "$R/etc/cascadia/root.tries" ] && ok "main: both files gone" || bad "files left"
run mount; want "main: the spare one's files" 0 "ubiattach mount " 'under .*/mnt/other \(ro\)'
grep -q '^mount -t ubifs -o ro,noatime,compr=lzo,chk_data_crc ubi0:rootfs' "$W/calls" && grep -q "^ubiattach -p /dev/mtd0" "$W/calls" && ok "main: read-only, checked, by the MTD's name" || bad "mount options: $(cat "$W/calls")"
run mount; want "main: not twice" 1 "" 'mounted already'
run umount; want "main: and away again" 0 "umount ubidetach " '^$'
run umount; want "main: nothing to unmount" 1 "" 'nothing is mounted'
run mount rw; grep -q '^mount -t ubifs -o rw,' "$W/calls" && ok "main: rw when asked" || bad "rw: $(cat "$W/calls")"
run umount; run mount now; want "main: no other option" 1 "" 'mount \[rw\]'
touch "$W/nomount"; run mount; want "main: a mount that fails leaves nothing attached" 1 "ubiattach mount ubidetach " "can't be mounted"
root main; run check; want "main: check reads the counters, no e2fsck on a mounted root" 0 "" 'ext4: 0 errors'

root spare; echo "ext4 has found 7 errors in it" > "$R/dev/.p105-spare"; run; want "spare: says so and why" 0 "" 'Why: ext4 has found 7 errors in it\.'
echo "$out" | grep -q 'The SPARE system runs' && ok "spare: in capitals" || bad "spare: $out"
rm "$R/dev/.p105-spare"; run; want "spare: from the backup loader" 0 "" 'Why: the kernel.s command line'
run spare; want "spare: is there already" 1 "" 'this is the spare system'
printf 'a\nb\nc\n' > "$W/vol/etc/cascadia/root.tries"; echo keep > "$W/vol/file"; run main; want "spare: failed starts forgotten" 0 "insmod mount umount rmmod " 'Next start: the main system'
[ ! -e "$W/vol/etc/cascadia/root.tries" ] && [ -e "$W/vol/file" ] && ok "spare: on the main system's volume, nothing else" || bad "volume: $(find "$W/vol")"
run mount; want "spare: the main one's files, read-only" 0 "insmod mount " '\(ro\)'
grep -q '^mount -t ext4 -o ro,noatime /dev/cowftl0' "$W/calls" && ok "spare: as ext4" || bad "ext4 mount: $(cat "$W/calls")"
run check; want "spare: no check while it is mounted" 1 "" 'is mounted'
run umount; run check; want "spare: check" 0 "insmod mount umount e2fsck rmmod " 'Nothing wrong found'
grep -q '^e2fsck -fn /dev/cowftl0$' "$W/calls" && ok "spare: e2fsck changes nothing (-fn)" || bad "e2fsck: $(cat "$W/calls")"
touch "$W/broken"; run check; want "spare: check that finds something" 4 "insmod mount umount e2fsck rmmod " 'found something.*Nothing was changed'
root spare; touch "$W/busy"; run main; want "spare: a volume that stays busy is reported" 1 "insmod mount umount " 'still mounted'
root old; run; want "one system only: refuses" 1 "" 'only one system'
run mount; want "one system only: also to mount" 1 "" 'only one system'
root main; run nonsense; want "usage" 2 "" 'other-root spare'
grep -nE 'e2fsck.* -[a-z]*[yp]' "$T/ipad/other-root" | grep -v '^[0-9]*:#' && bad "e2fsck that writes" || ok "no e2fsck that writes anywhere in it"
echo "SUMMARY pass=$pass fail=$fail"
[ $fail = 0 ]
