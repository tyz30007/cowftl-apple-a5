#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# stage1b-drive.sh - docs/ROOT.md, stage 1b: the comparison of stage 1 once more, with this branch's cowftl.ko.  On the PC.
#
#   stage1b-drive.sh check     is everything as it has to be?  Only reads.
#   stage1b-drive.sh run       all of it: check, baseline, new module, trial root, three rounds, everything back, proof
#   stage1b-drive.sh back      only the way back, if a run was interrupted; can be repeated
#
# What run writes on the iPad: about 125 MiB to the browser's volume and 125 MiB to the root, both deleted again, and
# /usr/local/sbin/cowftl-root, deleted again.  The new module is loaded from /tmp and never installed: a reboot at any
# moment comes back with the installed one.  Nothing that boots is touched.  About eight minutes, the screen stays off.
set -euo pipefail
cd "$(dirname "$0")/.."; INSTALLED=${INSTALLED:-e083a639bdb70a22}; KERNEL=${KERNEL:-#64 }
# DRIVE_*: for rehearsals in a VM: another way in, and a module for that machine
O=${DRIVE_OUT:-$PWD/build/stage1b}; mkdir -p "$O"; chmod 700 "$O"
KO=${DRIVE_KO:-$PWD/build/kmod-arm/cowftl.ko}; RDT=${DRIVE_RDT:-$PWD/build/rdtool.arm}
MAGIC=${DRIVE_MAGIC:-6.12.0-dirty SMP preempt mod_unload ARMv7 p2v8 }; MACHINE=${DRIVE_MACHINE:-ELF 32-bit LSB executable, ARM}
SSH=(ssh -o BatchMode=yes -o ConnectTimeout=8 -o ServerAliveInterval=5 -o ServerAliveCountMax=6 root@10.55.0.2)
on() { if [ -n "${DRIVE_VM:-}" ]; then "$DRIVE_VM" "$*"; else "${SSH[@]}" "$@"; fi; }
step() { echo; echo "== $* ($(date +%T))"; }
no() { echo "NO: $*"; exit 1; }
hashes() { on 'cd /mnt/cowftl && find . -xdev -type f ! -path "./rootfs*" ! -path "./.cmp*" -exec sha256sum {} \;' | sort -k2; }
push() {	# FILE DEST, by way of DEST.new and its hash
    local w g; w=$(sha256sum "$1" | cut -d' ' -f1)
    g=$(on "cat > $2.new && chmod 755 $2.new && sha256sum $2.new | cut -d' ' -f1" < "$1"); [ "$w" = "$g" ] || no "$2 arrived damaged"
    on "mv -f $2.new $2"; echo "$2 ${w:0:16}"
}

check() {
    step "the PC's side"
    [ -s "$KO" ] || no "no $KO: make kmod-arm ARMKDIR=../stage4/real-slim-64"
    [ -z "$(find . -maxdepth 1 -name 'ftl_*.[ch]' -newer "$KO")" ] || no "the sources are newer than the module: make kmod-arm"
    grep -q '^parm: *gather:' <<< "$(modinfo "$KO")" || no "$KO has no gather"
    [ "$(modinfo -F vermagic "$KO")" = "$MAGIC" ] || no "$KO is for another kernel"
    grep -q "$MACHINE.*statically linked" <<< "$(file "$RDT")" || no "no $RDT: arm-linux-gnueabihf-gcc -O2 -static -pthread -o build/rdtool.arm tests/rdtool.c"
    echo "module $(sha256sum "$KO" | cut -c1-16), build id $(readelf -n "$KO" | sed -n 's/.*Build ID: //p' | cut -c1-16)"
    step "the iPad's side"
    on 'sh -s' "'$KERNEL'" "$INSTALLED" <<'E' || no "the iPad isn't ready"
bad=0; no() { echo "  $*"; bad=1; }
echo "$(uname -v), up $(cut -d' ' -f1 /proc/uptime) s, battery $(cat /sys/class/power_supply/battery/capacity)%"
uname -v | grep -q "^$1" || no "another kernel than $1"
[ "$(awk '$2 == "/" { t = $3 } END { print t }' /proc/mounts)" = ubifs ] || no "the root isn't UBIFS"
[ "$(sha256sum /lib/modules/$(uname -r)/extra/cowftl.ko | cut -c1-16)" = "$2" ] || no "another cowftl.ko is installed than $2"
[ ! -e /sys/module/cowftl/parameters/gather ] || no "the new module is loaded already: stage1b-drive.sh back"
grep -q 'tree ok (0).*counts ok (0)' /sys/kernel/debug/cowftl/check || no "cowftl's check: $(cat /sys/kernel/debug/cowftl/check)"
for p in /mnt/cowftl/rootfs /usr/local/sbin/cowftl-root /root/.cowroot-compare /etc/cascadia/cowftl-root.next /tmp/cr; do [ ! -e $p ] || no "$p is there: left from an earlier run"; done
u=$(fuser -m /mnt/cowftl 2>/dev/null); [ -z "$u" ] || no "the browser's volume is in use by $u"
[ "$(cat /sys/class/backlight/apple-pmu-wled/bl_power)" = 4 ] || no "the screen is on: somebody uses it"
[ "$(cat /sys/class/power_supply/battery/capacity)" -ge 30 ] || no "battery too low"
[ "$(df -k /mnt/cowftl | awk 'END { print $4 }')" -gt 131000 ] || no "less than 128 MiB free on the browser's volume"
[ "$(df -k / | awk 'END { print $4 }')" -gt 1000000 ] || no "less than 1 GiB free on the root"
[ $bad = 0 ] && echo "  ready: nothing left over, nothing in use, screen off"
exit $bad
E
}

backup() {	# the browser's files, kept here until they are known to be the same afterwards
    local t; (umask 077; on 'cd /mnt/cowftl && tar -cf - .' > "$O/volume-before.tar"); t=$(mktemp -d "$O/t.XXXXXX")
    tar -xf "$O/volume-before.tar" -C "$t" --no-same-owner
    (cd "$t" && find . -type f -exec sha256sum {} \; | sort -k2) | cmp -s "$O/files-before.txt" - || no "the copy of the browser's files isn't right"
    chmod -R u+rwX "$t"; rm -rf "$t"
}

back() {
    local m
    step "everything back"
    # If the connection broke, the run may still be going.  It is a process group of its own: end it all, its clean-up included.
    on 'p=$(pgrep -f "^sh ./stage1-run.sh" | head -n 1); [ -n "$p" ] || exit 0; echo "the run is still going: stopping it"; kill -TERM -$p
        n=0; while kill -0 -$p 2>/dev/null && [ $n -lt 60 ]; do sleep 1; n=$((n + 1)); done; ! kill -0 -$p 2>/dev/null' ||
        no "no connection, or the run doesn't end.  Nothing is lost.  Later: stage1b-drive.sh back"
    m=$(on '[ ! -e /sys/module/cowftl/parameters/gather ] || echo new') || no "no connection.  Later: stage1b-drive.sh back"
    if [ "$m" = new ]; then
        on 'mkdir -p /tmp/cr'; push tests/cowftl-swap.sh /tmp/cr/cowftl-swap.sh
        on '/tmp/cr/cowftl-swap.sh back' || echo "PROBLEM: the new module is still loaded (why: above).  Then stage1b-drive.sh back again, or reboot"
    else
        echo "the installed module is loaded already"
    fi
    on 'sh -s' < tests/stage1-undo.sh
    step "is it as it was?"
    if [ "$(on 'cat /sys/module/cowftl/notes/.note.gnu.build-id | sha256sum')" = "$(cat "$O/module-before" 2>/dev/null)" ]; then echo "the installed module is loaded"
    else echo "PROBLEM: another module than before is loaded"; fi
    hashes > "$O/files-after.txt"
    if diff "$O/files-before.txt" "$O/files-after.txt"; then echo "the browser's volume: all $(wc -l < "$O/files-after.txt") files the same"; rm -f "$O/volume-before.tar"
    else echo "PROBLEM: the browser's files are not the same.  They are as they were in $O/volume-before.tar"; fi
    on 'sh -s' < tests/ipad-roothash.sh > "$O/root-after.txt"
    # p105-clock saves the time every half hour, a run or not
    if diff <(grep -v ' /var/lib/p105-clock$' "$O/root-before.txt") <(grep -v ' /var/lib/p105-clock$' "$O/root-after.txt"); then echo "the root: all $(wc -l < "$O/root-after.txt") files the same"; else echo "PROBLEM: the root's files above are not the same"; fi
    on dmesg > "$O/dmesg-after.txt"
    if diff "$O/dmesg-before.txt" "$O/dmesg-after.txt" | grep '^>' | grep -iE 'error|warn|fail|bug|oops|corrupt|read-only|recovery|I/O' | grep -v 'auth'; then echo "PROBLEM: the kernel log has the lines above"; else echo "nothing bad in the kernel log"; fi
}

gate() {	# fixed before anything was measured
    # the medians only: the single rounds below them begin with blanks
    awk '/^boot-best / { bu = $2; bc = $5 } /^waybar / { wu = $2; wc = $5 } /^waybar-ra32 / { w3 = $5 }
        END { if (!bu || !wu) { print "GATE 1b: no result"; exit }
              w = (w3 && w3 < wc) ? w3 : wc
              a = bc <= .9 * bu; b = w <= wu
              printf "GATE 1b: %s.  A boot'"'"'s files, each its best way: cowftl %.2f s, UBIFS %.2f s, %+.0f %% (needs -10 or less): %s.  waybar: %.2f against %.2f s (must not be slower): %s\n",
                  a && b ? "met" : "MISSED", bc, bu, (bc / bu - 1) * 100, a ? "yes" : "no", w, wu, b ? "yes" : "no" }' "$1"
}

run() {
    check
    step "how it is now, to compare with afterwards (every file of the root is hashed: two minutes)"
    on 'cat /sys/module/cowftl/notes/.note.gnu.build-id | sha256sum' > "$O/module-before"
    hashes > "$O/files-before.txt"; on 'sh -s' < tests/ipad-roothash.sh > "$O/root-before.txt"; on dmesg > "$O/dmesg-before.txt"
    backup
    echo "$(wc -l < "$O/files-before.txt") files on the browser's volume, copied to here; $(wc -l < "$O/root-before.txt") on the root"
    trap 'echo; echo "stopped: putting everything back"; back' EXIT
    step "copying"
    on 'mkdir -p /tmp/cr'
    push "$KO" /tmp/cr/cowftl.ko; push "$RDT" /tmp/cr/rdtool; push tests/cowftl-swap.sh /tmp/cr/cowftl-swap.sh
    push tests/stage1-run.sh /tmp/cr/stage1-run.sh; push ipad/cowftl-root /usr/local/sbin/cowftl-root
    step "the new module"
    on '/tmp/cr/cowftl-swap.sh try /tmp/cr/cowftl.ko'
    hashes | diff "$O/files-before.txt" - && echo "the browser's files read the same through it"
    step "trial root and three rounds"
    on 'cd /tmp/cr && { RDTOOL=/tmp/cr/rdtool setsid sh ./stage1-run.sh > log 2>&1 < /dev/null & }'
    on 'n=0; while [ ! -e /tmp/cr/done ] && [ $n -lt 240 ]; do sleep 5; n=$((n + 1)); done; cat /tmp/cr/log; [ "$(cat /tmp/cr/done)" = 0 ]' | tee "$O/run.log"
    on 'cat /sys/kernel/debug/cowftl/stats' > "$O/stats-run.txt"; grep '^gather' "$O/stats-run.txt"
    trap - EXIT; back; echo; gate "$O/run.log"
}

case ${1:-} in check) check ;; run) run ;; back) back ;; gate) gate "${2:-$O/run.log}" ;; *) sed -n '3,/^set/p' "$0" | sed -n 's/^# \{0,1\}//p'; exit 2 ;; esac
