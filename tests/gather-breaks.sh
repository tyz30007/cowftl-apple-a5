#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# gather-breaks.sh [NAME...] - does vm-gather.sh notice a mistake in the code it is about?  One module and one VM for each of these, two at a time.
# Each has to fail, by a wrong sector, a crash or a request that never comes back.  The code as it is has to pass beside them, or their failing would
# prove nothing.  About nine minutes.  Results: build/gather-breaks/NAME/.
#   none    no mistake: the control
#   reuse   a batch's buffer is used again while it is still being unpacked
#   early   a request is completed with its first piece, not its last
#   lost    now and then a request that didn't fit into a batch is forgotten
#   pages   two requests that want the same page: the second gets the page before it
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1
B=$PWD/build/gather-breaks; mkdir -p "$B"; [ -f build/kmod-host/cowftl.ko ] || make kmod > /dev/null || exit 1
one() {
    n=$1; d=$B/$n/src; rm -rf "${B:?}/$n"; mkdir -p "$d"; cp Kbuild ./*.[ch] "$d/"
    python3 - "$d/ftl_blk.c" "$n" <<'E' || { echo "FAIL  $n: that mistake can't be made any more, the code has changed"; return; }
import sys
if sys.argv[2] == 'none': sys.exit()
M = {
 'reuse': ('\tflush_work(&g->work);\n\tif (!mutex_trylock', '\tif (!mutex_trylock'),
 'early': ('\t\tif (atomic_dec_and_test(&rq->left))\n\t\t\tcowftl_end_bio', '\t\tif (atomic_dec_return(&rq->left) == (int)DIV_ROUND_UP(rq->bio->bi_iter.bi_size, ftl->geo.sec_size * COWFTL_GATHER_UNIT) - 1)\n\t\t\tcowftl_end_bio'),
 'lost': ('\t\t\tbio_list_add(&stay, bio);', '\t\t\tif (get_random_u32_below(4000)) bio_list_add(&stay, bio);'),
 'pages': ('\t\t\tgs->pg = k - 1;', '\t\t\tgs->pg = k > 1 && k < npgs ? k - 2 : k - 1;'),
}
old, new = M[sys.argv[2]]
s = open(sys.argv[1]).read()
sys.exit(s.count(old) != 1 or open(sys.argv[1], 'w').write(s.replace(old, new)) == 0)
E
    make -C "/lib/modules/$(uname -r)/build" M="$d" modules > "$B/$n/make.log" 2>&1 || { echo "FAIL  $n: doesn't build ($B/$n/make.log)"; return; }
    GUEST=vm-gather.sh OUT=$B/$n/out TIMEOUT=900 KAPPEND="COWFTL_KO=$d/cowftl.ko" tests/vmtest.sh 5 > "$B/$n/log" 2>&1
    local l=$B/$n/log bad
    if ! grep -q "cowftl.ko $(sha256sum "$d/cowftl.ko" | cut -c1-16)" "$l"; then echo "FAIL  $n: that module wasn't tested: $(tail -1 "$l" | cut -c1-120)"
    elif [ "$n" = none ]; then
        if grep -q '^SUMMARY gather pass=[1-9][0-9]* fail=0$' "$l" && ! grep -q '^FAIL' "$l"; then echo "ok    none: the code as it is passes, $(grep -c '^PASS' "$l") checks"
        else echo "FAIL  none: the code as it is fails here as well, so the others prove nothing: $(grep -m1 '^FAIL' "$l" | cut -c6-120)"; fi
    elif bad=$(grep -m1 -E '^FAIL (.*every sector read was right|the kernel crashed|still running)' "$l"); then echo "ok    $n is noticed: $(cut -c6-140 <<< "$bad")"
    else echo "FAIL  $n is not noticed: $(tail -1 "$l" | cut -c1-120)"; fi
}
export -f one; export B
[ $# -gt 0 ] || set -- none lost pages reuse early
printf '%s\n' "$@" | xargs -P 2 -I{} bash -c 'one {}' | tee "$B/result"
! grep -q '^FAIL' "$B/result"
