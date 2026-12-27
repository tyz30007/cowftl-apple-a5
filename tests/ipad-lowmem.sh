#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# ipad-lowmem.sh [SECS [ANON]] - too little memory on the iPad itself while its root is on cowftl (tests/lowmem.c): files written, synced, renamed, read
# back past the cache and compared; a shared mapping only the flash can clean; ANON MiB that go to zram and back; programs thrown out and read again.
# Runs beside the desktop, which is slow meanwhile.  Works in /root/.lowmem and deletes it.  Writes the flash: 1 to 2 GB in three minutes.
# The first process the kernel would kill is the test's own.  A failure leaves /root/.lowmem and the log where they are.
set -euo pipefail
cd "$(dirname "$0")/.."
SECS=${1:-180} ANON=${2:-380} STALL=60 MAP=60
KNOWN=$HOME/.local/state/ipad-transition/known_hosts; [ -s "$KNOWN" ] || KNOWN=$HOME/.ssh/known_hosts
S=(ssh -o BatchMode=yes -o ConnectTimeout=20 -o ServerAliveInterval=10 -o ServerAliveCountMax=12 -o "UserKnownHostsFile=$KNOWN" "${IPAD:-root@10.55.0.2}")
mkdir -p build
[ build/lowmem.arm -nt tests/lowmem.c ] || docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/src" -w /src cascadia-build \
    arm-linux-gnueabihf-gcc -std=gnu11 -O2 -Wall -Wextra -static -o build/lowmem.arm tests/lowmem.c
"${S[@]}" 'cat > /tmp/lowmem && chmod 755 /tmp/lowmem' < build/lowmem.arm
"${S[@]}" 'cat > /tmp/lowmem.sh' <<'E'
P=0 F=0; D=/root/.lowmem; C=/sys/kernel/debug/cowftl; WORK="$*"
check() { n=$1; shift; if "$@"; then echo "PASS $n"; P=$((P + 1)); else echo "FAIL $n"; F=$((F + 1)); fi; }
vm() { awk -v k="$1" '$1 == k { v = $2 } END { print v + 0 }' /proc/vmstat; }
verified() { /tmp/lowmem verify $D > /dev/null 2>&1; }
desktop() { for x in labwc waybar p105-keys; do echo "$x $(pidof $x | tr ' ' '\n' | sort -n | tr '\n' ' ')"; done | tr '\n' ' '; }	# not dropbear: every login has one
swapped() { awk '{ print int($7 / 8), int($3 / 8) }' /sys/block/zram0/stat; }
grep -q '^/dev/cowftl0 / ' /proc/mounts || { echo "STOP: the root isn't on cowftl"; echo "SUMMARY pass=0 fail=1"; exit 1; }
[ ! -e $D ] || { echo "STOP: $D exists, from a test that failed?"; echo "SUMMARY pass=0 fail=1"; exit 1; }
for p in /usr/sbin/dropbear /sbin/e2fsck; do [ -x $p ] || echo "INFO no $p here: the runner will call that an error"; done
mkdir $D; dmesg > /tmp/lowmem.dmesg; desk=$(desktop)
set -- $(swapped); o0=$1 i0=$2; r0=$(vm workingset_refault_file) d0=$(vm pgscan_direct) k0=$(vm oom_kill)
echo "INFO before: $(free -m | awk '/^Mem/ { print $7 " MiB available" }'); $(grep -h blocks: $C/* 2>/dev/null | head -n 1)"
/tmp/lowmem work $D $WORK > /tmp/lowmem.work 2>&1; rc=$?
sed 's/^/INFO   /' /tmp/lowmem.work | tail -n 30; check "work: nothing hung, nothing wrong, no errors" [ $rc = 0 ]
set -- $(swapped); o=$(($1 - o0)) i=$(($2 - i0)) r=$(($(vm workingset_refault_file) - r0)) d=$(($(vm pgscan_direct) - d0))
check "it was short of memory: $o pages to zram, $i back, $r file pages read again, $d looked at by those who waited, $(($(vm oom_kill) - k0)) processes killed" [ $((o > 5000 && i > 1000 && r > 2000)) = 1 ]
sync; echo 3 > /proc/sys/vm/drop_caches
check "read back from the flash: $(/tmp/lowmem verify $D 2>&1 | tail -n 1)" verified
check "cowftl: $(tr '\n' ' ' < $C/check)" grep -q 'tree ok (0).*counts ok (0)' $C/check
check "ext4: $(cat /sys/fs/ext4/cowftl0/errors_count) errors" [ "$(cat /sys/fs/ext4/cowftl0/errors_count)" = 0 ]
check "the desktop is the one from before: $desk" [ "$desk" = "$(desktop)" ]
dmesg | awk 'NR == FNR { o[$0]; next } !($0 in o)' /tmp/lowmem.dmesg - | grep -v 'Pubkey auth\|Child connection\|Exit (root)' > /tmp/lowmem.new
bad=$(grep -ciE 'BUG:|WARNING:|Oops|blocked for more|allocation failure|I/O error|EXT4-fs (error|warning)|apple-ppn|cowftl.*(fail|error)|Out of memory' /tmp/lowmem.new)
check "kernel log: $(wc -l < /tmp/lowmem.new) new lines, $bad of them bad" [ "$bad" = 0 ]; head -n 12 /tmp/lowmem.new | sed 's/^/INFO   /'
[ $F != 0 ] || { rm -rf $D; sync; }
echo "INFO after: $(free -m | awk '/^Mem/ { print $7 " MiB available" }'); $(grep -h blocks: $C/* 2>/dev/null | head -n 1)"; echo "SUMMARY pass=$P fail=$F"
E
"${S[@]}" "sh -n /tmp/lowmem.sh && rm -f /tmp/lowmem.log && { setsid sh /tmp/lowmem.sh $SECS $ANON $MAP $STALL > /tmp/lowmem.log 2>&1 < /dev/null & }"
end=$((SECONDS + SECS + STALL + 300))
until log=$("${S[@]}" 'cat /tmp/lowmem.log') && grep -q '^SUMMARY' <<< "$log"; do
    [ $SECONDS -lt $end ] || { echo "FAIL no end after $((SECS + STALL + 300)) s; so far:"; echo "$log"; exit 1; }
    sleep 10
done
echo "$log"; grep -q '^SUMMARY .*fail=0$' <<< "$log"
