// SPDX-License-Identifier: GPL-2.0
/*
 * tests/ftl_test.c - userspace test harness for cowftl (runs the same C as
 * the kernel module on top of ftl_sim).
 *
 * Every test checks the data model (each sector carries its lba and a
 * version, so misplaced or stale data is caught), the B-tree invariants, the
 * exact valid-count accounting, zero NAND-rule violations in the simulator
 * and zero WARNs (including the DMA buffer checks).
 *
 * Crash tests track, per lba, the version durable at the last successful
 * flush plus every version written after it: after power loss and remount
 * each sector must hold one of those, never garbage, never an older one.
 */
#include <stdarg.h>
#include <time.h>
#include "../ftl_core.h"
#include "../ftl_sim.h"

void ftl_user_seed(u32 seed);

static unsigned long n_checks, n_fail;
static const char *cur_test;

#define CHECK(c, ...) do {						\
	n_checks++;							\
	if (!(c)) {							\
		n_fail++;						\
		fprintf(stderr, "FAIL [%s] %s:%d: %s: ", cur_test,	\
			__FILE__, __LINE__, #c);			\
		fprintf(stderr, __VA_ARGS__);				\
		fprintf(stderr, "\n");					\
		return -1;						\
	}								\
} while (0)

/* ---- deterministic test RNG (independent of the FTL's) ------------------- */
static u64 trng = 88172645463325252ULL;

static u32 rnd(void)
{
	trng ^= trng << 13;
	trng ^= trng >> 7;
	trng ^= trng << 17;
	return (u32)(trng >> 16);
}

static u32 rnd_below(u32 n)
{
	return n ? rnd() % n : 0;
}

/* ---- optional op trace (FTL_TRACE=file): compare runs across architectures --- */
static FILE *trace;

static int tr_read(void *ctx, u32 page, u32 off, void *buf, u32 len)
{
	int ret = ftl_sim_ops.read(ctx, page, off, buf, len);

	fprintf(trace, "R %u %u %u %d %08x\n", page, off, len, ret, crc32_le(0, buf, len));
	return ret;
}

static int tr_prog(void *ctx, u32 page, const void *buf)
{
	struct ftl_sim *sim = ctx;
	int ret = ftl_sim_ops.prog(ctx, page, buf);

	fprintf(trace, "P %u %d %08x\n", page, ret, crc32_le(0, buf, sim->page_size));
	return ret;
}

static int tr_erase(void *ctx, u32 blk)
{
	int ret = ftl_sim_ops.erase(ctx, blk);

	fprintf(trace, "E %u %d\n", blk, ret);
	return ret;
}

static int tr_isbad(void *ctx, u32 blk)
{
	return ftl_sim_ops.isbad(ctx, blk);
}

static int tr_markbad(void *ctx, u32 blk)
{
	fprintf(trace, "B %u\n", blk);
	return ftl_sim_ops.markbad(ctx, blk);
}

static const struct ftl_nand_ops trace_ops = {
	.read = tr_read, .prog = tr_prog, .erase = tr_erase,
	.isbad = tr_isbad, .markbad = tr_markbad,
};

static const struct ftl_nand_ops *sim_ops(void)
{
	return trace ? &trace_ops : &ftl_sim_ops;
}

/* ---- environment ----------------------------------------------------------- */
struct env {
	struct ftl_sim *sim;
	struct ftl *ftl;
	struct ftl_geo geo;
	struct ftl_params par;
	u32 nsec;
	u32 *ver;		/* model: current version (0 = zeroes) */
	u32 *stable;		/* crash model: durable version */
	u32 **pend;		/* versions written since the last flush */
	u32 *npend, *cpend;
	u32 next_ver;
	u32 hot;		/* workload writes/trims only lbas below this (0 = all) */
	u32 comp_end;		/* lbas below this get contents that compress */
	u32 comp_keep;		/* bytes of each that don't (0: 64) */
	u8 *wbuf, *rbuf;
};

static void fill(const struct env *e, u32 lba, u32 ver, u8 *b)
{
	u32 i, x = lba * 2654435761U ^ ver * 40503U, keep = e->comp_keep ?: 64;

	if (!ver) {
		memset(b, 0, e->geo.sec_size);
		return;
	}
	put_unaligned_le32(lba, b);
	put_unaligned_le32(ver, b + 4);
	for (i = 8; i < e->geo.sec_size; i += 4) {
		if (lba >= e->comp_end || i < keep)
			x = x * 1103515245U + 12345U;
		put_unaligned_le32(x, b + i);
	}
}

/* version found in b for lba, or -1 if it is not a valid pattern */
static long decode(const struct env *e, u32 lba, const u8 *b)
{
	u32 ver, i;
	u8 tmp[16384];

	for (i = 0; i < e->geo.sec_size && !b[i]; i++)
		;
	if (i == e->geo.sec_size)
		return 0;
	if (get_unaligned_le32(b) != lba)
		return -1;
	ver = get_unaligned_le32(b + 4);
	fill(e, lba, ver, tmp);
	return memcmp(tmp, b, e->geo.sec_size) ? -1 : (long)ver;
}

static int env_init(struct env *e, u32 page, u32 ppb, u32 nblk, u32 sec,
		    const struct ftl_params *par, u32 seed)
{
	memset(e, 0, sizeof(*e));
	if (ftl_geo_init(&e->geo, page, ppb, nblk, sec))
		return -1;
	if (par)
		e->par = *par;
	e->sim = ftl_sim_create(page, ppb, nblk, seed);
	e->wbuf = malloc(sec);
	e->rbuf = malloc(sec);
	e->next_ver = 1;
	/* every test is reproducible on its own, whatever ran before it */
	ftl_user_seed(seed * 7 + 1);
	trng = 0x9e3779b97f4a7c15ULL ^ ((u64)seed << 32 | seed);
	return e->sim && e->wbuf && e->rbuf ? 0 : -1;
}

static void model_alloc(struct env *e)
{
	e->ver = calloc(e->nsec, sizeof(u32));
	e->stable = calloc(e->nsec, sizeof(u32));
	e->pend = calloc(e->nsec, sizeof(u32 *));
	e->npend = calloc(e->nsec, sizeof(u32));
	e->cpend = calloc(e->nsec, sizeof(u32));
}

static void model_free(struct env *e)
{
	u32 i;

	if (e->pend)
		for (i = 0; i < e->nsec; i++)
			free(e->pend[i]);
	free(e->ver);
	free(e->stable);
	free(e->pend);
	free(e->npend);
	free(e->cpend);
	e->ver = e->stable = e->npend = e->cpend = NULL;
	e->pend = NULL;
}

static void env_free(struct env *e)
{
	if (e->ftl)
		ftl_destroy(e->ftl);
	ftl_sim_destroy(e->sim);
	model_free(e);
	free(e->wbuf);
	free(e->rbuf);
	memset(e, 0, sizeof(*e));
}

static int do_format(struct env *e)
{
	int ret;

	if (e->ftl)
		ftl_destroy(e->ftl);
	e->ftl = ftl_create(&e->geo, sim_ops(), e->sim, &e->par);
	if (!e->ftl)
		return -ENOMEM;
	mutex_lock(&e->ftl->lock);
	ret = ftl_format(e->ftl);
	mutex_unlock(&e->ftl->lock);
	if (!ret && !e->ver) {
		e->nsec = e->ftl->user_sectors;
		model_alloc(e);
	}
	return ret;
}

/* power loss: drop the instance without writing anything */
static void do_crash(struct env *e)
{
	ftl_destroy(e->ftl);
	e->ftl = NULL;
}

static int do_mount(struct env *e)
{
	int ret;

	if (e->ftl)
		ftl_destroy(e->ftl);
	e->ftl = ftl_create(&e->geo, sim_ops(), e->sim, &e->par);
	if (!e->ftl)
		return -ENOMEM;
	mutex_lock(&e->ftl->lock);
	ret = ftl_mount(e->ftl);
	mutex_unlock(&e->ftl->lock);
	return ret;
}

static int do_unmount(struct env *e)
{
	int ret;

	mutex_lock(&e->ftl->lock);
	ret = ftl_unmount(e->ftl);
	mutex_unlock(&e->ftl->lock);
	ftl_destroy(e->ftl);
	e->ftl = NULL;
	return ret;
}

static void pend_add(struct env *e, u32 lba, u32 ver)
{
	if (e->npend[lba] == e->cpend[lba]) {
		e->cpend[lba] = e->cpend[lba] ? 2 * e->cpend[lba] : 4;
		e->pend[lba] = realloc(e->pend[lba], e->cpend[lba] * sizeof(u32));
	}
	e->pend[lba][e->npend[lba]++] = ver;
}

static int op_write(struct env *e, u32 lba)
{
	u32 ver = e->next_ver++;
	int ret;

	fill(e, lba, ver, e->wbuf);
	mutex_lock(&e->ftl->lock);
	ret = ftl_write_sector(e->ftl, lba, e->wbuf);
	mutex_unlock(&e->ftl->lock);
	if (lba >= e->nsec)
		return ret;
	pend_add(e, lba, ver);	/* even a failed write may have landed */
	if (!ret)
		e->ver[lba] = ver;
	return ret;
}

static int op_trim(struct env *e, u32 lba, u32 n)
{
	u32 i;
	int ret;

	mutex_lock(&e->ftl->lock);
	ret = ftl_trim(e->ftl, lba, n);
	mutex_unlock(&e->ftl->lock);
	for (i = lba; i < lba + n; i++) {
		pend_add(e, i, 0);
		if (!ret)
			e->ver[i] = 0;
	}
	return ret;
}

static int op_flush(struct env *e)
{
	u32 i;
	int ret;

	mutex_lock(&e->ftl->lock);
	ret = ftl_flush(e->ftl);
	mutex_unlock(&e->ftl->lock);
	if (ret)
		return ret;
	for (i = 0; i < e->nsec; i++) {
		if (e->npend[i]) {
			e->stable[i] = e->ver[i];
			e->npend[i] = 0;
		}
	}
	return 0;
}

static int op_read(struct env *e, u32 lba, long *ver)
{
	int ret;

	mutex_lock(&e->ftl->lock);
	ret = ftl_read_sector(e->ftl, lba, e->rbuf);
	mutex_unlock(&e->ftl->lock);
	if (ret)
		return ret;
	*ver = decode(e, lba, e->rbuf);
	return 0;
}

/* every sector must read back as the model says */
static int verify_all(struct env *e)
{
	u32 lba;
	long v;

	for (lba = 0; lba < e->nsec; lba++) {
		CHECK(op_read(e, lba, &v) == 0, "read lba %u", lba);
		CHECK(v == e->ver[lba], "lba %u: read version %ld, expected %u",
		      lba, v, e->ver[lba]);
	}
	return 0;
}

/* after a crash: each sector holds its stable or a pending version */
static int verify_crash(struct env *e)
{
	u32 lba, i;
	long v;

	for (lba = 0; lba < e->nsec; lba++) {
		bool ok;

		CHECK(op_read(e, lba, &v) == 0, "read lba %u", lba);
		ok = v == e->stable[lba];
		for (i = 0; !ok && i < e->npend[lba]; i++)
			ok = v == e->pend[lba][i];
		CHECK(ok, "lba %u: version %ld after crash, stable %u, %u pending",
		      lba, v, e->stable[lba], e->npend[lba]);
		e->ver[lba] = v;
		e->stable[lba] = v;
		e->npend[lba] = 0;
	}
	return 0;
}

static int check_structure(struct env *e)
{
	u32 keys = 0, lba, mapped = 0;
	int ret;

	mutex_lock(&e->ftl->lock);
	ret = ftl_btree_check(e->ftl, &keys);
	mutex_unlock(&e->ftl->lock);
	CHECK(ret == 0, "btree_check %d", ret);
	mutex_lock(&e->ftl->lock);
	ret = ftl_check_counts(e->ftl);
	mutex_unlock(&e->ftl->lock);
	CHECK(ret == 0, "valid-count accounting off in %d blocks", ret);
	CHECK(e->sim->violations == 0, "%llu NAND rule violations",
	      (unsigned long long)e->sim->violations);
	CHECK(ftl_user_warnings == 0, "%lu WARNs", ftl_user_warnings);
	if (e->ver && !e->ftl->md.n && !ftl_stream_pending(e->ftl)) {
		for (lba = 0; lba < e->nsec; lba++)
			mapped += e->ver[lba] != 0;
		CHECK(keys == mapped, "tree has %u keys, model %u", keys, mapped);
	}
	return 0;
}

/* ---- tests ------------------------------------------------------------------ */

static int t_basic(void)
{
	struct env e;
	u32 sec;
	long v;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 1) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	CHECK(e.nsec > 100, "size %u", e.nsec);
	CHECK(op_read(&e, 5, &v) == 0 && v == 0, "unmapped reads zero");
	CHECK(op_write(&e, 5) == 0, "write");
	CHECK(op_read(&e, 5, &v) == 0 && v == e.ver[5], "read staged");
	CHECK(op_flush(&e) == 0, "flush");
	CHECK(op_read(&e, 5, &v) == 0 && v == e.ver[5], "read flushed");
	CHECK(op_write(&e, 5) == 0 && op_write(&e, 6) == 0, "overwrite");
	CHECK(op_trim(&e, 6, 1) == 0, "trim");
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(do_unmount(&e) == 0, "unmount");
	CHECK(do_mount(&e) == 0, "mount");
	CHECK(verify_all(&e) == 0, "verify after remount");
	CHECK(check_structure(&e) == 0, "structure");
	CHECK(e.ftl->user_sectors == e.nsec, "size survives");
	CHECK(op_write(&e, e.nsec) == -EINVAL, "out of range write refused");
	CHECK(ftl_peek_sec_size(&ftl_sim_ops, e.sim, 2048, 32, &sec) == 0 && sec == 512,
	      "sector size read back from the superblock");
	env_free(&e);
	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 1) == 0, "init");
	CHECK(ftl_peek_sec_size(&ftl_sim_ops, e.sim, 2048, 32, &sec) == -ENODATA,
	      "blank device has no volume");
	CHECK(do_mount(&e) == -ENODATA, "blank device does not mount");
	env_free(&e);
	return 0;
}

/* Overwriting one lba never costs more than one memdelta entry. */
static int t_coalesce(void)
{
	struct env e;
	u32 i;
	u64 progs;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 2) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < 1000; i++)
		CHECK(op_write(&e, 42) == 0, "write %u", i);
	progs = e.ftl->stats.prog_data;
	CHECK(progs == 0, "staged rewrites programmed %llu pages",
	      (unsigned long long)progs);
	CHECK(e.ftl->md.n == 0, "nothing mapped before program");
	CHECK(op_flush(&e) == 0, "flush");
	CHECK(e.ftl->md.n == 1, "one memdelta entry, got %u", e.ftl->md.n);
	for (i = 0; i < 50; i++) {
		CHECK(op_write(&e, 42) == 0 && op_flush(&e) == 0, "write+flush");
	}
	CHECK(e.ftl->md.n == 1, "still one entry, got %u", e.ftl->md.n);
	CHECK(op_trim(&e, 42, 1) == 0 && e.ftl->md.n == 1, "trim coalesces");
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	env_free(&e);
	return 0;
}

/* Small fan-out: deep trees, many splits, merges back down to empty. */
static int t_splits(void)
{
	struct ftl_params par = { .node_cap = 8, .memdelta_max = 512,
				  .user_sectors = 6000 };
	struct env e;
	u32 i, maxdepth = 0, lba;

	CHECK(env_init(&e, 2048, 32, 512, 512, &par, 3) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < e.nsec; i += 2) {	/* ascending: right-edge splits */
		CHECK(op_write(&e, i) == 0, "write %u", i);
		maxdepth = max(maxdepth, e.ftl->depth);
	}
	for (i = 0; i < 4000; i++) {		/* random: splits in the middle */
		CHECK(op_write(&e, rnd_below(e.nsec)) == 0, "write");
		maxdepth = max(maxdepth, e.ftl->depth);
	}
	CHECK(op_flush(&e) == 0, "flush");
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_commit(e.ftl) == 0, "commit");
	mutex_unlock(&e.ftl->lock);
	maxdepth = max(maxdepth, e.ftl->depth);
	CHECK(maxdepth >= 4, "depth reached only %u", maxdepth);
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure deep");
	fprintf(stderr, "  splits: depth %u, %llu node pages written\n",
		maxdepth, (unsigned long long)e.ftl->stats.prog_node);

	/* trim in a scattered order until empty: removals + sibling merges */
	for (i = 0; i < e.nsec; i++) {
		lba = (i * 7919U) % e.nsec;
		CHECK(op_trim(&e, lba, 1) == 0, "trim");
		if (i % 997 == 0) {
			mutex_lock(&e.ftl->lock);
			CHECK(ftl_commit(e.ftl) == 0, "commit");
			mutex_unlock(&e.ftl->lock);
			CHECK(check_structure(&e) == 0, "structure while shrinking");
		}
	}
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_commit(e.ftl) == 0, "commit");
	mutex_unlock(&e.ftl->lock);
	CHECK(e.ftl->depth == 0 && e.ftl->root == FTL_PPA_NONE,
	      "empty tree, depth %u", e.ftl->depth);
	CHECK(check_structure(&e) == 0, "structure empty");
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	CHECK(verify_all(&e) == 0, "verify empty");
	env_free(&e);
	return 0;
}

static int count_leaves_fn(struct ftl *ftl, void *arg, u32 level, u32 node,
			   u32 key, u32 val)
{
	if (level == 0 && key == FTL_LBA_NONE)
		(*(u32 *)arg)++;
	return 0;
}

static u32 nr_leaves(struct env *e)
{
	u32 n = 0;

	mutex_lock(&e->ftl->lock);
	if (ftl_btree_walk(e->ftl, count_leaves_fn, &n))
		n = ~0U;
	mutex_unlock(&e->ftl->lock);
	return n;
}

static int commit_now(struct env *e)
{
	int ret;

	mutex_lock(&e->ftl->lock);
	ret = ftl_commit(e->ftl);
	mutex_unlock(&e->ftl->lock);
	return ret;
}

/*
 * Extents: sequential data costs a leaf entry per run, not per sector.
 * 20000 sequentially written 4 KiB sectors are ~40 runs (one per data
 * block); as points they need over a dozen leaves. Then single-sector
 * overwrites and trims in the middle of runs split them, and everything
 * is still read back right, before and after a remount.
 */
static int t_extents(void)
{
	struct ftl_params par = { .memdelta_max = 4096 };
	struct env e;
	u32 i, lba, leaves, keys;

	CHECK(env_init(&e, 16384, 128, 160, 4096, &par, 41) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	CHECK(e.nsec > 20000, "size %u", e.nsec);
	for (i = 0; i < 20000; i++)
		CHECK(op_write(&e, i) == 0, "seq write %u", i);
	CHECK(op_flush(&e) == 0 && commit_now(&e) == 0, "commit");
	leaves = nr_leaves(&e);
	fprintf(stderr, "  extents: 20000 sequential sectors -> %u leaves, depth %u\n",
		leaves, e.ftl->depth);
	CHECK(leaves == 1 && e.ftl->depth == 1, "sequential data took %u leaves", leaves);
	CHECK(ftl_btree_check(e.ftl, &keys) == 0 && keys == 20000,
	      "check counts %u mapped sectors", keys);

	/* split runs: lone overwrites, short trims, run edges */
	for (i = 0; i < 300; i++) {
		lba = rnd_below(20000);
		if (i % 3)
			CHECK(op_write(&e, lba) == 0, "overwrite");
		else
			CHECK(op_trim(&e, lba, 1 + rnd_below(5)) == 0, "trim");
	}
	CHECK(op_write(&e, 0) == 0 && op_write(&e, 19999) == 0, "edges");
	CHECK(op_trim(&e, 20000, 50) == 0, "trim past the data");
	CHECK(op_flush(&e) == 0 && commit_now(&e) == 0, "commit");
	CHECK(verify_all(&e) == 0, "verify after splits");
	CHECK(check_structure(&e) == 0, "structure after splits");

	/* rewrite the tail sequentially: runs merge again */
	for (i = 10000; i < 20000; i++)
		CHECK(op_write(&e, i) == 0, "rewrite");
	CHECK(op_flush(&e) == 0 && commit_now(&e) == 0, "commit");
	CHECK(verify_all(&e) == 0, "verify after rewrite");
	CHECK(check_structure(&e) == 0, "structure after rewrite");
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	CHECK(verify_all(&e) == 0, "verify after remount");
	CHECK(check_structure(&e) == 0, "structure after remount");
	CHECK(nr_leaves(&e) == 1, "still one leaf, got %u", nr_leaves(&e));
	env_free(&e);
	return 0;
}

/* Random workload with remounts, model checked. */
static int t_random(u32 page, u32 ppb, u32 nblk, u32 sec,
		    const struct ftl_params *par, u32 nops, u32 seed)
{
	struct env e;
	u32 i, lba, n;
	long v;

	CHECK(env_init(&e, page, ppb, nblk, sec, par, seed) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < nops; i++) {
		u32 r = rnd_below(100);

		lba = rnd_below(e.nsec);
		if (r < 60) {
			CHECK(op_write(&e, lba) == 0, "write op %u", i);
		} else if (r < 68) {
			n = 1 + rnd_below(8);
			n = min(n, e.nsec - lba);
			CHECK(op_trim(&e, lba, n) == 0, "trim op %u", i);
		} else if (r < 90) {
			CHECK(op_read(&e, lba, &v) == 0, "read op %u", i);
			CHECK(v == e.ver[lba], "op %u lba %u: %ld vs %u", i, lba, v,
			      e.ver[lba]);
		} else if (r < 98) {
			CHECK(op_flush(&e) == 0, "flush op %u", i);
		} else if (r < 99) {
			mutex_lock(&e.ftl->lock);
			CHECK(ftl_maintain(e.ftl, true) == 0, "maintain");
			mutex_unlock(&e.ftl->lock);
		} else {
			CHECK(do_unmount(&e) == 0, "unmount op %u", i);
			CHECK(do_mount(&e) == 0, "mount op %u", i);
			CHECK(check_structure(&e) == 0, "structure after remount");
		}
	}
	CHECK(verify_all(&e) == 0, "final verify");
	CHECK(check_structure(&e) == 0, "final structure");
	fprintf(stderr, "  random %ux%u: depth %u, %llu commits, %llu+%llu GC blocks, %llu moved, %llu erases, %llu NAND programs for %llu sector writes\n",
		page, sec, e.ftl->depth, (unsigned long long)e.ftl->stats.commits,
		(unsigned long long)e.ftl->stats.gc_data_blocks,
		(unsigned long long)e.ftl->stats.gc_node_blocks,
		(unsigned long long)e.ftl->stats.gc_moved,
		(unsigned long long)e.sim->nerase, (unsigned long long)e.sim->nprog,
		(unsigned long long)e.ftl->stats.user_writes);
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "final remount");
	CHECK(verify_all(&e) == 0, "verify after final remount");
	CHECK(check_structure(&e) == 0, "structure after final remount");
	env_free(&e);
	return 0;
}

/* Fill to capacity, then overwrite it several times over: GC must keep up. */
static int t_gc_fill(void)
{
	struct ftl_params par = { .memdelta_max = 256 };
	struct env e;
	u32 i, pass;
	u64 user_pages, nand_pages;

	CHECK(env_init(&e, 2048, 32, 128, 2048, &par, 4) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < e.nsec; i++)
		CHECK(op_write(&e, i) == 0, "fill %u", i);
	CHECK(op_flush(&e) == 0, "flush");
	for (pass = 0; pass < 5; pass++) {
		for (i = 0; i < e.nsec; i++)
			CHECK(op_write(&e, rnd_below(e.nsec)) == 0, "pass %u write %u",
			      pass, i);
		CHECK(op_flush(&e) == 0, "flush");
		CHECK(check_structure(&e) == 0, "structure pass %u", pass);
	}
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(e.ftl->stats.gc_data_blocks > 50, "GC ran %llu times",
	      (unsigned long long)e.ftl->stats.gc_data_blocks);
	user_pages = e.ftl->stats.user_writes;
	nand_pages = e.sim->nprog;
	fprintf(stderr, "  gc_fill: %u sectors, %llu GC data + %llu node blocks, WA %.2f, ec spread %u..%u\n",
		e.nsec, (unsigned long long)e.ftl->stats.gc_data_blocks,
		(unsigned long long)e.ftl->stats.gc_node_blocks,
		(double)nand_pages / (double)user_pages, 0U, 0U);
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	CHECK(verify_all(&e) == 0, "verify after remount");
	env_free(&e);
	return 0;
}

/*
 * One crash scenario: format, run the workload with a power cut armed after
 * `cut` program/erase operations, remount (repeating if the mount itself is
 * cut), verify, then prove the volume keeps working.
 */
struct crash_cfg {
	u32 page, ppb, nblk, sec;
	struct ftl_params par;
	u32 nops;
	u32 seed;
	u32 hot;		/* > 0: write every lba once first (cold data),
				 * then the workload only touches lbas < hot */
};

static int workload_step(struct env *e, u32 i)
{
	u32 r = rnd_below(100), lba = rnd_below(e->hot ? e->hot : e->nsec), n;
	long v;
	int ret;

	if (r < 62)
		return op_write(e, lba);
	if (r < 72) {
		n = min(1 + rnd_below(6), e->nsec - lba);
		return op_trim(e, lba, n);
	}
	if (r < 84) {
		ret = op_read(e, lba, &v);
		if (!ret && v != e->ver[lba]) {
			fprintf(stderr, "live read mismatch lba %u: %ld vs %u (op %u)\n",
				lba, v, e->ver[lba], i);
			return -EBADMSG;
		}
		return ret;
	}
	if (r < 97)
		return op_flush(e);
	mutex_lock(&e->ftl->lock);
	ret = ftl_maintain(e->ftl, false);
	mutex_unlock(&e->ftl->lock);
	return ret;
}

static int crash_once(const struct crash_cfg *c, s64 cut, s64 mount_cut,
		      u64 *ops_used)
{
	struct env e;
	u32 i, tries;
	int ret = 0;

	CHECK(env_init(&e, c->page, c->ppb, c->nblk, c->sec, &c->par, c->seed) == 0,
	      "init");
	CHECK(do_format(&e) == 0, "format");
	if (c->hot) {
		for (i = 0; i < e.nsec; i++)
			CHECK(op_write(&e, i) == 0, "cold fill");
		CHECK(op_flush(&e) == 0, "cold fill flush");
		e.hot = c->hot;
	}
	ftl_sim_cut_after(e.sim, cut);
	for (i = 0; i < c->nops; i++) {
		ret = workload_step(&e, i);
		if (ret == -EBADMSG)
			CHECK(0, "data mismatch before the cut");
		CHECK(!ret || e.sim->dead, "op %u failed with the power on: %d", i, ret);
		if (ret)
			break;
	}
	if (ops_used)
		*ops_used = e.sim->ops;
	if (cut < 0)
		fprintf(stderr, "  workload: %llu program/erase ops = %llu commits, %llu superblocks (2 anchors x %u pages), %llu GC data + %llu GC node blocks, %llu log pages (%llu inline), %llu node pages, %llu erases\n",
			(unsigned long long)e.sim->ops,
			(unsigned long long)e.ftl->stats.commits,
			(unsigned long long)e.ftl->stats.prog_super, c->ppb,
			(unsigned long long)e.ftl->stats.gc_data_blocks,
			(unsigned long long)e.ftl->stats.gc_node_blocks,
			(unsigned long long)e.ftl->stats.prog_log,
			(unsigned long long)e.ftl->stats.log_inline,
			(unsigned long long)e.ftl->stats.prog_node,
			(unsigned long long)e.sim->nerase);
	do_crash(&e);
	ftl_sim_power_on(&e.sim[0]);
	/* optionally cut the recovery mount too, then mount for real */
	for (tries = 0; tries < 3; tries++) {
		if (mount_cut >= 0 && tries == 0)
			ftl_sim_cut_after(e.sim, mount_cut);
		ret = do_mount(&e);
		ftl_sim_power_on(e.sim);
		if (!ret)
			break;
		CHECK(mount_cut >= 0 && tries == 0, "mount failed (%d) after cut %lld",
		      ret, (long long)cut);
		do_crash(&e);
	}
	CHECK(ret == 0, "mount after cut %lld: %d", (long long)cut, ret);
	CHECK(verify_crash(&e) == 0, "crash model, cut %lld", (long long)cut);
	CHECK(check_structure(&e) == 0, "structure, cut %lld", (long long)cut);
	/* the volume must be fully usable afterwards */
	for (i = 0; i < 60; i++) {
		ret = workload_step(&e, i);
		CHECK(ret == 0, "post-crash op %u: %d", i, ret);
	}
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "clean remount");
	CHECK(verify_all(&e) == 0, "verify after clean remount");
	CHECK(check_structure(&e) == 0, "structure after clean remount");
	env_free(&e);
	return 0;
}

/* Cut at every operation index of a fixed workload (exhaustive). */
static int t_crash_sweep(const struct crash_cfg *c, u32 stride, int with_mount_cut)
{
	u64 total = 0;
	s64 cut;
	u32 runs = 0;

	CHECK(crash_once(c, -1, -1, &total) == 0, "baseline");
	for (cut = 0; cut < (s64)total; cut += stride) {
		s64 mc = with_mount_cut ? (s64)rnd_below(40) : -1;

		if (crash_once(c, cut, mc, NULL))
			return -1;
		runs++;
	}
	fprintf(stderr, "  crash sweep %ux%u: %u cut points over %llu ops%s\n",
		c->page, c->sec, runs, (unsigned long long)total,
		with_mount_cut ? " (+ cut during recovery)" : "");
	return 0;
}

/* Long life: many crashes on one volume, no reformat in between. */
static int t_crash_long(const struct crash_cfg *c, u32 crashes)
{
	struct env e;
	u32 k, i, tries;
	int ret;

	CHECK(env_init(&e, c->page, c->ppb, c->nblk, c->sec, &c->par, c->seed) == 0,
	      "init");
	trng ^= 0xabcdef12345ULL;
	CHECK(do_format(&e) == 0, "format");
	for (k = 0; k < crashes; k++) {
		ftl_sim_cut_after(e.sim, 1 + rnd_below(c->nops));
		for (i = 0; i < c->nops; i++) {
			ret = workload_step(&e, i);
			if (ret == -EBADMSG)
				CHECK(0, "live mismatch, crash %u", k);
			CHECK(!ret || e.sim->dead, "crash %u, op %u failed with the power on: %d", k, i, ret);
			if (ret)
				break;
		}
		do_crash(&e);
		ftl_sim_power_on(e.sim);
		for (tries = 0; tries < 4; tries++) {
			if (tries == 0 && (k & 3) == 1)	/* cut the recovery too */
				ftl_sim_cut_after(e.sim, rnd_below(30));
			ret = do_mount(&e);
			ftl_sim_power_on(e.sim);
			if (!ret)
				break;
			do_crash(&e);
		}
		CHECK(ret == 0, "mount after crash %u: %d", k, ret);
		CHECK(verify_crash(&e) == 0, "crash %u", k);
		CHECK(check_structure(&e) == 0, "structure crash %u", k);
	}
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "final remount");
	CHECK(verify_all(&e) == 0, "final verify");
	fprintf(stderr, "  crash long: %u crashes, %llu erases, %llu programs\n",
		crashes, (unsigned long long)e.sim->nerase,
		(unsigned long long)e.sim->nprog);
	env_free(&e);
	return 0;
}

/* A torn log page at the tail: flushed data survives, replay stops there. */
static int t_torn_tail(void)
{
	struct env e;
	u32 i;
	u64 before;
	long v;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 5) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < 40; i++)
		CHECK(op_write(&e, i) == 0, "write");
	CHECK(op_flush(&e) == 0, "flush");
	for (i = 0; i < 8; i++)		/* two staged data pages' worth */
		CHECK(op_write(&e, 100 + i) == 0, "write");
	/* program the data pages, then tear the log page that maps them */
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_stream_program(e.ftl, FTL_ST_USER) == 0, "program");
	mutex_unlock(&e.ftl->lock);
	before = e.sim->ops;
	ftl_sim_cut_after(e.sim, 0);	/* the very next op: the log page */
	CHECK(op_flush(&e) != 0, "flush must fail");
	CHECK(e.sim->ops == before + 1, "exactly the log page was cut");
	do_crash(&e);
	ftl_sim_power_on(e.sim);
	CHECK(do_mount(&e) == 0, "mount");
	for (i = 0; i < 40; i++) {
		CHECK(op_read(&e, i, &v) == 0 && v == e.ver[i], "flushed lba %u", i);
	}
	CHECK(verify_crash(&e) == 0, "crash model");
	CHECK(check_structure(&e) == 0, "structure");
	env_free(&e);
	return 0;
}

/* Program failures retire blocks; erase failures and factory bad blocks. */
static int t_bad_blocks(void)
{
	struct ftl_params par = { .memdelta_max = 256 };
	struct env e;
	u32 i, bad = 0;

	CHECK(env_init(&e, 2048, 32, 128, 2048, &par, 6) == 0, "init");
	ftl_sim_set_bad(e.sim, 0);	/* first anchor candidate */
	ftl_sim_set_bad(e.sim, 3);
	ftl_sim_set_bad(e.sim, 40);
	CHECK(do_format(&e) == 0, "format with bad blocks");
	CHECK(e.ftl->anchor[0] == 1 && e.ftl->anchor[1] == 2, "anchors %u %u",
	      e.ftl->anchor[0], e.ftl->anchor[1]);
	e.sim->fail_prog_every = 499;	/* 8 program failures, spread out */
	e.sim->fail_prog_budget = 8;
	e.sim->fail_erase_blk = 60;
	for (i = 0; i < 4 * e.nsec; i++) {
		int r = op_write(&e, rnd_below(e.nsec));

		CHECK(r == 0, "write %u: %d (free %u reserve %u, %llu prog fails)", i, r,
		      e.ftl->nfree, e.ftl->reserve,
		      (unsigned long long)e.ftl->stats.prog_fail);
		if (i % 50 == 0)
			CHECK(op_flush(&e) == 0, "flush");
	}
	e.sim->fail_prog_every = 0;
	CHECK(op_flush(&e) == 0, "flush");
	mutex_lock(&e.ftl->lock);
	for (i = 0; i < 8; i++)
		CHECK(ftl_maintain(e.ftl, false) == 0, "maintain");
	mutex_unlock(&e.ftl->lock);
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	for (i = 0; i < e.geo.nblocks; i++)
		bad += e.sim->bad[i];
	CHECK(bad >= 3 + 8, "only %u bad blocks", bad);
	CHECK(e.sim->bad[60], "the failed erase of block 60 was marked once another erase worked");
	CHECK(e.ftl->stats.prog_fail == 8, "prog failures %llu",
	      (unsigned long long)e.ftl->stats.prog_fail);
	fprintf(stderr, "  bad blocks: %u bad after %llu program failures\n", bad,
		(unsigned long long)e.ftl->stats.prog_fail);
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	CHECK(verify_all(&e) == 0, "verify after remount");
	CHECK(check_structure(&e) == 0, "structure after remount");
	env_free(&e);
	return 0;
}

/*
 * A controller that fails every erase (wedged until a reset) must not get good
 * blocks marked bad: the FTL goes read-only and marks nothing, and the next
 * mount on a working controller has every block back.
 */
static int t_wedged_erase(void)
{
	struct ftl_params par = { .memdelta_max = 256 };
	struct env e;
	u32 i, bad = 0;
	int r = 0;

	CHECK(env_init(&e, 2048, 32, 64, 2048, &par, 15) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < e.nsec / 2; i++)
		CHECK(op_write(&e, i) == 0, "fill");
	CHECK(op_flush(&e) == 0, "flush");
	e.sim->fail_erase_all = true;
	for (i = 0; i < 4 * e.nsec && !r; i++)
		r = op_write(&e, rnd_below(e.nsec));
	CHECK(r != 0 && e.ftl->ro, "read-only after a wedged erase (r %d after %u writes)",
	      r, i);
	CHECK(e.ftl->stats.erase_fail == 3, "%llu erase failures",
	      (unsigned long long)e.ftl->stats.erase_fail);
	for (i = 0; i < e.geo.nblocks; i++)
		bad += e.sim->bad[i];
	CHECK(bad == 0, "%u good blocks marked bad by a wedged controller", bad);
	e.sim->fail_erase_all = false;
	do_crash(&e);
	CHECK(do_mount(&e) == 0, "mount once the controller works again");
	CHECK(verify_crash(&e) == 0, "crash model");
	CHECK(check_structure(&e) == 0, "structure");
	for (i = 0; i < 2 * e.nsec; i++)
		CHECK(op_write(&e, rnd_below(e.nsec)) == 0, "write after recovery");
	CHECK(op_flush(&e) == 0, "flush");
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	for (i = 0, bad = 0; i < e.geo.nblocks; i++)
		bad += e.sim->bad[i];
	CHECK(bad == 0, "%u blocks bad after recovery", bad);
	env_free(&e);
	return 0;
}

/* Free-block markers, and format never runs over UBI. */
static int t_format_guards(void)
{
	struct ftl_params par = { .memdelta_max = 512, .mark_free = true };
	struct env e;
	u64 p0, e0, ops_commit;
	u32 b, marked = 0, blank = 0, nmark;
	u8 *pg;

	CHECK(env_init(&e, 2048, 32, 64, 512, &par, 16) == 0, "init");
	/* a UBI erase-counter header in one block: format must write nothing */
	pg = ftl_sim_page(e.sim, 37 * 32);
	memcpy(pg, "UBI#", 4);
	e.sim->pstate[37 * 32] = SIM_PROGRAMMED;
	e.sim->next_prog[37] = 1;
	p0 = e.sim->nprog;
	e0 = e.sim->nerase;
	CHECK(do_format(&e) == -EEXIST, "format over a UBI header refused");
	CHECK(e.sim->nprog == p0 && e.sim->nerase == e0, "nothing written (%llu programs, %llu erases)",
	      (unsigned long long)(e.sim->nprog - p0), (unsigned long long)(e.sim->nerase - e0));
	CHECK(ftl_sim_ops.erase(e.sim, 37) == 0, "erase the region first");
	e0 = e.sim->ops;
	CHECK(do_format(&e) == 0, "format once erased");
	/* every free block has the marker in page 0; nothing in the volume reads blank */
	for (b = 0; b < e.geo.nblocks; b++) {
		pg = ftl_sim_page(e.sim, b * 32);
		if (e.ftl->bi[b].state == FTL_BS_FREE) {
			CHECK(e.sim->pstate[b * 32] == SIM_PROGRAMMED &&
			      get_unaligned_le32(pg + FTL_H_MAGIC) == FTL_MAGIC_FREE &&
			      ftl_hdr_check(e.ftl, pg, FTL_MAGIC_FREE), "block %u marked", b);
			marked++;
		}
		if (e.sim->pstate[b * 32] == SIM_ERASED)
			blank++;
	}
	nmark = marked;
	CHECK(marked == e.ftl->nfree && marked == e.ftl->stats.prog_mark, "%u marked, %u free",
	      marked, e.ftl->nfree);
	/*
	 * Blank only by design: the anchor area (spares, the other anchor) and
	 * blocks the FTL holds erased for its next log block or open streams.
	 * The tail, which an old kernel's guard always samples, reads non-blank.
	 */
	for (b = 0; b < e.geo.nblocks; b++) {
		bool held = e.ftl->bi[b].state == FTL_BS_ANCHOR || b == e.ftl->log.cur_blk ||
			    b == e.ftl->log.next_blk || b == e.ftl->nst_blk ||
			    b == e.ftl->st[0].blk || b == e.ftl->st[1].blk;

		if (e.sim->pstate[b * 32] == SIM_ERASED)
			CHECK(held, "block %u (state %u) reads blank after format", b,
			      e.ftl->bi[b].state);
		if (b >= e.geo.nblocks - 16)
			CHECK(e.sim->pstate[b * 32] != SIM_ERASED, "tail block %u blank", b);
	}
	(void)blank;
	ops_commit = e.sim->ops - e0 - 2 * nmark;
	/* the allocator erases before use: a full workload over marked blocks */
	for (b = 0; b < 3 * e.nsec; b++) {
		CHECK(op_write(&e, rnd_below(e.nsec)) == 0, "write");
		if (b % 100 == 0)
			CHECK(op_flush(&e) == 0, "flush");
	}
	CHECK(op_flush(&e) == 0, "flush");
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	env_free(&e);

	/* a power cut in the middle of marking leaves a valid, empty volume */
	CHECK(env_init(&e, 2048, 32, 64, 512, &par, 16) == 0, "init");
	ftl_sim_cut_after(e.sim, (s64)ops_commit + 7);
	CHECK(do_format(&e) != 0, "format cut while marking");
	do_crash(&e);
	ftl_sim_power_on(e.sim);
	CHECK(do_mount(&e) == 0, "mount after a cut while marking");
	CHECK(check_structure(&e) == 0, "structure");
	for (b = 0; b < e.nsec; b++)
		CHECK(op_write(&e, b) == 0, "write");
	CHECK(op_flush(&e) == 0, "flush");
	CHECK(verify_all(&e) == 0, "verify");
	env_free(&e);
	return 0;
}

/*
 * A mount asks the driver about the anchors only: on the iPad an answer is a
 * flash read.  What the volume's own table doesn't know yet is noticed when
 * the block is to be used, and one whose table can't be read asks for all.
 */
static int t_bad_lazy(void)
{
	static const struct ftl_params plain = { .memdelta_max = 256 };
	static const struct ftl_params pre = { .memdelta_max = 256, .pre_erase = true };
	u32 round;

	for (round = 0; round < 2; round++) {
		u32 b, x = FTL_BLK_NONE, i, ers, good;
		struct env e;
		u64 asked;

		CHECK(env_init(&e, 2048, 16, 400, 512, round ? &pre : &plain, 41 + round) == 0, "init");
		e.sim->bad[100] = 1;		/* from the factory */
		CHECK(do_format(&e) == 0, "format");
		CHECK(e.ftl->bi[100].state == FTL_BS_BAD, "the format asks about every block");
		CHECK(do_unmount(&e) == 0, "unmount");
		asked = e.sim->nasked;
		CHECK(do_mount(&e) == 0, "mount");
		asked = e.sim->nasked - asked;
		CHECK(asked <= FTL_ANCHOR_SCAN + 8, "a mount asks about %llu of 400 blocks", (unsigned long long)asked);
		CHECK(e.ftl->bi[100].state == FTL_BS_BAD && e.ftl->stats.bad_kept == 1, "the table knows the factory's");
		good = e.ftl->nfree;

		/* the block the allocator takes next goes bad, and only the driver knows */
		for (b = 0; b < e.geo.nblocks; b++)
			if (e.ftl->bi[b].state == FTL_BS_FREE &&
			    (x == FTL_BLK_NONE || e.ftl->bi[b].ec < e.ftl->bi[x].ec))
				x = b;
		e.sim->bad[x] = 1;
		ers = e.sim->blk_erases[x];
		for (i = 0; i < 2 * e.nsec && !e.ftl->stats.bad_found; i++) {
			int ret = op_write(&e, rnd_below(e.nsec));

			CHECK(ret == 0, "write %u: %d, %u free, %u in reserve", i, ret, e.ftl->nfree, e.ftl->reserve);
			if (i % 100 == 0) {
				CHECK(op_flush(&e) == 0, "flush");
				mutex_lock(&e.ftl->lock);
				CHECK(ftl_maintain(e.ftl, true) == 0, "maintain");
				mutex_unlock(&e.ftl->lock);
			}
		}
		CHECK(e.ftl->bi[x].state == FTL_BS_BAD && e.ftl->stats.bad_found == 1,
		      "block %u was noticed (%llu found)", x, (unsigned long long)e.ftl->stats.bad_found);
		for (i = 0; i < 4000; i++)
			CHECK(op_write(&e, rnd_below(e.nsec)) == 0, "write");
		CHECK(op_flush(&e) == 0, "flush");
		CHECK(e.sim->blk_erases[x] == ers && e.ftl->stats.erase_fail == 0,
		      "nobody tried to erase it (%llu failed)", (unsigned long long)e.ftl->stats.erase_fail);
		CHECK(verify_all(&e) == 0 && check_structure(&e) == 0, "data and structure");
		CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
		CHECK(e.ftl->bi[x].state == FTL_BS_BAD && e.ftl->stats.bad_kept == 2, "and it is in the table now");
		CHECK(e.ftl->nfree <= good, "free blocks");

		/* the table gone: ask about every block, as the format does */
		CHECK(e.ftl->nr_ec_pages == 1, "one page of it");
		e.sim->ecc_page = ftl_ppa_page(e.ftl, e.ftl->ec_ppa[0]);
		do_crash(&e);			/* an unmount would write a new one */
		ftl_sim_power_on(e.sim);
		asked = e.sim->nasked;
		CHECK(do_mount(&e) == 0, "mount without the table");
		e.sim->ecc_page = ~0U;
		CHECK(e.sim->nasked - asked >= 392, "asked about %llu of 400", (unsigned long long)(e.sim->nasked - asked));
		CHECK(e.ftl->bi[100].state == FTL_BS_BAD && e.ftl->bi[x].state == FTL_BS_BAD, "both are out of use");
		CHECK(verify_all(&e) == 0 && check_structure(&e) == 0, "data and structure without the table");
		env_free(&e);
	}
	return 0;
}

/*
 * apple_mtd forgets markbad at its next attach. The FTL keeps its own bad
 * blocks in the erase-count table, so a block that failed stays out of use.
 */
static int t_bad_persist(void)
{
	struct ftl_params par = { .memdelta_max = 256 };
	struct env e;
	u32 b, x = FTL_BLK_NONE, i, ers;
	u8 snap[64];

	CHECK(env_init(&e, 2048, 32, 64, 512, &par, 17) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	/* the block the allocator takes next (lowest erase count, lowest index) */
	for (b = 0; b < e.geo.nblocks; b++)
		if (e.ftl->bi[b].state == FTL_BS_FREE &&
		    (x == FTL_BLK_NONE || e.ftl->bi[b].ec < e.ftl->bi[x].ec))
			x = b;
	e.sim->fail_erase_blk = x;
	for (i = 0; i < 4 * e.nsec && e.ftl->bi[x].state != FTL_BS_BAD; i++)
		CHECK(op_write(&e, rnd_below(e.nsec)) == 0, "write");
	CHECK(e.ftl->bi[x].state == FTL_BS_BAD && e.sim->bad[x], "block %u failed its erase and was marked", x);
	CHECK(do_unmount(&e) == 0, "unmount (commit)");
	ftl_sim_forget_marks(e.sim);	/* the MTD forgets, as apple_mtd does */
	CHECK(!e.sim->bad[x], "sim forgot");
	memcpy(snap, ftl_sim_page(e.sim, x * 32), sizeof(snap));
	ers = e.sim->blk_erases[x];
	CHECK(do_mount(&e) == 0, "mount");
	CHECK(e.ftl->bi[x].state == FTL_BS_BAD && e.ftl->stats.bad_kept == 1,
	      "block %u still bad after the MTD forgot (kept %llu)", x,
	      (unsigned long long)e.ftl->stats.bad_kept);
	for (i = 0; i < 6 * e.nsec; i++) {
		CHECK(op_write(&e, rnd_below(e.nsec)) == 0, "write");
		if (i % 100 == 0)
			CHECK(op_flush(&e) == 0, "flush");
	}
	CHECK(op_flush(&e) == 0, "flush");
	CHECK(!memcmp(snap, ftl_sim_page(e.sim, x * 32), sizeof(snap)) &&
	      e.sim->blk_erases[x] == ers, "bad block %u erased again (%u -> %u)", x, ers,
	      e.sim->blk_erases[x]);
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	CHECK(e.ftl->bi[x].state == FTL_BS_BAD, "still bad after another commit");
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	env_free(&e);
	return 0;
}

/* Corrected reads schedule a scrub; uncorrectable data reads fail cleanly. */
static int t_read_errors(void)
{
	struct env e;
	u32 i, ppa, blk;
	long v;
	int ret;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 7) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < 64; i++)
		CHECK(op_write(&e, i) == 0, "write");
	CHECK(op_flush(&e) == 0, "flush");
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_map_lookup(e.ftl, 10, &ppa) == 0, "lookup");
	mutex_unlock(&e.ftl->lock);
	blk = ftl_ppa_blk(e.ftl, ppa);
	e.sim->flip_page = ftl_ppa_page(e.ftl, ppa);
	CHECK(op_read(&e, 10, &v) == 0 && v == e.ver[10], "corrected read");
	CHECK(e.ftl->bi[blk].flags & FTL_BF_SCRUB, "scrub flagged");
	e.sim->flip_page = 0xffffffffU;
	/* close the open block so the scrub can run */
	for (i = 0; i < 400; i++)
		CHECK(op_write(&e, 100 + (i % 200)) == 0, "write");
	CHECK(op_flush(&e) == 0, "flush");
	mutex_lock(&e.ftl->lock);
	for (i = 0; i < 4; i++)
		CHECK(ftl_maintain(e.ftl, false) == 0, "maintain");
	CHECK(ftl_map_lookup(e.ftl, 10, &ppa) == 0, "lookup");
	mutex_unlock(&e.ftl->lock);
	CHECK(ftl_ppa_blk(e.ftl, ppa) != blk, "scrubbed block was relocated");
	CHECK(verify_all(&e) == 0, "verify");

	e.sim->ecc_page = ftl_ppa_page(e.ftl, ppa);
	mutex_lock(&e.ftl->lock);
	ret = ftl_read_sector(e.ftl, 10, e.rbuf);
	mutex_unlock(&e.ftl->lock);
	CHECK(ret == -EIO, "uncorrectable read returns -EIO, got %d", ret);
	e.sim->ecc_page = 0xffffffffU;
	CHECK(check_structure(&e) == 0, "structure");
	env_free(&e);
	return 0;
}

/* The DMA rules are enforced, not just followed. */
static int t_dma_rules(void)
{
	struct env e;
	u8 stackbuf[2048] __attribute__((aligned(64)));
	u8 *heap = aligned_alloc(64, 4096);
	u8 *dma;
	unsigned long w0;
	int ret;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 8) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	CHECK(ftl_user_warnings == 0, "clean so far");
	w0 = ftl_user_warnings;
	mutex_lock(&e.ftl->lock);
	ret = ftl_nand_read(e.ftl, 0, 0, stackbuf, 2048);
	CHECK(ret == -EINVAL, "stack buffer refused (%d)", ret);
	ret = ftl_nand_read(e.ftl, 0, 0, heap, 2048);
	CHECK(ret == -EINVAL, "plain heap buffer refused (%d)", ret);
	dma = ftl_dma_alloc(2048);
	ret = ftl_nand_read(e.ftl, 0, 0, dma + 4, 512);
	CHECK(ret == -EINVAL, "misaligned buffer refused (%d)", ret);
	ret = ftl_nand_read(e.ftl, 0, 0, dma, 2048);
	CHECK(ret == 0, "proper DMA buffer accepted (%d)", ret);
	dma[2048] = 0;	/* overrun into the red zone */
	ret = ftl_nand_read(e.ftl, 0, 0, dma, 2048);
	CHECK(ret == -EINVAL, "overrun detected (%d)", ret);
	dma[2048] = 0xa5;
	ftl_dma_free(dma);
	mutex_unlock(&e.ftl->lock);
	CHECK(ftl_user_warnings == w0, "checks returned errors without WARN noise");
	free(heap);
	env_free(&e);
	CHECK(ftl_dma_outstanding() == 0, "%lu DMA buffers leaked",
	      ftl_dma_outstanding());
	return 0;
}

/* On-flash parsing is alignment-independent (byte-wise LE helpers). */
static int t_unaligned(void)
{
	struct env e;
	u8 *raw = malloc(2048 + 8), *src;
	u32 off;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 9) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	src = ftl_sim_page(e.sim, ftl_ppa_page(e.ftl, e.ftl->sb_ppa));
	for (off = 0; off < 8; off++) {
		memcpy(raw + off, src, 2048);
		CHECK(ftl_hdr_check(e.ftl, raw + off, FTL_MAGIC_SUPER),
		      "superblock parses at offset %u", off);
		CHECK(get_unaligned_le32(raw + off + FTL_SB_USER_SECTORS) == e.nsec,
		      "field read at offset %u", off);
		raw[off + 100] ^= 1;
		CHECK(!ftl_hdr_check(e.ftl, raw + off, FTL_MAGIC_SUPER),
		      "one flipped bit fails the CRC at offset %u", off);
	}
	free(raw);
	env_free(&e);
	return 0;
}

/* Hundreds of commits: the superblock ping-pongs between both anchors. */
static int t_anchor_pingpong(void)
{
	struct env e;
	u32 i, seen[2] = { 0, 0 };

	CHECK(env_init(&e, 2048, 16, 64, 512, NULL, 10) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < 100; i++) {
		CHECK(op_write(&e, i % e.nsec) == 0, "write");
		mutex_lock(&e.ftl->lock);
		CHECK(ftl_flush(e.ftl) == 0 && ftl_commit(e.ftl) == 0, "commit");
		mutex_unlock(&e.ftl->lock);
		seen[e.ftl->sb_cur]++;
	}
	CHECK(seen[0] && seen[1], "both anchors used (%u/%u)", seen[0], seen[1]);
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	CHECK(e.ftl->sb_seq >= 100, "sb_seq %llu", (unsigned long long)e.ftl->sb_seq);
	CHECK(verify_all(&e) == 0, "verify");
	env_free(&e);
	return 0;
}

/* Wear: dynamic (least-worn allocation) plus static levelling of cold data. */
static int t_wear(void)
{
	struct ftl_params par = { .memdelta_max = 256 };
	struct env e;
	u32 i, b, lo = ~0U, hi = 0, hot;

	CHECK(env_init(&e, 2048, 16, 96, 2048, &par, 11) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < e.nsec; i++)		/* cold data everywhere */
		CHECK(op_write(&e, i) == 0, "fill");
	hot = e.nsec / 10;
	for (i = 0; i < 60 * e.nsec; i++) {	/* hammer 10% of the space */
		CHECK(op_write(&e, rnd_below(hot)) == 0, "hot write");
		if (i % 64 == 0) {
			CHECK(op_flush(&e) == 0, "flush");
			mutex_lock(&e.ftl->lock);
			CHECK(ftl_wear_level(e.ftl, 8) == 0, "wear level");
			mutex_unlock(&e.ftl->lock);
		}
	}
	for (b = FTL_ANCHOR_SCAN; b < e.geo.nblocks; b++) {
		if (e.ftl->bi[b].state == FTL_BS_BAD)
			continue;
		lo = min(lo, e.ftl->bi[b].ec);
		hi = max(hi, e.ftl->bi[b].ec);
	}
	fprintf(stderr, "  wear: erase counts %u..%u after %u hot writes, %llu erases, %llu moves, free %u reserve %u\n",
		lo, hi, 60 * e.nsec, (unsigned long long)e.ftl->stats.erases,
		(unsigned long long)e.ftl->stats.wl_moves, e.ftl->nfree, e.ftl->reserve);
	CHECK(lo > 0, "a block was never erased (cold data pinned it)");
	CHECK(hi - lo <= hi / 2 + 16, "wear spread %u..%u too wide", lo, hi);
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	for (b = FTL_ANCHOR_SCAN; b < e.geo.nblocks; b++)
		if (e.ftl->bi[b].state != FTL_BS_BAD)
			CHECK(e.ftl->bi[b].ec >= lo, "erase counts persisted");
	env_free(&e);
	return 0;
}

/*
 * What the kernel actually runs: no direct ftl_wear_level() calls, only the
 * background worker's ftl_maintain() every so often, and the device is never
 * idle (the iPad's harness rounds write without pause). Cold data (written
 * once) must still not pin its blocks: the erase-count spread over all
 * usable blocks stays within wl_spread plus what one move can lag.
 */
static int t_wear_busy(void)
{
	struct ftl_params par = { .memdelta_max = 256, .wl_spread = 16 };
	struct env e;
	u32 i, b, lo = ~0U, hi = 0, hot;

	CHECK(env_init(&e, 2048, 16, 96, 2048, &par, 13) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < e.nsec; i++)		/* cold data everywhere */
		CHECK(op_write(&e, i) == 0, "fill");
	hot = e.nsec / 10;
	for (i = 0; i < 60 * e.nsec; i++) {	/* hammer 10% of the space */
		CHECK(op_write(&e, rnd_below(hot)) == 0, "hot write");
		if (i % 64 == 0) {
			CHECK(op_flush(&e) == 0, "flush");
			mutex_lock(&e.ftl->lock);
			CHECK(ftl_maintain(e.ftl, false) == 0, "maintain (busy)");
			mutex_unlock(&e.ftl->lock);
		}
	}
	for (b = FTL_ANCHOR_SCAN; b < e.geo.nblocks; b++) {
		if (e.ftl->bi[b].state == FTL_BS_BAD)
			continue;
		lo = min(lo, e.ftl->bi[b].ec);
		hi = max(hi, e.ftl->bi[b].ec);
	}
	fprintf(stderr, "  wear (busy, spread %u): erase counts %u..%u, %llu erases, %llu moves\n",
		par.wl_spread, lo, hi, (unsigned long long)e.ftl->stats.erases,
		(unsigned long long)e.ftl->stats.wl_moves);
	CHECK(hi - lo <= par.wl_spread + 8, "wear spread %u..%u exceeds %u + 8", lo, hi,
	      par.wl_spread);
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	CHECK(verify_all(&e) == 0, "verify after remount");
	env_free(&e);
	return 0;
}

/*
 * The spread that debugfs reports must be the one wear levelling acts on:
 * the least-worn block it may move (closed data or node block, not NOGC)
 * against the most worn usable block. The anchor area's spare blocks are
 * erased once at format and never again, so a plain min over all blocks
 * reports a spread wear levelling can never close.
 */
static int t_wear_range(void)
{
	struct ftl_params par = { .memdelta_max = 256, .wl_spread = 16 };
	struct env e;
	u32 i, b, cold_blk, cold, hi, naive_lo = ~0U, exp_cold = ~0U, exp_hi = 0;

	CHECK(env_init(&e, 2048, 16, 96, 2048, &par, 17) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < e.nsec; i++)
		CHECK(op_write(&e, i) == 0, "fill");
	for (i = 0; i < 60 * e.nsec; i++) {
		CHECK(op_write(&e, rnd_below(e.nsec / 10)) == 0, "hot write");
		if (i % 64 == 0) {
			CHECK(op_flush(&e) == 0, "flush");
			mutex_lock(&e.ftl->lock);
			CHECK(ftl_maintain(e.ftl, false) == 0, "maintain (busy)");
			mutex_unlock(&e.ftl->lock);
		}
	}
	mutex_lock(&e.ftl->lock);
	ftl_wear_range(e.ftl, &cold_blk, &cold, &hi);
	mutex_unlock(&e.ftl->lock);
	for (b = 0; b < e.geo.nblocks; b++) {
		const struct ftl_blkinfo *bi = &e.ftl->bi[b];

		if (bi->state == FTL_BS_BAD)
			continue;
		naive_lo = min(naive_lo, bi->ec);
		if (bi->state == FTL_BS_ANCHOR)
			continue;
		exp_hi = max(exp_hi, bi->ec);
		if (bi->state == FTL_BS_CLOSED && bi->kind != FTL_BK_NONE &&
		    !(bi->flags & FTL_BF_NOGC))
			exp_cold = min(exp_cold, bi->ec);
	}
	fprintf(stderr, "  wear range: all blocks %u..%u, wear levelling sees %u..%u (block %u)\n",
		naive_lo, exp_hi, cold, hi, cold_blk);
	CHECK(naive_lo < exp_cold, "scenario: anchor spares must sit below the closed blocks");
	CHECK(cold_blk < e.geo.nblocks && e.ftl->bi[cold_blk].ec == cold,
	      "coldest block %u does not carry ec %u", cold_blk, cold);
	CHECK(cold == exp_cold && hi == exp_hi, "range %u..%u, expected %u..%u", cold, hi,
	      exp_cold, exp_hi);
	env_free(&e);
	return 0;
}

/*
 * The iPad's block 69: a stream that rarely writes keeps its open block for a
 * long time, and open blocks are outside wear levelling, so that block sits at
 * its erase count while every other block wears. Phase 1 makes GC copy data
 * (random overwrites), so the GC stream has a part-filled open block; phase 2
 * overwrites a hot range in order, so every GC victim is already empty and the
 * GC stream never writes again. Every usable block must still stay within
 * wl_spread of the most worn, as in wear_busy.
 */
static int t_wear_idle_stream(void)
{
	struct ftl_params par = { .memdelta_max = 256, .wl_spread = 16 };
	struct env e;
	u32 i, b, hot, gc_blk, lo = ~0U, hi = 0, lo_blk = 0;

	CHECK(env_init(&e, 2048, 16, 96, 2048, &par, 19) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < e.nsec; i++)
		CHECK(op_write(&e, i) == 0, "fill");
	for (i = 0; i < 4 * e.nsec ||
		    e.ftl->st[FTL_ST_GC].blk == FTL_BLK_NONE ||
		    e.ftl->st[FTL_ST_GC].next_page < 2; i++) {
		CHECK(i < 40 * e.nsec, "phase 1 never left a part-filled GC block");
		CHECK(op_write(&e, rnd_below(e.nsec)) == 0, "random write");
		if (i % 64 == 0) {
			CHECK(op_flush(&e) == 0, "flush");
			mutex_lock(&e.ftl->lock);
			CHECK(ftl_maintain(e.ftl, false) == 0, "maintain (busy)");
			mutex_unlock(&e.ftl->lock);
		}
	}
	gc_blk = e.ftl->st[FTL_ST_GC].blk;
	hot = e.nsec / 10;
	for (i = 0; i < 60 * e.nsec; i++) {
		CHECK(op_write(&e, i % hot) == 0, "hot write");
		if (i % 64 == 0) {
			CHECK(op_flush(&e) == 0, "flush");
			mutex_lock(&e.ftl->lock);
			CHECK(ftl_maintain(e.ftl, false) == 0, "maintain (busy)");
			mutex_unlock(&e.ftl->lock);
		}
	}
	for (b = 0; b < e.geo.nblocks; b++) {
		const struct ftl_blkinfo *bi = &e.ftl->bi[b];

		if (bi->state == FTL_BS_BAD || bi->state == FTL_BS_ANCHOR)
			continue;
		if (bi->ec < lo) {
			lo = bi->ec;
			lo_blk = b;
		}
		hi = max(hi, bi->ec);
	}
	fprintf(stderr, "  idle stream: phase-1 GC block %u (ec %u, %s), usable blocks %u..%u (least worn: block %u, state %u), %llu moves\n",
		gc_blk, e.ftl->bi[gc_blk].ec,
		e.ftl->st[FTL_ST_GC].blk == gc_blk ? "still the open GC block" : "released",
		lo, hi, lo_blk, e.ftl->bi[lo_blk].state,
		(unsigned long long)e.ftl->stats.wl_moves);
	fprintf(stderr, "  open blocks: user %u, gc %u, wl %u, node %u, log %u\n",
		e.ftl->st[FTL_ST_USER].blk, e.ftl->st[FTL_ST_GC].blk, e.ftl->st[FTL_ST_WL].blk,
		e.ftl->nst_blk, e.ftl->log.cur_blk);
	CHECK(hi - lo <= par.wl_spread + 8, "wear spread %u..%u exceeds %u + 8 (block %u)", lo,
	      hi, par.wl_spread, lo_blk);
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
	CHECK(verify_all(&e) == 0, "verify after remount");
	env_free(&e);
	return 0;
}

/*
 * Erase counts live in the EC table, written at each commit. Blocks erased
 * after the last commit (new data and log blocks, GC destinations) must not
 * lose those erases in a power cut: after the cut and remount every block's
 * erase count equals the erases the NAND actually did.
 */
static u32 ec_mismatches(struct env *e, const char *when)
{
	u32 b, bad = 0;

	for (b = 0; b < e->geo.nblocks; b++) {
		const struct ftl_blkinfo *bi = &e->ftl->bi[b];

		if (bi->state == FTL_BS_BAD || bi->ec == e->sim->blk_erases[b])
			continue;
		if (bad++ < 12)
			fprintf(stderr, "  %s: block %u state %u kind %u: ec %u, NAND erased it %u times\n",
				when, b, bi->state, bi->kind, bi->ec, e->sim->blk_erases[b]);
	}
	return bad;
}

static int t_ec_after_crash(void)
{
	struct ftl_params par = { .memdelta_max = 4096, .log_max_blocks = 8 };
	struct env e;
	u32 i, bad;
	u64 commits;

	CHECK(env_init(&e, 2048, 16, 64, 2048, &par, 23) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < e.nsec; i++)
		CHECK(op_write(&e, i) == 0, "fill");
	CHECK(op_flush(&e) == 0, "flush");
	CHECK(commit_now(&e) == 0, "commit");
	CHECK(ec_mismatches(&e, "after commit") == 0, "RAM erase counts off before the cut");
	commits = e.ftl->stats.commits;
	for (i = 0; i < 4 * 15; i++) {		/* ~4 data blocks, several log blocks */
		CHECK(op_write(&e, i) == 0, "write");
		CHECK(op_flush(&e) == 0, "flush");
	}
	CHECK(e.ftl->stats.commits == commits, "scenario: a commit ran before the cut");
	do_crash(&e);
	CHECK(do_mount(&e) == 0, "mount after the cut");
	bad = ec_mismatches(&e, "after the cut");
	CHECK(bad == 0, "%u blocks lost erase counts in the cut", bad);
	CHECK(verify_crash(&e) == 0, "verify");
	env_free(&e);
	return 0;
}

/*
 * A commit that switches anchors erases the other anchor. That erase has to
 * be in the EC table the same commit writes, or a remount right after it
 * (clean or a cut) loses it for good.
 */
static int t_ec_anchor(void)
{
	struct env e;
	u32 i, cur, a;

	CHECK(env_init(&e, 2048, 16, 64, 2048, NULL, 29) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	cur = e.ftl->sb_cur;
	for (i = 0; e.ftl->sb_cur == cur; i++) {
		CHECK(i < 4 * e.geo.ppb, "no anchor switch after %u commits", i);
		CHECK(commit_now(&e) == 0, "commit");
	}
	do_crash(&e);
	CHECK(do_mount(&e) == 0, "mount after the cut");
	for (i = 0; i < 2; i++) {
		a = e.ftl->anchor[i];
		CHECK(e.ftl->bi[a].ec == e.sim->blk_erases[a],
		      "anchor %u: ec %u, NAND erased it %u times", a, e.ftl->bi[a].ec,
		      e.sim->blk_erases[a]);
	}
	env_free(&e);
	return 0;
}

/*
 * Many cuts at random points with GC and commits running (crash_small: tiny
 * memdelta, three log blocks): the counts may still miss an erase the log
 * cannot show (a block erased but not yet programmed, page-0 log entries
 * still unsynced in RAM, node blocks of a commit the cut interrupted), but
 * must never exceed what the NAND did.
 */
static const struct crash_cfg crash_small;	/* defined with the crash tests */

static int t_ec_crash_long(void)
{
	const struct crash_cfg *c = &crash_small;
	struct env e;
	u32 k, i, b, tries, crashes = 80, deficit = 0, worst = 0;
	int ret;

	CHECK(env_init(&e, c->page, c->ppb, c->nblk, c->sec, &c->par, 41) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	CHECK(commit_now(&e) == 0, "commit the format's marker erases");
	for (k = 0; k < crashes; k++) {
		ftl_sim_cut_after(e.sim, 1 + rnd_below(c->nops));
		for (i = 0; i < c->nops; i++) {
			ret = workload_step(&e, i);
			CHECK(ret != -EBADMSG, "live mismatch, crash %u", k);
			if (ret)
				break;
		}
		do_crash(&e);
		ftl_sim_power_on(e.sim);
		for (tries = 0; tries < 4; tries++) {
			ret = do_mount(&e);
			ftl_sim_power_on(e.sim);
			if (!ret)
				break;
			do_crash(&e);
		}
		CHECK(ret == 0, "mount after crash %u: %d", k, ret);
		CHECK(verify_crash(&e) == 0, "crash %u", k);
		deficit = 0;
		for (b = 0; b < e.geo.nblocks; b++) {
			u32 ec = e.ftl->bi[b].ec, nand = e.sim->blk_erases[b];

			if (e.ftl->bi[b].state == FTL_BS_BAD)
				continue;
			CHECK(ec <= nand, "crash %u: block %u (state %u) counted %u erases, NAND did %u",
			      k, b, e.ftl->bi[b].state, ec, nand);
			deficit += nand - ec;
			worst = max(worst, nand - ec);
		}
	}
	fprintf(stderr, "  ec after %u cuts: %u erases missing over %u blocks (worst block %u), %llu erases in all\n",
		crashes, deficit, e.geo.nblocks, worst, (unsigned long long)e.sim->nerase);
	for (b = 0; b < e.geo.nblocks; b++)
		if (e.sim->blk_erases[b] - e.ftl->bi[b].ec > 1)
			fprintf(stderr, "    block %u state %u kind %u: ec %u, NAND %u%s\n", b,
				e.ftl->bi[b].state, e.ftl->bi[b].kind, e.ftl->bi[b].ec,
				e.sim->blk_erases[b],
				b == e.ftl->anchor[0] || b == e.ftl->anchor[1] ? " (anchor)" : "");
	/* measured: 37 missing (196 without replay counting, 44 with late anchor erases) */
	CHECK(deficit <= crashes * 3 / 4, "%u erases missing after %u cuts", deficit, crashes);
	env_free(&e);
	return 0;
}

/*
 * A data block emptied by overwrites may only be erased once the log entries
 * that emptied it are durable. Force exactly that sequence: overwrite a whole
 * block without a flush, let GC release it, make the allocator hand it out
 * again for new data, then cut the power before any log sync.
 */
static int t_reuse_before_sync(void)
{
	struct ftl_params par = { .memdelta_max = 4096 };
	struct env e;
	u32 i, a, ppa, b;

	CHECK(env_init(&e, 2048, 16, 64, 2048, &par, 12) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < 15; i++)		/* exactly one data block */
		CHECK(op_write(&e, i) == 0, "fill");
	CHECK(op_flush(&e) == 0, "flush");
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_map_lookup(e.ftl, 0, &ppa) == 0, "lookup");
	mutex_unlock(&e.ftl->lock);
	a = ftl_ppa_blk(e.ftl, ppa);
	for (i = 0; i < 15; i++)		/* empty it, no flush */
		CHECK(op_write(&e, i) == 0, "overwrite");
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_stream_program(e.ftl, FTL_ST_USER) == 0, "program");
	mutex_unlock(&e.ftl->lock);
	/* make the old block close (its open successor must move on) */
	for (i = 0; i < 15; i++)
		CHECK(op_write(&e, 20 + i) == 0, "spill");
	CHECK(e.ftl->bi[a].state == FTL_BS_CLOSED && e.ftl->bi[a].valid == 0,
	      "block %u closed and empty (state %u valid %u)", a,
	      e.ftl->bi[a].state, e.ftl->bi[a].valid);
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_gc_block(e.ftl, a) == 0, "release");
	mutex_unlock(&e.ftl->lock);
	CHECK(e.ftl->bi[a].state == FTL_BS_FREE, "released");
	/* the allocator prefers low erase counts: make block a the obvious pick */
	for (b = 0; b < e.geo.nblocks; b++)
		if (b != a && e.ftl->bi[b].state == FTL_BS_FREE)
			e.ftl->bi[b].ec += 1000;
	for (i = 0; i < 45 && e.ftl->bi[a].state == FTL_BS_FREE; i++)
		CHECK(op_write(&e, 100 + i) == 0, "reuse");
	CHECK(e.ftl->bi[a].state == FTL_BS_OPEN, "block %u reused", a);
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_stream_program(e.ftl, FTL_ST_USER) == 0, "program");
	mutex_unlock(&e.ftl->lock);
	do_crash(&e);			/* no flush since the overwrites */
	CHECK(do_mount(&e) == 0, "mount");
	CHECK(verify_crash(&e) == 0, "crash model");
	CHECK(check_structure(&e) == 0, "structure");
	env_free(&e);
	return 0;
}

/*
 * A CRC-valid log page that does not continue the chain (here: an older page
 * of the same volume copied behind the tail) must end the replay.
 */
static int t_stale_log_page(void)
{
	struct env e;
	u32 tail, cur, pg;
	long v;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 13) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	tail = ftl_ppa_page(e.ftl, ftl_log_tail_ppa(e.ftl));
	CHECK(op_write(&e, 1) == 0 && op_flush(&e) == 0, "v1");
	CHECK(op_write(&e, 1) == 0 && op_flush(&e) == 0, "v2");
	cur = e.ftl->log.cur_blk;
	pg = e.ftl->log.next_page;
	CHECK(ftl_blk_page(e.ftl, cur, pg) == tail + 2, "two log pages after the tail");
	do_crash(&e);
	/* plant a copy of the first page (seq/prev of an older position) */
	memcpy(ftl_sim_page(e.sim, tail + 2), ftl_sim_page(e.sim, tail), 2048);
	e.sim->pstate[tail + 2] = SIM_PROGRAMMED;
	e.sim->next_prog[cur] = pg + 1;
	CHECK(do_mount(&e) == 0, "mount");
	CHECK(op_read(&e, 1, &v) == 0 && v == e.ver[1], "lba 1 is %ld, want %u", v,
	      e.ver[1]);
	CHECK(verify_crash(&e) == 0, "crash model");
	env_free(&e);
	return 0;
}

/*
 * A log page torn in the middle of its entries keeps a perfect header (magic,
 * seq, prev, count): only the CRC can tell. Replay must drop the whole page.
 * Same for the newest superblock: mount must fall back to the previous one.
 */
static int t_torn_contents(void)
{
	struct env e;
	u32 i, sb_before;
	u64 ops0;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 14) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < 40; i++)
		CHECK(op_write(&e, i) == 0, "write");
	CHECK(op_flush(&e) == 0, "flush");
	for (i = 0; i < 40; i++)	/* 40 entries pending in the log page */
		CHECK(op_write(&e, 100 + i) == 0, "write");
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_stream_program(e.ftl, FTL_ST_USER) == 0, "program");
	mutex_unlock(&e.ftl->lock);
	e.sim->tear_mode = 1;
	e.sim->tear_bytes = FTL_HDR_SIZE + 17 * FTL_LOG_ENT_SIZE + 5;
	ftl_sim_cut_after(e.sim, 0);
	CHECK(op_flush(&e) != 0, "flush is cut");
	do_crash(&e);
	ftl_sim_power_on(e.sim);
	CHECK(do_mount(&e) == 0, "mount after torn log page");
	CHECK(verify_crash(&e) == 0, "crash model (torn log page)");
	CHECK(check_structure(&e) == 0, "structure");

	/* now tear a superblock inside its payload: an empty commit programs
	 * only the EC pages and then the superblock */
	CHECK(op_write(&e, 7) == 0 && op_flush(&e) == 0, "write");
	mutex_lock(&e.ftl->lock);
	CHECK(ftl_commit(e.ftl) == 0, "commit A");
	sb_before = (u32)e.ftl->sb_seq;
	ops0 = e.sim->ops;
	e.sim->tear_bytes = FTL_SB_LOG_TAIL + 2;
	ftl_sim_cut_after(e.sim, e.ftl->nr_ec_pages);
	CHECK(ftl_commit(e.ftl) != 0, "commit B is cut");
	mutex_unlock(&e.ftl->lock);
	CHECK(e.sim->ops == ops0 + e.ftl->nr_ec_pages + 1,
	      "the cut hit the superblock (op %llu of the commit)",
	      (unsigned long long)(e.sim->ops - ops0));
	CHECK(e.sim->pstate[ftl_ppa_page(e.ftl, e.ftl->sb_ppa) + 1] == SIM_TORN,
	      "torn superblock page on flash");
	do_crash(&e);
	ftl_sim_power_on(e.sim);
	CHECK(do_mount(&e) == 0, "mount after torn superblock");
	CHECK(e.ftl->sb_seq == sb_before + 1, "fell back to sb %u (+1 for the mount), got %llu",
	      sb_before, (unsigned long long)e.ftl->sb_seq);
	CHECK(verify_crash(&e) == 0, "crash model (torn superblock)");
	CHECK(check_structure(&e) == 0, "structure");
	env_free(&e);
	return 0;
}

/* ---- main ---------------------------------------------------------------------- */

/* ---- inline flush (format v3) ------------------------------------------------ */

/* live sectors the map has in log blocks (inline copies) */
static u32 live_in_log(struct env *e)
{
	u32 b, n = 0;

	for (b = 0; b < e->geo.nblocks; b++)
		if (e->ftl->bi[b].state == FTL_BS_LOG)
			n += e->ftl->bi[b].valid;
	return n;
}

/*
 * A flush with a partial user page programs one log page that carries the
 * staged sectors. The data page is written when it fills (or by the next
 * commit); after a crash, replay maps the inline copies and the recovery
 * commit moves them to a data block. Rewrites and trims of a sector that is
 * only durable inline, and a commit in between, keep the newest version.
 */
static int t_inline_flush(void)
{
	struct env e;
	u64 data0, log0, inl0, evac0;
	u32 i;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 41) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	data0 = e.ftl->stats.prog_data;
	log0 = e.ftl->stats.prog_log;
	CHECK(op_write(&e, 5) == 0 && op_flush(&e) == 0, "write+flush");
	CHECK(e.ftl->stats.prog_data == data0, "a partial flush programmed %llu data pages",
	      (unsigned long long)(e.ftl->stats.prog_data - data0));
	CHECK(e.ftl->stats.prog_log == log0 + 1 && e.ftl->stats.log_inline == 1 &&
	      e.ftl->stats.inline_secs == 1, "log %llu, inline pages %llu, sectors %llu",
	      (unsigned long long)(e.ftl->stats.prog_log - log0),
	      (unsigned long long)e.ftl->stats.log_inline,
	      (unsigned long long)e.ftl->stats.inline_secs);
	CHECK(live_in_log(&e) == 1, "the map points into the log (%u)", live_in_log(&e));
	CHECK(op_flush(&e) == 0 && e.ftl->stats.prog_log == log0 + 1,
	      "a flush with nothing new programs nothing");
	CHECK(check_structure(&e) == 0, "structure with inline data");

	do_crash(&e);
	CHECK(do_mount(&e) == 0, "mount");
	CHECK(verify_crash(&e) == 0, "inline data after the crash");
	CHECK(e.ftl->stats.evac_pages == 1, "the recovery commit wrote %llu pages",
	      (unsigned long long)e.ftl->stats.evac_pages);
	CHECK(live_in_log(&e) == 0, "%u sectors left in log blocks", live_in_log(&e));
	CHECK(check_structure(&e) == 0, "structure after recovery");

	/* three inline, then the fourth fills the page: all four in a data page */
	data0 = e.ftl->stats.prog_data;
	inl0 = e.ftl->stats.inline_secs;
	for (i = 10; i < 13; i++)
		CHECK(op_write(&e, i) == 0, "write %u", i);
	CHECK(op_flush(&e) == 0, "flush");
	CHECK(e.ftl->stats.inline_secs == inl0 + 3 && e.ftl->stats.prog_data == data0,
	      "three sectors inline, no data page");
	CHECK(op_write(&e, 13) == 0, "write 13");
	CHECK(e.ftl->stats.prog_data == data0 + 1, "a full page is programmed");
	CHECK(live_in_log(&e) == 0, "the data page supersedes the inline copies");
	CHECK(op_flush(&e) == 0, "flush");

	/* a rewrite of a sector durable only inline is logged again; a trim drops it */
	CHECK(op_write(&e, 20) == 0 && op_flush(&e) == 0, "20 v1");
	inl0 = e.ftl->stats.inline_secs;
	CHECK(op_write(&e, 20) == 0 && op_flush(&e) == 0, "20 v2");
	CHECK(e.ftl->stats.inline_secs == inl0 + 1, "the rewrite went inline again");
	CHECK(op_write(&e, 30) == 0 && op_write(&e, 31) == 0, "30 31");
	CHECK(op_flush(&e) == 0 && op_trim(&e, 30, 1) == 0 && op_flush(&e) == 0, "trim 30");
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	do_crash(&e);
	CHECK(do_mount(&e) == 0, "mount");
	CHECK(verify_crash(&e) == 0, "rewrite and trim after the crash");
	CHECK(check_structure(&e) == 0, "structure");

	/* more pending entries than fit beside the data: the regular path */
	for (i = 100; i < 160; i++)
		CHECK(op_write(&e, i) == 0, "write %u", i);
	CHECK(e.ftl->log.nent >= 60, "%u entries pending", e.ftl->log.nent);
	CHECK(op_write(&e, 200) == 0 && op_write(&e, 201) == 0 && op_write(&e, 202) == 0,
	      "three staged");
	inl0 = e.ftl->stats.log_inline;
	data0 = e.ftl->stats.prog_data;
	CHECK(op_flush(&e) == 0, "flush");
	CHECK(e.ftl->stats.log_inline == inl0 && e.ftl->stats.prog_data == data0 + 1,
	      "backlog: data page + plain log page");
	do_crash(&e);
	CHECK(do_mount(&e) == 0, "mount");
	CHECK(verify_crash(&e) == 0, "backlog flush after the crash");

	/* a commit moves inline data out of the log before releasing it */
	CHECK(op_write(&e, 40) == 0 && op_flush(&e) == 0, "40");
	CHECK(live_in_log(&e) == 1, "40 inline");
	evac0 = e.ftl->stats.evac_pages;
	CHECK(commit_now(&e) == 0, "commit");
	CHECK(e.ftl->stats.evac_pages == evac0 + 1 && live_in_log(&e) == 0,
	      "the commit moved it (%llu pages, %u left)",
	      (unsigned long long)(e.ftl->stats.evac_pages - evac0), live_in_log(&e));
	CHECK(verify_all(&e) == 0, "verify after the commit");
	CHECK(check_structure(&e) == 0, "structure after the commit");
	do_crash(&e);
	CHECK(do_mount(&e) == 0, "mount");
	CHECK(verify_crash(&e) == 0, "after commit + crash");
	CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "clean remount");
	CHECK(verify_all(&e) == 0, "verify after remount");
	CHECK(check_structure(&e) == 0, "structure after remount");
	env_free(&e);
	return 0;
}

/* The inline log page fails to program: the commit fallback writes the data. */
static int t_inline_prog_fail(void)
{
	struct env e;
	u64 fail0, commits0;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 42) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	CHECK(op_write(&e, 50) == 0 && op_flush(&e) == 0, "50");
	CHECK(op_write(&e, 51) == 0 && op_write(&e, 50) == 0, "51, 50 again");
	CHECK(e.ftl->log.cur_blk != FTL_BLK_NONE && e.ftl->log.next_page < e.geo.ppb,
	      "a log block is open");
	e.sim->fail_prog_page = ftl_blk_page(e.ftl, e.ftl->log.cur_blk, e.ftl->log.next_page);
	fail0 = e.ftl->stats.prog_fail;
	commits0 = e.ftl->stats.commits;
	CHECK(op_flush(&e) == 0, "the flush survives a failed log page");
	CHECK(e.ftl->stats.prog_fail == fail0 + 1 && e.ftl->stats.commits == commits0 + 1,
	      "one failure, one commit");
	CHECK(live_in_log(&e) == 0, "nothing left in the log");
	CHECK(verify_all(&e) == 0, "verify");
	CHECK(check_structure(&e) == 0, "structure");
	do_crash(&e);
	CHECK(do_mount(&e) == 0, "mount");
	CHECK(verify_crash(&e) == 0, "after the crash");
	CHECK(check_structure(&e) == 0, "structure");
	env_free(&e);
	return 0;
}

/* no_inline: the old way (data page, then log page). */
static int t_inline_off(void)
{
	struct ftl_params par = { .no_inline = true };
	struct env e;
	u64 data0;

	CHECK(env_init(&e, 2048, 32, 64, 512, &par, 43) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	data0 = e.ftl->stats.prog_data;
	CHECK(op_write(&e, 7) == 0 && op_flush(&e) == 0, "write+flush");
	CHECK(e.ftl->stats.prog_data == data0 + 1 && e.ftl->stats.log_inline == 0,
	      "data page + plain log page");
	do_crash(&e);
	CHECK(do_mount(&e) == 0 && verify_crash(&e) == 0, "after the crash");
	env_free(&e);
	return 0;
}

static void set_sb_version(struct env *e, u32 ver)
{
	u8 *pg = ftl_sim_page(e->sim, ftl_ppa_page(e->ftl, e->ftl->sb_ppa));

	put_unaligned_le32(ver, pg + FTL_H_W0);
	ftl_hdr_seal(e->ftl, pg);
}

/* A format v2 volume mounts and is upgraded at once; other versions are refused. */
static int t_format_upgrade(void)
{
	struct env e;
	u32 i;
	u8 *pg;

	CHECK(env_init(&e, 2048, 32, 64, 512, NULL, 44) == 0, "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < 10; i++)
		CHECK(op_write(&e, i) == 0, "write");
	CHECK(op_flush(&e) == 0 && commit_now(&e) == 0, "flush + commit");
	set_sb_version(&e, 2);
	do_crash(&e);
	CHECK(do_mount(&e) == 0, "a v2 superblock mounts");
	pg = ftl_sim_page(e.sim, ftl_ppa_page(e.ftl, e.ftl->sb_ppa));
	CHECK(get_unaligned_le32(pg + FTL_H_W0) == FTL_FORMAT_VERSION,
	      "the mount wrote a v%u superblock", get_unaligned_le32(pg + FTL_H_W0));
	CHECK(verify_all(&e) == 0, "v2 data");
	CHECK(op_write(&e, 20) == 0 && op_flush(&e) == 0, "inline write on the upgraded volume");
	set_sb_version(&e, FTL_FORMAT_VERSION + 1);
	do_crash(&e);
	CHECK(do_mount(&e) == -EINVAL, "a newer version is refused");
	CHECK(do_mount(&e) == -EINVAL, "still refused");
	env_free(&e);
	return 0;
}

static void fill_v4_sector(u8 *buf, u32 sec, u32 lba, u32 ver, int mode)
{
	u32 i;

	if (mode == 0) {
		/* All zero (tests zero-page elision) */
		memset(buf, 0, sec);
		return;
	}
	if (mode == 1) {
		/* Highly compressible structured pattern (tests LZ4 packing) */
		memset(buf, (u8)(0x40 + (lba & 0x1f)), sec);
		put_unaligned_le32(lba, buf);
		put_unaligned_le32(ver, buf + 4);
		put_unaligned_le32(lba ^ ver ^ 0xa5a55a5aU, buf + sec - 4);
		return;
	}
	/* Incompressible pseudo-random pattern (tests entropy bypass + dual-bus + batch) */
	{
		u32 x = (lba * 2654435761U) ^ (ver * 2246822519U) ^ 0x9e3779b9U;

		for (i = 0; i < sec; i += 4) {
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			put_unaligned_le32(x, buf + i);
		}
	}
}

/*
 * End-to-end verification of all Format v4 optimizations:
 * flat L2P mirror, multi-page batch reads/writes, adaptive LZ4 sub-page
 * packing, compressed inline log flush, extent delta log, hot/cold dual-bus
 * streams, CBW GC (incl. verbatim compressed GC), zero-page elision, and
 * background pre-erase pool.
 */
static int t_v4_all(void)
{
	struct ftl_params par = {
		.memdelta_max = 4096,
		.op_percent = 15,
		.inline_defer = true,
		.compress = true,
		.comp_inline = true,
		.ext_log = true,
		.hotcold = true,
		.dualbus = true,
		.cbw_gc = true,
		.zero_elide = true,
		.pre_erase = true,
		.write_batch = 4,
	};
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	u32 nsec = 600, i, keys = 0;
	u8 *ref, *tmp, *bulk;

	CHECK(ftl_geo_init(&geo, 16384, 32, 48, 4096) == 0, "geo");
	sim = ftl_sim_create(16384, 32, 48, 101);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	CHECK(f != NULL && f->cmax_slots >= 8, "create v4 (cmax=%u)", f ? f->cmax_slots : 0);
	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format");
	CHECK(f->l2p != NULL && f->heat != NULL, "l2p + heat allocated");

	ref = calloc(nsec, 4096);
	tmp = malloc(4096);
	bulk = malloc(32 * 4096);
	CHECK(ref && tmp && bulk, "alloc");

	/* 1. Compressible sequential run (128 sectors -> packs into ~8-12 cdata pages) */
	for (i = 0; i < 128; i++)
		fill_v4_sector(ref + (size_t)i * 4096, 4096, i, 1, 1);
	for (i = 0; i < 128; i += 16)
		CHECK(ftl_write_sectors(f, i, 16, ref + (size_t)i * 4096, true, false) == 0, "comp write");

	/* 2. Incompressible sequential run (128 sectors -> dual-bus cold + batch write) */
	for (i = 128; i < 256; i++)
		fill_v4_sector(ref + (size_t)i * 4096, 4096, i, 1, 2);
	for (i = 128; i < 256; i += 16)
		CHECK(ftl_write_sectors(f, i, 16, ref + (size_t)i * 4096, true, false) == 0, "cold write");

	/* 3. Zero-page elision (32 sectors) */
	for (i = 256; i < 288; i++)
		fill_v4_sector(ref + (size_t)i * 4096, 4096, i, 1, 0);
	CHECK(ftl_write_sectors(f, 256, 32, ref + 256 * 4096, true, false) == 0, "zero write");
	CHECK(f->stats.zero_elided == 32, "zero elided (%llu)",
	      (unsigned long long)f->stats.zero_elided);

	/* 4. Multi-sector (6 sectors = 24 KiB) hot fsync -> 1-program compressed inline flush! */
	CHECK(ftl_flush(f) == 0, "flush bulk");
	{
		u64 lp0 = f->stats.prog_log, dp0 = f->stats.prog_data;

		for (i = 300; i < 306; i++)
			fill_v4_sector(ref + (size_t)i * 4096, 4096, i, 2, 1);
		CHECK(ftl_write_sectors(f, 300, 6, ref + 300 * 4096, false, true) == 0, "hot 6-sec write");
		CHECK(ftl_flush(f) == 0, "comp inline flush");
		CHECK(f->stats.prog_data == dp0 && f->stats.prog_log == lp0 + 1 &&
		      f->stats.comp_inline_pages >= 1,
		      "6-sec fsync in 1 log page (data +%llu, log +%llu, comp_inl %llu)",
		      (unsigned long long)(f->stats.prog_data - dp0),
		      (unsigned long long)(f->stats.prog_log - lp0),
		      (unsigned long long)f->stats.comp_inline_pages);
	}

	/* 5. Multi-page batch read verification across incompressible + compressed + zero */
	for (i = 0; i < 320; i += 32) {
		CHECK(ftl_read_sectors(f, i, 32, bulk) == 0, "batch read %u", i);
		CHECK(memcmp(bulk, ref + (size_t)i * 4096, 32 * 4096) == 0, "batch data %u", i);
	}
	CHECK(f->stats.batch_reads > 0 && f->stats.batch_progs > 0 &&
	      f->stats.comp_pages > 0 && f->stats.ext_log_ents > 0,
	      "stats: batch_rd=%llu batch_wr=%llu comp_pg=%llu ext_log=%llu",
	      (unsigned long long)f->stats.batch_reads,
	      (unsigned long long)f->stats.batch_progs,
	      (unsigned long long)f->stats.comp_pages,
	      (unsigned long long)f->stats.ext_log_ents);

	/* 6. Background pre-erase pool + heavy overwrites forcing GC of raw & cdata blocks */
	CHECK(ftl_maintain(f, true) == 0, "maintain idle");
	CHECK(f->stats.pre_erases > 0 && f->nerased > 0, "pre-erase active (%llu, ready %u)",
	      (unsigned long long)f->stats.pre_erases, f->nerased);
	for (i = 0; i < 16; i++) {
		u32 j;

		for (j = 0; j < 128; j++) {
			fill_v4_sector(ref + (size_t)j * 4096, 4096, j, 10 + i, 1);
			CHECK(ftl_write_sector(f, j, ref + (size_t)j * 4096) == 0, "ow comp");
		}
		for (j = 128; j < 256; j++) {
			fill_v4_sector(ref + (size_t)j * 4096, 4096, j, 10 + i, 2);
			CHECK(ftl_write_sector(f, j, ref + (size_t)j * 4096) == 0, "ow raw");
		}
		if (i % 3 == 0)
			CHECK(ftl_flush(f) == 0, "flush round");
		if (i % 5 == 0) {
			CHECK(ftl_trim(f, 200, 16) == 0, "trim round");
			memset(ref + 200 * 4096, 0, 16 * 4096);
		}
		CHECK(ftl_maintain(f, i % 2 == 0) == 0, "maintain");
	}
	CHECK(ftl_flush(f) == 0, "final flush");
	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0, "check live");

	/* 7. Crash + recovery mount (with live compressed inline log + cdata + ext_log!) */
	for (i = 310; i < 318; i++)
		fill_v4_sector(ref + (size_t)i * 4096, 4096, i, 99, 1);
	CHECK(ftl_write_sectors(f, 310, 8, ref + 310 * 4096, false, true) == 0, "pre-crash hot write");
	CHECK(ftl_flush(f) == 0, "pre-crash comp inline flush");
	mutex_unlock(&f->lock);
	ftl_destroy(f);

	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	CHECK(f != NULL, "recreate");
	mutex_lock(&f->lock);
	CHECK(ftl_mount(f) == 0, "mount after crash");
	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0, "check after mount");
	for (i = 0; i < nsec; i++) {
		CHECK(ftl_read_sector(f, i, tmp) == 0, "read %u", i);
		CHECK(memcmp(tmp, ref + (size_t)i * 4096, 4096) == 0, "verify %u after crash", i);
	}
	CHECK(ftl_unmount(f) == 0, "unmount");
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);
	free(ref);
	free(tmp);
	free(bulk);
	return 0;
}

/*
 * Exhaustive power-cut sweep over a Format v4 workload (LZ4 packing,
 * compressed inline log flush, extent log, hot/cold dual-bus, CBW GC,
 * pre-erase, write_batch=4, inline_defer).
 */
static int t_v4_crash_sweep(void)
{
	struct ftl_params par = {
		.memdelta_max = 1024,
		.log_max_blocks = 2,
		.op_percent = 15,
		.inline_defer = true,
		.compress = true,
		.comp_inline = true,
		.ext_log = true,
		.hotcold = true,
		.dualbus = true,
		.cbw_gc = true,
		.zero_elide = true,
		.pre_erase = true,
		.write_batch = 4,
	};
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	u32 nsec = 320, total_ops, cut, step, i, keys = 0;
	u8 *tmp = malloc(4096), *blk = malloc(16 * 4096);
	u8 *durable = calloc(nsec, 4096), *staged = calloc(nsec, 4096);
	u8 *dirty_since_flush = calloc(nsec, 1);

	CHECK(ftl_geo_init(&geo, 16384, 16, 40, 4096) == 0, "geo");

	/* Measure total NAND ops in one run of the workload */
	ftl_user_seed(202);
	sim = ftl_sim_create(16384, 16, 40, 202);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format measure");
	{
		u64 ops0 = sim->nprog + sim->nerase;

		for (step = 0; step < 30; step++) {
			u32 base = (step * 11) % (nsec - 16);
			int mode = step % 3;

			for (i = 0; i < 8; i++)
				fill_v4_sector(blk + (size_t)i * 4096, 4096,
					       base + i, step + 1, mode);
			CHECK(ftl_write_sectors(f, base, 8, blk, (step % 4) != 0, (step % 4) == 0) == 0, "w");
			if ((step % 5) == 4)
				CHECK(ftl_trim(f, (base + 4) % (nsec - 4), 4) == 0, "t");
			if ((step % 2) == 0)
				CHECK(ftl_flush(f) == 0, "fl");
			if ((step % 6) == 3)
				CHECK(ftl_maintain(f, true) == 0, "m");
		}
		CHECK(ftl_flush(f) == 0, "fl end");
		total_ops = (u32)(sim->nprog + sim->nerase - ops0);
	}
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);

	/* Cut at every single NAND op! */
	for (cut = 1; cut <= total_ops; cut++) {
		int ret = 0;

		ftl_user_seed(202);
		sim = ftl_sim_create(16384, 16, 40, 202);
		f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		mutex_lock(&f->lock);
		CHECK(ftl_format(f) == 0, "format cut %u", cut);
		memset(durable, 0, (size_t)nsec * 4096);
		memset(staged, 0, (size_t)nsec * 4096);
		memset(dirty_since_flush, 0, nsec);
		ftl_sim_cut_after(sim, cut);
		for (step = 0; step < 30 && !ret; step++) {
			u32 base = (step * 11) % (nsec - 16);
			int mode = step % 3;

			for (i = 0; i < 8; i++) {
				fill_v4_sector(blk + (size_t)i * 4096, 4096,
					       base + i, step + 1, mode);
				memcpy(staged + (size_t)(base + i) * 4096,
				       blk + (size_t)i * 4096, 4096);
				dirty_since_flush[base + i] = 1;
			}
			ret = ftl_write_sectors(f, base, 8, blk, (step % 4) != 0, (step % 4) == 0);
			if (!ret && (step % 5) == 4) {
				u32 tb = (base + 4) % (nsec - 4);

				for (i = 0; i < 4; i++) {
					memset(staged + (size_t)(tb + i) * 4096, 0, 4096);
					dirty_since_flush[tb + i] = 1;
				}
				ret = ftl_trim(f, tb, 4);
			}
			if (!ret && (step % 2) == 0) {
				ret = ftl_flush(f);
				if (!ret) {
					memcpy(durable, staged, (size_t)nsec * 4096);
					memset(dirty_since_flush, 0, nsec);
				}
			}
			if (!ret && (step % 6) == 3)
				ret = ftl_maintain(f, true);
		}
		if (!ret) {
			ret = ftl_flush(f);
			if (!ret) {
				memcpy(durable, staged, (size_t)nsec * 4096);
				memset(dirty_since_flush, 0, nsec);
			}
		}
		mutex_unlock(&f->lock);
		ftl_destroy(f);

		ftl_sim_power_on(sim);
		f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		mutex_lock(&f->lock);
		CHECK(ftl_mount(f) == 0, "recover cut %u/%u", cut, total_ops);
		CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0,
		      "structure cut %u", cut);
		for (i = 0; i < nsec; i++) {
			CHECK(ftl_read_sector(f, i, tmp) == 0, "read %u cut %u", i, cut);
			if (!dirty_since_flush[i]) {
				CHECK(memcmp(tmp, durable + (size_t)i * 4096, 4096) == 0,
				      "durable mismatch lba %u at cut %u", i, cut);
			}
		}
		mutex_unlock(&f->lock);
		ftl_destroy(f);
		ftl_sim_destroy(sim);
	}
	fprintf(stderr, "  v4_crash_sweep: %u/%u cut points recovered cleanly\n",
		total_ops, total_ops);
	free(tmp);
	free(blk);
	free(durable);
	free(staged);
	free(dirty_since_flush);
	return 0;
}

/*
 * Format v5 SQLite-inspired features test:
 * - Delta-varint B-tree leaves (FTL_MAGIC_VNODE w/ 16-key restart points):
 *   packs >1600 fragmented extents into a SINGLE depth-1 root leaf!
 * - WAL payload-only fast checksum (log & compressed pages) + corruption check.
 * - Incremental partial-block GC (ftl_gc_step) interleaved with foreground writes.
 * - Cooperative WAL2 pre-evacuation (ftl_pre_evacuate_step).
 */
static int t_v5_sqlite_all(void)
{
	struct ftl_params par = {
		.memdelta_max = 4096,
		.op_percent = 15,
		.inline_defer = true,
		.compress = true,
		.comp_inline = true,
		.ext_log = true,
		.hotcold = true,
		.dualbus = true,
		.cbw_gc = true,
		.zero_elide = true,
		.pre_erase = true,
		.fast_cksum = true,
		.varint_leaves = true,
		.inc_gc = true,
		.write_batch = 4,
	};
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	u32 nsec = 2200, i, keys = 0;
	u8 *ref, *tmp;

	CHECK(ftl_geo_init(&geo, 16384, 32, 64, 4096) == 0, "geo");
	sim = ftl_sim_create(16384, 32, 64, 505);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	CHECK(f != NULL, "create v5");
	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format");

	ref = calloc(nsec, 4096);
	tmp = malloc(4096);
	CHECK(ref && tmp, "alloc");

	/* 1. Write 1800 fragmented extents (odd LBAs incompressible, even LBAs
	 *    compressible -> forces ~1800 distinct leaf extents > node_cap=1362!).
	 *    With delta-varint FTL_MAGIC_VNODE, ALL 1800 fit in 1 depth-1 leaf! */
	for (i = 0; i < 1800; i++) {
		int mode = (i & 1) ? 2 : 1;

		fill_v4_sector(ref + (size_t)i * 4096, 4096, i, 1, mode);
		CHECK(ftl_write_sector(f, i, ref + (size_t)i * 4096) == 0, "w %u", i);
	}
	CHECK(ftl_flush(f) == 0 && ftl_commit(f) == 0, "commit vnode");
	CHECK(f->depth == 1 && f->stats.vnode_pages >= 1,
	      "1800 fragmented extents in 1 delta-varint leaf (depth=%u vnode=%llu)",
	      f->depth, (unsigned long long)f->stats.vnode_pages);
	CHECK(f->stats.fast_cksum_pages > 0, "fast WAL checksums active (%llu)",
	      (unsigned long long)f->stats.fast_cksum_pages);
	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0, "vnode check");

	/* Verify vnode binary-search lookup directly (bypassing L2P via ftl_btree_lookup) */
	for (i = 0; i < 1800; i += 7) {
		u32 ppa_bt = 0, ppa_l2p = f->l2p[i];

		CHECK(ftl_btree_lookup(f, i, &ppa_bt) == 0 && ppa_bt == ppa_l2p,
		      "vnode lookup lba %u: bt=%#x l2p=%#x", i, ppa_bt, ppa_l2p);
	}

	/* 2. Cooperative WAL2 pre-evacuation of inline log-resident sectors */
	for (i = 1800; i < 1812; i++) {
		fill_v4_sector(ref + (size_t)i * 4096, 4096, i, 2, 1);
		CHECK(ftl_write_sectors(f, i, 1, ref + (size_t)i * 4096, false, true) == 0, "hot");
		if ((i % 3) == 2)
			CHECK(ftl_flush(f) == 0, "inline fl");
	}
	CHECK(ftl_pre_evacuate_step(f, 4) == 0, "pre-evac");
	CHECK(f->stats.pre_evac_pages > 0, "pre-evac moved %llu pages",
	      (unsigned long long)f->stats.pre_evac_pages);

	/* 3. Incremental partial-block GC interleaved with live foreground overwrites */
	for (i = 0; i < 600; i++) {
		fill_v4_sector(ref + (size_t)i * 4096, 4096, i, 3, (i & 1) ? 2 : 1);
		CHECK(ftl_write_sector(f, i, ref + (size_t)i * 4096) == 0, "ow");
	}
	CHECK(ftl_flush(f) == 0, "fl before inc_gc");
	for (i = 0; i < 12; i++) {
		int rc = ftl_gc_step(f, 4);

		CHECK(rc == 0 || rc == -ENOSPC, "gc_step %u: %d", i, rc);
		/* Foreground overwrite while GC cursor is paused mid-block! */
		fill_v4_sector(ref + (size_t)(10 + i) * 4096, 4096, 10 + i, 50 + i, 1);
		CHECK(ftl_write_sector(f, 10 + i, ref + (size_t)(10 + i) * 4096) == 0, "fg ow");
	}
	CHECK(f->stats.gc_steps > 0, "inc_gc steps=%llu",
	      (unsigned long long)f->stats.gc_steps);
	CHECK(ftl_flush(f) == 0, "fl after inc_gc");
	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0, "post inc_gc check");

	/* 4. Crash + recovery mount with VNODE + fast WAL cksum + compressed inline */
	for (i = 1900; i < 1908; i++)
		fill_v4_sector(ref + (size_t)i * 4096, 4096, i, 77, 1);
	CHECK(ftl_write_sectors(f, 1900, 8, ref + 1900 * 4096, false, true) == 0, "pre-crash");
	CHECK(ftl_flush(f) == 0, "pre-crash fl");
	mutex_unlock(&f->lock);
	ftl_destroy(f);

	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	mutex_lock(&f->lock);
	CHECK(ftl_mount(f) == 0, "mount v5 after crash");
	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0, "check after mount");
	for (i = 0; i < nsec; i++) {
		CHECK(ftl_read_sector(f, i, tmp) == 0, "read %u", i);
		CHECK(memcmp(tmp, ref + (size_t)i * 4096, 4096) == 0, "verify %u", i);
	}
	CHECK(ftl_unmount(f) == 0, "unmount");
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);
	free(ref);
	free(tmp);
	return 0;
}

static int t_v5_crash_sweep(void)
{
	struct ftl_params par = {
		.memdelta_max = 1024,
		.log_max_blocks = 2,
		.op_percent = 15,
		.inline_defer = true,
		.compress = true,
		.comp_inline = true,
		.ext_log = true,
		.hotcold = true,
		.dualbus = true,
		.cbw_gc = true,
		.zero_elide = true,
		.pre_erase = true,
		.fast_cksum = true,
		.varint_leaves = true,
		.inc_gc = true,
		.write_batch = 4,
	};
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	u32 nsec = 320, total_ops, cut, step, i, keys = 0;
	u8 *tmp = malloc(4096), *blk = malloc(16 * 4096);
	u8 *durable = calloc(nsec, 4096), *staged = calloc(nsec, 4096);
	u8 *dirty_since_flush = calloc(nsec, 1);

	CHECK(ftl_geo_init(&geo, 16384, 16, 40, 4096) == 0, "geo");
	ftl_user_seed(505);
	sim = ftl_sim_create(16384, 16, 40, 505);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format measure");
	{
		u64 ops0 = sim->nprog + sim->nerase;

		for (step = 0; step < 32; step++) {
			u32 base = (step * 13) % (nsec - 16);
			int mode = step % 3;

			for (i = 0; i < 8; i++)
				fill_v4_sector(blk + (size_t)i * 4096, 4096,
					       base + i, step + 1, mode);
			CHECK(ftl_write_sectors(f, base, 8, blk, (step % 4) != 0,
						(step % 4) == 0) == 0, "w");
			if ((step % 5) == 4)
				CHECK(ftl_trim(f, (base + 4) % (nsec - 4), 4) == 0, "t");
			if ((step % 2) == 0)
				CHECK(ftl_flush(f) == 0, "fl");
			if ((step % 4) == 3)
				CHECK(ftl_maintain(f, true) == 0, "m");
		}
		CHECK(ftl_flush(f) == 0, "fl end");
		total_ops = (u32)(sim->nprog + sim->nerase - ops0);
	}
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);

	for (cut = 1; cut <= total_ops; cut++) {
		int ret = 0;

		ftl_user_seed(505);
		sim = ftl_sim_create(16384, 16, 40, 505);
		f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		mutex_lock(&f->lock);
		CHECK(ftl_format(f) == 0, "format cut %u", cut);
		memset(durable, 0, (size_t)nsec * 4096);
		memset(staged, 0, (size_t)nsec * 4096);
		memset(dirty_since_flush, 0, nsec);
		ftl_sim_cut_after(sim, cut);
		for (step = 0; step < 32 && !ret; step++) {
			u32 base = (step * 13) % (nsec - 16);
			int mode = step % 3;

			for (i = 0; i < 8; i++) {
				fill_v4_sector(blk + (size_t)i * 4096, 4096,
					       base + i, step + 1, mode);
				memcpy(staged + (size_t)(base + i) * 4096,
				       blk + (size_t)i * 4096, 4096);
				dirty_since_flush[base + i] = 1;
			}
			ret = ftl_write_sectors(f, base, 8, blk, (step % 4) != 0,
						(step % 4) == 0);
			if (!ret && (step % 5) == 4) {
				u32 tb = (base + 4) % (nsec - 4);

				for (i = 0; i < 4; i++) {
					memset(staged + (size_t)(tb + i) * 4096, 0, 4096);
					dirty_since_flush[tb + i] = 1;
				}
				ret = ftl_trim(f, tb, 4);
			}
			if (!ret && (step % 2) == 0) {
				ret = ftl_flush(f);
				if (!ret) {
					memcpy(durable, staged, (size_t)nsec * 4096);
					memset(dirty_since_flush, 0, nsec);
				}
			}
			if (!ret && (step % 4) == 3)
				ret = ftl_maintain(f, true);
		}
		if (!ret) {
			ret = ftl_flush(f);
			if (!ret) {
				memcpy(durable, staged, (size_t)nsec * 4096);
				memset(dirty_since_flush, 0, nsec);
			}
		}
		mutex_unlock(&f->lock);
		ftl_destroy(f);

		ftl_sim_power_on(sim);
		f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		mutex_lock(&f->lock);
		CHECK(ftl_mount(f) == 0, "recover cut %u/%u", cut, total_ops);
		CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0,
		      "structure cut %u", cut);
		for (i = 0; i < nsec; i++) {
			CHECK(ftl_read_sector(f, i, tmp) == 0, "read %u cut %u", i, cut);
			if (!dirty_since_flush[i]) {
				CHECK(memcmp(tmp, durable + (size_t)i * 4096, 4096) == 0,
				      "durable mismatch lba %u at cut %u", i, cut);
			}
		}
		mutex_unlock(&f->lock);
		ftl_destroy(f);
		ftl_sim_destroy(sim);
	}
	fprintf(stderr, "  v5_crash_sweep: %u/%u cut points recovered cleanly\n",
		total_ops, total_ops);
	free(tmp);
	free(blk);
	free(durable);
	free(staged);
	free(dirty_since_flush);
	return 0;
}

static void fill_v6_sector(u8 *dst, u32 sec, u32 lba, u32 gen, int mode)
{
	u32 i;

	switch (mode) {
	case 0: /* CONST: uniform non-zero fill byte */
		memset(dst, (u8)(0x20 + ((lba + gen) % 200)), sec);
		break;
	case 1: /* ZTRIM: sparse metadata/header with leading + trailing zeroes */
		memset(dst, 0, sec);
		for (i = 0; i < 320; i++)
			dst[256 + i] = (u8)((lba * 17 + gen * 31 + i * 7) ^ 0x5a);
		break;
	case 2: /* LZ4: code-like compressible pattern */
		fill_v4_sector(dst, sec, lba, gen, 1);
		break;
	default: /* RAW: incompressible pseudo-random */
		fill_v4_sector(dst, sec, lba, gen, 2);
		break;
	}
}

struct mvcc_test_ctx {
	u8 *p;
	u32 sec;
};

static u8 *mvcc_test_map(void *c)
{
	struct mvcc_test_ctx *m = c;
	u8 *o = m->p;

	m->p += m->sec;
	return o;
}

static void mvcc_test_unmap(void *c)
{
	(void)c;
}

static int t_v6_duckdb_all(void)
{
	struct ftl_geo geo;
	struct ftl_params par = {
		.memdelta_max = 1024,
		.log_max_blocks = 4,
		.write_batch = 4,
		.inline_defer = true,
		.compress = true,
		.comp_inline = true,
		.ext_log = true,
		.hotcold = true,
		.dualbus = true,
		.cbw_gc = true,
		.zero_elide = true,
		.pre_erase = true,
		.fast_cksum = true,
		.varint_leaves = true,
		.inc_gc = true,
		.cascade_codec = true,
		.cdata_cache = true,
	};
	struct ftl_sim *sim;
	struct ftl *f;
	u32 nsec, i, keys = 0;
	u8 *model, *blk, *tmp, *ctmp;
	void *lw;

	CHECK(ftl_geo_init(&geo, 16384, 32, 48, 4096) == 0, "geo");
	sim = ftl_sim_create(16384, 32, 48, 601);
	CHECK(sim != NULL, "sim");
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	CHECK(f != NULL, "ftl");
	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format");
	nsec = f->user_sectors;
	model = calloc(nsec, 4096);
	blk = malloc(16 * 4096);
	tmp = malloc(16 * 4096);
	ctmp = malloc(4096 + 256);
	lw = calloc(1, FTL_LZ4_WORKMEM_SIZE);
	CHECK(model && blk && tmp && ctmp && lw, "alloc");

	/* 1. Exercise CONST, ZTRIM, LZ4, RAW in bulk compressed stream */
	for (i = 0; i < 64; i++) {
		fill_v6_sector(blk, 4096, i, 1, (int)(i % 4));
		memcpy(model + (size_t)i * 4096, blk, 4096);
		CHECK(ftl_write_sectors(f, i, 1, blk, true, false) == 0, "wr %u", i);
	}
	/* 2. Exercise ftl_write_precompressed (dual-core write morsel path) */
	for (i = 64; i < 96; i++) {
		u32 clen = 0;
		u8 codec = FTL_CODEC_LZ4;
		int rc;

		fill_v6_sector(blk, 4096, i, 2, (int)(i % 4));
		memcpy(model + (size_t)i * 4096, blk, 4096);
		rc = ftl_encode_sector_cascade(4096, true, blk, ctmp,
					       4096 - 512, lw, &clen, &codec);
		CHECK(ftl_write_precompressed(f, i, blk, rc == 0 ? ctmp : NULL,
					      clen, codec, true, false) == 0,
		      "precomp %u", i);
	}
	CHECK(ftl_flush(f) == 0, "flush bulk");
	CHECK(f->stats.codec_const > 0 && f->stats.codec_ztrim > 0 &&
	      f->stats.codec_lz4 > 0, "all 3 compressed codecs used");

	/* 3. Exercise mixed compressible + RAW inside ONE compressed inline log page
	 *    + Memgraph compact 12-byte ftl_delta & compressed inline arena */
	BUILD_BUG_ON(sizeof(struct ftl_delta) != 12);
	{
		u64 raw_before = f->stats.codec_raw;
		u64 cinl_before = f->stats.comp_inline_pages;
		u64 saved_before = f->stats.ic_arena_saved;

		for (i = 100; i < 105; i++) {
			/* 4 compressible (CONST/ZTRIM/LZ4) + 1 RAW incompressible */
			int m = (i == 102) ? 3 : (int)((i - 100) % 3);

			fill_v6_sector(blk, 4096, i, 3, m);
			memcpy(model + (size_t)i * 4096, blk, 4096);
			CHECK(ftl_write_sectors(f, i, 1, blk, false, true) == 0,
			      "hot inline %u", i);
		}
		CHECK(ftl_flush(f) == 0, "flush mixed comp_inline");
		CHECK(f->stats.comp_inline_pages > cinl_before, "comp_inline used");
		CHECK(f->stats.codec_raw > raw_before, "RAW-in-comp_inline used");
		CHECK(f->stats.ic_arena_saved > saved_before, "ic compressed arena saved bytes");
		for (i = 100; i < 105; i++) {
			CHECK(ftl_read_sector(f, i, tmp) == 0, "ic rd %u", i);
			CHECK(memcmp(tmp, model + (size_t)i * 4096, 4096) == 0,
			      "ic cmp %u", i);
		}
	}

	/* 4. Exercise 8-slot Clock compressed-page cache + MVCC snapshot RAM read */
	{
		u64 hits_before = f->stats.cc_hit;
		u32 r;

		for (r = 0; r < 4; r++) {
			for (i = 0; i < 48; i += 8) {
				CHECK(ftl_read_sector(f, i, tmp) == 0, "cc rd %u", i);
				CHECK(memcmp(tmp, model + (size_t)i * 4096, 4096) == 0,
				      "cc cmp %u", i);
			}
		}
		CHECK(f->stats.cc_hit > hits_before, "cc cache hit (%llu)",
		      (unsigned long long)(f->stats.cc_hit - hits_before));

		/* Verify MVCC lock-free RAM snapshot read hits cc[], ic arena, & zero page */
		{
			struct mvcc_test_ctx mc = { .p = tmp, .sec = 4096 };
			const struct ftl_read_sink msink = {
				.ctx = &mc,
				.map_sec = mvcc_test_map,
				.unmap_sec = mvcc_test_unmap,
			};

			ftl_mvcc_enter(f);
			/* 1) Compressed page cached in cc[] (lba 0) */
			mc.p = tmp;
			CHECK(ftl_read_mvcc_ram(f, 0, 1, &msink) == 0, "mvcc cc hit");
			CHECK(memcmp(tmp, model, 4096) == 0, "mvcc cc cmp");
			/* 2) Inline sector cached in compressed ic arena (lba 100..104) */
			mc.p = tmp;
			CHECK(ftl_read_mvcc_ram(f, 100, 5, &msink) == 0, "mvcc ic hit");
			CHECK(memcmp(tmp, model + 100 * 4096, 5 * 4096) == 0, "mvcc ic cmp");
			/* 3) Unmapped zero sector (lba 200) */
			mc.p = tmp;
			memset(tmp, 0xaa, 4096);
			CHECK(ftl_read_mvcc_ram(f, 200, 1, &msink) == 0, "mvcc zero hit");
			CHECK(!memchr_inv(tmp, 0, 4096), "mvcc zero cmp");
			/* 4) Uncached sector returns -EAGAIN without touching sink */
			mc.p = tmp;
			CHECK(ftl_read_mvcc_ram(f, 67, 1, &msink) == -EAGAIN, "mvcc miss");
			CHECK(mc.p == tmp, "mvcc miss untouched sink");
			ftl_mvcc_exit(f);
		}
	}

	/* 5. Overwrite + GC + incremental GC + zone-map verification */
	for (i = 0; i < 200; i++) {
		u32 base = (i * 19) % (nsec - 16);
		u32 j;

		for (j = 0; j < 8; j++) {
			fill_v6_sector(blk + (size_t)j * 4096, 4096, base + j,
				       i + 10, (int)((i + j) % 4));
			memcpy(model + (size_t)(base + j) * 4096,
			       blk + (size_t)j * 4096, 4096);
		}
		CHECK(ftl_write_sectors(f, base, 8, blk, true, false) == 0,
		      "loop wr %u", i);
		if ((i % 4) == 3)
			CHECK(ftl_flush(f) == 0, "loop flush %u", i);
		if ((i % 7) == 6)
			CHECK(ftl_maintain(f, true) == 0, "loop maint %u", i);
	}
	CHECK(ftl_flush(f) == 0, "final flush");
	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0, "check live");

	/* Verify every single sector via multi-sector read */
	for (i = 0; i < nsec; i += 16) {
		u32 cnt = min_t(u32, 16, nsec - i);

		CHECK(ftl_read_sectors(f, i, cnt, tmp) == 0, "rd %u", i);
		CHECK(memcmp(tmp, model + (size_t)i * 4096, (size_t)cnt * 4096) == 0,
		      "live mismatch at %u", i);
	}
	fprintf(stderr, "  v6_duckdb_all: const=%llu ztrim=%llu lz4=%llu raw=%llu cc_hit=%llu cc_miss=%llu\n",
		(unsigned long long)f->stats.codec_const,
		(unsigned long long)f->stats.codec_ztrim,
		(unsigned long long)f->stats.codec_lz4,
		(unsigned long long)f->stats.codec_raw,
		(unsigned long long)f->stats.cc_hit,
		(unsigned long long)f->stats.cc_miss);

	/* 6. Unmount, remount, and re-verify everything */
	CHECK(ftl_unmount(f) == 0, "unmount");
	mutex_unlock(&f->lock);
	ftl_destroy(f);

	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	CHECK(f != NULL, "recreate");
	mutex_lock(&f->lock);
	CHECK(ftl_mount(f) == 0, "remount");
	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0, "check remount");
	for (i = 0; i < nsec; i += 16) {
		u32 cnt = min_t(u32, 16, nsec - i);

		CHECK(ftl_read_sectors(f, i, cnt, tmp) == 0, "remount rd %u", i);
		CHECK(memcmp(tmp, model + (size_t)i * 4096, (size_t)cnt * 4096) == 0,
		      "remount mismatch at %u", i);
	}
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);
	free(lw);
	free(ctmp);
	free(tmp);
	free(blk);
	free(model);
	return 0;
}

/*
 * A compressed sector is in a packed data page or, if it was synced not long
 * ago, in a log page, which is laid out differently.  A read of several sectors
 * that begins in a data page must not take a log page for another one.
 */
/*
 * What ftl_blk.c does with the reads of many requests: ask where each sector is,
 * read the pages in one batch, take each sector out of its page.  That has to
 * give what an ordinary read gives.  With @flushed nothing is left in RAM, and
 * then only sectors in the log may be refused.
 */
struct gather_seen {
	u32 got, refused, in_log;	/* sectors; in_log: compressed into a log page */
};

static int gather_compare(struct env *e, bool flushed, struct gather_seen *seen)
{
	struct ftl *f = e->ftl;
	u32 lba[96], ppa[96], at[96], pgs[16], n = 0, npgs = 0, i, k, l = 0;
	u8 *buf = ftl_dma_alloc((size_t)16 * e->geo.page_size);

	CHECK(buf != NULL, "alloc");
	mutex_lock(&f->lock);
	for (i = 0; i < 96; i++) {
		u32 real = FTL_PPA_NONE;

		l = i % 6 ? l + 1 : rnd_below(e->nsec);	/* short runs, as files are */
		if (l >= e->nsec) {
			CHECK(!ftl_read_where(f, l, &ppa[n]), "sector %u of %u", l, e->nsec);
			continue;
		}
		CHECK(ftl_map_lookup(f, l, &real) == 0, "lookup %u", l);
		if (!ftl_read_where(f, l, &ppa[n])) {
			seen->refused++;
			if (real != FTL_PPA_NONE && ftl_ppa_is_comp(real) &&
			    f->bi[ftl_ppa_blk(f, real)].state == FTL_BS_LOG)
				seen->in_log++;
			CHECK(!flushed || (real != FTL_PPA_NONE &&
					   f->bi[ftl_ppa_blk(f, real)].state == FTL_BS_LOG),
			      "sector %u refused, ppa %x", l, real);
			continue;
		}
		CHECK(ppa[n] == real, "sector %u: %x, mapped to %x", l, ppa[n], real);
		if (real != FTL_PPA_NONE) {
			for (k = 0; k < npgs && pgs[k] != ftl_ppa_page(f, real); k++)
				;
			if (k == 16)
				continue;
			if (k == npgs)
				pgs[npgs++] = ftl_ppa_page(f, real);
			at[n] = k;
		}
		lba[n++] = l;
	}
	CHECK(ftl_nand_read_pages_vec(f, pgs, npgs, buf) == 0, "batch of %u", npgs);
	for (i = 0; i < n; i++) {
		if (ppa[i] == FTL_PPA_NONE)
			memset(e->rbuf, 0, e->geo.sec_size);
		else
			CHECK(ftl_read_decode(f, ppa[i], buf + (size_t)at[i] * e->geo.page_size,
					      e->rbuf) == 0, "sector %u, ppa %x", lba[i], ppa[i]);
		CHECK(decode(e, lba[i], e->rbuf) == (long)e->ver[lba[i]],
		      "sector %u: version %ld, not %u", lba[i],
		      decode(e, lba[i], e->rbuf), e->ver[lba[i]]);
	}
	mutex_unlock(&f->lock);
	ftl_dma_free(buf);
	seen->got += n;
	return 0;
}

/* A request's sectors in one call, with what ftl_blk.c makes of the request's flags. */
static int op_write_run(struct env *e, u32 lba, u32 n, bool cold, bool hot)
{
	static u8 buf[16 * 4096];
	u32 i;
	int ret;

	for (i = 0; i < n; i++)
		fill(e, lba + i, e->next_ver + i, buf + i * e->geo.sec_size);
	mutex_lock(&e->ftl->lock);
	ret = ftl_write_sectors(e->ftl, lba, n, buf, cold, hot);
	mutex_unlock(&e->ftl->lock);
	for (i = 0; i < n; i++) {
		pend_add(e, lba + i, e->next_ver);
		e->ver[lba + i] = e->next_ver++;
	}
	return ret;
}

static int t_gather(void)
{
	static const struct ftl_params all = {
		.memdelta_max = 1024, .log_max_blocks = 4, .write_batch = 4,
		.inline_defer = true, .compress = true, .comp_inline = true,
		.ext_log = true, .hotcold = true, .dualbus = true, .cbw_gc = true,
		.zero_elide = true, .fast_cksum = true, .varint_leaves = true,
		.inc_gc = true, .cascade_codec = true, .cdata_cache = true,
	};
	static const struct ftl_params plain = { .memdelta_max = 1024 };
	struct gather_seen seen = { 0 };
	u32 round, i;
	struct env e;

	for (round = 0; round < 2; round++) {
		CHECK(env_init(&e, 16384, 32, 48, 4096, round ? &plain : &all, 31 + round) == 0, "init");
		CHECK(do_format(&e) == 0, "format");
		e.comp_end = e.nsec / 2;
		for (i = 0; i < 12000; i++) {
			u32 r = rnd_below(100), lba = rnd_below(e.nsec), n = 1 + rnd_below(8);

			n = min(n, e.nsec - lba);
			if (r < 40) {
				CHECK(op_write_run(&e, lba, n, true, false) == 0, "cold write");
			} else if (r < 60) {
				for (; n--; lba++)
					CHECK(op_write(&e, lba) == 0, "write");
			} else if (r < 80) {	/* a small synced one: it goes into the log */
				CHECK(op_write_run(&e, lba, n, false, true) == 0, "hot write");
				CHECK(op_flush(&e) == 0, "flush");
				if (rnd_below(4) == 0)
					CHECK(gather_compare(&e, true, &seen) == 0, "op %u, synced", i);
			} else if (r < 84) {
				CHECK(op_trim(&e, lba, n) == 0, "trim");
			} else if (r < 90) {
				CHECK(op_flush(&e) == 0, "flush");
				CHECK(gather_compare(&e, true, &seen) == 0, "op %u, flushed", i);
			} else if (r < 99) {
				CHECK(gather_compare(&e, false, &seen) == 0, "op %u", i);
			} else {
				CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
				CHECK(gather_compare(&e, true, &seen) == 0, "op %u, mounted", i);
			}
		}
		CHECK(check_structure(&e) == 0, "structure");
		env_free(&e);
	}
	fprintf(stderr, "  gather: %u sectors right; refused %u, %u of them compressed into a log page\n",
		seen.got, seen.refused, seen.in_log);
	CHECK(seen.in_log > 200 && seen.got > 5 * seen.refused, "not the case to test");

	/* no L2P table: there is nowhere to look */
	CHECK(env_init(&e, 16384, 32, 48, 4096, &(struct ftl_params){ .no_l2p = true }, 5) == 0, "init");
	CHECK(do_format(&e) == 0 && op_write(&e, 1) == 0 && op_flush(&e) == 0, "no L2P");
	mutex_lock(&e.ftl->lock);
	CHECK(!ftl_read_where(e.ftl, 1, &i), "no L2P");
	mutex_unlock(&e.ftl->lock);
	env_free(&e);
	return 0;
}

/*
 * A commit of a big tree takes several blocks, and it can come in the middle of
 * a write that has just looked for free ones.  450 leaves at 32 pages a block
 * are about 14 blocks a commit; a volume of 5 GiB on the iPad has 2,000 leaves
 * at 128 pages, 16 blocks.  The volumes of the other tests need one or two.
 * The last two have data that compresses a little: that has a stream of its own.
 */
static const struct ftl_params big_all = {
	.memdelta_max = 2048, .log_max_blocks = 4, .write_batch = 4,
	.inline_defer = true, .compress = true, .comp_inline = true,
	.ext_log = true, .hotcold = true, .dualbus = true, .cbw_gc = true,
	.zero_elide = true, .pre_erase = true, .fast_cksum = true,
	.varint_leaves = true, .inc_gc = true, .cascade_codec = true,
	.cdata_cache = true,
};

static int big_tree_step(struct env *e)
{
	u32 r = rnd_below(1000), lba = rnd_below(e->nsec);
	int ret;

	if (r < 900)
		return op_write(e, lba);
	if (r < 940)
		return op_write_run(e, lba, min(1 + rnd_below(8), e->nsec - lba), r & 1, false);
	if (r < 960)
		return op_trim(e, lba, min(1 + rnd_below(6), e->nsec - lba));
	if (r < 990)
		return op_flush(e);
	mutex_lock(&e->ftl->lock);
	ret = ftl_maintain(e->ftl, r & 1);
	mutex_unlock(&e->ftl->lock);
	return ret;
}

static int t_big_tree(void)
{
	static const struct ftl_params plain = { .memdelta_max = 256 };
	static const struct ftl_params big_delta = { .memdelta_max = 4096 };
	/* compression starts at pages of 4 KiB; fixed-size entries make more leaves */
	static struct ftl_params all_small, bulk;
	static const struct ftl_params *const pars[] = { &plain, &big_delta, &big_all, &all_small, &bulk };
	u64 late[2] = { 0 };
	u32 k, i;

	all_small = big_all;
	all_small.memdelta_max = 320;
	all_small.varint_leaves = false;
	bulk = all_small;
	bulk.inc_gc = false;
	bulk.pre_erase = false;
	for (k = 0; k < ARRAY_SIZE(pars); k++) {
		u32 low = ~0U, commits = 0, most = 0;
		struct env e;
		u64 nodes;

		if (k < 3)
			CHECK(env_init(&e, 2048, 32, 400, 512, pars[k], 51 + k) == 0, "init");
		else
			CHECK(env_init(&e, 4096, 16, 1000, 1024, pars[k], 51 + k) == 0, "init");
		CHECK(do_format(&e) == 0, "format");
		if (k >= 3) {
			CHECK(e.ftl->cmax_slots, "compression is on");
			e.comp_end = e.nsec;
			e.comp_keep = 640;
			for (i = 0; i + 32 <= e.nsec; i += 32)
				CHECK(op_write_run(&e, i, 32, true, false) == 0, "fill");
		}
		for (i = 0; i < 100000; i++) {
			int ret;

			nodes = e.ftl->stats.prog_node;
			ret = big_tree_step(&e);
			CHECK(ret == 0, "volume %u, op %u: %d with %u free, %u in reserve", k, i, ret, e.ftl->nfree,
			      e.ftl->reserve);
			nodes = e.ftl->stats.prog_node - nodes;
			most = max(most, (u32)nodes);
			low = min(low, e.ftl->nfree);
		}
		commits = (u32)e.ftl->stats.commits;
		late[k >= 3] += e.ftl->stats.late_gc;
		CHECK(op_flush(&e) == 0 && verify_all(&e) == 0, "volume %u: data", k);
		CHECK(check_structure(&e) == 0, "volume %u: structure", k);
		fprintf(stderr, "  big_tree %u: %u sectors, %u commits, up to %u node pages in one write, %u free at least (reserve %u), GC %llu + %llu, %llu late\n",
			k, e.nsec, commits, most, low, e.ftl->reserve,
			(unsigned long long)e.ftl->stats.gc_data_blocks,
			(unsigned long long)e.ftl->stats.gc_node_blocks,
			(unsigned long long)e.ftl->stats.late_gc);
		CHECK(most > 3 * e.geo.ppb, "a commit that takes several blocks: %u pages", most);
		CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0, "remount");
		CHECK(verify_all(&e) == 0 && check_structure(&e) == 0, "volume %u after a remount", k);
		env_free(&e);
	}
	CHECK(late[0] && late[1], "the case to test came %llu times, compressed %llu",
	      (unsigned long long)late[0], (unsigned long long)late[1]);
	return 0;
}

/*
 * The power goes while such a write is making room: that is rare enough that a
 * cut at a random moment doesn't meet it, so these wait for it.
 */
static int t_crash_big_tree(void)
{
	static struct ftl_params all;
	struct env e;
	u32 k, i, v;
	int ret;

	all = big_all;
	all.memdelta_max = 320;
	all.varint_leaves = false;
	for (v = 0; v < 2; v++) {
		u32 cuts = 0;

		CHECK(env_init(&e, 4096, 16, 1000, 1024, &all, 61 + v) == 0, "init");
		CHECK(do_format(&e) == 0, "format");
		CHECK(e.ftl->cmax_slots, "compression is on");
		e.comp_end = v ? e.nsec : 0;
		e.comp_keep = 640;
		for (i = 0; i + 32 <= e.nsec; i += 32)
			CHECK(op_write_run(&e, i, 32, true, false) == 0, "fill");
		for (k = 0; k < 16; k++) {
			e.sim->cut_seen = e.ftl->stats.late_gc;
			e.sim->cut_then = rnd_below(k % 3 ? 20 : 200);
			e.sim->cut_watch = &e.ftl->stats.late_gc;
			for (i = 0; i < 30000; i++) {
				ret = big_tree_step(&e);
				CHECK(!ret || e.sim->dead, "volume %u, cut %u, op %u failed with the power on: %d", v, k, i,
				      ret);
				if (ret)
					break;
			}
			cuts += e.sim->dead;
			e.sim->cut_watch = NULL;
			do_crash(&e);
			ftl_sim_power_on(e.sim);
			CHECK(do_mount(&e) == 0, "volume %u, mount after cut %u", v, k);
			CHECK(verify_crash(&e) == 0, "volume %u, data after cut %u", v, k);
			CHECK(check_structure(&e) == 0, "volume %u, structure after cut %u", v, k);
		}
		CHECK(do_unmount(&e) == 0 && do_mount(&e) == 0 && verify_all(&e) == 0, "volume %u: remount", v);
		fprintf(stderr, "  crash_big_tree, %s: %u of 16 cuts while a write made room, %llu erases, %llu programs\n",
			v ? "compressed" : "raw", cuts, (unsigned long long)e.sim->nerase, (unsigned long long)e.sim->nprog);
		CHECK(cuts >= 12, "enough cuts where they are wanted: %u", cuts);
		env_free(&e);
	}
	return 0;
}

/* One page of a batch was corrected: its block is rewritten, the other fifteen are not. */
static int t_batch_flips(void)
{
	struct ftl_params par = { .memdelta_max = 1024 };
	u32 pgs[16], n = 0, i, k, marked, which;
	unsigned long long reads;
	struct env e;
	u8 *buf, *one;

	CHECK(env_init(&e, 16384, 16, 64, 4096, &par, 9) == 0 && do_format(&e) == 0, "init");
	for (i = 0; i < e.nsec * 3 / 4; i++)
		CHECK(op_write(&e, i) == 0, "write");
	CHECK(op_flush(&e) == 0, "flush");
	buf = ftl_dma_alloc(16 * 16384);
	one = ftl_dma_alloc(16384);
	CHECK(buf && one, "alloc");
	mutex_lock(&e.ftl->lock);
	for (i = 0; i < e.nsec * 3 / 4 && n < 16; i++) {	/* sixteen blocks */
		u32 ppa;

		CHECK(ftl_map_lookup(e.ftl, i, &ppa) == 0 && ppa != FTL_PPA_NONE, "lookup");
		for (k = 0; k < n && pgs[k] / 16 != ftl_ppa_blk(e.ftl, ppa); k++)
			;
		if (k == n)
			pgs[n++] = ftl_ppa_page(e.ftl, ppa);
	}
	CHECK(n == 16, "%u blocks", n);
	for (which = 0; which < 16; which++) {
		e.sim->flip_page = pgs[which];
		CHECK(ftl_nand_read_pages_vec(e.ftl, pgs, 16, buf) == 0, "batch");
		for (marked = 0, i = 0; i < e.geo.nblocks; i++)
			marked += !!(e.ftl->bi[i].flags & FTL_BF_SCRUB);
		CHECK(marked == 1 && e.ftl->bi[pgs[which] / 16].flags & FTL_BF_SCRUB,
		      "page %u corrected: %u blocks marked", which, marked);
		/* until it has been rewritten, reading it costs no more than any other */
		reads = e.ftl->stats.reads;
		CHECK(ftl_nand_read_pages_vec(e.ftl, pgs, 16, buf) == 0, "batch");
		CHECK(e.ftl->stats.reads - reads == 16, "%llu reads", e.ftl->stats.reads - reads);
		e.sim->flip_page = 0xffffffffU;
		for (i = 0; i < 16; i++) {
			CHECK(ftl_nand_read(e.ftl, pgs[i], 0, one, 16384) == 0, "read");
			CHECK(!memcmp(one, buf + i * 16384, 16384), "page %u differs", i);
		}
		e.ftl->bi[pgs[which] / 16].flags &= ~FTL_BF_SCRUB;
	}
	CHECK(e.ftl->stats.scrub_marks == 16, "%llu marks", (unsigned long long)e.ftl->stats.scrub_marks);
	mutex_unlock(&e.ftl->lock);
	ftl_dma_free(buf);
	ftl_dma_free(one);
	env_free(&e);
	return 0;
}

static int t_batch_read_log(void)
{
	struct ftl_geo geo;
	struct ftl_params par = {
		.memdelta_max = 1024, .log_max_blocks = 4, .write_batch = 4,
		.inline_defer = true, .compress = true, .comp_inline = true,
		.ext_log = true, .hotcold = true, .dualbus = true,
		.cbw_gc = true, .zero_elide = true, .fast_cksum = true,
		.varint_leaves = true, .inc_gc = true, .cascade_codec = true,
		.cdata_cache = true,
	};
	static const u32 hot[] = { 5, 9, 10, 31 };
	static u8 model[64 * 4096], got[64 * 4096];
	struct ftl_sim *sim;
	struct ftl *f;
	u32 i, n, round;

	CHECK(ftl_geo_init(&geo, 16384, 32, 48, 4096) == 0, "geo");
	sim = ftl_sim_create(16384, 32, 48, 77);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	CHECK(sim && f, "create");
	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format");
	for (i = 0; i < 64; i++)
		fill_v6_sector(model + i * 4096, 4096, i, 1, i % 3);
	CHECK(ftl_write_sectors(f, 0, 64, model, true, false) == 0, "bulk");
	CHECK(ftl_flush(f) == 0, "flush");
	for (i = 0; i < ARRAY_SIZE(hot); i++) {
		fill_v6_sector(model + hot[i] * 4096, 4096, hot[i], 2, i % 3);
		CHECK(ftl_write_sectors(f, hot[i], 1, model + hot[i] * 4096,
					false, true) == 0, "small %u", hot[i]);
	}
	CHECK(ftl_flush(f) == 0, "flush");

	for (round = 0; round < 2; round++) {	/* again after a power cut */
		for (i = 0; !round && i < 64; i++) {	/* (mounting empties the log) */
			u32 ppa = FTL_PPA_NONE, st;
			bool is_hot = i == 5 || i == 9 || i == 10 || i == 31;

			CHECK(ftl_map_lookup(f, i, &ppa) == 0 && ppa != FTL_PPA_NONE, "map %u", i);
			st = f->bi[ftl_ppa_blk(f, ppa)].state;
			CHECK(ftl_ppa_is_comp(ppa) && (st == FTL_BS_LOG) == is_hot,
			      "sector %u: ppa %x in state %u: not the case to test", i, ppa, st);
		}
		for (i = 0; i < 64; i++)
			for (n = 1; n <= 64 - i; n++) {
				int ret = ftl_read_sectors(f, i, n, got);

				CHECK(ret == 0, "round %u: read %u+%u: %d", round, i, n, ret);
				CHECK(!memcmp(got, model + i * 4096, (size_t)n * 4096),
				      "round %u: %u+%u differs", round, i, n);
			}
		if (!round) {
			mutex_unlock(&f->lock);
			ftl_destroy(f);
			f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
			CHECK(f != NULL, "recreate");
			mutex_lock(&f->lock);
			CHECK(ftl_mount(f) == 0, "mount");
		}
	}
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);
	return 0;
}

static int t_v6_crash_sweep(void)
{
	struct ftl_geo geo;
	struct ftl_params par = {
		.memdelta_max = 512,
		.log_max_blocks = 3,
		.write_batch = 4,
		.inline_defer = true,
		.compress = true,
		.comp_inline = true,
		.ext_log = true,
		.hotcold = true,
		.dualbus = true,
		.cbw_gc = true,
		.zero_elide = true,
		.pre_erase = true,
		.fast_cksum = true,
		.varint_leaves = true,
		.inc_gc = true,
		.cascade_codec = true,
		.cdata_cache = true,
	};
	struct ftl_sim *sim;
	struct ftl *f;
	u32 total_ops, cut, nsec = 0, step, i, keys = 0;
	u8 *durable, *staged, *blk, *tmp, *dirty_since_flush;

	CHECK(ftl_geo_init(&geo, 16384, 32, 48, 4096) == 0, "geo");
	sim = ftl_sim_create(16384, 32, 48, 602);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format dry");
	nsec = f->user_sectors;
	blk = malloc(8 * 4096);
	tmp = malloc(4096);
	durable = calloc(nsec, 4096);
	staged = calloc(nsec, 4096);
	dirty_since_flush = calloc(nsec, 1);
	CHECK(blk && tmp && durable && staged && dirty_since_flush, "alloc");

	for (step = 0; step < 30; step++) {
		u32 base = (step * 17) % (nsec - 16);

		for (i = 0; i < 6; i++)
			fill_v6_sector(blk + (size_t)i * 4096, 4096, base + i,
				       step + 1, (int)((step + i) % 4));
		CHECK(ftl_write_sectors(f, base, 6, blk, (step % 3) != 0,
					(step % 3) == 0) == 0, "dry wr");
		if ((step % 5) == 4)
			CHECK(ftl_trim(f, (base + 2) % (nsec - 4), 4) == 0, "dry trim");
		if ((step % 2) == 0)
			CHECK(ftl_flush(f) == 0, "dry flush");
		if ((step % 4) == 3)
			CHECK(ftl_maintain(f, true) == 0, "dry maint");
	}
	CHECK(ftl_flush(f) == 0, "dry final flush");
	total_ops = (u32)sim->ops;
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);

	for (cut = 1; cut <= total_ops; cut++) {
		int ret = 0;

		sim = ftl_sim_create(16384, 32, 48, 602);
		f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		mutex_lock(&f->lock);
		CHECK(ftl_format(f) == 0, "format cut %u", cut);
		memset(durable, 0, (size_t)nsec * 4096);
		memset(staged, 0, (size_t)nsec * 4096);
		memset(dirty_since_flush, 0, nsec);
		ftl_sim_cut_after(sim, cut);
		for (step = 0; step < 30 && !ret; step++) {
			u32 base = (step * 17) % (nsec - 16);

			for (i = 0; i < 6; i++) {
				fill_v6_sector(blk + (size_t)i * 4096, 4096,
					       base + i, step + 1,
					       (int)((step + i) % 4));
				memcpy(staged + (size_t)(base + i) * 4096,
				       blk + (size_t)i * 4096, 4096);
				dirty_since_flush[base + i] = 1;
			}
			ret = ftl_write_sectors(f, base, 6, blk, (step % 3) != 0,
						(step % 3) == 0);
			if (!ret && (step % 5) == 4) {
				u32 tb = (base + 2) % (nsec - 4);

				for (i = 0; i < 4; i++) {
					memset(staged + (size_t)(tb + i) * 4096, 0, 4096);
					dirty_since_flush[tb + i] = 1;
				}
				ret = ftl_trim(f, tb, 4);
			}
			if (!ret && (step % 2) == 0) {
				ret = ftl_flush(f);
				if (!ret) {
					memcpy(durable, staged, (size_t)nsec * 4096);
					memset(dirty_since_flush, 0, nsec);
				}
			}
			if (!ret && (step % 4) == 3)
				ret = ftl_maintain(f, true);
		}
		if (!ret) {
			ret = ftl_flush(f);
			if (!ret) {
				memcpy(durable, staged, (size_t)nsec * 4096);
				memset(dirty_since_flush, 0, nsec);
			}
		}
		mutex_unlock(&f->lock);
		ftl_destroy(f);

		ftl_sim_power_on(sim);
		f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		mutex_lock(&f->lock);
		CHECK(ftl_mount(f) == 0, "v6 recover cut %u/%u", cut, total_ops);
		CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0,
		      "v6 structure cut %u", cut);
		for (i = 0; i < nsec; i++) {
			CHECK(ftl_read_sector(f, i, tmp) == 0, "v6 read %u cut %u", i, cut);
			if (!dirty_since_flush[i]) {
				CHECK(memcmp(tmp, durable + (size_t)i * 4096, 4096) == 0,
				      "v6 durable mismatch lba %u at cut %u", i, cut);
			}
		}
		mutex_unlock(&f->lock);
		ftl_destroy(f);
		ftl_sim_destroy(sim);
	}
	fprintf(stderr, "  v6_crash_sweep: %u/%u cut points recovered cleanly\n",
		total_ops, total_ops);
	free(tmp);
	free(blk);
	free(durable);
	free(staged);
	free(dirty_since_flush);
	return 0;
}

/*
 * Batched multi-page FTL_CST_USER + FTL_CST_GC verification:
 * - ppb=16 (15 usable pages/block, not divisible by 4) forces block-boundary
 *   batch splits on every block transition.
 * - Tests mid-batch staged reads, mid-batch overwrites of earlier staged pages,
 *   full-page drop compaction (dropping every slot of a middle staged page),
 *   bus-alternating block opens, and full remount data integrity.
 */
static int t_v6_cstream_batch(void)
{
	struct ftl_geo geo;
	struct ftl_params par = {
		.memdelta_max = 1024,
		.op_percent = 25,
		.write_batch = 4,
		.compress = true,
		.comp_inline = true,
		.ext_log = true,
		.hotcold = true,
		.dualbus = true,
		.cbw_gc = true,
		.zero_elide = true,
		.pre_erase = true,
		.fast_cksum = true,
		.varint_leaves = true,
		.inc_gc = true,
		.cascade_codec = true,
		.cdata_cache = true,
	};
	struct ftl_sim *sim;
	struct ftl *f;
	u8 *expected, *tmp, *wbuf;
	u32 nsec, i, keys = 0;

	CHECK(ftl_geo_init(&geo, 16384, 16, 48, 4096) == 0, "geo");
	sim = ftl_sim_create(16384, 16, 48, 603);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	CHECK(f != NULL, "create");

	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format");
	nsec = f->user_sectors;
	expected = calloc(nsec, 4096);
	wbuf = malloc(4096);
	tmp = malloc(4096);
	CHECK(expected && wbuf && tmp, "alloc");

	/* Phase 1: stream compressible sectors across multiple blocks (ppb-1 = 15) */
	for (i = 0; i < 320 && i < nsec; i++) {
		fill_v6_sector(wbuf, 4096, i, 1, (int)(i % 3));	/* CONST/ZTRIM/LZ4 */
		memcpy(expected + (size_t)i * 4096, wbuf, 4096);
		CHECK(ftl_write_sectors(f, i, 1, wbuf, true, false) == 0, "wr1 %u", i);
	}
	CHECK(f->stats.batch_progs > 0, "compressed batch writes active (%llu)",
	      (unsigned long long)f->stats.batch_progs);
	CHECK(f->stats.batch_prog_pgs >= 8, "compressed batch pages >= 8 (%llu)",
	      (unsigned long long)f->stats.batch_prog_pgs);
	CHECK(ftl_flush(f) == 0, "flush1");

	/* Phase 2: stage ~3 compressed pages in RAM (without triggering 4-page flush),
	 * verify staged reads across pages, overwrite a slot in pg[0], and trim ALL
	 * slots of pg[1] to exercise live-page compaction in ftl_cstream_program(). */
	{
		u32 base = 320;
		u32 p0_end = 0, p1_start = 0, p1_end = 0;

		for (i = 0; i < 48 && base + i < nsec; i++) {
			fill_v6_sector(wbuf, 4096, base + i, 2, 2); /* LZ4 (~1-2 KiB) */
			memcpy(expected + (size_t)(base + i) * 4096, wbuf, 4096);
			CHECK(ftl_write_sectors(f, base + i, 1, wbuf, true, false) == 0,
			      "stage %u", i);
			if (!p0_end && f->cst[FTL_CST_USER].cur_pg == 1) {
				p0_end = i;
				p1_start = i;
			} else if (p1_start && !p1_end && f->cst[FTL_CST_USER].cur_pg == 2) {
				p1_end = i;
				break;
			}
		}
		CHECK(f->cst[FTL_CST_USER].cur_pg == 2 && p1_end > p1_start,
		      "staged 3 compressed pages (cur_pg=%u p1=%u..%u)",
		      f->cst[FTL_CST_USER].cur_pg, p1_start, p1_end);

		/* Read back staged sectors across pg[0], pg[1], pg[2] */
		for (i = 0; i <= p1_end; i++) {
			CHECK(ftl_read_sector(f, base + i, tmp) == 0, "staged rd %u", i);
			CHECK(memcmp(tmp, expected + (size_t)(base + i) * 4096, 4096) == 0,
			      "staged data %u", i);
		}

		/* Overwrite sector 0 (sitting in pg[0]) */
		fill_v6_sector(wbuf, 4096, base, 99, 1); /* ZTRIM */
		memcpy(expected + (size_t)base * 4096, wbuf, 4096);
		CHECK(ftl_write_sectors(f, base, 1, wbuf, true, false) == 0, "ovw pg0");

		/* Trim EVERY sector in pg[1] so pg[1] becomes 100% dead */
		for (i = p1_start; i < p1_end; i++)
			memset(expected + (size_t)(base + i) * 4096, 0, 4096);
		CHECK(ftl_trim(f, base + p1_start, p1_end - p1_start) == 0, "trim pg1");

		/* Flush compacted batch (pg[0] + pg[2] live, pg[1] dropped) */
		CHECK(ftl_flush(f) == 0, "flush2");
	}

	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0,
	      "post-batch check");
	for (i = 0; i < nsec; i++) {
		CHECK(ftl_read_sector(f, i, tmp) == 0, "rd live %u", i);
		CHECK(memcmp(tmp, expected + (size_t)i * 4096, 4096) == 0,
		      "live mismatch %u", i);
	}
	mutex_unlock(&f->lock);
	ftl_destroy(f);

	/* Remount and verify every sector + invariants from flash */
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	CHECK(f != NULL, "recreate");
	mutex_lock(&f->lock);
	CHECK(ftl_mount(f) == 0, "remount");
	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0,
	      "remount check");
	for (i = 0; i < nsec; i++) {
		CHECK(ftl_read_sector(f, i, tmp) == 0, "rd remount %u", i);
		CHECK(memcmp(tmp, expected + (size_t)i * 4096, 4096) == 0,
		      "remount mismatch %u", i);
	}
	fprintf(stderr, "  v6_cstream_batch: comp_pages=%llu batch_wr=%llu/%llu keys=%u\n",
		(unsigned long long)f->stats.comp_pages,
		(unsigned long long)f->stats.batch_progs,
		(unsigned long long)f->stats.batch_prog_pgs, keys);
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);
	free(expected);
	free(wbuf);
	free(tmp);
	return 0;
}

struct tdef {
	const char *name;
	int (*fn)(void);
};

static int t_random_small(void)
{
	struct ftl_params par = { .node_cap = 16, .memdelta_max = 256,
				  .user_sectors = 1500, .log_max_blocks = 3 };

	return t_random(2048, 32, 96, 512, &par, 40000, 21);
}

static int t_random_spp1(void)
{
	struct ftl_params par = { .memdelta_max = 300 };

	return t_random(4096, 32, 96, 4096, &par, 40000, 22);
}

static int t_random_ipad(void)
{
	/* the iPad's shape: 16 KiB pages, 4 KiB sectors, real fan-out */
	struct ftl_params par = { .memdelta_max = 2048 };

	return t_random(16384, 64, 48, 4096, &par, 60000, 23);
}

static const struct crash_cfg crash_small = {
	.page = 2048, .ppb = 16, .nblk = 64, .sec = 512,
	.par = { .node_cap = 16, .memdelta_max = 200, .user_sectors = 600,
		 .log_max_blocks = 3 },
	.nops = 3000, .seed = 31,
};

static const struct crash_cfg crash_spp1 = {
	.page = 2048, .ppb = 16, .nblk = 64, .sec = 2048,
	.par = { .memdelta_max = 160, .log_max_blocks = 2 },
	.nops = 3000, .seed = 32,
};

/* wear levelling on a hair trigger: the workload relocates cold blocks */
static const struct crash_cfg crash_wl = {
	.page = 2048, .ppb = 16, .nblk = 64, .sec = 512,
	.par = { .node_cap = 16, .memdelta_max = 200, .user_sectors = 600,
		 .log_max_blocks = 3, .wl_spread = 1 },
	.nops = 12000, .seed = 33, .hot = 60,
};

/*
 * Cut at every program/erase inside the workload steps that moved a cold
 * block (static wear levelling), and nowhere else: a plain sweep of this
 * workload would be ~5,000 cut points of mostly user writes.
 */
static int t_crash_sweep_wl(void)
{
	const struct crash_cfg *c = &crash_wl;
	u64 lo[16], hi[16], base, o0, m0;
	u32 i, nr = 0, runs = 0, k;
	struct env e;
	s64 cut;

	CHECK(env_init(&e, c->page, c->ppb, c->nblk, c->sec, &c->par, c->seed) == 0,
	      "init");
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < e.nsec; i++)
		CHECK(op_write(&e, i) == 0, "cold fill");
	CHECK(op_flush(&e) == 0, "cold fill flush");
	e.hot = c->hot;
	base = e.sim->ops;	/* crash_once() arms the cut here */
	for (i = 0; i < c->nops; i++) {
		o0 = e.sim->ops;
		m0 = e.ftl->stats.wl_moves;
		CHECK(workload_step(&e, i) == 0, "op %u", i);
		if (e.ftl->stats.wl_moves != m0 && nr < ARRAY_SIZE(lo)) {
			lo[nr] = o0 - base;
			hi[nr] = e.sim->ops - base;
			nr++;
		}
	}
	fprintf(stderr, "  %llu wear-levelling moves in %u steps (%llu erases)\n",
		(unsigned long long)e.ftl->stats.wl_moves, nr,
		(unsigned long long)e.ftl->stats.erases);
	env_free(&e);
	CHECK(nr >= 5, "only %u wear-levelling steps to cut", nr);
	for (k = 0; k < nr; k++) {
		for (cut = lo[k]; cut <= (s64)hi[k]; cut++) {
			if (crash_once(c, cut, -1, NULL))
				return -1;
			runs++;
		}
	}
	fprintf(stderr, "  crash sweep inside wear levelling: %u cut points\n", runs);
	return 0;
}

static int t_crash_sweep_small(void)
{
	return t_crash_sweep(&crash_small, 1, 0);
}

static int t_crash_sweep_mount(void)
{
	return t_crash_sweep(&crash_small, 3, 1);
}

static int t_crash_sweep_spp1(void)
{
	return t_crash_sweep(&crash_spp1, 1, 0);
}

static int t_crash_long_small(void)
{
	return t_crash_long(&crash_small, 300);
}

static int t_crash_long_spp1(void)
{
	return t_crash_long(&crash_spp1, 300);
}

/*
 * The iPad's power-loss rounds on one volume: workload, crash, replay mount,
 * verify, a burst of writes (ext4's journal replay), clean unmount (commit),
 * mount again and verify everything, then the next round. On the device,
 * round 6 lost data across exactly this unmount/mount after a 14,262-entry
 * replay; the small configs above never replay more than a few hundred.
 */
static int t_crash_cycle(const struct crash_cfg *c, u32 rounds, u32 post_ops)
{
	struct env e;
	u32 k, i;
	u64 replayed, rmax = 0;
	int ret;

	CHECK(env_init(&e, c->page, c->ppb, c->nblk, c->sec, &c->par, c->seed) == 0,
	      "init");
	CHECK(do_format(&e) == 0, "format");
	for (k = 0; k < rounds; k++) {
		ftl_sim_cut_after(e.sim, 1 + rnd_below(c->nops));
		for (i = 0; i < 40 * c->nops; i++) {
			ret = workload_step(&e, i);
			if (ret == -EBADMSG)
				CHECK(0, "live mismatch, round %u", k);
			CHECK(!ret || e.sim->dead, "round %u, op %u failed with the power on: %d", k, i, ret);
			if (ret)
				break;
		}
		do_crash(&e);
		ftl_sim_power_on(e.sim);
		ret = do_mount(&e);
		CHECK(ret == 0, "mount after crash %u: %d", k, ret);
		replayed = e.ftl->stats.replayed;
		rmax = max(rmax, replayed);
		CHECK(verify_crash(&e) == 0, "round %u: crash model (replayed %llu)",
		      k, (unsigned long long)replayed);
		CHECK(check_structure(&e) == 0, "round %u: structure after the crash mount", k);
		for (i = 0; i < post_ops; i++) {
			ret = workload_step(&e, i);
			CHECK(ret == 0, "round %u: post-crash op %u: %d", k, i, ret);
		}
		CHECK(do_unmount(&e) == 0, "round %u: clean unmount", k);
		CHECK(do_mount(&e) == 0, "round %u: remount", k);
		CHECK(verify_all(&e) == 0, "round %u: verify after the clean remount (replayed %llu at the crash mount)",
		      k, (unsigned long long)replayed);
		CHECK(check_structure(&e) == 0, "round %u: structure after the clean remount", k);
	}
	fprintf(stderr, "  crash cycle: %u rounds, largest replay %llu entries, %llu erases, %llu programs\n",
		rounds, (unsigned long long)rmax, (unsigned long long)e.sim->nerase,
		(unsigned long long)e.sim->nprog);
	env_free(&e);
	return 0;
}

/* the iPad's raw partition and module defaults: 128 x 128 x 16 KiB, 4 KiB sectors */
static const struct crash_cfg crash_ipad = {
	.page = 16384, .ppb = 128, .nblk = 128, .sec = 4096,
	.par = { .memdelta_max = 16384 },
	.nops = 6000, .seed = 33,
};

static int t_crash_cycle_ipad(void)
{
	return t_crash_cycle(&crash_ipad, 12, 3000);
}

/* replays close to memdelta_max, so the first commits after recovery are forced by it */
static const struct crash_cfg crash_ipad_tight = {
	.page = 16384, .ppb = 128, .nblk = 128, .sec = 4096,
	.par = { .memdelta_max = 4096 },
	.nops = 3000, .seed = 34,
};

static int t_crash_cycle_tight(void)
{
	return t_crash_cycle(&crash_ipad_tight, 25, 2500);
}

/*
 * A batch of staged raw pages can cross the end of the open block.  Room for
 * the block that needs has to be made first: without that the allocation fails
 * with -ENOSPC whenever the free blocks are down to the reserve, although GC
 * could free plenty (half of the volume is never written here).
 */
static int t_v6_batch_space(void)
{
	struct ftl_params par = {
		.memdelta_max = 4096,
		.op_percent = 7,
		.inline_defer = true,
		.compress = true,
		.comp_inline = true,
		.ext_log = true,
		.hotcold = true,
		.dualbus = true,
		.cbw_gc = true,
		.zero_elide = true,
		.pre_erase = true,
		.write_batch = 4,
		.fast_cksum = true,
		.varint_leaves = true,
		.inc_gc = true,
		.cascade_codec = true,
		.cdata_cache = true,
	};
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	u32 nsec, i, op, n, lba, *ver;
	u8 *buf, *want;
	int ret;

	CHECK(ftl_geo_init(&geo, 16384, 32, 96, 4096) == 0, "geo");
	sim = ftl_sim_create(16384, 32, 96, 77);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	CHECK(f != NULL, "create");
	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format");
	nsec = f->user_sectors / 2;
	ver = calloc(nsec, sizeof(*ver));
	buf = malloc(330 * 4096);
	want = malloc(4096);
	CHECK(ver && buf && want, "alloc");
	for (op = 1; op <= 400; op++) {
		n = 5 + rnd_below(325);
		lba = rnd_below(nsec - n);
		for (i = 0; i < n; i++) {
			ver[lba + i] = op;
			fill_v4_sector(buf + (size_t)i * 4096, 4096, lba + i, op, 2);
		}
		ret = ftl_write_sectors(f, lba, n, buf, true, false);
		CHECK(ret == 0, "op %u: write %u+%u: %d, %u blocks free, reserve %u",
		      op, lba, n, ret, f->nfree, f->reserve);
		if (rnd_below(2)) {
			ret = ftl_flush(f);
			CHECK(ret == 0, "op %u: flush: %d, %u blocks free, reserve %u",
			      op, ret, f->nfree, f->reserve);
		}
		if (!rnd_below(4)) {	/* a journal commit */
			lba = rnd_below(64);
			ver[lba] = op;
			fill_v4_sector(buf, 4096, lba, op, 2);
			ret = ftl_write_sectors(f, lba, 1, buf, false, true);
			CHECK(ret == 0 && ftl_flush(f) == 0, "op %u: small write: %d", op, ret);
		}
	}
	for (i = 0; i < nsec; i++) {
		CHECK(ftl_read_sectors(f, i, 1, buf) == 0, "read %u", i);
		if (!ver[i])
			continue;
		fill_v4_sector(want, 4096, i, ver[i], 2);
		CHECK(memcmp(buf, want, 4096) == 0, "sector %u is not what op %u wrote", i, ver[i]);
	}
	CHECK(sim->violations == 0, "%llu violations", (unsigned long long)sim->violations);
	CHECK(sim->nerase > 96, "went round the flash only %llu/96 times", (unsigned long long)sim->nerase);
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);
	free(ver);
	free(buf);
	free(want);
	return 0;
}

/* ---- a commit inside GC, and GC inside a flush --------------------------------- */

/*
 * The streams commit at the watermarks, so GC can commit while it copies a
 * block, and so can whatever makes room by GC. That commit reads log pages into
 * pg_b, writes out and empties the user stream's staged slots, and sorts and
 * resets memdelta: nobody up the call chain may go on with a page, a slot count
 * or a memdelta entry from before.
 *
 * Every case builds the same volume each time: blocks of old data with holes,
 * and small synced writes that are live only in the log. Then the commit
 * watermark is put where the commit falls inside the operation under test.
 */
enum { NC_GC, NC_STEP, NC_WL, NC_FLUSH, NC_PRE_EVAC };

enum { NC_RAW, NC_COMP, NC_COMP_OFF };	/* old data; OFF: mounted with compress=0 since */
#define NC_NO_COMMIT	1000		/* slack: GC, but no commit */

struct nc_case {
	const char *name;
	int op, data;
	u32 keep;		/* sectors that stay live in a page of old data */
	u32 batch;		/* write_batch */
	u32 nlog;		/* sectors live in the log */
	u32 nsync;		/* ... after this many synced writes */
	u32 slack;		/* memdelta entries left until the watermark */
};

static const struct nc_case nc_gc[] = {
	{ "GC, raw block", NC_GC, NC_RAW, 3, 4, 50, 90, 0 },
	{ "GC, compressed block", NC_GC, NC_COMP, 10, 4, 50, 90, 0 },
	{ "GC, compressed block, compress=0", NC_GC, NC_COMP_OFF, 3, 4, 50, 90, 0 },
	{ "GC step, raw block", NC_STEP, NC_RAW, 3, 1, 50, 90, 1 },
	{ "GC step, compressed block", NC_STEP, NC_COMP, 10, 1, 50, 90, 1 },
	{ "GC step, compressed block, compress=0", NC_STEP, NC_COMP_OFF, 3, 1, 50, 90, 1 },
	{ "wear levelling, raw block", NC_WL, NC_RAW, 3, 4, 50, 90, 0 },
	{ "wear levelling, compressed block", NC_WL, NC_COMP, 10, 4, 50, 90, 0 },
};
static const struct nc_case nc_flush[] = {
	{ "flush of 13 sectors", NC_FLUSH, NC_RAW, 3, 4, 40, 40, 1 },
};
static const struct nc_case nc_pre_evac[] = {
	{ "pre-evacuation, 1-page batches", NC_PRE_EVAC, NC_RAW, 3, 1, 62, 62, 1 },
	{ "pre-evacuation, 2-page batches", NC_PRE_EVAC, NC_RAW, 3, 2, 62, 62, 1 },
	{ "pre-evacuation, compress=0", NC_PRE_EVAC, NC_COMP_OFF, 1, 1, 62, 62, NC_NO_COMMIT },
};

#define NC_LOG_LBA	1000	/* the synced writes */
#define NC_NEW_LBA	1100	/* written, not flushed yet */

static int nc_build(struct env *e, const struct nc_case *c)
{
	struct ftl_params par = {
		.memdelta_max = 1024, .write_batch = c->batch,
		.user_sectors = NC_NEW_LBA + 100,
		.inline_defer = true, .compress = true, .comp_inline = true,
		.ext_log = true, .hotcold = true, .dualbus = true,
		.cbw_gc = true, .zero_elide = true, .pre_erase = true,
		.fast_cksum = true, .varint_leaves = true, .inc_gc = true,
		.cascade_codec = true, .cdata_cache = true,
	};
	u32 i, n = c->data == NC_RAW ? 6 * 15 * 4 : 4 * 15 * 16;	/* whole blocks */
	struct ftl *f;

	CHECK(env_init(e, 16384, 16, 64, 4096, &par, 91) == 0, "init");
	e->comp_end = c->data == NC_RAW ? 0 : n;
	CHECK(do_format(e) == 0, "format");
	for (i = 0; i < n; i++)
		CHECK(op_write(e, i) == 0, "old data %u", i);
	CHECK(op_flush(e) == 0, "flush");
	/*
	 * Holes such that the batches of a GC stream end inside a source page.
	 * Of the raw pages (four sectors) only every other one stays, so that GC
	 * reads them one by one and not through rbuf. A compressed page has 16
	 * sectors; after a mount GC takes such a block only once it is emptier
	 * than a raw one.
	 */
	for (i = 0; i < n; i++)
		if (c->data == NC_RAW ? (i / 4) % 2 || i % 4 >= c->keep : i % 16 >= c->keep)
			CHECK(op_trim(e, i, 1) == 0, "hole %u", i);
	CHECK(op_flush(e) == 0 && commit_now(e) == 0, "commit");
	if (c->data == NC_COMP_OFF) {
		CHECK(do_unmount(e) == 0, "unmount");
		e->par.compress = false;
		CHECK(do_mount(e) == 0, "mount with compress=0");
	}
	f = e->ftl;
	mutex_lock(&f->lock);
	for (i = 0; i < e->geo.nblocks; i++)	/* leave GC only the old data */
		if (f->bi[i].state == FTL_BS_CLOSED && f->bi[i].kind == FTL_BK_NODE)
			CHECK(ftl_gc_block(f, i) == 0, "GC of node block %u", i);
	mutex_unlock(&f->lock);

	/* highest lba first: sorting memdelta moves every entry */
	for (i = 0; i < c->nsync; i++) {
		CHECK(op_write(e, NC_LOG_LBA + (c->nsync - 1 - i) % c->nlog) == 0,
		      "small write %u", i);
		if (i % 3 == 2 || i + 1 == c->nsync)
			CHECK(op_flush(e) == 0, "sync %u", i);
	}
	CHECK(live_in_log(e) == c->nlog, "%u sectors live in the log", live_in_log(e));
	if (c->nsync > c->nlog)		/* the commit has to read log pages */
		CHECK(f->ic_arena_pos + 4096 > f->ic_arena_size,
		      "the inline cache still has room");
	if (c->op == NC_FLUSH)
		for (i = 0; i < 13; i++)
			CHECK(op_write(e, NC_NEW_LBA + i) == 0, "staged %u", i);
	if (c->op == NC_WL) {
		for (i = 0; i < e->geo.nblocks && f->bi[i].state != FTL_BS_FREE; i++)
			;
		CHECK(i < e->geo.nblocks, "a free block");
		f->bi[i].ec += 50;	/* something to level */
	} else if (c->op == NC_STEP) {
		f->reserve = f->nfree - 4;	/* the worker starts to collect */
	} else if (c->op != NC_GC) {
		f->reserve = f->nfree - 1;	/* as on a full volume */
	}
	CHECK(!ftl_need_commit(f), "a commit is due already");
	f->md_hiwat = f->md.n + c->slack;
	return 0;
}

static int nc_op(struct env *e, const struct nc_case *c)
{
	struct ftl *f = e->ftl;
	u64 blocks = f->stats.gc_data_blocks;
	u32 i;
	int ret;

	if (c->op == NC_FLUSH)
		return op_flush(e);
	mutex_lock(&f->lock);
	switch (c->op) {
	case NC_GC:
		ret = ftl_gc_one(f);
		break;
	case NC_WL:
		ret = ftl_wear_level(f, 8);
		break;
	default:		/* the background worker, until it has emptied a block */
		for (i = 0, ret = 0; i < 16 && !ret && f->stats.gc_data_blocks == blocks; i++)
			ret = ftl_maintain(f, false);
	}
	mutex_unlock(&f->lock);
	return ret;
}

static int nc_check(struct env *e, const struct nc_case *c, s64 cut, int tear, u32 *nops)
{
	u64 commits, moved, nodes, ops;
	u32 i;
	int ret;

	CHECK(nc_build(e, c) == 0, "%s: setup", c->name);
	commits = e->ftl->stats.commits;
	moved = e->ftl->stats.gc_moved;
	nodes = e->ftl->stats.gc_node_blocks;	/* GC of those commits on its own */
	ops = e->sim->ops;
	e->sim->tear_mode = tear;
	ftl_sim_cut_after(e->sim, cut);
	ret = nc_op(e, c);
	if (cut < 0) {
		CHECK(ret == 0, "%s: %d", c->name, ret);
		CHECK((e->ftl->stats.commits > commits) == (c->slack != NC_NO_COMMIT) &&
		      e->ftl->stats.gc_moved > moved && e->ftl->stats.gc_node_blocks == nodes,
		      "%s: %llu commits, %llu sectors moved, %llu node blocks", c->name,
		      (unsigned long long)(e->ftl->stats.commits - commits),
		      (unsigned long long)(e->ftl->stats.gc_moved - moved),
		      (unsigned long long)(e->ftl->stats.gc_node_blocks - nodes));
		CHECK(verify_all(e) == 0, "%s: data", c->name);
		CHECK(check_structure(e) == 0, "%s: structure", c->name);
		*nops = (u32)(e->sim->ops - ops);
	}
	do_crash(e);
	ftl_sim_power_on(e->sim);
	CHECK(do_mount(e) == 0, "%s: mount, cut %lld/%d", c->name, (long long)cut, tear);
	CHECK(verify_crash(e) == 0, "%s: data, cut %lld/%d", c->name, (long long)cut, tear);
	CHECK(check_structure(e) == 0, "%s: structure, cut %lld/%d", c->name,
	      (long long)cut, tear);
	/* and it goes on working */
	for (i = 0; i < 40; i++)
		CHECK(op_write(e, NC_LOG_LBA + rnd_below(120)) == 0, "write");
	CHECK(op_flush(e) == 0 && verify_all(e) == 0, "%s: afterwards", c->name);
	return 0;
}

/* Run one case; @cut >= 0: power off at that program/erase inside the operation. */
static int nc_run(const struct nc_case *c, s64 cut, int tear, u32 *nops)
{
	struct env e;
	int ret = nc_check(&e, c, cut, tear, nops);

	env_free(&e);		/* also after a failure: the next case runs too */
	return ret;
}

static int nc_all(const struct nc_case *c, u32 n)
{
	u32 i, nops;
	int bad = 0;

	for (i = 0; i < n; i++)
		bad |= nc_run(&c[i], -1, -1, &nops);
	return bad;
}

static int t_nested_commit_gc(void)
{
	return nc_all(nc_gc, ARRAY_SIZE(nc_gc));
}

static int t_nested_commit_flush(void)
{
	return nc_all(nc_flush, ARRAY_SIZE(nc_flush));
}

static int t_nested_commit_pre_evac(void)
{
	return nc_all(nc_pre_evac, ARRAY_SIZE(nc_pre_evac));
}

/*
 * Power off at every program and erase of those operations. The torn one lands
 * not at all, in part or whole, by turns; FTL_ALL_TEARS=1 tries all three each time.
 */
static int nc_cuts(const struct nc_case *c, u32 n)
{
	bool all = getenv("FTL_ALL_TEARS");
	u32 i, cut, nops, runs;
	int tear;

	for (i = 0; i < n; i++) {
		CHECK(nc_run(&c[i], -1, -1, &nops) == 0, "%s", c[i].name);
		for (cut = 0, runs = 0; cut < nops; cut++)
			for (tear = 0; tear < 3; tear++) {
				if (!all && tear != (int)(cut % 3))
					continue;
				CHECK(nc_run(&c[i], cut, tear, NULL) == 0,
				      "%s: cut %u/%u, tear %d", c[i].name, cut, nops, tear);
				runs++;
			}
		fprintf(stderr, "  %s: %u cut points, %u cuts\n", c[i].name, nops, runs);
	}
	return 0;
}

static int t_nested_commit_cuts(void)
{
	return nc_cuts(nc_gc, ARRAY_SIZE(nc_gc)) ||
	       nc_cuts(nc_flush, ARRAY_SIZE(nc_flush)) ||
	       nc_cuts(nc_pre_evac, ARRAY_SIZE(nc_pre_evac)) ? -1 : 0;
}

/* ---- a log page that fails while sectors are being mapped ---------------------- */

/*
 * A commit takes the place of a log page that doesn't program. It writes out
 * what the user stream has staged and moves what is live in the log. So it must
 * not come between programming a batch and mapping it, and nobody may go on with
 * a mapping from before it.
 *
 * Every case gives the pending log page room for @slack more entries, for each
 * place in the batch, and makes it fail.
 */
#define LF_COMP_LBA	0	/* three blocks of compressed data */
#define LF_CLOG_LBA	740	/* 20 sectors, live only in the log */
#define LF_RAW_LBA	800	/* two blocks of raw data; what is below compresses */
#define LF_LOG_LBA	1000	/* 20 sectors, live only in the log */
#define LF_NEW_LBA	1100

enum { LF_WRITE, LF_RUN, LF_FLUSH, LF_COMP, LF_GC, LF_GC_COMP, LF_TRIM, LF_TRIM_OLD };

struct lf_case {
	const char *name;
	int op;
	u32 slack, step;	/* try 0, step, .. slack */
	bool no_ext, no_l2p;
};

static const struct lf_case lf_cases[] = {
	{ "a batch of writes", LF_WRITE, 15, 1, false, false },
	{ "a batch of writes, no extents", LF_WRITE, 15, 1, true, true },
	{ "a run of writes", LF_RUN, 0, 1, false, false },
	{ "a flush", LF_FLUSH, 11, 1, false, false },
	{ "a batch of compressed writes", LF_COMP, 63, 7, false, false },
	{ "a batch of compressed writes, no extents", LF_COMP, 63, 7, true, false },
	{ "GC, raw", LF_GC, 15, 1, false, false },
	{ "GC, compressed", LF_GC_COMP, 63, 7, false, false },
	{ "trim", LF_TRIM, 0, 1, false, false },
	{ "trim, no extents", LF_TRIM, 9, 1, true, false },
	{ "trim, no L2P", LF_TRIM, 9, 1, true, true },
	{ "trim along a tree extent", LF_TRIM_OLD, 3, 1, false, true },
};

/* The page the pending log page goes to. */
static u32 lf_log_page(const struct ftl *f)
{
	return ftl_ppa_page(f, ftl_log_tail_ppa(f));
}

/* Into the user stream, whatever the contents. */
static int op_write_hot(struct env *e, u32 lba)
{
	u32 ver = e->next_ver++;
	int ret;

	fill(e, lba, ver, e->wbuf);
	mutex_lock(&e->ftl->lock);
	ret = ftl_write_sectors(e->ftl, lba, 1, e->wbuf, false, true);
	mutex_unlock(&e->ftl->lock);
	pend_add(e, lba, ver);
	if (!ret)
		e->ver[lba] = ver;
	return ret;
}

static int lf_build(struct env *e, const struct lf_case *c, u32 slack)
{
	struct ftl_params par = {
		.memdelta_max = 1024, .write_batch = 4, .user_sectors = 1300,
		.inline_defer = true, .compress = true, .comp_inline = true,
		.ext_log = !c->no_ext, .hotcold = true, .dualbus = true,
		.cbw_gc = true, .zero_elide = true, .pre_erase = true,
		.fast_cksum = true, .varint_leaves = true, .inc_gc = true,
		.cascade_codec = true, .cdata_cache = true, .no_l2p = c->no_l2p,
	};
	struct ftl *f;
	u32 i;

	CHECK(env_init(e, 4096, 16, 64, 1024, &par, 92) == 0, "init");
	e->comp_end = LF_RAW_LBA;
	CHECK(do_format(e) == 0, "format");
	f = e->ftl;
	for (i = 0; i < 720; i++)
		CHECK(op_write(e, LF_COMP_LBA + i) == 0, "compressed %u", i);
	for (i = 0; i < 120; i++)
		CHECK(op_write(e, LF_RAW_LBA + i) == 0, "raw %u", i);
	CHECK(op_flush(e) == 0 && commit_now(e) == 0, "commit");
	for (i = 0; i < 20; i++) {
		CHECK(op_write_hot(e, LF_CLOG_LBA + i) == 0 && op_flush(e) == 0, "small %u", i);
		CHECK(op_write(e, LF_LOG_LBA + i) == 0 && op_flush(e) == 0, "small raw %u", i);
	}
	CHECK(live_in_log(e) == 40, "%u sectors live in the log", live_in_log(e));

	/* what is staged when it happens */
	if (c->op == LF_FLUSH)
		for (i = 0; i < 13; i++)
			CHECK(op_write(e, LF_NEW_LBA + 2 * i) == 0, "staged %u", i);
	if (c->op == LF_GC || c->op == LF_GC_COMP)	/* newer than what GC copies */
		for (i = 0; i < 15; i++)
			CHECK(op_write_hot(e, (c->op == LF_GC ? LF_RAW_LBA :
					       LF_COMP_LBA + slack) + i) == 0, "newer %u", i);
	if (c->op == LF_TRIM_OLD)
		for (i = 0; i < 10; i++)
			CHECK(op_write(e, LF_RAW_LBA + slack + 1 + i) == 0, "newer %u", i);

	/* a batch must still fit into an empty page */
	mutex_lock(&f->lock);
	while (f->log.nent < 80)
		CHECK(ftl_log_append(f, FTL_D_BARRIER, 0, 0, ++f->epoch) == 0, "entry");
	mutex_unlock(&f->lock);
	CHECK(!ftl_need_commit(f), "a commit is due already");
	f->log.max_ent = f->log.nent + slack;
	e->sim->fail_prog_page = lf_log_page(f);
	return 0;
}

static int lf_op(struct env *e, const struct lf_case *c)
{
	struct ftl *f = e->ftl;
	u32 i, ppa;
	int ret = 0;

	switch (c->op) {
	case LF_WRITE:		/* ten that are live in the log, six new */
		for (i = 0; !ret && i < 16; i++)
			ret = op_write(e, i < 10 ? LF_LOG_LBA + 2 * i : LF_NEW_LBA + 2 * i);
		return ret;
	case LF_RUN:
		for (i = 0; !ret && i < 16; i++)
			ret = op_write(e, LF_LOG_LBA + i);
		return ret;
	case LF_COMP:		/* ten that are live in the log, 54 old ones */
		for (i = 0; !ret && i < 64; i++)
			ret = op_write(e, i < 10 ? LF_CLOG_LBA + 2 * i : LF_COMP_LBA + 2 * i);
		return ret;
	case LF_FLUSH:
		return op_flush(e);
	case LF_TRIM:
		return op_trim(e, LF_LOG_LBA + 3, 10);
	case LF_TRIM_OLD:
		return op_trim(e, LF_RAW_LBA, 20);
	default:		/* the block that holds the first old sector */
		mutex_lock(&f->lock);
		ret = ftl_map_lookup(f, c->op == LF_GC ? LF_RAW_LBA : LF_COMP_LBA, &ppa);
		if (!ret)
			ret = ftl_gc_block(f, ftl_ppa_blk(f, ppa));
		mutex_unlock(&f->lock);
		return ret;
	}
}

static int lf_check(struct env *e, const struct lf_case *c, u32 slack, s64 cut, u32 *nops)
{
	u64 commits, fails, ops;
	u32 i;
	int ret;

	CHECK(lf_build(e, c, slack) == 0, "%s: setup", c->name);
	commits = e->ftl->stats.commits;
	fails = e->ftl->stats.prog_fail;
	ops = e->sim->ops;
	e->sim->tear_mode = cut < 0 ? -1 : cut % 3;
	ftl_sim_cut_after(e->sim, cut);
	ret = lf_op(e, c);
	if (cut < 0) {
		CHECK(ret == 0, "%s, slack %u: %d", c->name, slack, ret);
		CHECK(e->ftl->stats.prog_fail == fails + 1 && e->ftl->stats.commits > commits,
		      "%s, slack %u: %llu failures, %llu commits", c->name, slack,
		      (unsigned long long)(e->ftl->stats.prog_fail - fails),
		      (unsigned long long)(e->ftl->stats.commits - commits));
		CHECK(verify_all(e) == 0, "%s, slack %u: data", c->name, slack);
		CHECK(check_structure(e) == 0, "%s, slack %u: structure", c->name, slack);
		if (nops)
			*nops = (u32)(e->sim->ops - ops);
	}
	do_crash(e);
	ftl_sim_power_on(e->sim);
	CHECK(do_mount(e) == 0, "%s, slack %u: mount, cut %lld", c->name, slack, (long long)cut);
	CHECK(verify_crash(e) == 0, "%s, slack %u: data, cut %lld", c->name, slack,
	      (long long)cut);
	CHECK(check_structure(e) == 0, "%s, slack %u: structure, cut %lld", c->name, slack,
	      (long long)cut);
	/* and it goes on working */
	for (i = 0; i < 40; i++)
		CHECK(op_write(e, rnd_below(e->nsec)) == 0, "write");
	CHECK(op_flush(e) == 0 && verify_all(e) == 0, "%s, slack %u: afterwards", c->name, slack);
	return 0;
}

static int lf_run(const struct lf_case *c, u32 slack, s64 cut, u32 *nops)
{
	struct env e;
	int ret = lf_check(&e, c, slack, cut, nops);

	env_free(&e);
	return ret;
}

static int t_log_fail(void)
{
	u32 i, slack;
	int bad = 0;

	for (i = 0; i < ARRAY_SIZE(lf_cases); i++)
		for (slack = 0; slack <= lf_cases[i].slack; slack += lf_cases[i].step)
			if (lf_run(&lf_cases[i], slack, -1, NULL)) {
				bad = -1;	/* once per case, and the next one too */
				break;
			}
	return bad;
}

/* The same, and the power goes at every program and erase on the way. */
static int t_log_fail_cuts(void)
{
	u32 i, cut, nops, slack;

	for (i = 0; i < ARRAY_SIZE(lf_cases); i++) {
		slack = lf_cases[i].slack / 2 / lf_cases[i].step * lf_cases[i].step;
		CHECK(lf_run(&lf_cases[i], slack, -1, &nops) == 0, "%s", lf_cases[i].name);
		for (cut = 0; cut < nops; cut++)
			CHECK(lf_run(&lf_cases[i], slack, cut, NULL) == 0, "%s: cut %u/%u",
			      lf_cases[i].name, cut, nops);
		fprintf(stderr, "  %s: %u cut points\n", lf_cases[i].name, nops);
	}
	return 0;
}

/* Log pages that fail at random under a random load, mostly when they fill up. */
static int lf_random(u32 seed)
{
	struct ftl_params par = {
		.memdelta_max = 2048, .write_batch = 1 + seed % 4, .user_sectors = 5000,
		.inline_defer = seed % 5 != 0, .compress = seed % 3 != 0,
		.comp_inline = seed % 4 != 0, .ext_log = seed % 2, .hotcold = seed % 7 < 4,
		.dualbus = seed % 7 < 2, .zero_elide = true, .fast_cksum = seed % 2,
		.inc_gc = seed % 3 != 1, .cascade_codec = seed % 4 != 1,
		.no_l2p = seed % 5 == 1,
	};
	struct env e;
	u32 i, hits = 0;

	CHECK(env_init(&e, 4096, 32, 96, 1024, &par, seed) == 0, "init");
	e.comp_end = 2500;
	CHECK(do_format(&e) == 0, "format");
	for (i = 0; i < 60000 && hits < 12; i++) {
		struct ftl *f = e.ftl;
		u64 fails = f->stats.prog_fail;
		u32 k = rnd_below(1000), lba = rnd_below(e.nsec);
		int ret;

		if (f->log.nent + rnd_below(80) >= f->log.max_ent && i > 6000)
			e.sim->fail_prog_page = lf_log_page(f);
		if (k < 15)
			ret = op_flush(&e);
		else if (k < 60)
			ret = op_trim(&e, lba, min_t(u32, 1 + rnd_below(20), e.nsec - lba));
		else if (k < 80) {
			mutex_lock(&f->lock);
			ret = ftl_maintain(f, k & 1);
			mutex_unlock(&f->lock);
		} else
			ret = k & 1 ? op_write(&e, lba) : op_write_hot(&e, lba);
		CHECK(ret == 0, "seed %u, op %u (%u): %d after %u failed log pages", seed, i, k,
		      ret, hits);
		if (f->stats.prog_fail == fails)
			continue;
		hits++;
		CHECK(verify_all(&e) == 0, "seed %u, failure %u: data", seed, hits);
		CHECK(check_structure(&e) == 0, "seed %u, failure %u: structure", seed, hits);
		if (hits % 4 == 0) {
			do_crash(&e);
			CHECK(do_mount(&e) == 0 && verify_crash(&e) == 0 &&
			      check_structure(&e) == 0, "seed %u: after a crash", seed);
		}
	}
	CHECK(hits, "seed %u: no log page failed", seed);
	CHECK(op_flush(&e) == 0 && do_unmount(&e) == 0 && do_mount(&e) == 0 &&
	      verify_all(&e) == 0 && check_structure(&e) == 0, "seed %u: at the end", seed);
	env_free(&e);
	return 0;
}

static int t_log_fail_random(void)
{
	u32 seed, n = getenv("FTL_LF_SEEDS") ? (u32)atoi(getenv("FTL_LF_SEEDS")) : 8;

	for (seed = 1; seed <= n; seed++)
		CHECK(lf_random(seed) == 0, "seed %u", seed);
	return 0;
}

static const struct tdef tests[] = {
	{ "basic", t_basic },
	{ "coalesce", t_coalesce },
	{ "dma_rules", t_dma_rules },
	{ "unaligned", t_unaligned },
	{ "splits", t_splits },
	{ "random_small", t_random_small },
	{ "random_spp1", t_random_spp1 },
	{ "random_ipad", t_random_ipad },
	{ "gc_fill", t_gc_fill },
	{ "anchor_pingpong", t_anchor_pingpong },
	{ "torn_tail", t_torn_tail },
	{ "reuse_before_sync", t_reuse_before_sync },
	{ "stale_log_page", t_stale_log_page },
	{ "torn_contents", t_torn_contents },
	{ "bad_blocks", t_bad_blocks },
	{ "wedged_erase", t_wedged_erase },
	{ "format_guards", t_format_guards },
	{ "bad_persist", t_bad_persist },
	{ "bad_lazy", t_bad_lazy },
	{ "big_tree", t_big_tree },
	{ "crash_big_tree", t_crash_big_tree },
	{ "read_errors", t_read_errors },
	{ "wear", t_wear },
	{ "extents", t_extents },
	{ "wear_busy", t_wear_busy },
	{ "wear_range", t_wear_range },
	{ "wear_idle_stream", t_wear_idle_stream },
	{ "ec_after_crash", t_ec_after_crash },
	{ "ec_anchor", t_ec_anchor },
	{ "ec_crash_long", t_ec_crash_long },
	{ "crash_sweep_small", t_crash_sweep_small },
	{ "crash_sweep_wl", t_crash_sweep_wl },
	{ "crash_sweep_spp1", t_crash_sweep_spp1 },
	{ "crash_sweep_mount", t_crash_sweep_mount },
	{ "crash_long_small", t_crash_long_small },
	{ "crash_long_spp1", t_crash_long_spp1 },
	{ "crash_cycle_ipad", t_crash_cycle_ipad },
	{ "crash_cycle_tight", t_crash_cycle_tight },
	{ "inline_flush", t_inline_flush },
	{ "inline_prog_fail", t_inline_prog_fail },
	{ "inline_off", t_inline_off },
	{ "format_upgrade", t_format_upgrade },
	{ "v4_all", t_v4_all },
	{ "v4_crash_sweep", t_v4_crash_sweep },
	{ "v5_sqlite_all", t_v5_sqlite_all },
	{ "v5_crash_sweep", t_v5_crash_sweep },
	{ "v6_duckdb_all", t_v6_duckdb_all },
	{ "batch_read_log", t_batch_read_log },
	{ "gather", t_gather },
	{ "batch_flips", t_batch_flips },
	{ "v6_crash_sweep", t_v6_crash_sweep },
	{ "v6_cstream_batch", t_v6_cstream_batch },
	{ "v6_batch_space", t_v6_batch_space },
	{ "nested_commit_gc", t_nested_commit_gc },
	{ "nested_commit_flush", t_nested_commit_flush },
	{ "nested_commit_pre_evac", t_nested_commit_pre_evac },
	{ "nested_commit_cuts", t_nested_commit_cuts },
	{ "log_fail", t_log_fail },
	{ "log_fail_cuts", t_log_fail_cuts },
	{ "log_fail_random", t_log_fail_random },
};

int main(int argc, char **argv)
{
	unsigned int i, run = 0, failed = 0;
	struct timespec t0, t1;

	if (getenv("FTL_TRACE"))
		trace = fopen(getenv("FTL_TRACE"), "w");
	if (getenv("FTL_VERBOSE"))
		ftl_user_verbose = atoi(getenv("FTL_VERBOSE"));
	for (i = 0; i < ARRAY_SIZE(tests); i++) {
		int a, sel = argc < 2;
		unsigned long before = n_fail;

		for (a = 1; a < argc; a++)
			if (!strcmp(argv[a], tests[i].name))
				sel = 1;
		if (!sel)
			continue;
		cur_test = tests[i].name;
		ftl_user_warnings = 0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		fprintf(stderr, "[ RUN  ] %s\n", cur_test);
		tests[i].fn();
		clock_gettime(CLOCK_MONOTONIC, &t1);
		run++;
		if (n_fail != before || ftl_user_warnings) {
			failed++;
			fprintf(stderr, "[ FAIL ] %s (%lu warnings)\n", cur_test,
				ftl_user_warnings);
		} else {
			fprintf(stderr, "[  OK  ] %s (%.2fs)\n", cur_test,
				(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9);
		}
	}
	fprintf(stderr, "%u tests, %u failed, %lu checks\n", run, failed, n_checks);
	return failed ? 1 : 0;
}
