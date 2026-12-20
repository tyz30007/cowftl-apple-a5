#!/bin/sh
# Stop a running ipad-ifctrl-margin.sh and restore what its EXIT trap would (a killed sh
# may skip that trap). Usage: ssh ... 'sh -s -- READ_IF_CTRL RCACHE_SLOTS' < this
set -u
R0=${1:?read_if_ctrl to restore}; RC=${2:?rcache slots to restore}
pids=$(ps w | grep '[s]h /tmp/fsbench/ipad-ifctrl-margin' | awk '{print $1}')
echo "killing: ${pids:-none}"
[ -n "$pids" ] && kill $pids
sleep 1
echo "$R0" > /sys/module/apple_ppn/parameters/read_if_ctrl
echo "$RC" > /sys/module/apple_ftl/parameters/mtd_rcache_slots
ps w | grep -c '[i]pad-ifctrl-margin'
echo "read_if_ctrl=$(cat /sys/module/apple_ppn/parameters/read_if_ctrl) rcache=$(cat /sys/module/apple_ftl/parameters/mtd_rcache_slots)"
[ -f /tmp/fsbench/margin.log ] && mv /tmp/fsbench/margin.log /tmp/fsbench/margin-stopped.log
rm -f /tmp/fsbench/margin.done
