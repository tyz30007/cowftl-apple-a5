#!/bin/sh
# On the iPad: app-start A/B of apple_ppn.read_if_ctrl, stock (0) vs 0x20210, as rounds
# stock, fast, stock, fast (drift check). Runtime parameter only: back to the boot's value
# at the end. Logs in /tmp/fsbench/ab-*.log, summary in /tmp/fsbench/ab.done.
set -u
B=/tmp/fsbench; P=/sys/module/apple_ppn/parameters
cd $B || exit 1
R0=$(cat $P/read_if_ctrl)	# the boot's value: restored at the end
trap 'echo $R0 > $P/read_if_ctrl' EXIT
errs() { dmesg | grep -ciE 'ubifs error|ubi0 error|ubi0 warning|apple[-_]ppn.*(error|timeout|mismatch|disagree|fail|disabling)|uncorrect' ; }
st() { echo "if_ctrl=$(cat $P/read_if_ctrl) dma_fallbacks=$(cat $P/dma_fallbacks) dma_verified=$(cat $P/dma_verified) dma_verify_unstable=$(cat $P/dma_verify_unstable) errs=$(errs)"; }
{
echo "start $(date) $(st)"
for round in 1 2; do
  for v in 0 131600; do
    echo $v > $P/read_if_ctrl
    tag=$( [ $v = 0 ] && echo stock || echo 20210 )
    LOG=$B/ab-$tag-$round.log RAS=16 REPS=${REPS:-4} sh $B/ipad-appstart.sh </dev/null >/dev/null 2>&1
    echo "round $round $tag rc=$? $(st)"
  done
done
echo $R0 > $P/read_if_ctrl
echo "end $(date) $(st)"
} > $B/ab.summary 2>&1
touch $B/ab.done