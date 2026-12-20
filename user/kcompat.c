// SPDX-License-Identifier: GPL-2.0
/*
 * user/kcompat.c - userspace implementations behind user/kcompat.h.
 *
 * The DMA allocator is deliberately strict: each buffer gets 64-byte red
 * zones on both sides and is listed in a registry. ftl_dma_ok() accepts only
 * a pointer inside a live registered buffer, aligned to FTL_DMA_ALIGN, whose
 * red zones are intact. A stack buffer, a plain malloc() buffer, a buffer
 * that overran its neighbour or a misaligned pointer all fail the check, which
 * is how the harness enforces the "DMA buffers only from the DMA allocator"
 * rule that the kernel build enforces with object_is_on_stack() and friends.
 */
#include "kcompat.h"

int ftl_user_verbose;
unsigned long ftl_user_warnings;

/* ---- crc32_le: bit-reflected 0xedb88320, no pre/post inversion (as lib/crc32.c) */
static u32 crc_table[256];

static void crc_init(void)
{
	u32 i, j, c;

	for (i = 0; i < 256; i++) {
		c = i;
		for (j = 0; j < 8; j++)
			c = (c & 1) ? (c >> 1) ^ 0xedb88320U : c >> 1;
		crc_table[i] = c;
	}
}

u32 crc32_le(u32 crc, const void *p, size_t len)
{
	const u8 *b = p;

	if (!crc_table[1])
		crc_init();
	while (len--)
		crc = crc_table[(crc ^ *b++) & 0xff] ^ (crc >> 8);
	return crc;
}

/* ---- random: xorshift, seeded by the tests for reproducibility ------------ */
static u32 rnd_state = 0x12345678;

void ftl_user_seed(u32 seed)
{
	rnd_state = seed ? seed : 1;
}

u32 ftl_random_u32(void)
{
	u32 x = rnd_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rnd_state = x;
	return x;
}

void sort(void *base, size_t num, size_t size,
	  int (*cmp)(const void *, const void *), void *swap_fn)
{
	(void)swap_fn;
	qsort(base, num, size, cmp);
}

/* ---- DMA buffers ---------------------------------------------------------- */
#define RZ		64
#define RZ_BYTE		0xa5
#define MAX_DMA_BUFS	256

struct dma_rec {
	u8 *base;	/* start of the left red zone */
	size_t len;	/* usable length */
};

static struct dma_rec dma_bufs[MAX_DMA_BUFS];
static unsigned long dma_live;

static bool rz_intact(const struct dma_rec *r)
{
	size_t i;

	for (i = 0; i < RZ; i++)
		if (r->base[i] != RZ_BYTE || r->base[RZ + r->len + i] != RZ_BYTE)
			return false;
	return true;
}

void *ftl_dma_alloc(size_t len)
{
	size_t alen = ALIGN(len, (size_t)FTL_DMA_ALIGN);
	u8 *base;
	int i;

	base = aligned_alloc(FTL_DMA_ALIGN, alen + 2 * RZ);
	if (!base)
		return NULL;
	memset(base, RZ_BYTE, RZ);
	memset(base + RZ, 0, alen);
	memset(base + RZ + alen, RZ_BYTE, RZ);
	for (i = 0; i < MAX_DMA_BUFS; i++) {
		if (!dma_bufs[i].base) {
			dma_bufs[i].base = base;
			dma_bufs[i].len = alen;
			dma_live++;
			return base + RZ;
		}
	}
	free(base);
	return NULL;
}

void ftl_dma_free(void *p)
{
	int i;

	if (!p)
		return;
	for (i = 0; i < MAX_DMA_BUFS; i++) {
		if (dma_bufs[i].base && dma_bufs[i].base + RZ == p) {
			WARN_ON(!rz_intact(&dma_bufs[i]));
			free(dma_bufs[i].base);
			dma_bufs[i].base = NULL;
			dma_live--;
			return;
		}
	}
	WARN_ON(1);	/* not a DMA buffer */
	free(p);
}

bool ftl_dma_ok(const void *p, size_t len)
{
	const u8 *b = p;
	int i;

	if (!IS_ALIGNED((uintptr_t)b, (uintptr_t)FTL_DMA_ALIGN))
		return false;
	for (i = 0; i < MAX_DMA_BUFS; i++) {
		const struct dma_rec *r = &dma_bufs[i];

		if (!r->base)
			continue;
		if (b >= r->base + RZ && b + len <= r->base + RZ + r->len)
			return rz_intact(r);
	}
	return false;
}

unsigned long ftl_dma_outstanding(void)
{
	return dma_live;
}

const void *memchr_inv(const void *start, int c, size_t bytes)
{
	const u8 *p = start;
	u8 val = (u8)c;
	size_t i;

	for (i = 0; i < bytes; i++)
		if (p[i] != val)
			return p + i;
	return NULL;
}

/* ---- standard LZ4 block codec (byte-wise, strict alignment, UBSan-safe) --- */
#define LZ4_HASH_BITS	12
#define LZ4_HASH_SIZE	(1U << LZ4_HASH_BITS)
#define LZ4_MINMATCH	4
#define LZ4_LASTLIT	5
#define LZ4_MFLIMIT	12

static inline u32 lz4_hash4(const u8 *p)
{
	return (get_unaligned_le32(p) * 2654435761U) >> (32 - LZ4_HASH_BITS);
}

int ftl_lz4_compress(const void *src_p, void *dst_p, int src_len, int dst_cap,
		     void *work)
{
	const u8 *src = src_p;
	u8 *dst = dst_p;
	u16 *ht = work;
	int ip = 0, anchor = 0, op = 0;
	int mflimit = src_len - LZ4_MFLIMIT;
	int matchlimit = src_len - LZ4_LASTLIT;

	if (src_len <= 0 || src_len > 65535 || dst_cap <= 0 || !work)
		return 0;
	memset(ht, 0, LZ4_HASH_SIZE * sizeof(u16));

	if (src_len < LZ4_MFLIMIT + 1)
		goto last_literals;

	ht[lz4_hash4(src)] = 0;
	ip = 1;

	while (ip < mflimit) {
		int ref, lit, mlen, off;
		u32 h = lz4_hash4(src + ip);
		u8 *tok;

		ref = ht[h];
		ht[h] = (u16)ip;
		if (ip - ref <= 0 || ip - ref > 65535 ||
		    get_unaligned_le32(src + ref) != get_unaligned_le32(src + ip)) {
			ip++;
			continue;
		}
		/* Extend match */
		mlen = LZ4_MINMATCH;
		while (ip + mlen < matchlimit &&
		       src[ref + mlen] == src[ip + mlen])
			mlen++;

		/* Emit token + literals */
		lit = ip - anchor;
		if (op + 1 + lit + lit / 255 + 2 + mlen / 255 + 2 > dst_cap)
			return 0;
		tok = dst + op++;
		if (lit >= 15) {
			int rem = lit - 15;
			*tok = 0xf0;
			while (rem >= 255) {
				dst[op++] = 255;
				rem -= 255;
			}
			dst[op++] = (u8)rem;
		} else {
			*tok = (u8)(lit << 4);
		}
		if (lit) {
			memcpy(dst + op, src + anchor, (size_t)lit);
			op += lit;
		}
		/* Emit offset + match length */
		off = ip - ref;
		put_unaligned_le16((u16)off, dst + op);
		op += 2;
		mlen -= LZ4_MINMATCH;
		if (mlen >= 15) {
			int rem = mlen - 15;
			*tok |= 0x0f;
			while (rem >= 255) {
				dst[op++] = 255;
				rem -= 255;
			}
			dst[op++] = (u8)rem;
		} else {
			*tok |= (u8)mlen;
		}
		ip += mlen + LZ4_MINMATCH;
		anchor = ip;
		if (ip < mflimit)
			ht[lz4_hash4(src + ip - 2)] = (u16)(ip - 2);
	}

last_literals:
	{
		int lit = src_len - anchor;

		if (op + 1 + lit + lit / 255 + 1 > dst_cap)
			return 0;
		if (lit >= 15) {
			int rem = lit - 15;
			dst[op++] = 0xf0;
			while (rem >= 255) {
				dst[op++] = 255;
				rem -= 255;
			}
			dst[op++] = (u8)rem;
		} else {
			dst[op++] = (u8)(lit << 4);
		}
		if (lit) {
			memcpy(dst + op, src + anchor, (size_t)lit);
			op += lit;
		}
	}
	return op;
}

int ftl_lz4_decompress(const void *src_p, void *dst_p, int src_len, int dst_cap)
{
	const u8 *src = src_p;
	u8 *dst = dst_p;
	int ip = 0, op = 0;

	if (src_len < 0 || dst_cap < 0)
		return -1;
	while (ip < src_len) {
		u8 tok = src[ip++];
		int lit = tok >> 4;
		int mlen, off, i;

		if (lit == 15) {
			u8 b;

			do {
				if (ip >= src_len)
					return -1;
				b = src[ip++];
				lit += b;
			} while (b == 255);
		}
		if (ip + lit > src_len || op + lit > dst_cap)
			return -1;
		if (lit) {
			memcpy(dst + op, src + ip, (size_t)lit);
			ip += lit;
			op += lit;
		}
		if (ip >= src_len)
			break;
		if (ip + 2 > src_len)
			return -1;
		off = get_unaligned_le16(src + ip);
		ip += 2;
		if (!off || off > op)
			return -1;
		mlen = (tok & 0x0f) + LZ4_MINMATCH;
		if ((tok & 0x0f) == 15) {
			u8 b;

			do {
				if (ip >= src_len)
					return -1;
				b = src[ip++];
				mlen += b;
			} while (b == 255);
		}
		if (op + mlen > dst_cap)
			return -1;
		for (i = 0; i < mlen; i++)
			dst[op + i] = dst[op - off + i];
		op += mlen;
	}
	return op;
}
