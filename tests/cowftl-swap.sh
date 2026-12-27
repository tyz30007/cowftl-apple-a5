#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# cowftl-swap.sh - another cowftl.ko on the running iPad, for as long as it runs: tests/stage1-run.sh with a new module.
#
#   cowftl-swap.sh try FILE.ko    the volume away for a moment, FILE.ko instead of the loaded module, the volume back
#   cowftl-swap.sh back           the same with the installed module, the way a boot loads it (cowftl-boot)
#   cowftl-swap.sh which          which one is loaded
#
# It installs nothing: FILE.ko is in /tmp, and any reboot comes back with the installed module.  The volume itself has to be
# of the same format.  Refuses while something uses the volume (the browser).  If a step fails the old state is put back.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
V=${COWFTL_VOL:-/mnt/cowftl}; DEV=/dev/cowftl0; N=/sys/module/cowftl/notes/.note.gnu.build-id
OPTS="mtd=apple-nand-raw"
[ -r /etc/cascadia/cowftl.conf ] && . /etc/cascadia/cowftl.conf
mounted() { awk -v m="$1" '$2 == m { f = 1 } END { exit !f }' /proc/mounts; }
loaded() { grep -q '^cowftl ' /proc/modules; }
which_() { loaded && echo "loaded: build id $(od -An -tx1 -j16 $N 2>/dev/null | tr -d ' \n' | cut -c1-16), $(cat /sys/kernel/debug/cowftl/check 2>/dev/null | tr '\n' ' ')" || echo "not loaded"; }
up() {	# as cowftl-boot mounts it
    n=0; while [ ! -b $DEV ] && [ $n -lt 30 ]; do sleep 0.1; n=$((n + 1)); done
    mounted "$V" || mount -o noatime,discard $DEV "$V" || return 1
    [ ! -d "$V/home-browser" ] || mounted /home/browser || mount --bind "$V/home-browser" /home/browser
    [ ! -d "$V/p105-prefetch" ] || mounted /var/lib/p105-prefetch || mount --bind "$V/p105-prefetch" /var/lib/p105-prefetch
}
down() {
    u=$(fuser -m "$V" 2>/dev/null); [ -z "$u" ] || { echo "$V is in use by: $u"; return 1; }
    sync
    for m in /var/lib/p105-prefetch /home/browser "$V"; do
        if mounted $m && ! umount $m; then echo "can't unmount $m"; up; return 1; fi
    done
    ! loaded || rmmod cowftl || { echo "can't unload cowftl"; up; return 1; }
}
p=$(pidof p105-prefetchd); [ -z "$p" ] || trap 'kill -CONT $p' EXIT
case $1 in
which) which_ ;;
try)
    [ -f "$2" ] || { echo "no $2"; exit 2; }
    [ ! -e "${V}/rootfs" ] || { echo "$V/rootfs is there: finish with that first"; exit 1; }
    [ -z "$p" ] || kill -STOP $p
    echo "before: $(which_)"
    down || exit 1
    # shellcheck disable=SC2086 # OPTS is a list
    if insmod "$2" $OPTS && up && grep -q 'tree ok (0).*counts ok (0)' /sys/kernel/debug/cowftl/check; then echo "now:    $(which_)"; exit 0; fi
    echo "$2 doesn't do: back to the installed one"; dmesg | tail -n 5
    ! mounted "$V" || down; ! loaded || rmmod cowftl; cowftl-boot; echo "now:    $(which_)"; exit 1 ;;
back)
    [ -z "$p" ] || kill -STOP $p
    echo "before: $(which_)"; down || exit 1
    cowftl-boot; mounted "$V" && echo "now:    $(which_)" ;;
*) sed -n '3,/^export/p' "$0" | sed -n 's/^# \{0,1\}//p'; exit 2 ;;
esac
