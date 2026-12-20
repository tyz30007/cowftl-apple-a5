#!/bin/sh
# Dry run of ipad-ifctrl-lowbat.sh on the iPad with a fake battery and fake USB state (no power-off).
# ssh ... 'sh -s -- PHASE' < this ; PHASE = start1 | drop1 | final1 | start2 | back2 | status | clean
set -u
D=/tmp/fakebat; B=/tmp/fsbench
run() {  # run LOGNAME
    BATDIR=$D USBFILE=$D/usb POWEROFF=true TICK=5 WAIT_MIN=5 VALS="${VALS:-0x20210 0x10210}" \
    KEEP=/root/ifctrl-lowbat-dry LOG=$B/$1 setsid sh $B/ipad-ifctrl-lowbat.sh </dev/null >/dev/null 2>&1 &
}
fake() { mkdir -p $D; echo "$1" > $D/capacity; echo "$2" > $D/voltage_now; echo -350000 > $D/current_now; echo 331 > $D/temp; echo "$3" > $D/usb; }
case "$1" in
start1) rm -f $B/lowbat.done $B/dry1.log; fake 97 4200000 1; run dry1.log; echo started ;;
unplug) echo 0 > $D/usb ;;
drop1)  echo 89 > $D/capacity; echo 3950000 > $D/voltage_now ;;
final1) echo 9 > $D/capacity; echo 3640000 > $D/voltage_now ;;
start2) rm -f $B/lowbat.done $B/dry2.log; fake 60 3800000 1; VALS=0x20210 run dry2.log; echo started ;;
back2)  echo 1 > $D/usb ;;
status) for f in $B/dry1.log $B/dry2.log; do [ -f $f ] && { echo "== $f"; cat $f; }; done; ls $B/lowbat.done 2>&1
        ls /root/ifctrl-lowbat-dry 2>&1; ls /etc/cascadia/no-auto-s2idle 2>&1
        echo "if=$(cat /sys/module/apple_ppn/parameters/read_if_ctrl) rcache=$(cat /sys/module/apple_ftl/parameters/mtd_rcache_slots) loads=$(ps w | grep -c '[s]h /tmp/fsbench/ipad-ifctrl-lowbat')" ;;
clean)  rm -rf /root/ifctrl-lowbat-dry $D; echo cleaned ;;
esac
