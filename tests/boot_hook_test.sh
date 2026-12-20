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

sh -n "$T/ipad/cowftl-boot" && ok "cowftl-boot parses (sh -n)" || bad "cowftl-boot syntax"
echo "SUMMARY pass=$pass fail=$fail"
[ $fail = 0 ]
