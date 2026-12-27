#!/bin/sh
# stage1-why.sh - after stage1-run.sh, with the trial root still on the volume: what makes the difference?  One change at a time.
#   A  the clock held at its highest: does the governor slow down the side that waits more?
#   B  one reader instead of two: does one side gain more from reading in parallel?
# Changes only settings that a reboot loses anyway, and puts them back.  Result in /tmp/cr/why.log, end marked by /tmp/cr/why.done.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
R=/tmp/cr; Q=/sys/devices/system/cpu/cpu0/cpufreq; C=/sys/devices/system/cpu
min=$(cat $Q/scaling_min_freq)
trap 'echo "$min" > $Q/scaling_min_freq; rm -f $R/cowftl-root.1; echo "clock limits back: $(cat $Q/scaling_min_freq) to $(cat $Q/scaling_max_freq), $(cat $Q/scaling_governor)"; echo end > $R/why.done' EXIT
trap 'exit 1' INT TERM HUP
[ "$(cat $C/online)" = 0-1 ] || { echo "the second core is off"; exit 1; }
[ -d /mnt/cowftl/rootfs ] || { echo "no trial root on the volume"; exit 1; }
sum() { grep -E 'median|time [+-]|NOTE|boot-files  '; }

echo "== A: clock held at $(cat $Q/scaling_max_freq) (it was free from $min), two readers"
cat $Q/scaling_max_freq > $Q/scaling_min_freq; echo "   lowest now $(cat $Q/scaling_min_freq)"
cowftl-root compare 3 | sum
echo "$min" > $Q/scaling_min_freq

echo "== B: clock free again, ONE reader"
sed 's/BOOT_PRELOAD_READERS=2 one /BOOT_PRELOAD_READERS=1 one /' /usr/local/sbin/cowftl-root > $R/cowftl-root.1
[ "$(grep -c 'BOOT_PRELOAD_READERS=1 one ' $R/cowftl-root.1)" = 1 ] || { echo "the script doesn't look as expected"; exit 1; }
sh $R/cowftl-root.1 compare 3 | sum
echo "== cpus $(cat $C/online), screen $(cat /sys/class/backlight/apple-pmu-wled/bl_power), battery $(cat /sys/class/power_supply/battery/capacity)%"
