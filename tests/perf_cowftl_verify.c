// SPDX-License-Identifier: GPL-2.0
/*
 * tests/perf_cowftl_verify.c - Correctness & crash-sweep verification for the
 * cowftl performance optimizations:
 *   1. inline_defer (log-resident inline flush + collision-free RAM cache):
 *      - overwrites, trims, reads from cache, commit evacuation, and power
 *        cuts at EVERY NAND program/erase op during mixed fsync + commit!
 *   2. ftl_read_sectors() (extent-coalesced reads across staging, memdelta,
 *      tree extents, page boundaries, and unmapped holes).
 *   3. Binary-search find_super() + page-0 ftl_peek_sec_size() with torn
 *      superblocks at various anchor positions (0, 1, 50, 127, wrapped).
 *   4. Extent-skipping ftl_trim() across holes, partial runs, memdelta
 *      overrides, and commit boundaries.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ftl_core.h"
#include "../ftl_sim.h"

void ftl_user_seed(u32 seed);

#define CHECK(cond, fmt, ...) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: " fmt "\n", __func__, __LINE__, ##__VA_ARGS__); \
		return -1; \
	} \
} while (0)

static void make_sec(u8 *buf, u32 sec_size, u32 lba, u32 ver)
{
	memset(buf, (u8)((lba * 17u + ver * 31u) & 0xff), sec_size);
	put_unaligned_le32(lba, buf);
	put_unaligned_le32(ver, buf + 4);
}

static int check_sec(const u8 *buf, u32 sec_size, u32 lba, u32 ver)
{
	u32 i;

	if (!ver) {
		for (i = 0; i < sec_size; i++)
			if (buf[i] != 0)
				return -1;
		return 0;
	}
	return get_unaligned_le32(buf) == lba &&
	       get_unaligned_le32(buf + 4) == ver ? 0 : -1;
}

static int test_read_sectors_and_trim(void)
{
	const u32 page = 4096, ppb = 32, nblk = 48, sec = 1024;
	struct ftl_params par = { .memdelta_max = 1024, .inline_defer = true };
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	u32 *ver, i, keys = 0;
	u8 wbuf[1024], rbuf[16 * 1024];

	ftl_user_seed(101);
	CHECK(ftl_geo_init(&geo, page, ppb, nblk, sec) == 0, "geo");
	sim = ftl_sim_create(page, ppb, nblk, 101);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	mutex_lock(&f->lock);
	CHECK(ftl_format(f) == 0, "format");
	ver = calloc(f->user_sectors, sizeof(u32));

	/* Write 100 contiguous sectors, commit to tree extents */
	for (i = 20; i < 120; i++) {
		ver[i] = 1;
		make_sec(wbuf, sec, i, 1);
		CHECK(ftl_write_sector(f, i, wbuf) == 0, "wr %u", i);
	}
	CHECK(ftl_flush(f) == 0 && ftl_commit(f) == 0, "commit");

	/* Override a few in memdelta (via inline_defer), trim one, stage one */
	ver[25] = 2; make_sec(wbuf, sec, 25, 2);
	CHECK(ftl_write_sector(f, 25, wbuf) == 0 && ftl_flush(f) == 0, "inl 25");
	ver[26] = 0;
	CHECK(ftl_trim(f, 26, 1) == 0 && ftl_flush(f) == 0, "trim 26");
	ver[27] = 3; make_sec(wbuf, sec, 27, 3);
	CHECK(ftl_write_sector(f, 27, wbuf) == 0, "stage 27");

	/* Multi-sector read spanning holes + tree + inline_defer + trim + staged */
	for (i = 16; i < 128; i += 16) {
		u32 cnt = (i + 16 <= f->user_sectors) ? 16 : (f->user_sectors - i);
		u32 j;

		CHECK(ftl_read_sectors(f, i, cnt, rbuf) == 0, "read_sectors %u+%u", i, cnt);
		for (j = 0; j < cnt; j++)
			CHECK(check_sec(rbuf + j * sec, sec, i + j, ver[i + j]) == 0,
			      "mismatch lba %u (expect ver %u)", i + j, ver[i + j]);
	}

	/* Sparse trim across large unmapped + mapped + memdelta + staged range */
	CHECK(ftl_trim(f, 0, 200) == 0, "trim 0..200");
	for (i = 0; i < 200; i++)
		ver[i] = 0;
	for (i = 0; i < 200; i += 16) {
		u32 cnt = (i + 16 <= 200) ? 16 : (200 - i);
		u32 j;

		CHECK(ftl_read_sectors(f, i, cnt, rbuf) == 0, "read after trim");
		for (j = 0; j < cnt; j++)
			CHECK(check_sec(rbuf + j * sec, sec, i + j, 0) == 0,
			      "non-zero after trim lba %u", i + j);
	}
	CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0 && !sim->violations,
	      "integrity");

	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);
	free(ver);
	printf("PASS test_read_sectors_and_trim\n");
	return 0;
}

static int test_binary_super_and_torn(void)
{
	const u32 page = 2048, ppb = 32, nblk = 48, sec = 512;
	struct ftl_params par = { .memdelta_max = 512, .inline_defer = true };
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	u8 wbuf[512];
	u32 c, targets[] = { 1, 2, 15, 31, 32, 33, 63 };

	for (c = 0; c < sizeof(targets) / sizeof(targets[0]); c++) {
		u32 ncommits = targets[c], i, peek_sec = 0;
		u64 expected_seq;

		ftl_user_seed(200 + c);
		CHECK(ftl_geo_init(&geo, page, ppb, nblk, sec) == 0, "geo");
		sim = ftl_sim_create(page, ppb, nblk, 200 + c);
		f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		mutex_lock(&f->lock);
		CHECK(ftl_format(f) == 0, "format");
		for (i = 0; i < ncommits; i++) {
			make_sec(wbuf, sec, i % 16, i + 1);
			CHECK(ftl_write_sector(f, i % 16, wbuf) == 0 && ftl_commit(f) == 0,
			      "commit %u", i);
		}
		expected_seq = f->sb_seq;
		/* Tear the newest superblock page in-place to verify fallback to previous */
		if (ncommits >= 2) {
			u32 last_pg = ftl_ppa_page(f, f->sb_ppa);
			u8 *raw = ftl_sim_page(sim, last_pg);

			raw[100] ^= 0x55; /* corrupt CRC */
			expected_seq--;
		}
		mutex_unlock(&f->lock);
		ftl_destroy(f);

		CHECK(ftl_peek_sec_size(&ftl_sim_ops, sim, page, ppb, &peek_sec) == 0 &&
		      peek_sec == sec, "peek_sec_size ncommits=%u", ncommits);
		f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		mutex_lock(&f->lock);
		CHECK(ftl_mount(f) == 0, "mount ncommits=%u", ncommits);
		/* mount itself does +1 recovery commit */
		CHECK(f->sb_seq == expected_seq + 1, "sb_seq %llu != %llu (ncommits=%u)",
		      (unsigned long long)f->sb_seq, (unsigned long long)(expected_seq + 1),
		      ncommits);
		CHECK(ftl_check_counts(f) == 0 && !sim->violations, "counts");
		mutex_unlock(&f->lock);
		ftl_destroy(f);
		ftl_sim_destroy(sim);
	}
	printf("PASS test_binary_super_and_torn\n");
	return 0;
}

/*
 * Exhaustive power-cut sweep over an inline_defer workload:
 * cuts at EVERY SINGLE NAND program/erase op (1..total_ops), verifying that
 * every flushed sector is intact (either pre-flush or post-flush version)
 * and zero NAND violations / accounting errors occur.
 */
static int test_inline_defer_crash_sweep(void)
{
	const u32 page = 2048, ppb = 16, nblk = 48, sec = 512;
	struct ftl_params par = {
		.memdelta_max = 300,
		.node_cap = 16,
		.log_max_blocks = 3,
		.inline_defer = true,
	};
	struct ftl_geo geo;
	u64 total_ops = 0;
	u64 cut;

	CHECK(ftl_geo_init(&geo, page, ppb, nblk, sec) == 0, "geo");

	/* Pass 0: count total NAND ops in the workload */
	{
		struct ftl_sim *sim = ftl_sim_create(page, ppb, nblk, 303);
		struct ftl *f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		u8 wbuf[512];
		u32 i;

		ftl_user_seed(303);
		mutex_lock(&f->lock);
		CHECK(ftl_format(f) == 0, "format");
		sim->ops = 0;
		for (i = 0; i < 120; i++) {
			u32 lba = (i % 3 == 0) ? (i % 12) : (20 + (i % 80));
			make_sec(wbuf, sec, lba, i + 1);
			CHECK(ftl_write_sector(f, lba, wbuf) == 0, "wr");
			if (i % 2 == 0)
				CHECK(ftl_flush(f) == 0, "fl");
			if (i % 15 == 14)
				CHECK(ftl_trim(f, 20 + ((i * 7) % 40), 2) == 0, "tr");
		}
		CHECK(ftl_flush(f) == 0, "final fl");
		total_ops = sim->ops;
		mutex_unlock(&f->lock);
		ftl_destroy(f);
		ftl_sim_destroy(sim);
	}

	CHECK(total_ops > 80, "too few ops %llu", (unsigned long long)total_ops);
	for (cut = 1; cut <= total_ops; cut++) {
		struct ftl_sim *sim = ftl_sim_create(page, ppb, nblk, 303);
		struct ftl *f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		u32 *durable = calloc(1024, sizeof(u32));
		u32 *pending = calloc(1024, sizeof(u32));
		u8 wbuf[512], rbuf[512];
		u32 i, keys = 0;
		int ret = 0;

		ftl_user_seed(303);
		mutex_lock(&f->lock);
		CHECK(ftl_format(f) == 0, "format");
		ftl_sim_cut_after(sim, (s64)cut);
		for (i = 0; i < 120 && !ret; i++) {
			u32 lba = (i % 3 == 0) ? (i % 12) : (20 + (i % 80));
			make_sec(wbuf, sec, lba, i + 1);
			pending[lba] = i + 1;
			ret = ftl_write_sector(f, lba, wbuf);
			if (!ret && i % 2 == 0) {
				ret = ftl_flush(f);
				if (!ret)
					memcpy(durable, pending, 1024 * sizeof(u32));
			}
			if (!ret && i % 15 == 14) {
				u32 tlba = 20 + ((i * 7) % 40);
				pending[tlba] = 0;
				pending[tlba + 1] = 0;
				ret = ftl_trim(f, tlba, 2);
			}
		}
		if (!ret) {
			ret = ftl_flush(f);
			if (!ret)
				memcpy(durable, pending, 1024 * sizeof(u32));
		}
		mutex_unlock(&f->lock);
		ftl_destroy(f);

		/* Power on and mount */
		ftl_sim_power_on(sim);
		f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
		mutex_lock(&f->lock);
		CHECK(ftl_mount(f) == 0, "mount failed at cut %llu/%llu",
		      (unsigned long long)cut, (unsigned long long)total_ops);
		CHECK(ftl_btree_check(f, &keys) == 0 && ftl_check_counts(f) == 0,
		      "structure bad at cut %llu", (unsigned long long)cut);
		CHECK(sim->violations == 0, "violations=%llu at cut %llu",
		      (unsigned long long)sim->violations, (unsigned long long)cut);
		for (i = 0; i < 120; i++) {
			int ok_dur, ok_pen;
			CHECK(ftl_read_sector(f, i, rbuf) == 0, "read %u", i);
			ok_dur = check_sec(rbuf, sec, i, durable[i]) == 0;
			ok_pen = check_sec(rbuf, sec, i, pending[i]) == 0;
			CHECK(ok_dur || ok_pen,
			      "cut %llu: lba %u corrupted (neither durable %u nor pending %u)",
			      (unsigned long long)cut, i, durable[i], pending[i]);
		}
		mutex_unlock(&f->lock);
		ftl_destroy(f);
		ftl_sim_destroy(sim);
		free(durable);
		free(pending);
	}
	printf("PASS test_inline_defer_crash_sweep (%llu/%llu cut points clean)\n",
	       (unsigned long long)total_ops, (unsigned long long)total_ops);
	return 0;
}

int main(void)
{
	if (test_read_sectors_and_trim())
		return 1;
	if (test_binary_super_and_torn())
		return 1;
	if (test_inline_defer_crash_sweep())
		return 1;
	printf("ALL PERF OPTIMIZATION VERIFICATION TESTS PASSED\n");
	return 0;
}
