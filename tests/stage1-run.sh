#!/bin/sh
# stage1-run.sh - docs/ROOT.md, stage 1, on the iPad: wake the second core, copy the trial root, time it against UBIFS.
# Runs detached; result in /tmp/cr/log, end marked by /tmp/cr/done.  Cleans nothing up: that is a step of its own.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
R=/tmp/cr; F=/sys/module/apple_ftl/parameters; C=/sys/devices/system/cpu
up() { cut -d' ' -f1 /proc/uptime; }
state() {
    echo "STATE $1 at $(up): cpus $(cat $C/online), $(cat $C/cpu0/cpufreq/scaling_governor) $(cat $C/cpu0/cpufreq/scaling_cur_freq), screen $(cat /sys/class/backlight/apple-pmu-wled/bl_power), standby $([ -e /run/p105-standby ] && echo yes || echo no), battery $(cat /sys/class/power_supply/battery/capacity)%, load $(cut -d' ' -f1 /proc/loadavg), slots $(cat $F/mtd_rcache_slots), CPU1 came up $(dmesg | grep -c 'CPU1: thread') times"
}
end() { state "end"; echo "rc=$1"; echo "$1" > $R/done; exit "$1"; }
state "before"
p105-standby exit; sleep 2
# a boot runs on both cores: without the second one the times would answer another question
[ "$(cat $C/online)" = 0-1 ] || { echo "the second core didn't come up"; end 1; }
state "awake"
t0=$(up); cowftl-root populate || end 1
echo "populate took $(echo "$t0 $(up)" | awk '{ printf "%.0f", $2 - $1 }') s"
df -k /mnt/cowftl | tail -n 1; grep -E '^(blocks|erases|comp)' /sys/kernel/debug/cowftl/stats; cat /sys/kernel/debug/cowftl/check
sync; sleep 10
state "before compare"
t0=$(up); cowftl-root compare 3 || end 1
echo "compare took $(echo "$t0 $(up)" | awk '{ printf "%.0f", $2 - $1 }') s"
end 0
