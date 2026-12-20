// SPDX-License-Identifier: GPL-2.0
/*
 * tests/ftl_bench.c - write amplification and RAM use on an iPad-shaped
 * volume (16 KiB pages, 128-page SLC blocks, 4 KiB sectors), scaled to
 * 256 blocks (512 MiB of simulated NAND). Not a pass/fail test.
 *
 *   build/ftl_bench [blocks] [memdelta_max] [op_percent]   (defaults 256 16384 7,
 *   the kernel module's defaults)
 */
#include <time.h>
#include "../ftl_core.h"
#include "../ftl_sim.h"

void ftl_user_seed(u32 seed);

static u64 rng = 0x2545f4914f6cdd1dULL;

static u32 rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (u32)(rng >> 16);
}

static size_t ram_bytes(const struct ftl *f)
{
	size_t b = sizeof(*f);

	b += f->md.max * sizeof(struct ftl_delta) + (f->md.hmask + 1) * sizeof(u32);
	b += (FTL_MAX_TREE_DEPTH + 2) * (size_t)f->wcap * sizeof(struct ftl_kv);
	b += (size_t)f->nc_n * (f->geo.page_size + sizeof(struct ftl_ncache_ent));
	b += FTL_MAX_TREE_DEPTH * (size_t)f->geo.page_size;		/* walk */
	b += 3 * (size_t)f->geo.page_size;				/* pg_a, pg_b, log */
	b += FTL_NR_STREAMS * ((size_t)f->geo.page_size +
			       (f->geo.ppb - 1) * f->geo.spp * sizeof(u32));
	b += f->geo.ppb * f->geo.spp * sizeof(u32);			/* gc_p2l */
	b += f->geo.nblocks * sizeof(struct ftl_blkinfo);
	return b;
}

static void report(const char *what, struct ftl *f, struct ftl_sim *sim,
		   u64 user, u64 p0, u64 e0, struct ftl_stats *s0, double secs)
{
	const struct ftl_stats *s = &f->stats;
	u64 progs = sim->nprog - p0;
	double per = (double)f->geo.spp;	/* sectors per NAND page */

	printf("%-28s WA %.2f  (%llu sectors -> %llu page programs, %llu erases, %.1fs)\n",
	       what, progs * per / (double)user, (unsigned long long)user,
	       (unsigned long long)progs, (unsigned long long)(sim->nerase - e0), secs);
	printf("%28s data %llu  gc %llu  node %llu  log %llu  super %llu  ec %llu  summary %llu\n", "",
	       (unsigned long long)(s->prog_data - s0->prog_data),
	       (unsigned long long)(s->prog_gc - s0->prog_gc),
	       (unsigned long long)(s->prog_node - s0->prog_node),
	       (unsigned long long)(s->prog_log - s0->prog_log),
	       (unsigned long long)(s->prog_super - s0->prog_super),
	       (unsigned long long)(s->prog_ec - s0->prog_ec),
	       (unsigned long long)(s->prog_sum - s0->prog_sum));
	printf("%28s commits %llu, GC %llu data + %llu node blocks, depth %u\n", "",
	       (unsigned long long)(s->commits - s0->commits),
	       (unsigned long long)(s->gc_data_blocks - s0->gc_data_blocks),
	       (unsigned long long)(s->gc_node_blocks - s0->gc_node_blocks), f->depth);
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	u32 nblk = argc > 1 ? atoi(argv[1]) : 256;
	struct ftl_params par = {
		.memdelta_max = argc > 2 ? atoi(argv[2]) : 16384,
		.op_percent = argc > 3 ? atoi(argv[3]) : 7,
	};
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	struct ftl_stats s0;
	u8 *buf = malloc(4096);
	u64 p0, e0, n, i;
	double t0;

	ftl_user_seed(1);
	if (ftl_geo_init(&geo, 16384, 128, nblk, 4096))
		return 1;
	sim = ftl_sim_create(16384, 128, nblk, 1);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	mutex_lock(&f->lock);
	if (ftl_format(f)) {
		fprintf(stderr, "format failed\n");
		return 1;
	}
	printf("volume: %u blocks x 128 x 16 KiB = %u MiB NAND, %u MiB exported (%.1f%%), reserve %u blocks, op %u%%\n",
	       nblk, nblk * 2, f->user_sectors / 256,
	       100.0 * f->user_sectors / (nblk * 128.0 * 4), f->reserve, par.op_percent);
	printf("RAM: %.2f MiB (memdelta_max %u, fan-out %u, node cache %u pages)\n",
	       ram_bytes(f) / 1048576.0, f->md.max, f->node_cap, f->nc_n);

	/* 1. sequential fill, flush every 1 MiB */
	memset(buf, 0x5a, 4096);
	s0 = f->stats; p0 = sim->nprog; e0 = sim->nerase; t0 = now();
	for (i = 0; i < f->user_sectors; i++) {
		put_unaligned_le32((u32)i, buf);
		if (ftl_write_sector(f, (u32)i, buf) ||
		    (i % 256 == 255 && ftl_flush(f)))
			return 2;
	}
	ftl_flush(f);
	report("sequential fill", f, sim, f->user_sectors, p0, e0, &s0, now() - t0);

	/* 2. random 4 KiB overwrites, 2x the volume, fsync every 64 writes */
	n = 2ULL * f->user_sectors;
	s0 = f->stats; p0 = sim->nprog; e0 = sim->nerase; t0 = now();
	for (i = 0; i < n; i++) {
		u32 lba = rnd() % f->user_sectors;

		put_unaligned_le32(lba, buf);
		if (ftl_write_sector(f, lba, buf) || (i % 64 == 63 && ftl_flush(f)))
			return 3;
	}
	ftl_flush(f);
	report("random 4K, fsync/64", f, sim, n, p0, e0, &s0, now() - t0);

	/* 3. same, fsync after every write (worst case for the log) */
	n = f->user_sectors / 4;
	s0 = f->stats; p0 = sim->nprog; e0 = sim->nerase; t0 = now();
	for (i = 0; i < n; i++) {
		u32 lba = rnd() % f->user_sectors;

		if (ftl_write_sector(f, lba, buf) || ftl_flush(f))
			return 4;
	}
	report("random 4K, fsync/1", f, sim, n, p0, e0, &s0, now() - t0);

	/* 4. crash with a full memdelta, then time and count the recovery */
	for (i = 0; i < f->md.max / 2; i++) {
		u32 lba = rnd() % f->user_sectors;

		if (ftl_write_sector(f, lba, buf) || (i % 64 == 63 && ftl_flush(f)))
			return 5;
	}
	ftl_flush(f);
	n = f->md.n;
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	mutex_lock(&f->lock);
	p0 = sim->nread; t0 = now();
	if (ftl_mount(f))
		return 6;
	printf("%-28s %llu memdelta entries replayed, %llu page reads (%.1f MiB), %.2fs on this CPU\n",
	       "mount after crash", (unsigned long long)f->stats.replayed,
	       (unsigned long long)(sim->nread - p0),
	       (sim->nread - p0) * 16384.0 / 1048576.0, now() - t0);
	(void)n;
	mutex_unlock(&f->lock);
	ftl_destroy(f);
	ftl_sim_destroy(sim);
	free(buf);
	return 0;
}
