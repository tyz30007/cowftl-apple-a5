/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Simulated raw NAND for tests (userspace harness and the
 * cowftl_simmtd kernel module).
 *
 * It enforces the rules real NAND imposes and the FTL must respect: a page is
 * programmed at most once per erase, pages of a block are programmed in
 * increasing order, a block whose erase was interrupted must be erased again.
 * Breaking a rule counts a violation (the tests require zero) and fails the op.
 *
 * Fault injection: power cut after N program/erase operations (the op in
 * flight is torn: nothing, part or all of it lands, chosen at random, and
 * every later op fails until ftl_sim_power_on()), program/erase failures,
 * ECC-corrected reads (returns 1) and uncorrectable reads (-EBADMSG).
 */
#ifndef FTL_SIM_H
#define FTL_SIM_H

#include "ftl_core.h"

enum ftl_sim_pstate { SIM_ERASED = 0, SIM_PROGRAMMED, SIM_TORN };

struct ftl_sim {
	u32 page_size, ppb, nblocks;
	u8 *mem;
	u8 *pstate;		/* per page */
	u8 *torn_ecc;		/* per page: torn page reads fail ECC */
	u32 *next_prog;		/* per block: lowest page that may be programmed */
	u8 *bad;		/* per block: 1 = bad (factory or marked) */
	u8 *erase_torn;		/* per block: interrupted erase */
	u8 *marked;		/* per block: bad by markbad (not factory) */
	u32 *blk_erases;	/* per block: completed erases */
	u32 rnd;

	bool dead;		/* power is off */
	s64 cut_after;		/* program/erase ops until the cut, -1 = never */
	const u64 *cut_watch;	/* or: when this counter changes, */
	u64 cut_seen;		/* from this, */
	s64 cut_then;		/* that many ops later */
	u32 fail_prog_page;	/* next program of this page fails */
	u32 fail_erase_blk;	/* next erase of this block fails */
	bool fail_erase_all;	/* wedged controller: every erase fails, the
				 * blocks themselves are fine */
	u32 ecc_page;		/* reads of this page: -EBADMSG */
	u32 flip_page;		/* reads of this page: corrected (returns 1) */
	u32 fail_prog_every;	/* every Nth program fails (0 = never) */
	u32 fail_prog_budget;	/* ... at most this many times (0 = no limit) */
	u32 fail_log_ents;	/* the next log page with this many entries or
				 * more fails (0 = none); back to 0 when it has */
	s32 tear_mode;		/* power cut on a program: -1 random, 0 nothing
				 * written, 1 partial, 2 complete */
	u32 tear_bytes;		/* mode 1: bytes that land (0 = random) */

	u64 nread, nprog, nerase, violations, ops;
	u64 nasked;		/* "is it bad?" */
	u32 prog_count;		/* 32-bit: the modulo above must not need libgcc */
};

struct ftl_sim *ftl_sim_create(u32 page_size, u32 ppb, u32 nblocks, u32 seed);
void ftl_sim_destroy(struct ftl_sim *sim);
void ftl_sim_cut_after(struct ftl_sim *sim, s64 ops);
void ftl_sim_power_on(struct ftl_sim *sim);
void ftl_sim_set_bad(struct ftl_sim *sim, u32 blk);
/* Drop every markbad (keep factory bad), as apple_mtd does at each attach. */
void ftl_sim_forget_marks(struct ftl_sim *sim);
u8 *ftl_sim_page(struct ftl_sim *sim, u32 page);

extern const struct ftl_nand_ops ftl_sim_ops;

#endif /* FTL_SIM_H */
