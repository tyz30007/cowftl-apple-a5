#!/bin/sh
# tests/guard_test.sh - ipad/cowftl-guard on the iPad itself (root, BusyBox),
# against a scratch tmpfs instead of /dev/cowftl0. Nothing of cowftl is
# touched: the "device" is a tmpfs named gtest<pid>, rmmod is an echo, and
# the shutdown message is a test line written to /dev/kmsg.
#
#   scp -O ipad/cowftl-guard tests/guard_test.sh root@10.55.0.2:/tmp/
#   ssh root@10.55.0.2 sh /tmp/guard_test.sh /tmp/cowftl-guard
G=${1:?usage: guard_test.sh /path/to/cowftl-guard}
W=/tmp/guard-test.$$
D=gtest$$
MSG="cowftl-guard-test $$ going down"
pass=0; fail=0
ok()  { pass=$((pass + 1)); echo "ok   $*"; }
bad() { fail=$((fail + 1)); echo "FAIL $*"; }
mounted() { awk -v d="$D" '$1 == d' /proc/mounts | wc -l; }
alive() { kill -0 "$1" 2>/dev/null && ! grep -q '^State:.*Z' "/proc/$1/status" 2>/dev/null; }

cleanup() {
    [ -f "$W/pid" ] && kill -KILL "$(cat "$W/pid")" 2>/dev/null
    for p in $holders; do kill -KILL "$p" 2>/dev/null; done
    for m in $(awk -v d="$D" '$1 == d || $1 == d"x" { print $2 }' /proc/mounts | sort -r); do umount "$m" 2>/dev/null; done
    rm -rf "$W"
}
trap cleanup EXIT

export COWFTL_GUARD_DEV=$D COWFTL_GUARD_LOG=$W/log COWFTL_GUARD_PID=$W/pid \
       COWFTL_GUARD_RMMOD="echo fake-rmmod" COWFTL_GUARD_DOWN_RE="$MSG"

setup() {
    mkdir -p "$W/mnt" "$W/bind"
    mount -t tmpfs "$D" "$W/mnt" && mkdir -p "$W/mnt/sub" && mount --bind "$W/mnt/sub" "$W/bind"
}
start_guard() {
    rm -f "$W/pid"
    setsid sh "$G" </dev/null >/dev/null 2>&1 &
    n=0; while [ ! -s "$W/pid" ] && [ $n -lt 40 ]; do sleep 0.05; n=$((n + 1)); done
    gp=$(cat "$W/pid" 2>/dev/null)
}
wait_gone() {  # pid, tenths
    n=0; while alive "$1" && [ $n -lt "$2" ]; do sleep 0.1; n=$((n + 1)); done
    ! alive "$1"
}

sh -n "$G" && ok "parses (sh -n, this busybox)" || bad "syntax"
setup && [ "$(mounted)" = 2 ] && ok "scratch tmpfs + bind mounted" || { bad "setup"; exit 1; }

# 1. starts once
start_guard
[ -n "$gp" ] && alive "$gp" && ok "guard running (pid $gp)" || { bad "guard did not start"; exit 1; }
out=$(sh "$G" 2>&1); [ "$out" = "cowftl-guard: already running (pid $gp)" ] && ok "second instance refuses" || bad "second instance: $out"

# 2. a stray TERM is ignored
kill -TERM "$gp"; sleep 0.5
alive "$gp" && ok "stray TERM: still running" || bad "stray TERM killed the guard"
[ "$(mounted)" = 2 ] && ok "stray TERM: nothing unmounted" || bad "stray TERM unmounted"
grep -q 'ignored' "$W/log" && ok "stray TERM logged as ignored" || bad "no 'ignored' in log"
ns=$(for p in /proc/[0-9]*; do [ "$(awk '/^PPid:/{print $2}' $p/status 2>/dev/null)" = "$gp" ] && echo x; done | wc -l)
[ "$ns" = 1 ] && ok "one sleep child after the stray TERM" || bad "$ns children after the stray TERM"

# 3. shutdown: a polite holder, a holder that ignores TERM, then TERM to all
(cd "$W/bind" && exec sleep 1000) & polite=$!
sh -c "trap '' TERM; exec 3>$W/mnt/stubborn; while :; do sleep 1; done" & stubborn=$!
holders="$polite $stubborn"
sleep 0.3
[ "$(fuser -m "$W/mnt" 2>/dev/null | wc -w)" -ge 2 ] && ok "holders are using the scratch fs" || bad "holders not seen by fuser"
echo "$MSG" > /dev/kmsg
t0=$(awk '{ printf "%d", $1 * 100 }' /proc/uptime)
kill -TERM "$gp" "$polite" "$stubborn"
for p in /proc/[0-9]*; do   # the stubborn holder's sleep, as kill -TERM -1 would
    [ "$(awk '/^PPid:/{print $2}' $p/status 2>/dev/null)" = "$stubborn" ] && kill -TERM "${p#/proc/}" 2>/dev/null
done
wait_gone "$gp" 30 && ok "guard finished and exited" || bad "guard still running after 3 s"
t1=$(awk '{ printf "%d", $1 * 100 }' /proc/uptime)
[ $((t1 - t0)) -lt 200 ] && ok "done within PID 1's 2 s ($(( (t1 - t0) * 10 )) ms)" || bad "took $(( (t1 - t0) * 10 )) ms"
[ "$(mounted)" = 0 ] && ok "both mounts gone" || bad "$(mounted) mounts left"
alive "$stubborn" && bad "stubborn holder survived" || ok "holder that ignored TERM was killed"
alive "$polite" && bad "polite holder survived" || ok "polite holder exited"
grep -q "killing users of $W/mnt" "$W/log" && ok "log: killed users" || bad "log: no kill line"
b=$(grep -n "unmounted $W/bind" "$W/log" | cut -d: -f1); m=$(grep -n "unmounted $W/mnt\$" "$W/log" | cut -d: -f1)
[ -n "$b" ] && [ -n "$m" ] && [ "$b" -lt "$m" ] && ok "log: bind unmounted before the main mount" || bad "unmount order (bind=$b mnt=$m)"
grep -q '^fake-rmmod$' "$W/log" && grep -q ' detached$' "$W/log" && ok "log: detach ran after the unmounts" || bad "log: no detach"
[ ! -e "$W/pid" ] && ok "pid file removed" || bad "pid file left"
holders=

# 4. still busy at the deadline: a submount nobody holds blocks the umount
cp "$W/log" "$W/log.shutdown"; : > "$W/log"
setup; mkdir -p "$W/mnt/inner"; mount -t tmpfs "${D}x" "$W/mnt/inner"
export COWFTL_GUARD_DEADLINE=50
start_guard
echo "$MSG" > /dev/kmsg; kill -TERM "$gp"
wait_gone "$gp" 30 && ok "deadline case: guard exited" || bad "deadline case: guard still running"
grep -q "remounted $W/mnt read-only" "$W/log" && awk -v m="$W/mnt" '$2 == m && $4 ~ /^ro/' /proc/mounts | grep -q . &&
    ok "deadline case: busy mount remounted read-only" || bad "deadline case: no read-only fallback"
grep -q 'detaching' "$W/log" && bad "deadline case: detached while still mounted" || ok "deadline case: no detach while mounted"

echo "---- guard log, shutdown case"; cat "$W/log.shutdown"
echo "---- guard log, deadline case"; cat "$W/log"
echo "---- $pass passed, $fail failed"
[ "$fail" = 0 ]
