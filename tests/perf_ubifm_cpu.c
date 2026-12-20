// SPDX-License-Identifier: GPL-2.0
/*
 * tests/perf_ubifm_cpu.c - Microbenchmark of Linux UBI fastmap CPU bottlenecks
 * on iPad mini 1 geometry (4,085 PEBs, 200+100 pools, 2,064,384 B LEB).
 *
 * Compares stock drivers/mtd/ubi/fastmap.c algorithms:
 *   1. ubi_attach_fastmap() EBA->used O(N^2) linked-list linear scan
 *   2. scan_pool() -> unmap_peb() O(P * N) full RB-tree scan per free pool PEB
 *   3. crc32() over full 2 MiB fm_buf (including ~2.01 MiB of 0xFF padding)
 * against O(1) pnum-indexed lookup + exact GF(2) crc32_combine_ff() for the
 * 0xFF tail. Verifies bit-exact equivalence of both CRC and attach state.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PEB_COUNT	4085
#define LEB_SIZE	2064384u
#define FM_USED_BYTES	49152u	/* 3 x 16 KiB pages (iPad's live 48,784 B fastmap) */
#define POOL_SIZE	300	/* 200 + 100 default on 4085 PEBs */

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* ---- Standard IEEE 802.3 CRC32 (matches Linux kernel crc32_le / crc32) ---- */
static uint32_t crc_tab[256];

static void crc32_init(void)
{
	uint32_t i, j, c;

	for (i = 0; i < 256; i++) {
		c = i;
		for (j = 0; j < 8; j++)
			c = (c & 1) ? (0xedb88320U ^ (c >> 1)) : (c >> 1);
		crc_tab[i] = c;
	}
}

static uint32_t crc32_le_ref(uint32_t crc, const uint8_t *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		crc = crc_tab[(crc ^ buf[i]) & 0xff] ^ (crc >> 8);
	return crc;
}

/*
 * Exact GF(2) affine stepping for extending CRC32 with @len bytes of 0xFF:
 * One step: crc' = (crc >> 8) ^ crc_tab[(crc ^ 0xFF) & 0xFF]
 * Since this is an affine map over GF(2)^32: f(x) = M * x ^ c,
 * iterating f^n(x) takes O(log n) 32x32 bit-matrix squarings (~21 steps for 2 MiB)
 * and produces the EXACT bit-identical CRC32 without touching the 2 MiB buffer.
 */
static uint32_t gf2_mat_vec(const uint32_t mat[32], uint32_t vec)
{
	uint32_t sum = 0;
	int i = 0;

	while (vec) {
		if (vec & 1)
			sum ^= mat[i];
		vec >>= 1;
		i++;
	}
	return sum;
}

static void gf2_mat_sq(uint32_t dst[32], const uint32_t src[32])
{
	int i;

	for (i = 0; i < 32; i++)
		dst[i] = gf2_mat_vec(src, src[i]);
}

static uint32_t crc32_extend_ff(uint32_t crc, size_t len)
{
	uint32_t even[32], odd[32], c_vec;
	uint32_t i;

	if (!len)
		return crc;

	/* Step-1 linear part M (effect of 1 byte of 0x00 on state) and affine offset c */
	c_vec = crc_tab[0xff]; /* f(0) = crc_tab[0 ^ 0xff] ^ 0 */
	for (i = 0; i < 32; i++) {
		uint32_t b = 1u << i;
		/* f(b) ^ f(0) = linear part M * e_i */
		even[i] = ((b >> 8) ^ crc_tab[(b ^ 0xff) & 0xff]) ^ c_vec;
	}

	/* Binary exponentiation of affine map (M, c):
	 * (M, c) composed with (M, c) = (M^2, M*c ^ c) */
	while (len) {
		if (len & 1)
			crc = gf2_mat_vec(even, crc) ^ c_vec;
		len >>= 1;
		if (!len)
			break;
		c_vec = gf2_mat_vec(even, c_vec) ^ c_vec;
		gf2_mat_sq(odd, even);
		memcpy(even, odd, sizeof(even));
	}
	return crc;
}

/* ---- Linked list + array model of ubi_attach_fastmap() & unmap_peb() ---- */
struct aeb {
	int pnum;
	int lnum;
	int vol_id;
	struct aeb *next, *prev;
	int in_vol;
};

static uint32_t rng_state = 0x12345678u;
static uint32_t xrand(void)
{
	uint32_t x = rng_state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rng_state = x;
	return x;
}

static void shuffle(int *a, int n)
{
	int i;

	for (i = n - 1; i > 0; i--) {
		int j = xrand() % (i + 1);
		int t = a[i];
		a[i] = a[j];
		a[j] = t;
	}
}

static void bench_attach(int used_n, int pool_n, int reps)
{
	int *perm = malloc(sizeof(int) * PEB_COUNT);
	int *eba = malloc(sizeof(int) * PEB_COUNT);
	int *pool = malloc(sizeof(int) * pool_n);
	struct aeb *nodes = malloc(sizeof(struct aeb) * PEB_COUNT);
	struct aeb **vol_nodes = malloc(sizeof(struct aeb *) * PEB_COUNT);
	struct aeb **by_pnum = malloc(sizeof(struct aeb *) * PEB_COUNT);
	int i, r;
	double t0, t_stock, t_opt;
	uint64_t stock_checksum = 0, opt_checksum = 0;

	for (i = 0; i < PEB_COUNT; i++)
		perm[i] = i;
	shuffle(perm, PEB_COUNT);

	/* Used list contains perm[0..used_n-1]; pool contains perm[used_n..used_n+pool_n-1] */
	for (i = 0; i < PEB_COUNT; i++)
		eba[i] = -1;
	for (i = 0; i < used_n; i++)
		eba[i] = perm[i];
	/* Shuffle EBA order relative to used list (realistic after wear-leveling/writes) */
	shuffle(eba, used_n);
	for (i = 0; i < pool_n; i++)
		pool[i] = perm[used_n + i];

	/* --- Stock O(N^2) used list scan + O(P*N) unmap_peb scan --- */
	t0 = now_ms();
	for (r = 0; r < reps; r++) {
		struct aeb head = { .next = &head, .prev = &head };
		int vol_cnt = 0;

		/* Build used doubly-linked list in perm order */
		for (i = 0; i < used_n; i++) {
			struct aeb *a = &nodes[i];
			a->pnum = perm[i];
			a->lnum = -1;
			a->in_vol = 0;
			a->prev = head.prev;
			a->next = &head;
			head.prev->next = a;
			head.prev = a;
		}
		/* Stock EBA loop: linear walk of &used for every mapped LEB */
		for (i = 0; i < used_n; i++) {
			int pnum = eba[i];
			struct aeb *cur, *found = NULL;

			for (cur = head.next; cur != &head; cur = cur->next) {
				if (cur->pnum == pnum) {
					found = cur;
					break;
				}
			}
			if (found) {
				found->prev->next = found->next;
				found->next->prev = found->prev;
				found->lnum = i;
				found->in_vol = 1;
				vol_nodes[vol_cnt++] = found;
				stock_checksum += (uint32_t)(found->pnum ^ i);
			}
		}
		/* Stock unmap_peb(): for each free pool PEB, scan all mapped volume nodes */
		for (i = 0; i < pool_n; i++) {
			int pnum = pool[i];
			int k;

			for (k = 0; k < vol_cnt; k++) {
				if (vol_nodes[k] && vol_nodes[k]->pnum == pnum) {
					vol_nodes[k]->in_vol = 0;
					vol_nodes[k] = NULL;
					break;
				}
			}
		}
	}
	t_stock = (now_ms() - t0) / reps;

	/* --- Optimized O(1) pnum-indexed lookup for both EBA & unmap_peb --- */
	t0 = now_ms();
	for (r = 0; r < reps; r++) {
		struct aeb head = { .next = &head, .prev = &head };

		memset(by_pnum, 0, sizeof(struct aeb *) * PEB_COUNT);
		for (i = 0; i < used_n; i++) {
			struct aeb *a = &nodes[i];
			a->pnum = perm[i];
			a->lnum = -1;
			a->in_vol = 0;
			a->prev = head.prev;
			a->next = &head;
			head.prev->next = a;
			head.prev = a;
			by_pnum[a->pnum] = a;
		}
		for (i = 0; i < used_n; i++) {
			int pnum = eba[i];
			struct aeb *found = by_pnum[pnum];

			if (found) {
				found->prev->next = found->next;
				found->next->prev = found->prev;
				found->lnum = i;
				found->in_vol = 1;
				opt_checksum += (uint32_t)(found->pnum ^ i);
			}
		}
		for (i = 0; i < pool_n; i++) {
			int pnum = pool[i];
			struct aeb *found = by_pnum[pnum];

			if (found && found->in_vol) {
				found->in_vol = 0;
				by_pnum[pnum] = NULL;
			}
		}
	}
	t_opt = (now_ms() - t0) / reps;

	if (stock_checksum != opt_checksum) {
		fprintf(stderr, "CHECKSUM MISMATCH!\n");
		exit(1);
	}
	printf("used=%4d pool=%3d | stock=%8.3f ms | opt=%6.3f ms | speedup=%6.1fx\n",
	       used_n, pool_n, t_stock, t_opt, t_stock / (t_opt > 1e-6 ? t_opt : 1e-6));

	free(perm);
	free(eba);
	free(pool);
	free(nodes);
	free(vol_nodes);
	free(by_pnum);
}

int main(void)
{
	uint8_t *fm_buf = malloc(LEB_SIZE);
	uint32_t c_full, c_fast;
	double t0, t_full, t_fast;
	int i, reps = 200;

	crc32_init();

	printf("=== UBI Fastmap Attach CPU Scaling (4085 PEBs, iPad geometry) ===\n");
	bench_attach(250, POOL_SIZE, 200);
	bench_attach(500, POOL_SIZE, 100);
	bench_attach(1000, POOL_SIZE, 50);
	bench_attach(2000, POOL_SIZE, 20);
	bench_attach(3500, POOL_SIZE, 10);

	/* Benchmark CRC32 over full 2 MiB vs sparse + GF(2) 0xFF-tail */
	for (i = 0; i < (int)FM_USED_BYTES; i++)
		fm_buf[i] = (uint8_t)(xrand() & 0xff);
	memset(fm_buf + FM_USED_BYTES, 0xff, LEB_SIZE - FM_USED_BYTES);

	c_full = crc32_le_ref(~0u, fm_buf, LEB_SIZE);
	c_fast = crc32_extend_ff(crc32_le_ref(~0u, fm_buf, FM_USED_BYTES),
				 LEB_SIZE - FM_USED_BYTES);
	if (c_full != c_fast) {
		fprintf(stderr, "CRC32 MISMATCH: full=%08x fast=%08x\n", c_full, c_fast);
		return 1;
	}

	t0 = now_ms();
	for (i = 0; i < reps; i++)
		c_full ^= crc32_le_ref(~0u, fm_buf, LEB_SIZE);
	t_full = (now_ms() - t0) / reps;

	t0 = now_ms();
	for (i = 0; i < reps; i++)
		c_fast ^= crc32_extend_ff(crc32_le_ref(~0u, fm_buf, FM_USED_BYTES),
					  LEB_SIZE - FM_USED_BYTES);
	t_fast = (now_ms() - t0) / reps;

	printf("\n=== UBI Fastmap CRC32 (48 KiB data + 1968 KiB 0xFF tail = 2016 KiB) ===\n");
	printf("full_2MiB=%7.3f ms | sparse+gf2_ff=%6.3f ms | speedup=%5.1fx | bit_exact=%s\n",
	       t_full, t_fast, t_full / (t_fast > 1e-6 ? t_fast : 1e-6),
	       c_full == c_fast ? "PASS" : "FAIL");

	free(fm_buf);
	return 0;
}
