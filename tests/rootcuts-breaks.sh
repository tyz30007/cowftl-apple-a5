#!/bin/bash
# rootcuts-breaks.sh [KIND...] - does cut_drive.py in ROOT mode notice damage?  One VM per kind (vm-rootcuts.sh, BREAK=), two at a time; every one has to end
# with a FAIL that names what was broken.  About five minutes.  Results: build/vm-rootcuts-KIND/.
cd "$(dirname "$0")/.." || exit 1
one() {
    b=$1; o=$PWD/build/vm-rootcuts-$b
    GUEST=vm-rootcuts.sh OUT=$o MEM=3000 SEED=${SEED:-3} TIMEOUT=560 KAPPEND="BREAK=$b" tests/vmtest.sh 2 > "$o.out" 2>&1
    case $b in
    file) want='usr/include/.*: changed or gone' ;; gone) want='usr/include/.*: changed or gone' ;; mode) want='usr/include/stdio.h: changed or gone' ;;
    fsck) want='e2fsck: failed' ;; whole) want='BAD 9: half of one version, half of another' ;; old) want='BAD 1[0-9]* sector 9: garbage' ;; ext4) want='ext4 has noted errors: failed' ;;
    esac
    if grep -q "INFO broken on purpose: $b" "$o.out" && grep -qE "$want" "$o.out" && grep -qE '^SUMMARY .*fail=[1-9]' "$o.out"; then
        echo "ok    $b: $(grep -E "$want" "$o.out" | head -1 | cut -c1-150)"
    else echo "FAIL  $b was not noticed (or never made): $(tail -2 "$o.out" | tr '\n' '|' | cut -c1-200)"; fi
}
export -f one; mkdir -p build
printf '%s\n' "${@:-file}" $([ $# -gt 0 ] || echo gone mode fsck whole old ext4) | xargs -P 2 -I{} bash -c 'one {}'
