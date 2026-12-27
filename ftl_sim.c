// SPDX-License-Identifier: GPL-2.0
/*
 * Simulated raw NAND with fault injection (see ftl_sim.h).
 *
 * The medium itself lives in ordinary (vmalloc'd) memory: it stands in for
 * the flash array, not for a DMA buffer. Buffers passed in by the FTL are
 * checked by the FTL's own ftl_nand_*() wrappers before they get here.
 */
#include "ftl_sim.h"

#define SIM_NONE	0xffffffffU

static u32 sim_rand(struct ftl_sim *sim)
{
	u32 x = sim->rnd;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	sim->rnd = x;
	return x;
}

u8 *ftl_sim_page(struct ftl_sim *sim, u32 page)
{
	return sim->mem + (size_t)page * sim->page_size;
}

/* kvzalloc() refuses more than 2 GiB; the iPad's part of the flash has 7 */
#ifdef __KERNEL__
#include <linux/vmalloc.h>
#define medium_alloc(n)	vzalloc(n)
#else
#define medium_alloc(n)	ftl_vzalloc(n)
#endif

struct ftl_sim *ftl_sim_create(u32 page_size, u32 ppb, u32 nblocks, u32 seed)
{
	struct ftl_sim *sim = ftl_vzalloc(sizeof(*sim));
	u32 npages = ppb * nblocks;

	if (!sim)
		return NULL;
	sim->page_size = page_size;
	sim->ppb = ppb;
	sim->nblocks = nblocks;
	sim->mem = medium_alloc((size_t)npages * page_size);
	sim->pstate = ftl_vzalloc(npages);
	sim->torn_ecc = ftl_vzalloc(npages);
	sim->next_prog = ftl_vzalloc(sizeof(u32) * nblocks);
	sim->bad = ftl_vzalloc(nblocks);
	sim->erase_torn = ftl_vzalloc(nblocks);
	sim->marked = ftl_vzalloc(nblocks);
	sim->blk_erases = ftl_vzalloc(sizeof(u32) * nblocks);
	if (!sim->mem || !sim->pstate || !sim->torn_ecc || !sim->next_prog ||
	    !sim->bad || !sim->erase_torn || !sim->marked || !sim->blk_erases) {
		ftl_sim_destroy(sim);
		return NULL;
	}
	/* factory state: erased */
	memset(sim->mem, 0xff, (size_t)npages * page_size);
	sim->rnd = seed ? seed : 0x2545f491;
	sim->cut_after = -1;
	sim->fail_prog_page = SIM_NONE;
	sim->fail_erase_blk = SIM_NONE;
	sim->ecc_page = SIM_NONE;
	sim->flip_page = SIM_NONE;
	sim->tear_mode = -1;
	return sim;
}

void ftl_sim_destroy(struct ftl_sim *sim)
{
	if (!sim)
		return;
	ftl_vfree(sim->mem);
	ftl_vfree(sim->pstate);
	ftl_vfree(sim->torn_ecc);
	ftl_vfree(sim->next_prog);
	ftl_vfree(sim->bad);
	ftl_vfree(sim->erase_torn);
	ftl_vfree(sim->marked);
	ftl_vfree(sim->blk_erases);
	ftl_vfree(sim);
}

void ftl_sim_cut_after(struct ftl_sim *sim, s64 ops)
{
	sim->cut_after = ops;
}

void ftl_sim_power_on(struct ftl_sim *sim)
{
	sim->dead = false;
	sim->cut_after = -1;
}

void ftl_sim_set_bad(struct ftl_sim *sim, u32 blk)
{
	sim->bad[blk] = 1;
}

/* true when this program/erase is the one the power cut interrupts */
static bool sim_cut_now(struct ftl_sim *sim)
{
	if (sim->cut_watch && *sim->cut_watch != sim->cut_seen) {
		sim->cut_watch = NULL;
		sim->cut_after = sim->cut_then;
	}
	if (sim->cut_after < 0)
		return false;
	if (sim->cut_after-- > 0)
		return false;
	sim->dead = true;
	return true;
}

static void sim_violation(struct ftl_sim *sim, const char *what, u32 where)
{
	sim->violations++;
	pr_err("sim: NAND rule violated: %s at %u\n", what, where);
}

static int sim_read(void *ctx, u32 page, u32 off, void *buf, u32 len)
{
	struct ftl_sim *sim = ctx;

	if (sim->dead)
		return -EIO;
	if (page >= sim->ppb * sim->nblocks || off + len > sim->page_size)
		return -EINVAL;
	sim->nread++;
	memcpy(buf, ftl_sim_page(sim, page) + off, len);
	if (page == sim->ecc_page)
		return -EBADMSG;
	if (sim->pstate[page] == SIM_TORN && sim->torn_ecc[page])
		return -EBADMSG;
	if (page == sim->flip_page)
		return 1;
	return 0;
}

/* the log page that @fail_log_ents is waiting for */
static bool full_log_page(const struct ftl_sim *sim, const u8 *buf)
{
	return sim->fail_log_ents &&
	       get_unaligned_le32(buf + FTL_H_MAGIC) == FTL_MAGIC_LOG &&
	       (get_unaligned_le32(buf + FTL_H_W1) & FTL_LOG_NENT_MASK) >= sim->fail_log_ents;
}

static int sim_prog(void *ctx, u32 page, const void *buf)
{
	struct ftl_sim *sim = ctx;
	u32 blk = page / sim->ppb, pg = page % sim->ppb;
	u8 *dst;

	if (sim->dead)
		return -EIO;
	if (page >= sim->ppb * sim->nblocks)
		return -EINVAL;
	sim->ops++;
	if (sim->bad[blk]) {
		sim_violation(sim, "program of a bad block", blk);
		return -EIO;
	}
	if (sim->erase_torn[blk]) {
		sim_violation(sim, "program after an interrupted erase", page);
		return -EIO;
	}
	if (sim->pstate[page] != SIM_ERASED) {
		sim_violation(sim, "page programmed twice", page);
		return -EIO;
	}
	if (pg < sim->next_prog[blk]) {
		sim_violation(sim, "out-of-order program", page);
		return -EIO;
	}
	dst = ftl_sim_page(sim, page);
	sim->next_prog[blk] = pg + 1;

	if (sim_cut_now(sim)) {
		u32 mode = sim->tear_mode >= 0 ? (u32)sim->tear_mode : sim_rand(sim) % 3;
		u32 cut, i;

		if (mode == 2) {	/* completed just before the cut */
			memcpy(dst, buf, sim->page_size);
			sim->pstate[page] = SIM_PROGRAMMED;
			return -EIO;
		}
		sim->pstate[page] = SIM_TORN;
		sim->torn_ecc[page] = sim_rand(sim) & 1;
		if (mode == 1) {	/* partly programmed */
			cut = sim->tear_bytes ? sim->tear_bytes : sim_rand(sim) % sim->page_size;
			memcpy(dst, buf, cut);
			for (i = cut; i < sim->page_size; i++)
				dst[i] = (u8)sim_rand(sim);
		}			/* mode 0: still reads erased, but is not */
		return -EIO;
	}
	sim->prog_count++;
	if (page == sim->fail_prog_page || full_log_page(sim, buf) ||
	    (sim->fail_prog_every && sim->prog_count % sim->fail_prog_every == 0)) {
		u32 i;

		if (page == sim->fail_prog_page)
			sim->fail_prog_page = SIM_NONE;
		else if (full_log_page(sim, buf))
			sim->fail_log_ents = 0;
		else if (sim->fail_prog_budget && !--sim->fail_prog_budget)
			sim->fail_prog_every = 0;
		sim->pstate[page] = SIM_TORN;
		sim->torn_ecc[page] = 1;
		for (i = 0; i < sim->page_size; i++)
			dst[i] = (u8)sim_rand(sim);
		return -EIO;
	}
	sim->nprog++;
	memcpy(dst, buf, sim->page_size);
	sim->pstate[page] = SIM_PROGRAMMED;
	return 0;
}

static int sim_erase(void *ctx, u32 blk)
{
	struct ftl_sim *sim = ctx;
	u32 first = blk * sim->ppb, i;

	if (sim->dead)
		return -EIO;
	if (blk >= sim->nblocks)
		return -EINVAL;
	sim->ops++;
	if (sim->bad[blk]) {
		sim_violation(sim, "erase of a bad block", blk);
		return -EIO;
	}
	if (sim->fail_erase_all)
		return -EIO;
	if (sim_cut_now(sim)) {
		/* some pages erased, some not: unusable until erased again */
		for (i = 0; i < sim->ppb; i++) {
			if (sim_rand(sim) & 1)
				memset(ftl_sim_page(sim, first + i), 0xff, sim->page_size);
			sim->pstate[first + i] = SIM_TORN;
			sim->torn_ecc[first + i] = 0;
		}
		sim->erase_torn[blk] = 1;
		return -EIO;
	}
	if (blk == sim->fail_erase_blk) {
		sim->fail_erase_blk = SIM_NONE;
		return -EIO;
	}
	sim->nerase++;
	sim->blk_erases[blk]++;
	memset(ftl_sim_page(sim, first), 0xff, (size_t)sim->ppb * sim->page_size);
	memset(sim->pstate + first, SIM_ERASED, sim->ppb);
	memset(sim->torn_ecc + first, 0, sim->ppb);
	sim->next_prog[blk] = 0;
	sim->erase_torn[blk] = 0;
	return 0;
}

static int sim_isbad(void *ctx, u32 blk)
{
	struct ftl_sim *sim = ctx;

	sim->nasked++;
	return sim->bad[blk];
}

static int sim_markbad(void *ctx, u32 blk)
{
	struct ftl_sim *sim = ctx;

	if (sim->dead)
		return -EIO;
	sim->bad[blk] = 1;
	sim->marked[blk] = 1;
	return 0;
}

void ftl_sim_forget_marks(struct ftl_sim *sim)
{
	u32 b;

	for (b = 0; b < sim->nblocks; b++)
		if (sim->marked[b]) {
			sim->marked[b] = 0;
			sim->bad[b] = 0;
		}
}

static int sim_read_pages(void *ctx, u32 page, u32 npages, void *buf)
{
	struct ftl_sim *sim = ctx;
	u32 i;
	int ret, flips = 0;

	for (i = 0; i < npages; i++) {
		ret = sim_read(ctx, page + i, 0,
			       (u8 *)buf + (size_t)i * sim->page_size,
			       sim->page_size);
		if (ret < 0)
			return ret;
		if (ret > flips)
			flips = ret;
	}
	return flips;
}

static int sim_prog_pages(void *ctx, u32 page, u32 npages, const void *buf)
{
	struct ftl_sim *sim = ctx;
	u32 i;
	int ret;

	for (i = 0; i < npages; i++) {
		ret = sim_prog(ctx, page + i,
			       (const u8 *)buf + (size_t)i * sim->page_size);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int sim_read_pages_vec(void *ctx, const u32 *pages, u32 npages, void *buf)
{
	struct ftl_sim *sim = ctx;
	u32 i;
	int ret, flips = 0;

	for (i = 0; i < npages; i++) {
		ret = sim_read(ctx, pages[i], 0,
			       (u8 *)buf + (size_t)i * sim->page_size,
			       sim->page_size);
		if (ret < 0)
			return ret;
		if (ret > flips)
			flips = ret;
	}
	return flips;
}

static int sim_prog_pages_vec(void *ctx, const u32 *pages, u32 npages,
			      const void *buf)
{
	struct ftl_sim *sim = ctx;
	u32 i;
	int ret;

	for (i = 0; i < npages; i++) {
		ret = sim_prog(ctx, pages[i],
			       (const u8 *)buf + (size_t)i * sim->page_size);
		if (ret < 0)
			return ret;
	}
	return 0;
}

const struct ftl_nand_ops ftl_sim_ops = {
	.read = sim_read,
	.prog = sim_prog,
	.erase = sim_erase,
	.isbad = sim_isbad,
	.markbad = sim_markbad,
	.read_pages = sim_read_pages,
	.prog_pages = sim_prog_pages,
	.read_pages_vec = sim_read_pages_vec,
	.prog_pages_vec = sim_prog_pages_vec,
};
