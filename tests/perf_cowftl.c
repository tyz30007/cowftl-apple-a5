// SPDX-License-Identifier: GPL-2.0
/*
 * tests/perf_cowftl.c - cowftl performance discovery & verification suite.
 *
 * Benchmarks 7 iPad-shaped workloads (16 KiB pages, 128-page SLC blocks,
 * 4 KiB sectors, 128 blocks = 256 MiB raw partition) and prints exact NAND
 * operation counts (reads, programs, erases), WA/RA, node-cache stats, CPU
 * time, and projected iPad mini 1 (#51fi: 0.95 ms/read, 1.23 ms/prog,
 * 3.0 ms/erase) latency.
 *
 * Usage:
 *   build/perf_cowftl [--inline-defer] [--read-coalesce] [--json]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../ftl_core.h"
#include "../ftl_sim.h"

void ftl_user_seed(u32 seed);

/* Measured iPad mini 1 (#51fi, CDMA + read_if_ctrl=0x20210) per-op timings (ms) */
#define IPAD_READ_MS	0.95
#define IPAD_PROG_MS	1.23
#define IPAD_ERASE_MS	3.00

static u64 rng = 0x9e3779b97f4a7c15ULL;

static u32 rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (u32)(rng >> 16);
}

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

struct snap {
	u64 nread, nprog, nerase;
	struct ftl_stats st;
	double t_ms;
};

static struct snap take_snap(const struct ftl *f, const struct ftl_sim *sim)
{
	struct snap s = {
		.nread = sim->nread,
		.nprog = sim->nprog,
		.nerase = sim->nerase,
		.st = f->stats,
		.t_ms = now_ms(),
	};
	return s;
}

static void print_row(const char *name, const struct snap *a, const struct snap *b,
		      u64 ops, const char *note)
{
	u64 rd = b->nread - a->nread;
	u64 pr = b->nprog - a->nprog;
	u64 er = b->nerase - a->nerase;
	double cpu = b->t_ms - a->t_ms;
	double ipad_ms = rd * IPAD_READ_MS + pr * IPAD_PROG_MS + er * IPAD_ERASE_MS;

	printf("%-22s | rd=%6llu pr=%6llu er=%4llu | cpu=%7.2f ms | est_ipad=%8.1f ms",
	       name, (unsigned long long)rd, (unsigned long long)pr,
	       (unsigned long long)er, cpu, ipad_ms);
	if (ops)
		printf(" (%.2f ms/op, %.2f pr/op)", ipad_ms / (double)ops,
		       (double)pr / (double)ops);
	if (note && *note)
		printf(" | %s", note);
	printf("\n");
}

static void fill_sec(u8 *buf, u32 lba, u32 ver)
{
	memset(buf, (u8)(lba ^ ver), 4096);
	put_unaligned_le32(lba, buf);
	put_unaligned_le32(ver, buf + 4);
}

static int verify_sec(const u8 *buf, u32 lba, u32 ver)
{
	return get_unaligned_le32(buf) == lba &&
	       get_unaligned_le32(buf + 4) == ver ? 0 : -1;
}

int main(int argc, char **argv)
{
	const u32 nblk = 128, ppb = 128, page_size = 16384, sec_size = 4096;
	struct ftl_params par = {
		.memdelta_max = 16384,
		.op_percent = 7,
		.mark_free = false,
	};
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	u8 *buf, *rbuf;
	u32 *ver;
	struct snap s0, s1;
	u32 i, k, n;
	int ret;
	bool opt_defer = false;
	bool opt_read_coalesce = false;
	char note[128];

	for (i = 1; i < (u32)argc; i++) {
		if (!strcmp(argv[i], "--inline-defer"))
			opt_defer = true;
		else if (!strcmp(argv[i], "--read-coalesce"))
			opt_read_coalesce = true;
	}
#ifdef COWFTL_HAS_INLINE_DEFER
	par.inline_defer = opt_defer;
#else
	(void)opt_defer;
#endif
	(void)opt_read_coalesce;

	ftl_user_seed(42);
	if (ftl_geo_init(&geo, page_size, ppb, nblk, sec_size)) {
		fprintf(stderr, "geo init failed\n");
		return 1;
	}
	sim = ftl_sim_create(page_size, ppb, nblk, 42);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	if (!sim || !f)
		return 1;

	buf = malloc(16384);
	rbuf = malloc(16384);
	mutex_lock(&f->lock);
	if (ftl_format(f)) {
		fprintf(stderr, "format failed\n");
		return 1;
	}
	ver = calloc(f->user_sectors, sizeof(u32));

	printf("=== cowftl Performance Suite (128x128x16KiB, %u sectors = %u MiB",
	       f->user_sectors, f->user_sectors / 256);
#ifdef COWFTL_HAS_INLINE_DEFER
	printf(", inline_defer=%d", par.inline_defer);
#else
	printf(", baseline");
#endif
#ifdef COWFTL_HAS_READ_SECTORS
	printf(", read_sectors=%d", opt_read_coalesce);
#endif
	printf(") ===\n");

	/* W1: Sequential fill 16 MiB (4096 sectors) to populate extents */
	n = 4096;
	s0 = take_snap(f, sim);
	for (i = 0; i < n; i++) {
		ver[i] = 1;
		fill_sec(buf, i, ver[i]);
		if (ftl_write_sector(f, i, buf))
			return 2;
	}
	if (ftl_flush(f) || ftl_commit(f))
		return 2;
	s1 = take_snap(f, sim);
	snprintf(note, sizeof(note), "WA=%.2f depth=%u",
		 (s1.nprog - s0.nprog) * 4.0 / n, f->depth);
	print_row("W1_seq_fill_16MiB", &s0, &s1, n, note);

	/* W2: Sequential 16 MiB read in 16 KiB (4-sector) chunks */
	s0 = take_snap(f, sim);
	for (i = 0; i < n; i += 4) {
#ifdef COWFTL_HAS_READ_SECTORS
		if (opt_read_coalesce) {
			if (ftl_read_sectors(f, i, 4, rbuf))
				return 3;
			for (k = 0; k < 4; k++) {
				if (verify_sec(rbuf + k * 4096, i + k, ver[i + k])) {
					fprintf(stderr, "W2 verify fail lba %u\n", i + k);
					return 3;
				}
			}
			continue;
		}
#endif
		for (k = 0; k < 4; k++) {
			if (ftl_read_sector(f, i + k, rbuf + k * 4096))
				return 3;
			if (verify_sec(rbuf + k * 4096, i + k, ver[i + k])) {
				fprintf(stderr, "W2 verify fail lba %u\n", i + k);
				return 3;
			}
		}
	}
	s1 = take_snap(f, sim);
	snprintf(note, sizeof(note), "RA=%.2fx nc_hit=%llu nc_miss=%llu",
		 (double)(s1.nread - s0.nread) / (n / 4.0),
		 (unsigned long long)(s1.st.nc_hit - s0.st.nc_hit),
		 (unsigned long long)(s1.st.nc_miss - s0.st.nc_miss));
	print_row("W2_seq_read_16MiB", &s0, &s1, n / 4, note);

	/* W3: 1-sector hot random write + fsync (2000 ops over 64 hot LBAs = journal/SQLite) */
	n = 2000;
	s0 = take_snap(f, sim);
	for (i = 0; i < n; i++) {
		u32 lba = 100 + (rnd() % 64);

		ver[lba]++;
		fill_sec(buf, lba, ver[lba]);
		if (ftl_write_sector(f, lba, buf) || ftl_flush(f))
			return 4;
	}
	s1 = take_snap(f, sim);
	snprintf(note, sizeof(note), "data=%llu log=%llu inl=%llu evac=%llu WA=%.2f",
		 (unsigned long long)(s1.st.prog_data - s0.st.prog_data),
		 (unsigned long long)(s1.st.prog_log - s0.st.prog_log),
		 (unsigned long long)(s1.st.log_inline - s0.st.log_inline),
		 (unsigned long long)(s1.st.evac_pages - s0.st.evac_pages),
		 (s1.nprog - s0.nprog) * 4.0 / n);
	print_row("W3_fsync_1sec_hot", &s0, &s1, n, note);

	/* W4: 2-sector mixed write + fsync (1000 ops: 1 new data LBA + 1 hot journal LBA) */
	n = 1000;
	s0 = take_snap(f, sim);
	for (i = 0; i < n; i++) {
		u32 d_lba = 5000 + i;
		u32 j_lba = 200 + (i & 15);

		ver[d_lba]++;
		fill_sec(buf, d_lba, ver[d_lba]);
		if (ftl_write_sector(f, d_lba, buf))
			return 5;
		ver[j_lba]++;
		fill_sec(buf, j_lba, ver[j_lba]);
		if (ftl_write_sector(f, j_lba, buf) || ftl_flush(f))
			return 5;
	}
	s1 = take_snap(f, sim);
	snprintf(note, sizeof(note), "data=%llu log=%llu inl=%llu evac=%llu WA=%.2f",
		 (unsigned long long)(s1.st.prog_data - s0.st.prog_data),
		 (unsigned long long)(s1.st.prog_log - s0.st.prog_log),
		 (unsigned long long)(s1.st.log_inline - s0.st.log_inline),
		 (unsigned long long)(s1.st.evac_pages - s0.st.evac_pages),
		 (s1.nprog - s0.nprog) * 4.0 / (2.0 * n));
	print_row("W4_fsync_2sec_fc", &s0, &s1, n, note);

	/* Verify all written data so far */
	for (i = 0; i < 6500; i++) {
		if (!ver[i])
			continue;
		if (ftl_read_sector(f, i, rbuf) || verify_sec(rbuf, i, ver[i])) {
			fprintf(stderr, "verify fail lba %u after W4\n", i);
			return 5;
		}
	}

	/* W5: Trim sparse range (32000 unmapped sectors + 2000 mapped sectors) */
	s0 = take_snap(f, sim);
	if (ftl_trim(f, 8000, 32000))
		return 6;
	if (ftl_trim(f, 2000, 2000))
		return 6;
	for (i = 2000; i < 4000; i++)
		ver[i] = 0;
	s1 = take_snap(f, sim);
	snprintf(note, sizeof(note), "nc_hit=%llu nc_miss=%llu",
		 (unsigned long long)(s1.st.nc_hit - s0.st.nc_hit),
		 (unsigned long long)(s1.st.nc_miss - s0.st.nc_miss));
	print_row("W5_trim_34k_sparse", &s0, &s1, 34000, note);

	/* W6: Large commit (8000 memdelta entries) */
	for (i = 0; i < 8000; i++) {
		u32 lba = 10000 + ((i * 7919) % 16000);

		ver[lba]++;
		fill_sec(buf, lba, ver[lba]);
		if (ftl_write_sector(f, lba, buf))
			return 7;
	}
	s0 = take_snap(f, sim);
	if (ftl_commit(f))
		return 7;
	s1 = take_snap(f, sim);
	snprintf(note, sizeof(note), "nodes=%llu evac=%llu",
		 (unsigned long long)(s1.st.prog_node - s0.st.prog_node),
		 (unsigned long long)(s1.st.evac_pages - s0.st.evac_pages));
	print_row("W6_commit_8k_deltas", &s0, &s1, 1, note);

	/* W7: Aged mount (after 100 commits in current anchor) + peek_sec_size */
	for (i = 0; i < 100; i++) {
		ver[0]++;
		fill_sec(buf, 0, ver[0]);
		if (ftl_write_sector(f, 0, buf) || ftl_commit(f))
			return 8;
	}
	if (ftl_unmount(f))
		return 8;
	mutex_unlock(&f->lock);
	ftl_destroy(f);

	s0.nread = sim->nread;
	s0.nprog = sim->nprog;
	s0.nerase = sim->nerase;
	memset(&s0.st, 0, sizeof(s0.st));
	s0.t_ms = now_ms();
	{
		u32 sec = 0;
		ret = ftl_peek_sec_size(&ftl_sim_ops, sim, page_size, ppb, &sec);
		if (ret || sec != sec_size) {
			fprintf(stderr, "peek_sec_size failed (%d, %u)\n", ret, sec);
			return 8;
		}
	}
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	mutex_lock(&f->lock);
	if (ftl_mount(f)) {
		fprintf(stderr, "mount failed\n");
		return 8;
	}
	s1 = take_snap(f, sim);
	snprintf(note, sizeof(note), "sb_seq=%llu depth=%u",
		 (unsigned long long)f->sb_seq, f->depth);
	print_row("W7_peek+mount_aged100", &s0, &s1, 1, note);

	/* W8: Post-mount GC with p2l_by_walk (crash-closed block, warm vs cold nc) */
	{
		u32 victim = FTL_BLK_NONE;
		/* Find a closed data block with live data */
		for (i = 0; i < f->geo.nblocks; i++) {
			if (f->bi[i].state == FTL_BS_CLOSED &&
			    f->bi[i].kind == FTL_BK_DATA && f->bi[i].valid > 0) {
				victim = i;
				break;
			}
		}
		if (victim != FTL_BLK_NONE) {
			/* Corrupt its summary page in RAM to force p2l_by_walk (like crash-closed) */
			memset(ftl_sim_page(sim, ftl_blk_page(f, victim, ppb - 1)), 0xff, page_size);
			s0 = take_snap(f, sim);
			if (ftl_gc_block(f, victim)) {
				fprintf(stderr, "gc_block failed\n");
				return 9;
			}
			s1 = take_snap(f, sim);
			snprintf(note, sizeof(note), "moved=%llu walk_p2l=%llu nc_hit=%llu nc_miss=%llu",
				 (unsigned long long)(s1.st.gc_moved - s0.st.gc_moved),
				 (unsigned long long)(s1.st.walk_p2l - s0.st.walk_p2l),
				 (unsigned long long)(s1.st.nc_hit - s0.st.nc_hit),
				 (unsigned long long)(s1.st.nc_miss - s0.st.nc_miss));
			print_row("W8_gc_walk_p2l", &s0, &s1, 1, note);
		}
	}

	/* Final integrity check */
	{
		u32 keys = 0;
		if (ftl_btree_check(f, &keys) || ftl_check_counts(f) || sim->violations) {
			fprintf(stderr, "FINAL INTEGRITY CHECK FAILED (violations=%llu)\n",
				(unsigned long long)sim->violations);
			return 10;
		}
		printf("INTEGRITY: PASS (keys=%u, counts=ok, violations=0)\n", keys);
	}

	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);
	free(ver);
	free(buf);
	free(rbuf);
	return 0;
}
