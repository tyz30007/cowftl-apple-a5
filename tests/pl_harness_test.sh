#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/pl_harness_test.sh - the power-loss harness's refusals, on the PC
# (no iPad, no NAND): pl_drive.py's record and order guards, and
# ipad-powerloss.sh's "verified on this boot" guard. `make test-harness`.
set -u
T=$(cd "$(dirname "$0")" && pwd)
W=$(mktemp -d "${TMPDIR:-/tmp}/plh.XXXXXX")
trap 'rm -rf "$W"' EXIT
pass=0 fail=0
ok() { pass=$((pass + 1)); echo "PASS $1"; }
bad() { fail=$((fail + 1)); echo "FAIL $1"; }
expect_rc() {	# WANT NAME CMD...
    want=$1 name=$2; shift 2
    out=$("$@" 2>&1); rc=$?
    if [ "$rc" = "$want" ]; then ok "$name (rc $rc)"; else bad "$name: rc $rc, wanted $want: $out"; fi
}
drive() { python3 "$T/pl_drive.py" "$@"; }
good_verify() { printf 'ATTACH_OK in 0.1 s\nFILES listed=3 ok=3 bad=0\nRMMOD_OK\n' > "$1"; }

P=$W/pl; mkdir -p "$P"
echo "SYNCED x  p5_1" > "$P/round-5.log"
touch -d '-60 sec' "$P/round-5.log"

expect_rc 2 "next round refused without the previous round's verify" drive "$P/round-6.log" echo hello
[ ! -e "$P/round-6.log" ] && ok "a refused round leaves no log" || bad "a refused round left a log"
good_verify "$P/verify-5.log"; touch -d '-120 sec' "$P/verify-5.log"
expect_rc 2 "refused when the verify is older than the round" drive "$P/round-6.log" echo hello
good_verify "$P/verify-5.log"
printf 'FILES listed=3 ok=0 bad=3\nRMMOD_OK\n' > "$P/verify-5.log"
expect_rc 2 "refused after a verify with bad files" drive "$P/round-6.log" echo hello
expect_rc 0 "PL_FORCE=1 overrides a failed verify" env PL_FORCE=1 python3 "$T/pl_drive.py" "$P/round-6.log" echo forced
grep -q '^forced$' "$P/round-6.log" && ok "forced round's output recorded" || bad "forced round's output missing"
grep -q '^START 5 seeded' "$P/pl-ledger.txt" && ok "ledger seeded from existing round logs" || bad "ledger not seeded"
grep -q '^START 6 ' "$P/pl-ledger.txt" && grep -q '^END 6 .* rc=0 ' "$P/pl-ledger.txt" &&
    ok "ledger has START/END for the round" || bad "ledger lacks START/END 6"

expect_rc 2 "an existing round log is never reused" drive "$P/round-6.log" echo again
grep -q '^again$' "$P/round-6.log" && bad "round-6.log was appended to" || ok "round-6.log untouched"
rm -f "$P/round-6.log"	# the round-6 mistake: delete the record, run the round again
expect_rc 2 "a deleted round log can't be re-run (ledger)" env PL_FORCE=1 python3 "$T/pl_drive.py" "$P/round-6.log" echo again
expect_rc 2 "LOG must be named round-N.log" drive "$P/whatever.log" echo x

Q=$W/ok; mkdir -p "$Q"
echo "SYNCED x  p8_1" > "$Q/round-8.log"; touch -d '-60 sec' "$Q/round-8.log"; good_verify "$Q/verify-8.log"
printf '#!/bin/sh\necho "ACKREQ 4"\nread a\necho "GOT $a"\n' > "$W/ack.sh"
expect_rc 0 "verified previous round: the next round runs" drive "$Q/round-9.log" sh "$W/ack.sh"
grep -q '^GOT ACK 4$' "$Q/round-9.log" && ok "ACK still answered after the record line" || bad "ACK path broken"
expect_rc 0 "first round ever (no previous round) runs" drive "$W/round-0.log" echo first

# ipad-powerloss.sh on the PC: the guard comes before anything touches MTD.
S=$W/ipadtmp; mkdir -p "$S"
out=$(PL_DIR=$S sh "$T/ipad-powerloss.sh" write 7 2>&1); rc=$?
[ $rc = 6 ] && echo "$out" | grep -q '^REFUSED: no verify on this boot' &&
    ok "write refused without img.verify (rc 6)" || bad "write without img.verify: rc $rc: $out"
out=$(PL_DIR=$S sh "$T/ipad-powerloss.sh" write 7 fresh 2>&1); rc=$?
[ $rc = 1 ] && echo "$out" | grep -q 'ERR no apple-nand-raw' &&
    ok "fresh write passes the guard (stops at the MTD check here)" || bad "fresh write: rc $rc: $out"
echo "0 0123456789abcdef" > "$S/img.verify"
out=$(PL_DIR=$S sh "$T/ipad-powerloss.sh" write 7 2>&1); rc=$?
[ $rc = 1 ] && echo "$out" | grep -q 'ERR no apple-nand-raw' &&
    ok "write with img.verify passes the guard" || bad "write with img.verify: rc $rc: $out"

echo "SUMMARY pass=$pass fail=$fail"
[ $fail = 0 ]
