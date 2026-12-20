#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""fsbench_summary.py LOG... - median per (workload, fs) over the reps of
tests/ipad-fsbench.sh, as a markdown table (min..max under each median)."""
import re
import statistics
import sys
from collections import defaultdict

# workload -> (metric, unit, higher_is_better, label)
METRICS = [
    ("rand_write", "mibs", "MiB/s", True, "write 16 MiB + fsync, data that does not compress"),
    ("rand_read", "mibs", "MiB/s", True, "cold read of it"),
    ("rand_4k", "lat_p50", "ms", False, "cold random 4 KiB read, median latency"),
    ("rand_4k", "lat_p95", "ms", False, "cold random 4 KiB read, p95 latency"),
    ("rand_4k", "lat_mean", "ms", False, "cold random 4 KiB read, mean latency"),
    ("elf_write", "mibs", "MiB/s", True, "write 16 MiB of a shared library + fsync"),
    ("elf_read", "mibs", "MiB/s", True, "cold read of it"),
    ("elf_4k", "lat_p50", "ms", False, "cold random 4 KiB read of it, median"),
    ("elf_4k", "lat_p95", "ms", False, "cold random 4 KiB read of it, p95"),
    ("elf_4k", "lat_mean", "ms", False, "cold random 4 KiB read of it, mean"),
    ("small_fsync", "lat_p50", "ms", False, "new 4 KiB file + fsync, median latency"),
    ("small_fsync", "lat_p95", "ms", False, "new 4 KiB file + fsync, p95 latency"),
    ("small_fsync", "lat_max", "ms", False, "new 4 KiB file + fsync, worst"),
    ("append_sync", "lat_p50", "ms", False, "4 KiB append + fdatasync, median latency"),
    ("append_sync", "lat_p95", "ms", False, "4 KiB append + fdatasync, p95 latency"),
    ("lib_write", "ms", "ms", False, "install an app's libraries (unpack + syncfs)"),
    ("lib_read", "ms", "ms", False, "cold read of all those files"),
    ("lib_stat", "ms", "ms", False, "cold stat of all those files"),
]


def main():
    vals = defaultdict(list)
    reps = set()
    for path in sys.argv[1:]:
        for line in open(path):
            if not line.startswith("RESULT fs="):
                continue
            kv = dict(re.findall(r"(\w+)=(\S+)", line))
            reps.add((path, kv["rep"]))
            for k, v in kv.items():
                try:
                    vals[(kv["w"], kv["fs"], k)].append(float(v))
                except ValueError:
                    pass
    print(f"{len(reps)} reps per file system\n")
    print("| operation | UBIFS root | ext4 on cowftl | cowftl vs UBIFS |")
    print("|---|---|---|---|")
    for w, m, unit, hib, label in METRICS:
        u, c = vals.get((w, "ubifs", m)), vals.get((w, "cowftl", m))
        if not u or not c:
            continue
        mu, mc = statistics.median(u), statistics.median(c)
        ratio = mc / mu if hib else mu / mc   # > 1 = cowftl better
        verdict = f"{ratio:.2f}x {'faster' if ratio >= 1 else 'slower'}"
        if 0.95 <= ratio <= 1.05:
            verdict = f"same ({ratio:.2f}x)"
        fmt = (lambda x: f"{x:.1f}") if unit == "MiB/s" or m == "ms" else (lambda x: f"{x:.2f}")
        print(f"| {label} | {fmt(mu)} {unit} ({fmt(min(u))}..{fmt(max(u))}) | "
              f"{fmt(mc)} {unit} ({fmt(min(c))}..{fmt(max(c))}) | {verdict} |")
    # integrity: every read hash equals its write hash
    bad = 0
    for path in sys.argv[1:]:
        last = {}
        for line in open(path):
            kv = dict(re.findall(r"(\w+)=(\S+)", line))
            if "fnv" not in kv:
                continue
            key = (kv["fs"], kv["rep"], kv["w"].split("_")[0])
            if kv["test"] == "seqwrite":
                last[key] = kv["fnv"]
            elif last.get(key) != kv["fnv"]:
                bad += 1
    print(f"\nread-back hashes that differ from what was written: {bad}")


if __name__ == "__main__":
    main()
