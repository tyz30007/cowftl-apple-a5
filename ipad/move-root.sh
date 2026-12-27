#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# move-root.sh STEP - the iPad's root from UBIFS to cowftl, with a spare root on UBIFS beside it.  Runs on the PC.
# docs/ROOT.md has the why, and what this expects to find on the PC.
#
# While the iPad runs as always:
#   check       is everything ready, here and there?  Only reads
#   prepare     the browser's files to the PC; the new kernel's set to /root/boot-65 on the iPad
#   slot        WRITES THE BOOT SLOT: the new kernel.  /boot stays as it is: the Pico's backup loader still starts the old one
#   slot-back   the old kernel into the slot again.  Once the iPad has been switched off, the Pico's backup loader has to start the
#               old system for it: the buttons a second time.  Possible until the old root is erased
#   off         switches the iPad off.  Then the owner's buttons (DFU) and the cable back to the PC.  The new kernel finds the
#               flash split the old way, touches nothing and waits in its RAM root
# In the RAM root:
#   ram         ssh into it, the tools over
#   backup      the old root, read-only: copied and compared.  Both new roots are made of it on the PC.  The flash stays as it is
#   move erase-the-old-root
#               ERASES THE FLASH except the boot slot; makes and fills both roots, compares every file, and looks at them the way
#               stage 1 and the backup loader will.  After a cut or a broken connection: the same again, the backup is on the PC
#   off         and the buttons again: the iPad starts from cowftl
# After that:
#   after       which root runs, what has changed in it since the move?
#
# O=DIR   where the backup goes (~/ipad-mini1/backups/move-root).  It holds the whole root: keys, passwords, the browser's data
set -euo pipefail
cd "$(dirname "$0")/.."; HERE=$PWD; IPAD=${IPAD_DIR:-$(realpath ..)}; S4=$IPAD/stage4
O=${O:-$IPAD/backups/move-root}; umask 077; mkdir -p "$O"; chmod 700 "$O"
SET=${SET:-$S4/realslim-65}; SPARESET=${SPARESET:-$S4/realslim-64spare}; RUNS=${RUNS:-$S4/realslim-64}
KO=${KO:-$SET/cowftl.ko}; A5=${A5:-$IPAD/cascadia-65/devices/a5}; PRELOAD=${PRELOAD:-$A5/build/boot-preload/boot-preload}
UPDATER=${UPDATER:-$IPAD/ipad-mini1-linux/m1n1-stage1/update-boot-slot.sh}
KREL=${KREL:-6.12.0-dirty}; RT="python3 $HERE/ipad/roottar.py"; OLDRAW=128; INIT=sbin/p105-nand-init
split() { tr ' ' '\n' < "$1/cmdline" | sed -n 's/^apple_ftl.mtd_raw=//p'; }
M="env MOVE_RAW=$(split "$SET") ${MOVE_SPARE:+MOVE_SPARE=$MOVE_SPARE} /tmp/move/cowftl-move"
KNOWN=$HOME/.local/state/ipad-transition/known_hosts; [ -s "$KNOWN" ] || KNOWN=$HOME/.ssh/known_hosts
SSH=(ssh -o BatchMode=yes -o ConnectTimeout=8 -o ServerAliveInterval=5 -o ServerAliveCountMax=6 -o StrictHostKeyChecking=yes
     -o "UserKnownHostsFile=$KNOWN" root@10.55.0.2)
# MOVE_VM, TOOLS: for rehearsals in a VM: another way in, and the tools for that machine
on() { if [ -n "${MOVE_VM:-}" ]; then "$MOVE_VM" "$*"; else "${SSH[@]}" "$@"; fi; }
step() { echo; echo "== $* ($(date +%T))"; }
no() { echo "STOP: $*" >&2; exit 1; }
h16() { sha256sum "$1" | cut -c1-16; }

tools() {	# everything the RAM root needs and hasn't got, as a tar.  The iPad's own programs, from the newest backup of its root
    local t=$O/tools a=$O/arm p f
    local want=('usr/sbin/ubi*' usr/sbin/flash_erase usr/sbin/mkfs.ubifs usr/sbin/dropbear sbin/mke2fs sbin/e2fsck etc/mke2fs.conf
        'usr/lib/lib*.so*' 'lib/lib*.so*' 'lib/ld-musl-*')
    rm -rf "$t"; mkdir -p "$t"/{bin,lib}
    if [ -n "${TOOLS:-}" ]; then cp -r --preserve=mode "$TOOLS"/. "$t/"; else
        f=${ROOTTAR:-$(find "$IPAD/backups/" -name 'ubi-rootfs-*.tar.zst' -printf '%f %p\n' | sort | tail -n 1 | cut -d' ' -f2)}
        [ -s "$f" ] || no "no backup of the iPad's root in $IPAD/backups to take the tools from (ROOTTAR=)"
        if [ "$(cat "$a/ok" 2> /dev/null)" != "$f ${want[*]}" ]; then	# unpacked before, but another backup or other files
            rm -rf "$a"; mkdir -p "$a"; zstd -dcq "$f" | tar -xf - -C "$a" --no-same-owner --wildcards "${want[@]}"; echo "$f ${want[*]}" > "$a/ok"
        fi
        for p in usr/sbin/{ubiformat,ubimkvol,ubiattach,ubidetach,flash_erase,mkfs.ubifs} sbin/mke2fs sbin/e2fsck; do cp "$a/$p" "$t/bin/"; done
        need() {	# DIR FILE: the libraries of a program, and theirs, to DIR/lib.  The loader too: the RAM disk has only static programs
            local l f
            for l in $(readelf -d "$2" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); do
                case $l in libc.musl*) l=$(basename "$a"/lib/ld-musl-*) ;; esac
                [ ! -e "$1/lib/$l" ] || continue
                f=$(find "$a/lib" "$a/usr/lib" -maxdepth 1 -name "$l" | head -n 1); [ -n "$f" ] || no "no $l for $2"
                cp -L "$f" "$1/lib/$l"; need "$1" "$1/lib/$l"
            done
        }
        for p in "$t"/bin/*; do need "$t" "$p"; done
        rm -rf "$O/ssh"; mkdir -p "$O/ssh/lib"; cp "$a/usr/sbin/dropbear" "$O/ssh/"; need "$O/ssh" "$O/ssh/dropbear"
        tar -C "$O/ssh" --owner=0 --group=0 -cf "$O/ssh.tar" .
        cp "$a/etc/mke2fs.conf" "$t/"
        [ build/xattrs.arm -nt ipad/xattrs.c ] || docker run --rm --user "$(id -u):$(id -g)" -v "$HERE:/src" -w /src cascadia-build \
            arm-linux-gnueabihf-gcc -std=gnu11 -O2 -Wall -Wextra -static -o build/xattrs.arm ipad/xattrs.c
        cp build/xattrs.arm "$t/bin/xattrs"
    fi
    install -m755 ipad/cowftl-move "$t/"
    tar -C "$t" --owner=0 --group=0 -cf "$O/tools.tar" .
}

roots() {	# both new roots out of the backup
    local common k set
    [ "$(cut -d' ' -f1 "$SET/cowftl.kernel")" != "$(cut -d' ' -f1 "$RUNS/cowftl.kernel")" ] || no "$SET and $RUNS are the same kernel"
    cat "$RUNS/cowftl.kernel" "$SET/cowftl.kernel" > "$O/cowftl.kernel"	# the spare root starts with either
    common=(usr/local/sbin/{cowftl-boot,cowftl-guard,other-root}:755=ipad/X "usr/local/sbin/boot-preload:755=$PRELOAD"
        "usr/local/bin/update-boot-slot:755=$UPDATER" "lib/modules/$KREL/extra/cowftl.ko=$KO" "lib/modules/$KREL/extra/cowftl.kernel=$O/cowftl.kernel")
    for k in 0 1 2; do common[k]=${common[k]%X}$(basename "${common[k]%%:*}"); done
    for k in main spare; do
        set=$SET; [ $k = main ] || set=$SPARESET
        $RT make $k "$O/old.tar.zst" "$O/browser.tar.zst" "$O/$k.tar.zst" "${common[@]}" "boot/zImage:755=$set/zImage" \
            "boot/p105.dtb=$set/p105.dtb" "boot/overlay.cpio=$set/overlay.cpio" "boot/cmdline=$set/cmdline" "boot/SHA256SUMS=$set/SHA256SUMS"
    done
}

sets() {	# are the two sets what they have to be?
    local s
    for s in "$SET" "$SPARESET"; do (cd "$s" && sha256sum -c --quiet SHA256SUMS) || no "$s is damaged"; done
    grep -q ' root=/dev/cowftl0 ' "$SET/cmdline" || no "$SET doesn't start from cowftl"
    grep -q ' root=ubi0:rootfs ' "$SPARESET/cmdline" || no "$SPARESET doesn't start from UBIFS"
    [ "$(split "$SET")" = "$(split "$SPARESET")" ] && [ "$(split "$SET")" -gt "$OLDRAW" ] || no "the two sets split the flash differently"
    cmp -s "$KO" "$SET/cowftl.ko" || no "$KO isn't the module in $SET"
}
slot_image() {	# FILE: the boot slot, read
    on 'F=/sys/module/apple_ftl/parameters; was=$(cat $F/mtd_reserved); [ "$was" = 1 ] || echo 1 > $F/mtd_reserved; sleep 1
        d=$(sed -n "s/^\(mtd[0-9]*\): .* \"apple-nand-reserved\"$/\1/p" /proc/mtd)
        [ -z "$d" ] || dd if=/dev/$d bs=16384 2>/dev/null; [ "$was" = 1 ] || echo 0 > $F/mtd_reserved' > "$1"
    [ "$(stat -c %s "$1")" = 12582912 ] || no "the slot can't be read"
}

slot_write() {	# SET-ON-THE-IPAD IMAGE: the set into the slot, by the system that runs from the old root, and is it there bit for bit?
    local old r=; old=$(h16 "$RUNS/zImage")
    on 'sh -s' "$1" "$old" <<'E' || no "not started: the slot is as it was"
d=$1; no() { echo "  $*"; exit 1; }
[ "$(awk '$2 == "/" { t = $3 } END { print t }' /proc/mounts)" = ubifs ] || no "this isn't the old root"
[ "$(ps | grep -c '[u]pdate-boot-slot')" = 0 ] || no "the updater is running"
awk '$5 == "/boot" { f = 1 } END { exit !f }' /proc/self/mountinfo && no "something is mounted at /boot"
[ "$(sha256sum /boot/zImage | cut -c1-16)" = "$2" ] || no "/boot isn't the set that runs"
(cd $d && sha256sum -c SHA256SUMS > /dev/null) || no "$d is damaged"
[ ! -e /root/ubs.log ] || mv /root/ubs.log /root/ubs-before.log
# P105_ALLOW_OTHER_SPLIT: the new kernel splits the flash the new way on purpose; its stage 1 attaches nothing before the move
setsid sh -c "mount -o bind $d /boot && P105_ALLOW_OTHER_SPLIT=1 /usr/local/bin/update-boot-slot; rc=\$?; umount /boot; echo UBS_RC=\$rc" > /root/ubs.log 2>&1 < /dev/null &
echo started
E
    for _ in $(seq 180); do sleep 2; r=$(on 'cat /root/ubs.log' 2> /dev/null || true); ! grep -q '^UBS_RC=' <<< "$r" || break; done
    tail -n 5 <<< "$r"; grep -q '^UBS_RC=0$' <<< "$r" || no "THE SLOT WRITE DID NOT END WELL: don't switch the iPad off before the slot is right (this step again, or slot-back)"
    slot_image "$O/slot-after.img"; cmp "$O/slot-after.img" "$2" || no "THE SLOT ISN'T WHAT IT HAS TO BE: don't switch the iPad off"
    [ "$(on "sha256sum /boot/zImage | cut -c1-16")" = "$old" ] || no "/boot has changed"
}

same_root() {	# main|spare: is what the iPad has under /mnt/$1 the tar, but for the file that makes it start?
    on "$M list /mnt/$1" > "$O/$1.list"; on "$M hash /mnt/$1" > "$O/$1.hash"
    $RT check "$O/$1.tar.zst" "$O/$1.list" "$O/$1.hash" $INIT || no "the $1 root on the iPad is not what it has to be"
    on "/tmp/move/bin/xattrs list /mnt/$1" 2> /dev/null | sort | cmp -s - <(sort "$O/old.xattrs") || no "the $1 root lacks extended attributes"
}

case ${1:-} in
check)
    step "here"
    sets; WORK=$(mktemp -d); export WORK; "$S4/slot-check.sh" "$SET" "$RUNS" || no "the set doesn't fit the slot"; cp "$WORK/host.img" "$O/slot-new.img"; rm -r "$WORK"
    cmp "$SET/cowftl.ko" "$S4/realslim-rootfs-${SET##*-}/lib/cowftl.ko" || no "the RAM disk has another cowftl.ko"
    for f in "$PRELOAD" "$UPDATER"; do [ -s "$f" ] || no "no $f"; done
    for f in ipad/cowftl-boot ipad/cowftl-guard ipad/other-root ipad/cowftl-move "$UPDATER"; do sh -n "$f" || no "$f"; done
    [ "$(df -Pk "$O" | awk 'END { print $4 }')" -gt 4000000 ] || no "less than 4 GB free in $O"
    tools; echo "tools for the RAM root: $(find "$O/tools" -type f | wc -l) files, $(($(stat -c %s "$O/tools.tar") / 1024)) KiB"
    step "the iPad"
    on 'sh -s' "'$(cat "$RUNS/cowftl.kernel")'" "$(sha256sum "$RUNS/zImage" | cut -d' ' -f1)" <<'E' || no "the iPad isn't ready"
bad=0; no() { echo "  $*"; bad=1; }
echo "$(uname -v), up $(cut -d' ' -f1 /proc/uptime) s, battery $(cat /sys/class/power_supply/battery/capacity)%"
[ "$(uname -v)" = "$1" ] || no "another kernel than '$1'"
[ "$(awk '$2 == "/" { t = $3 } END { print t }' /proc/mounts)" = ubifs ] || no "the root isn't UBIFS"
[ "$(sha256sum /boot/zImage | cut -d' ' -f1)" = "$2" ] && (cd /boot && sha256sum -c SHA256SUMS > /dev/null) || no "/boot isn't the set that runs"
[ "$(cat /sys/class/power_supply/battery/capacity)" -ge 50 ] || no "battery under 50%"
u=$(fuser -m /mnt/cowftl 2>/dev/null); [ -z "$u" ] || no "the browser's volume is in use by $u"
[ "$(df -k / | awk 'END { print $4 }')" -gt 100000 ] || no "less than 100 MB free on the root"
[ "$(cat /sys/class/ubi/ubi0/bad_peb_count)" = 0 ] || echo "  note: $(cat /sys/class/ubi/ubi0/bad_peb_count) bad blocks"
exit $bad
E
    echo "ready"
    ;;
prepare)
    sets
    step "the browser's files"
    [ -z "$(on 'fuser -m /mnt/cowftl 2>/dev/null')" ] || no "the browser is running: close it first"
    on 'grep -q "^/dev/cowftl0 /mnt/cowftl " /proc/mounts' || no "the browser's volume isn't mounted"
    # shellcheck disable=SC2016
    on 'cd /mnt/cowftl && find home-browser p105-prefetch -exec stat -c "%F|%a|%u|%g|%s|%h|%Y|%i|%n|%N" {} +' > "$O/browser.list"
    on 'cd /mnt/cowftl && find home-browser p105-prefetch -type f -exec sha256sum {} +' > "$O/browser.hash"
    on 'cd /mnt/cowftl && tar -cf - --numeric-owner home-browser p105-prefetch' | zstd -3 -q -f -o "$O/browser.tar.zst"
    $RT check "$O/browser.tar.zst" "$O/browser.list" "$O/browser.hash" || no "the copy isn't right: does something still write there?"
    step "the new set to /root/boot-${SET##*-}"
    d=/root/boot-${SET##*-}; on "mkdir -p $d"
    for f in zImage p105.dtb overlay.cpio cmdline SHA256SUMS; do on "cat > $d/$f" < "$SET/$f"; done
    on "cd $d && sha256sum -c SHA256SUMS && sync"
    ;;
slot)
    sets; [ -s "$O/slot-new.img" ] || no "check comes first"
    step "the slot as it is"
    [ -s "$O/slot-before.img" ] || { slot_image "$O/slot.tmp"; mv "$O/slot.tmp" "$O/slot-before.img"; }
    echo "copied to $O/slot-before.img ($(h16 "$O/slot-before.img"))"
    step "writing the new kernel into the slot"
    slot_write "/root/boot-${SET##*-}" "$O/slot-new.img"
    echo "the slot has the new kernel, bit for bit; /boot is still the old one"
    ;;
slot-back)
    [ ! -e "$O/started" ] || no "the old root is gone: its kernel can't start this flash any more"
    [ -s "$O/slot-before.img" ] || no "nothing was written into the slot"
    step "the old kernel into the slot again"
    slot_write /boot "$O/slot-before.img"
    echo "the slot is as it was before"
    ;;
off)
    on 'sync; (sleep 1; poweroff) > /dev/null 2>&1 &'; echo "switched off"
    ;;
ram)
    step "the RAM root"
    tools
    if ! on true 2> /dev/null; then
        [ -c /dev/ttyACM0 ] || no "no /dev/ttyACM0: is the iPad on this PC's cable, and has the new kernel started?"
        python3 ipad/ram-ssh.py "$O/ssh.tar" || no "the console didn't start ssh"
        for _ in $(seq 20); do ! on true 2> /dev/null || break; sleep 1; done
    fi
    [ -n "${MOVE_VM:-}" ] || [ "$(on 'uname -v')" = "$(cat "$SET/cowftl.kernel")" ] || no "this is another kernel: $(on 'uname -v')"
    on "date -u -s '$(date -u '+%F %T')' > /dev/null; rm -rf /tmp/move; mkdir -p /tmp/move && tar -C /tmp/move -xf -" < "$O/tools.tar"
    on "cd /tmp/move && find . -type f -exec sha256sum {} +" | sort -k2 | cmp - <(cd "$O/tools" && find . -type f -exec sha256sum {} + | sort -k2) || no "the tools arrived damaged"
    on "$M state"; on 'free -m | sed -n 2p'
    ;;
backup)
    [ ! -e "$O/moved" ] || no "this move is done.  Another one: another directory (O=)"
    step "the old root, read-only"
    on "$M close; $M open-old"
    on "$M list /mnt/old" > "$O/old.list"; on "$M hash /mnt/old" > "$O/old.hash"; on "/tmp/move/bin/xattrs list /mnt/old" > "$O/old.xattrs"
    step "copying it"
    on 'cd /mnt/old && tar -cf - --numeric-owner .' | zstd -3 -T0 -q -f -o "$O/old.tar.zst"
    $RT check "$O/old.tar.zst" "$O/old.list" "$O/old.hash" || no "the copy isn't right"
    step "cowftl's old blocks as they are"
    on "dd if=\$(sed -n 's|^\\(mtd[0-9]*\\):.*\"apple-nand\"\$|/dev/\\1|p' /proc/mtd | tail -n 1) bs=2097152 skip=\$((\$(cat /sys/class/mtd/mtd0/size) / 2097152 - $OLDRAW)) count=$OLDRAW 2> /dev/null" |
        zstd -3 -T0 -q -f -o "$O/raw-old.img.zst"
    [ "$(zstd -dcq "$O/raw-old.img.zst" | wc -c)" = $((OLDRAW * 2097152)) ] || no "they can't be read"
    on "$M close"
    step "the two new roots"
    roots; sha256sum "$O"/{old,browser,main,spare}.tar.zst > "$O/backup-ok"
    ls -la "$O"/*.zst
    echo "backup done and compared.  Nothing on the flash has changed"
    ;;
move)
    [ "${2:-}" = erase-the-old-root ] || no "this erases the iPad's root: move-root.sh move erase-the-old-root"
    [ ! -e "$O/moved" ] || no "this move is done: what is on the iPad is newer than this backup"
    [ -s "$O/backup-ok" ] && sha256sum -c --quiet "$O/backup-ok" || no "no backup that was compared: backup comes first"
    sets; on "$M close"; s=$(on "$M state"); echo "$s"
    if [ -e "$O/started" ]; then
        echo "begun on $(cat "$O/started"): once more from the start, with the backup from then"
    else
        grep -q 'not moved yet' <<< "$s" || no "this flash isn't the one that was copied"
        step "is the old root still what was copied?"
        on "$M open-old && $M list /mnt/old" | grep -v '^cowftl-move:' | cmp - "$O/old.list" || { on "$M close"; no "it has changed since: backup again"; }
        on "$M close"
        date > "$O/started"
    fi
    step "erasing"
    on "$M wipe yes-erase-everything"
    for k in main spare; do
        step "the $k root"
        on "$M new-$k"
        zstd -dcq "$O/$k.tar.zst" | on "cd /mnt/$k && tar -xf - --numeric-owner --exclude $INIT --exclude ./$INIT"
        on "/tmp/move/bin/xattrs set /mnt/$k" < "$O/old.xattrs"
        $RT times "$O/$k.tar.zst" | on "cd /mnt/$k && sh -s"
        on "sync"
    done
    on "$M close && $M reopen"		# compared as it is on the flash, not as it is in memory
    for k in main spare; do step "comparing the $k root"; same_root $k; done
    on "$M close && $M reopen rw"
    for k in spare main; do		# whole and compared: now they may start
        $RT member "$O/$k.tar.zst" $INIT $INIT.new > "$O/init.tar"; on "$M arm /mnt/$k" < "$O/init.tar"
        [ "$(on "sha256sum < /mnt/$k/$INIT")" = "$(tar -xOf "$O/init.tar" | sha256sum)" ] || no "$INIT of the $k root is damaged"
        $RT times "$O/$k.tar.zst" | grep "'./sbin'\$" | on "cd /mnt/$k && sh -s"
    done
    on "sync; $M close"
    step "as the backup loader and stage 1 will see them"
    on "$M as-loader"; on "$M as-boot"
    date > "$O/moved"
    echo; echo "moved.  Next: move-root.sh off, the buttons, and the iPad starts from cowftl"
    ;;
after)
    step "what runs"
    on 'uname -v; awk "\$2 == \"/\"" /proc/mounts | tail -n 1; /usr/local/sbin/other-root; cat /tmp/cowftl-boot.log; df -h / | tail -n 1; tr "\n" " " < /sys/kernel/debug/cowftl/check; echo; grep -E "^(blocks|replayed|free-block)" /sys/kernel/debug/cowftl/stats
        dmesg | grep -E "P105 (COW|UBI)|EXT4-fs|cowftl" | head -n 20'
    [ "$(on 'awk "\$2 == \"/\" { d = \$1 } END { print d }" /proc/mounts')" = /dev/cowftl0 ] || no "the root isn't on cowftl"
    step "every file against what was written"
    # by way of a second mount: /dev, /proc and others lie over files of the root
    on 'mkdir -p /tmp/bare && mount --bind / /tmp/bare && cd /tmp/bare && find . -xdev -type f -exec sha256sum {} +; r=$?; cd / && umount /tmp/bare; exit $r' > "$O/after.hash"
    $RT changed "$O/main.tar.zst" "$O/after.hash"
    ;;
*) sed -n '3,/^set -euo/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 2 ;;
esac
