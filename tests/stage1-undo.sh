#!/bin/sh
# stage1-undo.sh - takes away what stage 1 of docs/ROOT.md put on the iPad, and shows that it is gone
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
[ ! -e /usr/local/sbin/cowftl-root ] || cowftl-root remove
rm -f /usr/local/sbin/cowftl-root
[ ! -d /root/predeploy-cowroot ] || rmdir /root/predeploy-cowroot
rm -rf /tmp/cr /tmp/cowroot /tmp/cowroot.cmp
sync; sleep 7	# ext4 commits, cowftl hears of the freed space
for p in /usr/local/sbin/cowftl-root /root/predeploy-cowroot /root/.cowroot-compare /root/.cmp /mnt/cowftl/rootfs /mnt/cowftl/rootfs.new /mnt/cowftl/rootfs.old \
         /mnt/cowftl/.cmp /etc/cascadia/cowftl-root.next /etc/cascadia/cowftl-root.tried /var/log/cowftl-root.log /tmp/cr; do
    [ ! -e $p ] || echo "STILL THERE: $p"
done
p=$(pidof p105-prefetchd) && kill -CONT $p	# cowftl-swap.sh had it wait; if it was cut off, it still does
[ "$(cat /sys/class/backlight/apple-pmu-wled/bl_power)" != 4 ] || p105-standby enter	# not while somebody uses it
echo "standby $([ -e /run/p105-standby ] && echo yes || echo no), cpus $(cat /sys/devices/system/cpu/online), screen $(cat /sys/class/backlight/apple-pmu-wled/bl_power), slots $(cat /sys/module/apple_ftl/parameters/mtd_rcache_slots), clock from $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq)"
df -k / /mnt/cowftl | tail -n 2
cat /sys/kernel/debug/cowftl/check; grep -E '^(blocks|erases)' /sys/kernel/debug/cowftl/stats
