#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
tests/callgraph.py - prove "no recursion" and bound the stack, from the
compiler's own call graph.

Build the ARM modules with KCFLAGS=-fcallgraph-info=su (make callgraph does
this), then run: tests/callgraph.py build/kmod-cg/*.ci

GCC writes, per function, its static frame size and every direct call. The
FTL's indirect calls are few and known (the raw page ops, the walk callbacks)
and are resolved below. The script fails if any function in the module can
reach itself, or if a frame is dynamic, and prints the deepest stack path
from each kernel entry point. Kernel functions called (mtd_read, mutex_lock,
...) are leaves here; their own stack is the kernel's budget, listed apart.
"""
import re
import sys
from collections import defaultdict

INDIRECT = {
    # ftl_nand_read/prog/erase and friends call ftl->ops->X
    "ftl_nand_read": ["mtdb_read"],
    "ftl_nand_read_pages": ["mtdb_read_pages"],
    "ftl_nand_prog": ["mtdb_prog"],
    "ftl_nand_prog_pages": ["mtdb_prog_pages"],
    "ftl_nand_erase": ["mtdb_erase"],
    "blk_mark_bad": ["mtdb_markbad"],
    "scan_blocks": ["mtdb_isbad"],
    "ftl_peek_sec_size": ["mtdb_read", "mtdb_isbad"],
    # ftl_btree_walk calls its callback
    "ftl_btree_walk": ["mount_walk_fn", "p2l_walk_fn", "count_walk_fn"],
    # ftl_read_sectors_sink calls direct-bio or flat-buffer callbacks
    "ftl_read_sectors_sink": ["bio_sink_copy", "bio_sink_map_sec", "bio_sink_unmap_sec",
                              "bio_pipe_cdata_batch",
                              "flat_sink_copy", "flat_sink_map_sec", "flat_sink_unmap_sec"],
    "emit_comp_slot_to_sink": ["bio_sink_copy", "bio_sink_map_sec", "bio_sink_unmap_sec",
                               "flat_sink_copy", "flat_sink_map_sec", "flat_sink_unmap_sec"],
    "ftl_read_mvcc_ram": ["bio_sink_map_sec", "bio_sink_unmap_sec",
                          "flat_sink_map_sec", "flat_sink_unmap_sec"],
    "ftl_maintain": ["cowftl_bg_should_yield"],
}
ENTRIES = ["cowftl_io_work", "cowftl_bg_work", "cowftl_submit_bio", "cowftl_init",
           "cowftl_exit", "stats_show", "check_show",
           "cowftl_rdec_work", "cowftl_wenc_work"]

node_re = re.compile(r'node: \{ title: "([^"]+)" label: "([^"]*)"')
edge_re = re.compile(r'edge: \{ sourcename: "([^"]+)" targetname: "([^"]+)"')


def short(title):
    name = title.split(":")[-1]
    return re.sub(r"\.(part|isra|constprop|cold)\.\d+", "", name)


def main(files, inject=None):
    frame = {}          # defined function -> bytes
    dynamic = []
    calls = defaultdict(set)
    for f in files:
        if f.endswith(".mod.ci"):
            continue
        for line in open(f):
            m = node_re.search(line)
            if m:
                fn, label = short(m.group(1)), m.group(2)
                sm = re.search(r"(\d+) bytes \((\w+)", label)
                if sm:
                    frame[fn] = max(frame.get(fn, 0), int(sm.group(1)))
                    if sm.group(2) != "static":
                        dynamic.append(fn)
                continue
            m = edge_re.search(line)
            if m:
                src, dst = short(m.group(1)), short(m.group(2))
                # f -> f.part.0 is GCC splitting one function, not a call cycle
                if src == dst and m.group(1) != m.group(2):
                    continue
                calls[src].add(dst)
    for src, dsts in INDIRECT.items():
        calls[src].update(dsts)
    if inject:          # self-test: a known back edge must be reported
        calls[inject[0]].add(inject[1])
    calls = {k: {d for d in v if d != "__indirect_call"} for k, v in calls.items()}

    # cycles among our own functions (Tarjan SCC, iterative)
    ours = set(frame)
    index, low, onstack, stack, sccs, counter = {}, {}, set(), [], [], [0]
    for root in sorted(ours):
        if root in index:
            continue
        work = [(root, iter(sorted(calls.get(root, set()) & ours)))]
        index[root] = low[root] = counter[0]; counter[0] += 1
        stack.append(root); onstack.add(root)
        while work:
            v, it = work[-1]
            for w in it:
                if w not in index:
                    index[w] = low[w] = counter[0]; counter[0] += 1
                    stack.append(w); onstack.add(w)
                    work.append((w, iter(sorted(calls.get(w, set()) & ours))))
                    break
                if w in onstack:
                    low[v] = min(low[v], index[w])
            else:
                work.pop()
                if work:
                    low[work[-1][0]] = min(low[work[-1][0]], low[v])
                if low[v] == index[v]:
                    comp = []
                    while True:
                        w = stack.pop(); onstack.discard(w); comp.append(w)
                        if w == v:
                            break
                    if len(comp) > 1 or v in calls.get(v, ()):
                        sccs.append(comp)

    # deepest path (graph is acyclic if sccs is empty)
    memo = {}

    def deepest(fn):
        if fn in memo:
            return memo[fn]
        best = (0, [])
        for c in calls.get(fn, ()):
            if c in ours:
                d = deepest(c)
                if d[0] > best[0]:
                    best = d
        memo[fn] = (frame.get(fn, 0) + best[0], [fn] + best[1])
        return memo[fn]

    print(f"{len(ours)} functions with frames, largest:")
    for fn, b in sorted(frame.items(), key=lambda x: -x[1])[:8]:
        print(f"  {b:5} bytes  {fn}")
    ok = True
    if dynamic:
        ok = False
        print("DYNAMIC frames:", ", ".join(sorted(set(dynamic))))
    if sccs:
        ok = False
        for c in sccs:
            print("RECURSION:", " -> ".join(sorted(c)))
    else:
        print("no recursion: the module's call graph is acyclic")
        for e in ENTRIES:
            if e in ours:
                total, path = deepest(e)
                ext = sorted({c for f in path for c in calls.get(f, ()) if c not in ours
                              and not c.startswith("__")})
                print(f"  {e}: {total} bytes over {len(path)} frames")
                print("    " + " -> ".join(path))
                leaf_ext = sorted(c for c in calls.get(path[-1], ()) if c not in ours)
                if leaf_ext:
                    print("    + kernel callees of the last frame: " + ", ".join(leaf_ext[:6]))
    return 0 if ok else 1


if __name__ == "__main__":
    args = sys.argv[1:]
    if args and args[0] == "--selftest":
        # mtdb_erase -> ftl_commit would be a real cycle (commit allocates,
        # allocation erases): the checker has to flag it
        rc = main(args[1:], inject=("mtdb_erase", "ftl_commit"))
        print("selftest:", "ok, cycle reported" if rc else "FAILED, cycle missed")
        sys.exit(0 if rc else 1)
    sys.exit(main(args))
