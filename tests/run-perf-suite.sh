#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/run-perf-suite.sh - One-command runner for the full iPad storage
# performance discovery & verification suite:
#   1. cowftl userspace benchmark (baseline flags vs optimized flags)
#   2. cowftl optimization correctness + exhaustive crash sweep (ASan/UBSan)
#   3. UBI fastmap CPU scaling + GF(2) CRC32 benchmark
#   4. apple_mtd / apple_ppn boot integration simulation test
#   5. Real-kernel KVM benchmark (stock vs opt UBI fastmap + cowftl/ext4 A/B)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
OUT=$ROOT/build/perf-suite
mkdir -p "$OUT"

cd "$ROOT"
echo "=== [1/5] Building & running cowftl userspace performance suite ==="
gcc -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
    -Wshadow -Wcast-align=strict -Wpointer-arith -Wstrict-prototypes -Wvla \
    -I. -o "$OUT/perf_cowftl_opt" \
    ftl_delta.c ftl_btree.c ftl_meta.c ftl_io.c ftl_sim.c user/kcompat.c tests/perf_cowftl.c
"$OUT/perf_cowftl_opt" --inline-defer --read-coalesce | tee "$OUT/opt_cowftl.log"

echo ""
echo "=== [2/5] Running cowftl optimization correctness & 82-point crash sweep (ASan/UBSan) ==="
gcc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
    -Wshadow -Wcast-align=strict -Wpointer-arith -Wstrict-prototypes -Wvla \
    -fsanitize=address,undefined,alignment -fno-sanitize-recover=all \
    -I. -o "$OUT/perf_cowftl_verify" \
    ftl_delta.c ftl_btree.c ftl_meta.c ftl_io.c ftl_sim.c user/kcompat.c tests/perf_cowftl_verify.c
"$OUT/perf_cowftl_verify"

echo ""
echo "=== [3/5] Running UBI fastmap CPU scaling & GF(2) CRC32 microbenchmark ==="
gcc -std=gnu11 -O2 -Wall -Wextra -o "$OUT/perf_ubifm_cpu" tests/perf_ubifm_cpu.c
"$OUT/perf_ubifm_cpu" | tee "$OUT/ubifm_cpu.log"

echo ""
echo "=== [4/5] Running apple_mtd + apple_ppn boot integration simulation ==="
python3 tests/test_apple_mtd_perf.py

echo ""
echo "=== [5/5] Running real-kernel KVM benchmark (UBI fastmap + cowftl/ext4) ==="
if [ -f "$OUT/ubi-opt/ubi.ko" ] && [ -f "$ROOT/build/ubi-km/stock/ubi.ko" ]; then
    make -s kmod
    GUEST=vm-perf-suite.sh OUT="$OUT/vm" TIMEOUT=180 ./tests/vmtest.sh </dev/null
else
    echo "SKIP KVM suite: build/ubi-km/stock/ubi.ko or build/perf-suite/ubi-opt/ubi.ko missing"
fi
