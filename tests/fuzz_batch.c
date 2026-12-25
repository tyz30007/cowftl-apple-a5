// SPDX-License-Identifier: GPL-2.0
/*
 * fuzz_batch.c - long sequential writes, as a file system sends them, of data
 * that compresses and data that does not, with small synchronous writes, trims,
 * flushes and background work between them, on a volume that goes round its flash many
 * times.  Every write must succeed (the live data stays under LIVE percent of
 * the volume) and every sector must read back as last written.  With GO_ON=1 in
 * the environment it carries on after a write that failed: then only the sectors
 * of that request may hold something else.
 *
 * fuzz_batch SEED OPS [BLOCKS PPB BATCH LIVE]
 */
#include <stdarg.h>
#include "ftl_core.h"
#include "ftl_sim.h"

#define SEC 4096

void ftl_user_seed(u32 seed);

static u64 r_ = 88172645463325252ULL;
static u32 *ver;	/* version last written, 0 = zeroes */
static bool *maybe;	/* its last write failed */
static u32 live, nsec;

static u32 rnd(u32 n)
{
	r_ ^= r_ << 13;
	r_ ^= r_ >> 7;
	r_ ^= r_ << 17;
	return n ? (u32)(r_ >> 16) % n : 0;
}

static void fill(u8 *b, u32 lba, u32 v)
{
	u64 x = ((u64)lba << 32 | v) * 0x9e3779b97f4a7c15ULL + 1;
	u32 len = SEC, i;

	/* two files of three compress, their sectors to different sizes */
	if ((v >> 7) % 3)
		len = 8 + v * 40 % 2560;
	for (i = 0; i < len; i += 8) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		memcpy(b + i, &x, 8);
	}
	for (x = v; i < SEC; i += 8)
		memcpy(b + i, &x, 8);
	memcpy(b, &lba, 4);
	memcpy(b + 4, &v, 4);
}

static int check(struct ftl *f, u32 lba, u32 n, const char *when, u32 op)
{
	static u8 got[512 * SEC], want[SEC];
	u32 bad = 0, first = 0, gv = 0, i;
	int ret = ftl_read_sectors(f, lba, n, got);

	if (ret) {
		printf("op %u %s: read %u+%u: %d\n", op, when, lba, n, ret);
		return 1;
	}
	for (i = 0; i < n; i++) {
		if (ver[lba + i])
			fill(want, lba + i, ver[lba + i]);
		else
			memset(want, 0, SEC);
		if (!maybe[lba + i] && memcmp(want, got + i * SEC, SEC)) {
			if (!bad++) {
				first = i;
				memcpy(&gv, got + i * SEC + 4, 4);
			}
		}
	}
	if (bad)
		printf("op %u %s: %u of %u sectors wrong in %u+%u, first %u: version %u, not %u\n",
		       op, when, bad, n, lba, n, lba + first, gv, ver[lba + first]);
	return bad != 0;
}

int main(int c, char **a)
{
	u32 seed = c > 1 ? atoi(a[1]) : 1, ops = c > 2 ? atoi(a[2]) : 20000;
	u32 nb = c > 3 ? atoi(a[3]) : 128, ppb = c > 4 ? atoi(a[4]) : 128;
	u32 batch = c > 5 ? atoi(a[5]) : 4, pct = c > 6 ? atoi(a[6]) : 50;
	struct ftl_params par = {
		.memdelta_max = 16384, .op_percent = 7, .write_batch = batch,
		.inline_defer = true, .mark_free = true, .compress = true,
		.comp_inline = true, .ext_log = true, .hotcold = true,
		.dualbus = true, .cbw_gc = true, .zero_elide = true,
		.pre_erase = true, .fast_cksum = true, .varint_leaves = true,
		.inc_gc = true, .cascade_codec = true, .cdata_cache = true,
	};
	static u8 buf[512 * SEC];
	u32 v = 0, bad = 0, fails = 0, op, i;
	struct ftl_geo geo;
	struct ftl_sim *sim;
	struct ftl *f;
	bool go_on = getenv("GO_ON");
	int ret;

	r_ += seed * 1000003ull;
	ftl_user_seed(seed);
	if (ftl_geo_init(&geo, 16384, ppb, nb, SEC))
		return 3;
	sim = ftl_sim_create(16384, ppb, nb, seed);
	f = ftl_create(&geo, &ftl_sim_ops, sim, &par);
	mutex_lock(&f->lock);
	if (ftl_format(f))
		return 3;
	nsec = f->user_sectors;
	ver = calloc(nsec, 4);
	maybe = calloc(nsec, 1);

	for (op = 0; op < ops && bad < 3 && (go_on || fails < 3) && !f->ro; op++) {
		u32 k = rnd(100), n, lba;

		if (k < 45) {		/* a file, in requests of up to 128 sectors */
			n = 16 + rnd(315);
			lba = rnd((nsec - n) / 8) * 8;
			if (live + n > (u64)nsec * pct / 100) {
				k = 80;
			} else {
				for (i = 0; i < n; i++) {
					live += !ver[lba + i];
					ver[lba + i] = ++v;
					fill(buf + i * SEC, lba + i, v);
				}
				for (i = 0; i < n; i += 128) {
					u32 m = min_t(u32, 128, n - i);

					ret = ftl_write_sectors(f, lba + i, m, buf + i * SEC, true, false);
					memset(maybe + lba + i, ret != 0, m);
					if (ret) {
						fails++;
						if (go_on)
							continue;
						printf("op %u: write %u+%u: %d (free %u, reserve %u)\n",
						       op, lba + i, m, ret, f->nfree, f->reserve);
						break;
					}
				}
				if (rnd(2)) {
					ret = ftl_flush(f);
					if (ret) {
						fails++;
						printf("op %u: flush: %d (free %u, reserve %u)\n",
						       op, ret, f->nfree, f->reserve);
					}
				}
				if (!fails || go_on)
					bad += check(f, lba, n, "after writing it", op);
			}
		} else if (k < 65) {	/* the journal */
			n = 1 + rnd(4);
			lba = rnd(64);
			for (i = 0; i < n; i++) {
				live += !ver[lba + i];
				ver[lba + i] = ++v;
				fill(buf + i * SEC, lba + i, v);
			}
			ret = ftl_write_sectors(f, lba, n, buf, false, true);
			memset(maybe + lba, ret != 0, n);
			if (!ret)
				ret = ftl_flush(f);
			if (ret) {
				fails++;
				printf("op %u: small write: %d (free %u, reserve %u)\n",
				       op, ret, f->nfree, f->reserve);
			}
		} else if (k < 75) {
			ret = ftl_maintain(f, rnd(2));
			if (ret) {
				fails++;
				printf("op %u: maintain: %d\n", op, ret);
			}
		}
		if (k >= 75) {		/* a file goes */
			n = 64 + rnd(448);
			lba = rnd((nsec - n) / 8) * 8;
			ret = ftl_trim(f, lba, n);
			if (ret) {
				fails++;
				printf("op %u: trim: %d\n", op, ret);
			}
			for (i = 0; i < n; i++) {
				live -= ver[lba + i] != 0;
				ver[lba + i] = 0;
				maybe[lba + i] = ret != 0;
			}
		}
		if (!(op % 500) && (!fails || go_on))
			for (i = 0; i < nsec; i += 512)
				bad += check(f, i, min_t(u32, 512, nsec - i), "everything", op);
	}
	printf("seed %u batch %u: %u wrong, %u failed; %u ops, %u versions, %llu erases, %llu violations, ro %d\n",
	       seed, batch, bad, fails, op, v, (unsigned long long)sim->nerase,
	       (unsigned long long)sim->violations, f->ro);
	return bad || fails || sim->violations;
}
