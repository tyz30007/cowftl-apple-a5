#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/boot_hook_test.sh - ipad/cowftl-boot's decisions, on the PC: a fake
# root (COWFTL_ROOT) and a fake insmod on PATH; nothing is loaded.
set -u
T=$(cd "$(dirname "$0")/.." && pwd)
W=$(mktemp -d "${TMPDIR:-/tmp}/cbt.XXXXXX")
trap 'rm -rf "$W"' EXIT
pass=0 fail=0
ok() { pass=$((pass + 1)); echo "PASS $1"; }
bad() { fail=$((fail + 1)); echo "FAIL $1"; }
KV='#49 SMP PREEMPT Tue Dec 15 20:24:35 UTC 2026'

mkroot() {	# a root where everything is in place
    rm -rf "$W/r"; R=$W/r
    mkdir -p "$R/proc" "$R/etc/cascadia" "$R/lib/modules/$(uname -r)/extra" "$R/sys/kernel/debug/cowftl"
    printf 'dev:    size   erasesize  name\nmtd0: 1fea00000 00200000 "apple-nand"\nmtd1: 10000000 00200000 "apple-nand-raw"\n' > "$R/proc/mtd"
    : > "$R/proc/modules"
    echo "100.00 50.00" > "$R/proc/uptime"
    echo ko > "$R/lib/modules/$(uname -r)/extra/cowftl.ko"
    echo "$KV" > "$R/lib/modules/$(uname -r)/extra/cowftl.kernel"
    printf 'volume: 640f4e59 sectors 43896\nreplayed 12 barriers 0\n' > "$R/sys/kernel/debug/cowftl/stats"
}
mkdir -p "$W/bin"
printf '#!/bin/sh\necho "$@" >> %s/insmod.calls\nexit ${FAKE_INSMOD_RC:-0}\n' "$W" > "$W/bin/insmod"
chmod +x "$W/bin/insmod"
run() { rm -f "$W/insmod.calls"; out=$(PATH="$W/bin:$PATH" COWFTL_ROOT=$R COWFTL_UNAME_V=$KV sh "$T/ipad/cowftl-boot" 2>&1); rc=$?; }
calls() { cat "$W/insmod.calls" 2>/dev/null; }

mkroot; run
[ $rc = 0 ] && [ "$(calls)" = "$R/lib/modules/$(uname -r)/extra/cowftl.ko mtd=apple-nand-raw" ] &&
    echo "$out" | grep -q 'attached (mtd=apple-nand-raw)' && echo "$out" | grep -q 'replayed 12' &&
    ok "normal boot: insmod with mtd=apple-nand-raw, stats logged" || bad "normal boot: rc $rc calls '$(calls)' out: $out"

mkroot; echo 'OPTS="mtd=apple-nand-raw wl_spread=8"' > "$R/etc/cascadia/cowftl.conf"; run
[ "$(calls)" = "$R/lib/modules/$(uname -r)/extra/cowftl.ko mtd=apple-nand-raw wl_spread=8" ] &&
    ok "cowftl.conf OPTS passed to insmod" || bad "conf OPTS: calls '$(calls)'"

mkroot; touch "$R/etc/cascadia/cowftl.off"; run
[ $rc = 0 ] && [ -z "$(calls)" ] && echo "$out" | grep -q 'off' && ok "cowftl.off: not loaded" || bad "off: rc $rc calls '$(calls)'"

mkroot; printf 'mtd0: 20000000 00200000 "apple-nand"\n' > "$R/proc/mtd"; run
[ $rc = 0 ] && [ -z "$(calls)" ] && echo "$out" | grep -q 'no apple-nand-raw' &&
    ok "no mtd_raw split: not loaded" || bad "no split: rc $rc calls '$(calls)'"

mkroot; echo '#50 SMP PREEMPT Wed Dec 16 01:00:00 UTC 2026' > "$R/lib/modules/$(uname -r)/extra/cowftl.kernel"; run
[ $rc = 0 ] && [ -z "$(calls)" ] && echo "$out" | grep -q 'rebuild' &&
    ok "module installed for another kernel build: not loaded" || bad "kernel mismatch: rc $rc calls '$(calls)'"

mkroot; rm "$R/lib/modules/$(uname -r)/extra/cowftl.kernel"; run
[ -z "$(calls)" ] && ok "no kernel stamp: not loaded" || bad "no stamp: calls '$(calls)'"

mkroot; rm "$R/lib/modules/$(uname -r)/extra/cowftl.ko"; run
[ $rc = 0 ] && [ -z "$(calls)" ] && echo "$out" | grep -q 'missing' && ok "module missing: not loaded" || bad "missing: rc $rc"

mkroot; echo "cowftl 61440 0 - Live 0xbf000000" > "$R/proc/modules"; run
[ $rc = 0 ] && [ -z "$(calls)" ] && echo "$out" | grep -q 'already loaded' && ok "already loaded: no second insmod" || bad "loaded: calls '$(calls)'"

mkroot; rm -f "$W/insmod.calls"
out=$(PATH="$W/bin:$PATH" FAKE_INSMOD_RC=1 COWFTL_ROOT=$R COWFTL_UNAME_V=$KV sh "$T/ipad/cowftl-boot" 2>&1); rc=$?
[ $rc = 1 ] && echo "$out" | grep -q 'failed' && ok "insmod failure reported, rc 1" || bad "insmod fail: rc $rc out: $out"

mkroot; printf '%s\n%s\n' "$KV" '#65 SMP PREEMPT Fri Dec 25 22:33:54 UTC 2026' > "$R/lib/modules/$(uname -r)/extra/cowftl.kernel"; run
[ -n "$(calls)" ] && ok "stamp with two kernels, the first runs: loaded" || bad "two stamps, first: $out"
KV2=$KV; KV='#65 SMP PREEMPT Fri Dec 25 22:33:54 UTC 2026'; run
[ -n "$(calls)" ] && ok "the second runs: loaded" || bad "two stamps, second: $out"
KV='#65 SMP PREEMPT Fri Dec 25'; run
[ -z "$(calls)" ] && ok "part of a line is no match: not loaded" || bad "partial stamp: calls '$(calls)'"
KV=$KV2

# the root is on the volume itself, or this is the spare root (kernel #65 on)
printf '#!/bin/sh\n[ $# = 1 ] && grep -qx "$1" %s/procs\n' "$W" > "$W/bin/pidof"
printf '#!/bin/sh\nexit 0\n' > "$W/bin/sleep"	# seconds don't count here
chmod +x "$W/bin/pidof" "$W/bin/sleep"
cowroot() {
    mkroot; printf 'rootfs / rootfs rw 0 0\n/dev/cowftl0 / ext4 rw,noatime 0 0\n' > "$R/proc/mounts"
    echo "cowftl 61440 1 - Live 0xbf000000" > "$R/proc/modules"
    echo "ubi-slim #65" > "$R/etc/cascadia/root.tries"
    mkdir -p "$R/usr/local/bin"; : > "$R/usr/local/bin/desktop-labwc"; chmod +x "$R/usr/local/bin/desktop-labwc"
}
export COWFTL_UP_SECS=5
cowroot; printf 'labwc\nwaybar\ndropbear\n' > "$W/procs"; run
[ $rc = 0 ] && [ -z "$(calls)" ] && [ ! -e "$R/etc/cascadia/root.tries" ] && echo "$out" | grep -q 'the system is up' &&
    ok "root on cowftl, desktop there: this boot counts as good, nothing loaded" || bad "root up: rc $rc calls '$(calls)' out: $out"
for up in 'labwc dropbear' 'waybar dropbear' dropbear ''; do
    cowroot; echo "$up" | tr ' ' '\n' > "$W/procs"; run
    [ $rc = 1 ] && [ -z "$(calls)" ] && [ -s "$R/etc/cascadia/root.tries" ] && echo "$out" | grep -q 'did not come up' &&
        ok "root on cowftl, only '$up' runs: the try stays" || bad "root not up ('$up'): rc $rc out: $out"
done
cowroot; touch "$R/etc/cascadia/desktop-boot-off"; echo dropbear > "$W/procs"; run
[ $rc = 0 ] && [ ! -e "$R/etc/cascadia/root.tries" ] && ok "desktop switched off: ssh is enough" || bad "no desktop: rc $rc out: $out"
cowroot; rm "$R/usr/local/bin/desktop-labwc"; : > "$W/procs"; run
[ $rc = 1 ] && [ -s "$R/etc/cascadia/root.tries" ] && ok "no desktop, no ssh: the try stays" || bad "no ssh: rc $rc out: $out"
cowroot; touch "$R/etc/cascadia/cowftl.off"; printf 'labwc\nwaybar\n' > "$W/procs"; run
[ ! -e "$R/etc/cascadia/root.tries" ] && ok "cowftl.off is about the browser's volume, not about this" || bad "off on a cowftl root: $out"
mkroot; echo 'ubi0:rootfs / ubifs rw 0 0' > "$R/proc/mounts"; touch "$R/etc/cascadia/spare-root"; mkdir -p "$R/dev"; echo "it was asked for" > "$R/dev/.p105-spare"; run
[ $rc = 0 ] && [ -z "$(calls)" ] && echo "$out" | grep -q 'spare root (it was asked for)' &&
    ok "the spare root: the volume with the main one is left alone" || bad "spare: rc $rc calls '$(calls)' out: $out"
rm "$R/dev/.p105-spare"; run
[ -z "$(calls)" ] && echo "$out" | grep -q 'the kernel asks for it' && ok "the same started by the backup loader" || bad "spare, no reason: $out"
mkroot; echo 'ubi0:rootfs / ubifs rw 0 0' > "$R/proc/mounts"; run
[ -n "$(calls)" ] && ok "UBIFS root without a second one: the browser's volume, as before" || bad "plain ubifs: $out"

sh -n "$T/ipad/cowftl-boot" && ok "cowftl-boot parses (sh -n)" || bad "cowftl-boot syntax"
echo "SUMMARY pass=$pass fail=$fail"
[ $fail = 0 ]
