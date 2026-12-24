#!/bin/bash
# desktop_labwc_test.sh - ipad/desktop-labwc starts labwc without waiting for cowftl.
# Runs the script (argument 1, default ipad/desktop-labwc) with stub commands, cowftl enabled but NOT
# mounted, and checks: labwc is started, nothing slept for the mount, no MESA_SHADER_CACHE_* in its
# environment (this Mesa is built with -Dshader-cache=disabled), and nothing is created under
# /mnt/cowftl. The syntax check uses the iPad's BusyBox (qemu-arm); P105_ROOTFS = a slim root.
set -u
S=$(realpath "${1:-$(dirname "$0")/../ipad/desktop-labwc}"); R=${P105_ROOTFS:-$HOME/ipad-mini1/stage4/realslim-rootfs}
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; fails=0
ok() { echo "ok   $1"; }; bad() { echo "FAIL $1"; fails=$((fails+1)); }
qemu-arm -L "$R" "$R/bin/busybox" sh -n "$S" && ok "syntax (iPad busybox)" || bad "syntax"
mkdir -p "$T/bin" "$T/run/dbus" "$T/sbin" "$T/mnt" "$T/etc"
touch "$T/sbin/cowftl-boot"; chmod +x "$T/sbin/cowftl-boot"; echo "ubi0:rootfs / ubifs rw 0 0" > "$T/mounts"
sed -e "s#/usr/local/sbin/cowftl-boot#$T/sbin/cowftl-boot#g; s#/proc/mounts#$T/mounts#g; s#/mnt/cowftl/mesa-cache#$T/mnt/mesa-cache#g" \
    -e "s# /run/# $T/run/#g; s#/tmp/#$T/#g; s#/etc/#$T/etc/#g; s#^export PATH=.*#export PATH=$T/bin:/usr/bin:/bin#" "$S" > "$T/script"
echo "-d x -f y" > "$T/run/fbkeyboard.args"; touch "$T/run/dbus/dbus.pid"
stub() { printf '#!/bin/sh\n%s\n' "$2" > "$T/bin/$1"; chmod +x "$T/bin/$1"; }
stub pidof 'case "$1" in seatd|task-killer|fbkeyboard) exit 0;; *) exit 1;; esac'
stub pkill 'exit 0'; stub timeout 'exit 0'; stub dbus-uuidgen 'exit 0'; stub dbus-daemon 'exit 0'
stub sleep "echo \"\$1\" >> $T/sleeps"; stub fbkeyboard 'exit 0'
stub dbus-run-session "env > $T/labwc.env; echo \"\$1\" > $T/started"
env -u MESA_SHADER_CACHE_DIR -u MESA_SHADER_CACHE_MAX_SIZE sh "$T/script" > "$T/out" 2>&1
n=0; while [ ! -s "$T/started" ] && [ $n -lt 50 ]; do /usr/bin/sleep 0.1; n=$((n+1)); done
[ "$(cat "$T/started" 2>/dev/null)" = labwc ] && ok "labwc started" || bad "labwc not started: $(tail -2 "$T/out")"
[ ! -e "$T/sleeps" ] && ok "no wait with cowftl unmounted" || bad "slept $(wc -l < "$T/sleeps") times for the mount"
grep -q '^MESA_SHADER_CACHE' "$T/labwc.env" 2>/dev/null && bad "MESA_SHADER_CACHE_* still set" || ok "no Mesa cache settings"
grep -q '^LIBSEAT_BACKEND=seatd' "$T/labwc.env" 2>/dev/null && ok "seat settings kept" || bad "LIBSEAT_BACKEND missing"
[ ! -e "$T/mnt/mesa-cache" ] && ok "nothing created under the mount point" || bad "created mesa-cache"
if [ $fails = 0 ]; then echo PASS; else echo "$fails FAILED"; exit 1; fi
