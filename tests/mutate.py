#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
tests/mutate.py - prove the tests have teeth.

Equivalent mutations found and dropped: removing the first-child key fix in
ws_close() or the range extension after absorbing a sibling only costs extra
work (routing clamps to child 0 and re-descends), so neither changes results.

Each mutation re-introduces one bug that the design rules exist to prevent
(ordering, CRC, accounting, crash-closing, ...). The suite is rebuilt on a
scratch copy of the sources with the mutation applied and must FAIL. A
mutation the suite does not catch is a hole in the tests.

usage: tests/mutate.py [name ...]     (default: all)
"""
import os, shutil, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRCS = ["ftl_delta.c", "ftl_btree.c", "ftl_meta.c", "ftl_io.c", "ftl_sim.c",
        "user/kcompat.c", "tests/ftl_test.c"]
TESTS = ["basic", "splits", "random_small", "torn_tail", "reuse_before_sync",
         "stale_log_page", "torn_contents", "bad_blocks", "wedged_erase", "format_guards", "bad_persist", "gc_fill", "crash_sweep_small", "crash_long_spp1",
         "extents", "wear_busy", "crash_sweep_wl", "wear_range", "wear_idle_stream",
         "ec_after_crash", "ec_anchor", "ec_crash_long", "inline_flush", "inline_prog_fail",
         "format_upgrade", "crash_sweep_mount", "v6_batch_space",
         "nested_commit_gc", "nested_commit_flush", "nested_commit_pre_evac",
         "log_fail", "batch_read_log", "gather", "batch_flips", "bad_lazy"]

# name: (file, old, new, what it breaks)
MUTATIONS = {
    "gc-erase-before-log-sync": ("ftl_meta.c",
        "\t/* the remaps must be durable before the block can be erased */\n\tret = ftl_log_sync(ftl);",
        "\tret = 0;",
        "GC frees a block before the remap entries are durable"),
    "release-empty-without-sync": ("ftl_meta.c",
        "\t\tif (ftl->bi[victim].kind == FTL_BK_DATA) {\n\t\t\tret = ftl_log_sync(ftl);",
        "\t\tif (0) {\n\t\t\tret = ftl_log_sync(ftl);",
        "an emptied data block is freed before its trims/overwrites are durable"),
    "replay-ignores-crc": ("ftl_meta.c",
        "\treturn get_unaligned_le32(pg + FTL_H_CRC) == page_crc(ftl, pg);",
        "\treturn true;",
        "torn pages are trusted"),
    "replay-ignores-seq": ("ftl_delta.c",
        "\t\tif (get_unaligned_le64(p + FTL_H_SEQ) != seq ||\n\t\t    get_unaligned_le32(p + FTL_H_W0) != prev)\n\t\t\tbreak;",
        "",
        "stale log pages from an earlier life of a block are replayed"),
    "map-before-program": ("ftl_io.c",
        "\t\tret = ftl_nand_prog(ftl, page, s->buf);\n\t\tif (ret >= 0)\n\t\t\tbreak;",
        "\t\tret = 0;\n\t\tbreak;",
        "mappings are logged for data that never reached flash"),
    "flush-skips-log-sync": ("ftl_io.c",
        "\treturn ftl_log_sync(ftl);\n}\n\n/*\n * Background work",
        "\treturn 0;\n}\n\n/*\n * Background work",
        "REQ_PREFLUSH does not make the log durable"),
    "superblock-before-ec": ("ftl_meta.c",
        "\tret = write_ec_pages(ftl, seq);\n\tif (ret)\n\t\tgoto fail;\n\tret = write_super(ftl, seq);",
        "\tret = write_super(ftl, seq);\n\tif (ret)\n\t\tgoto fail;\n\tret = write_ec_pages(ftl, seq);",
        "superblock names EC pages that are not written yet"),
    "no-anchor-switch-after-mount": ("ftl_meta.c",
        "\tftl->sb_next_page = g->ppb;\t/* next commit erases and uses the other */",
        "\tftl->sb_next_page = ftl_ppa_page(ftl, ftl->sb_ppa) % g->ppb + 1;",
        "superblocks are appended behind a possibly torn page"),
    "reuse-log-tail-after-mount": ("ftl_meta.c",
        "\t/* new log after the replayed one; tail block may hold a torn page */\n\tret = ftl_log_open_fresh(ftl);\n\tif (ret)\n\t\treturn ret;",
        "\tftl->log.cur_blk = ftl_ppa_page(ftl, tail) / g->ppb;\n\tftl->log.next_page = ftl_ppa_page(ftl, tail) % g->ppb + (ftl->stats.replayed ? 1 : 0);\n\tftl->log.next_blk = next_blk;",
        "log appended behind a possibly torn page"),
    "no-valid-dec": ("ftl_delta.c",
        "\tif (old != FTL_PPA_NONE)\n\t\tftl_valid_dec(ftl, old);",
        "",
        "live-sector counts drift (GC would trust wrong numbers)"),
    # GC checks liveness twice (when it reads a sector and again when the copy
    # is programmed); each check alone masks the other, so mutate both.
    "gc-no-liveness-checks": ("ftl_meta.c",
        "\t\t\tif (cur != ppa)\n\t\t\t\tcontinue;\t/* overwritten or trimmed since */",
        "",
        "GC resurrects overwritten or trimmed data",
        ("ftl_io.c", "\t\t\tif (cur != s->slot[i].old_ppa)\n\t\t\t\tcontinue;", "")),
    "erase-fail-marks-at-once": ("ftl_meta.c",
        "\t\t\tsuspect[failures++] = best;\n",
        "\t\t\tsuspect[failures++] = best;\n\t\t\tblk_mark_bad(ftl, best);\n",
        "a wedged controller turns good blocks bad for good"),
    "erase-fail-never-marked": ("ftl_meta.c",
        "\t\tfor (i = 0; i < failures; i++)\n\t\t\tblk_mark_bad(ftl, suspect[i]);\n",
        "",
        "a block whose erase failed stays in use"),
    "format-over-ubi": ("ftl_meta.c",
        "\tret = check_not_ubi(ftl);\n\tif (ret)\n\t\treturn ret;\n",
        "",
        "format runs over a UBI device (the iPad's root)"),
    "bad-flag-not-written": ("ftl_meta.c",
        "\t\t\t\t\t    FTL_EC_BAD : 0),",
        "\t\t\t\t\t    0 : 0),",
        "bad blocks are forgotten when the MTD forgets its marks"),
    "bad-flag-not-loaded": ("ftl_meta.c",
        "\t\t\tif ((v & FTL_EC_BAD) && bi->state == FTL_BS_FREE) {",
        "\t\t\tif (0) {",
        "a stored bad block is used again"),
    "no-free-markers": ("ftl_meta.c",
        "\tif (ftl->par.mark_free) {\n\t\tret = mark_free_blocks(ftl);",
        "\tif (0) {\n\t\tret = mark_free_blocks(ftl);",
        "free blocks read blank: an old kernel's UBI guard lets UBI take them"),
    "summary-ignored-lba-check": ("ftl_io.c",
        "\t\ts->p2l[idx] = lba;",
        "\t\ts->p2l[idx] = (lba + 1) % ftl->user_sectors;",
        "wrong reverse map: GC must still not move the wrong data"),
    "extent-tail-not-advanced": ("ftl_btree.c",
        "\t\t\tcur.key++;\n\t\t\tcur.val++;",
        "\t\t\tcur.key++;",
        "the tail of a run split by a delta maps to the wrong sectors"),
    "extent-lookup-ignores-len": ("ftl_btree.c",
        "\t\tif (lo && lba - node_key(pg, lo - 1) < node_len(pg, lo - 1))",
        "\t\tif (lo)",
        "sectors past the end of a run (trimmed, unwritten) read as mapped"),
    "extent-merge-ignores-ppa": ("ftl_btree.c",
        "\t\tif ((u64)t->key + t->len == key && (u64)t->val + t->len == val &&",
        "\t\tif ((u64)t->key + t->len == key &&",
        "runs that are adjacent by lba but not by ppa are joined"),
    "wear-level-only-when-idle": ("ftl_io.c",
        "\tif (!ret && (idle || ftl->wl_erases >= FTL_WL_INTERVAL)) {",
        "\tif (!ret && idle) {",
        "a device that is never idle lets cold data pin its blocks"),
    # GC and wear levelling share the read-time liveness check, which alone
    # masks the wear-levelling stream's program-time check: drop both, so only
    # the GC stream keeps its own.
    "wear-level-no-liveness-checks": ("ftl_meta.c",
        "\t\t\tif (cur != ppa)\n\t\t\t\tcontinue;\t/* overwritten or trimmed since */",
        "",
        "a wear-levelling copy resurrects overwritten or trimmed data",
        ("ftl_io.c", "\t\tif (sid != FTL_ST_USER) {", "\t\tif (sid == FTL_ST_GC) {")),
    "wear-level-to-least-worn": ("ftl_io.c",
        "\t\tret = ftl_blk_alloc_worn(ftl, FTL_BS_OPEN, FTL_BK_DATA, true, &s->blk);",
        "\t\tret = ftl_blk_alloc(ftl, FTL_BS_OPEN, FTL_BK_DATA, true, &s->blk);",
        "cold data lands on the least-worn block and is moved again and again"),
    "wear-range-counts-open-blocks": ("ftl_meta.c",
        "\t\tif (bi->state == FTL_BS_CLOSED && bi->kind != FTL_BK_NONE &&",
        "\t\tif (bi->kind != FTL_BK_NONE &&",
        "the reported (and acted-on) cold end includes blocks wear levelling may not move"),
    "wear-level-no-seal": ("ftl_meta.c",
        "\tif (seal_idle_streams(ftl, spread, max_ec))",
        "\tif (0 && seal_idle_streams(ftl, spread, max_ec))",
        "an idle GC/WL stream keeps its open block out of wear levelling forever"),
    "ec-replay-no-page0": ("ftl_delta.c",
        "\t\t\t\t\tif (page0_blk != last0)\n\t\t\t\t\t\tftl->bi[page0_blk].ec++;",
        "\t\t\t\t\tif (page0_blk != last0)\n\t\t\t\t\t\t;",
        "data blocks erased since the last commit lose that erase in a cut"),
    "ec-replay-page0-every-entry": ("ftl_delta.c",
        "\t\t\t\t\tif (page0_blk != last0)\n",
        "\t\t\t\t\tif (1)\n",
        "every slot of a page-0 program counts as an erase (overcount)"),
    "ec-replay-no-logblk": ("ftl_delta.c",
        "\tif (blk != tail0 && blk != next0)\n\t\tftl->bi[blk].ec++;",
        "\tif (0)\n\t\tftl->bi[blk].ec++;",
        "log blocks allocated since the last commit lose that erase in a cut"),
    "inline-no-evacuate": ("ftl_meta.c",
        "\tret = ftl_evacuate_log_data(ftl);\n\tif (ret)\n\t\tgoto fail;\n",
        "",
        "a commit frees log blocks that still hold live inline data"),
    "inline-evac-skips-unstaged": ("ftl_io.c",
        "\t\tif (stream_find(s, e->lba) >= 0)\n\t\t\tcontinue;\n\t\tif (s->nslots == g->spp) {",
        "\t\tcontinue;\n\t\tif (s->nslots == g->spp) {",
        "after a crash the recovery commit frees log blocks holding replayed inline data"),
    "inline-coalesce-keeps-logged": ("ftl_io.c",
        "\t\t\ts->slot[i].logged = false;\t/* the inline copy is old now */\n",
        "",
        "a rewrite of a sector durable only inline is never made durable"),
    "inline-count-not-in-header": ("ftl_delta.c",
        "l->nent | l->ninline << FTL_LOG_INLINE_SHIFT",
        "l->nent",
        "replay cannot tell inline data slots from the entry area"),
    "inline-wrong-slot": ("ftl_io.c",
        "\t\tret = ftl_map_update(ftl, s->slot[i].lba, base | j, FTL_D_PUT, true);",
        "\t\tret = ftl_map_update(ftl, s->slot[i].lba, base | (g->spp - 1), FTL_D_PUT, true);",
        "inline sectors are mapped to the wrong slot"),
    "inline-room-ignores-data": ("ftl_io.c",
        "\troom = ((g->spp - k) * g->sec_size - FTL_HDR_SIZE) / FTL_LOG_ENT_SIZE;",
        "\troom = (g->page_size - FTL_HDR_SIZE) / FTL_LOG_ENT_SIZE;",
        "log entries overrun the inline data in the same page"),
    "commit-anchor-erase-late": ("ftl_meta.c",
        "\tprepare_anchor(ftl);\n\tret = write_ec_pages(ftl, seq);",
        "\tif (0)\n\t\tprepare_anchor(ftl);\n\tret = write_ec_pages(ftl, seq);",
        "the anchor erase of a commit misses that commit's EC table"),
    "batch-no-room": ("ftl_io.c",
        "s->next_page + npages <= ftl->geo.ppb - 1)\n\t\treturn 0;\n\treturn ftl_ensure_free(ftl);",
        "s->next_page < ftl->geo.ppb - 1 && npages)\n\t\treturn 0;\n\treturn ftl_ensure_free(ftl);",
        "a batch of pages that crosses the end of its block fails with ENOSPC",
        # since 26 Dec 2026 a second look, right before the block is opened, makes up for the first one: both have to go
        ("ftl_io.c", "\t\tif (!sid_is_user_stream(sid) || ftl->nfree > ftl->reserve ||", "\t\tif (1 ||")),
    "gc-shares-page-buffer": ("ftl_meta.c",
        "\tftl->gc_pg = ftl_dma_alloc(geo->page_size);",
        "\tftl->gc_pg = ftl->pg_b;",
        "GC goes on copying from a page that the commit inside it has overwritten",
        ("ftl_meta.c", "\tftl_dma_free(ftl->gc_pg);\n", "")),
    "flush-stale-slot-count": ("ftl_io.c",
        "\t\tfull_slots = (s->nslots / g->spp) * g->spp;\n\t\tret = stream_program_chunk",
        "\t\tret = stream_program_chunk",
        "a flush programs staged slots that a commit inside its GC has written and emptied"),
    # each half of the pre-evacuation fix alone: the entry, then the sector copy
    "pre-evac-stale-entry": ("ftl_io.c",
        "\t\t\tif (ftl->stats.commits != commits)\n\t\t\t\tbreak;\t/* it moved everything; @e is gone */\n"
        "\t\t}\n\t\tif (!ic_read(ftl, e->ppa, ftl->comp_tmp))\n\t\t\tcontinue;\n",
        "\t\t}\n",
        "pre-evacuation goes on with a memdelta entry from before a commit",
        ("ftl_io.c", "\t\tif (s->nslots + 1 >= s->cap_pages * g->spp) {\n\t\t\tu64 commits = ftl->stats.commits;\n",
         "\t\tif (!ic_read(ftl, e->ppa, ftl->comp_tmp))\n\t\t\tcontinue;\n"
         "\t\tif (s->nslots + 1 >= s->cap_pages * g->spp) {\n")),
    "pre-evac-sector-before-gc": ("ftl_io.c",
        "\t\t}\n\t\tif (!ic_read(ftl, e->ppa, ftl->comp_tmp))\n\t\t\tcontinue;\n",
        "\t\t}\n",
        "GC decompresses into the buffer that holds the sector to move",
        ("ftl_io.c", "\t\tif (s->nslots + 1 >= s->cap_pages * g->spp) {\n\t\t\tu64 commits = ftl->stats.commits;\n",
         "\t\tif (!ic_read(ftl, e->ppa, ftl->comp_tmp))\n\t\t\tcontinue;\n"
         "\t\tif (s->nslots + 1 >= s->cap_pages * g->spp) {\n\t\t\tu64 commits = ftl->stats.commits;\n")),
    "batch-read-log": ("ftl_io.c",
        "\t       ftl->bi[ftl_ppa_blk(ftl, ppa)].state != FTL_BS_LOG &&\n\t       !user_streams_have(ftl, lba);",
        "\t       !user_streams_have(ftl, lba);",
        "a long read takes a log page for a packed data page: I/O error for good data"),
    # a log page that fails inside a batch: one mutation for each place that has to know
    "log-fail-in-batch": ("ftl_io.c",
        "\t\tret = ftl_log_make_room(ftl, count);\n\t\tif (ret)\n\t\t\treturn ret;\n"
        "\t\tif (sid == FTL_ST_USER && ftl->stats.commits != commits)\n\t\t\treturn 0;",
        "\t\tif (commits > ftl->stats.commits)\n\t\t\treturn 0;",
        "the commit that replaces a failed log page programs the user's batch a second time"),
    "log-fail-in-gc-batch": ("ftl_io.c",
        "\tret = ftl_log_make_room(ftl, count);",
        "\tret = sid == FTL_ST_USER ? ftl_log_make_room(ftl, count) : 0;",
        "GC maps its old copy over a newer sector that the commit has just written"),
    "log-fail-in-compressed-batch": ("ftl_io.c",
        "\t\tret = ftl_log_make_room(ftl, chunk_slots);\n\t\tif (ret)\n\t\t\treturn ret;\n",
        "",
        "the same for compressed blocks"),
    "log-fail-stale-old": ("ftl_delta.c",
        "\t\tif (ftl->stats.commits != commits) {\n\t\t\t/* ... and moved",
        "\t\tif (commits > ftl->stats.commits) {\n\t\t\t/* ... and moved",
        "a trim takes the live sector off a block that the commit has moved it away from"),
    "log-fail-trim-extent": ("ftl_io.c",
        "\t\t\tif (user_streams_have(ftl, lba) ||\n\t\t\t    ftl->stats.commits != commits)",
        "\t\t\tif (user_streams_have(ftl, lba) || commits > ftl->stats.commits)",
        "a trim goes on along a tree extent from before the commit"),
    "gather-ram": ("ftl_io.c",
        "lba >= ftl->user_sectors ||\n\t    user_streams_have(ftl, lba))",
        "lba >= ftl->user_sectors)",
        "reads collected from many requests miss data that is still in RAM"),
    "gather-log": ("ftl_io.c",
        "\treturn *ppa == FTL_PPA_NONE ||\n\t       ftl->bi[ftl_ppa_blk(ftl, *ppa)].state != FTL_BS_LOG;",
        "\treturn true;",
        "reads collected from many requests take a log page for a data page"),
    "batch-flips-all": ("ftl_meta.c",
        "\tint ret = 0;\n\n\tfor (i = 0; i < npages; i++)\n\t\tif (ftl->bi[pages[i] / g->ppb].flags & FTL_BF_SCRUB)\n\t\t\treturn 0;",
        "\tint ret = 0;\n\n\tfor (i = 0; i < npages; i++) {\n\t\tftl->bi[pages[i] / g->ppb].flags |= FTL_BF_SCRUB;\n\t\tftl->stats.scrub_marks++;\n\t}\n\treturn 0;",
        "one corrected page has every block of its batch rewritten"),
    "bad-lazy-alloc": ("ftl_meta.c",
        "\t\tif (ftl->bi[best].state != FTL_BS_ERASED && blk_isbad(ftl, best)) {",
        "\t\tif (0) {",
        "a block the driver calls bad is erased all the same"),
    "bad-lazy-pre": ("ftl_meta.c",
        "\tif (blk_isbad(ftl, best))\n\t\treturn 0;",
        "\tif (0)\n\t\treturn 0;",
        "the same when blocks are erased ahead"),
    "bad-lazy-table": ("ftl_meta.c",
        "\t\t\t\tif (ftl->bi[first + j].state == FTL_BS_FREE &&\n\t\t\t\t    blk_isbad(ftl, first + j))",
        "\t\t\t\tif (0)",
        "with the erase-count table unreadable nobody knows the bad blocks"),
    "late-gc-raw": ("ftl_io.c",
        "\t\tif (!sid_is_user_stream(sid) || ftl->nfree > ftl->reserve ||",
        "\t\tif (1 ||",
        "a write fails for lack of space when a commit in it took the free blocks"),
    "late-gc-comp": ("ftl_io.c",
        "\t\tif (!reserve && open && ftl->nfree <= ftl->reserve &&",
        "\t\tif (0 &&",
        "the same for data that is compressed"),
}

# mutations that need a longer test than TESTS has
SLOW = {"late-gc-raw": ["big_tree"], "late-gc-comp": ["big_tree"]}


def run(cmd, cwd, timeout):
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       timeout=timeout, text=True)
    return p.returncode, p.stdout


def main():
    names = sys.argv[1:] or list(MUTATIONS)
    results = []
    base = tempfile.mkdtemp(prefix="cowftl-mut-", dir=os.environ.get("TMPDIR"))
    try:
        for name in names:
            f, old, new, what, *more = MUTATIONS[name]
            d = os.path.join(base, name)
            shutil.copytree(ROOT, d, ignore=shutil.ignore_patterns(
                ".git", "build", "*.o", "*.ko", "*.mod*", ".*.cmd"))
            stale = False
            for f1, old1, new1 in [(f, old, new)] + more:
                path = os.path.join(d, f1)
                src = open(path).read()
                stale |= src.count(old1) != 1
                open(path, "w").write(src.replace(old1, new1))
            if stale:
                results.append((name, "STALE", "mutation anchor not found once"))
                continue
            rc, out = run(["cc", "-std=gnu11", "-O2", "-g", "-I.", "-o", "t"] + SRCS, d, 300)
            if rc:
                results.append((name, "NOBUILD", out[-300:]))
                continue
            t0 = time.time()
            try:
                rc, out = run(["./t"] + SLOW.get(name, TESTS), d, 900)
            except subprocess.TimeoutExpired:
                rc, out = 124, "timeout"
            failed = [l.split()[3] for l in out.splitlines() if l.startswith("[ FAIL ]")]
            status = "CAUGHT" if rc != 0 else "MISSED"
            results.append((name, status, ",".join(failed) or out[-200:].replace("\n", " ")))
            print(f"{name:32} {status:7} {time.time() - t0:6.1f}s  {what}", flush=True)
            if failed:
                print(f"{'':32} failed: {', '.join(failed)}", flush=True)
    finally:
        shutil.rmtree(base, ignore_errors=True)
    missed = [r for r in results if r[1] != "CAUGHT"]
    print(f"\n{len(results) - len(missed)}/{len(results)} mutations caught")
    for r in missed:
        print("NOT CAUGHT:", r)
    return 1 if missed else 0


if __name__ == "__main__":
    sys.exit(main())
