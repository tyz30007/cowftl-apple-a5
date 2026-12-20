/* SPDX-License-Identifier: GPL-2.0 */
/*
 * user/kcompat.h - minimal kernel API shim for the userspace test harness.
 *
 * Only what the FTL core uses. Byte-order helpers are byte-wise so that the
 * harness behaves the same on any host, and so that an unaligned buffer can
 * never be dereferenced as a wider type (UBSan -fsanitize=alignment checks it).
 */
#ifndef FTL_USER_KCOMPAT_H
#define FTL_USER_KCOMPAT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <assert.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef int64_t s64;

#define U32_MAX		0xffffffffU
#define GFP_KERNEL	0
#define GFP_NOIO	0
#define __must_check	__attribute__((warn_unused_result))
#define likely(x)	__builtin_expect(!!(x), 1)
#define unlikely(x)	__builtin_expect(!!(x), 0)
#define fallthrough	__attribute__((fallthrough))
#define ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))
#define BIT(n)		(1UL << (n))
#define DIV_ROUND_UP(n, d)	(((n) + (d) - 1) / (d))
#define ALIGN(x, a)	(((x) + ((a) - 1)) & ~((__typeof__(x))(a) - 1))
#define IS_ALIGNED(x, a)	(((x) & ((__typeof__(x))(a) - 1)) == 0)
#define min(a, b)	({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a < _b ? _a : _b; })
#define max(a, b)	({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a > _b ? _a : _b; })
#define min_t(t, a, b)	({ t _a = (a); t _b = (b); _a < _b ? _a : _b; })
#define max_t(t, a, b)	({ t _a = (a); t _b = (b); _a > _b ? _a : _b; })
#define swap(a, b)	do { __typeof__(a) _t = (a); (a) = (b); (b) = _t; } while (0)
#define BUILD_BUG_ON(c)	_Static_assert(!(c), #c)

/* ---- logging and assertions ------------------------------------------- */
extern int ftl_user_verbose;
extern unsigned long ftl_user_warnings;

#define pr_err(fmt, ...)	fprintf(stderr, "cowftl: " fmt, ##__VA_ARGS__)
#define pr_warn(fmt, ...)	fprintf(stderr, "cowftl: " fmt, ##__VA_ARGS__)
#define pr_notice(fmt, ...)	do { if (ftl_user_verbose) fprintf(stderr, "cowftl: " fmt, ##__VA_ARGS__); } while (0)
#define pr_info(fmt, ...)	do { if (ftl_user_verbose) fprintf(stderr, "cowftl: " fmt, ##__VA_ARGS__); } while (0)
#define pr_debug(fmt, ...)	do { if (ftl_user_verbose > 1) fprintf(stderr, "cowftl: " fmt, ##__VA_ARGS__); } while (0)

#define WARN_ON(c) ({							\
	bool _w = !!(c);						\
	if (unlikely(_w)) {						\
		ftl_user_warnings++;					\
		fprintf(stderr, "WARNING %s:%d: %s\n", __FILE__,	\
			__LINE__, #c);					\
	}								\
	_w;								\
})
#define WARN_ON_ONCE(c)	WARN_ON(c)
#define BUG_ON(c)	do { if (unlikely(c)) { fprintf(stderr, "BUG %s:%d: %s\n", __FILE__, __LINE__, #c); abort(); } } while (0)
#define BUG()		BUG_ON(1)

/* ---- locking (the harness is single threaded; we still check the rules) */
struct mutex {
	int held;
};
#define mutex_init(m)		((m)->held = 0)
#define mutex_destroy(m)	do { } while (0)
#define mutex_lock(m)		do { assert(!(m)->held); (m)->held = 1; } while (0)
#define mutex_unlock(m)		do { assert((m)->held); (m)->held = 0; } while (0)
#define lockdep_assert_held(m)	assert((m)->held)
#define might_sleep()		do { } while (0)

struct rw_semaphore {
	int readers;
};
#define init_rwsem(s)		((s)->readers = 0)
#define down_read(s)		((s)->readers++)
#define up_read(s)		((s)->readers--)
#define down_write(s)		do { assert((s)->readers == 0); } while (0)
#define up_write(s)		do { } while (0)
#define READ_ONCE(x)		(*(const volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v)	(*(volatile __typeof__(x) *)&(x) = (v))
#define smp_load_acquire(p)	READ_ONCE(*(p))
#define smp_store_release(p, v)	WRITE_ONCE(*(p), (v))

/* ---- memory ------------------------------------------------------------ */
#define kmalloc(n, g)		malloc(n)
#define kzalloc(n, g)		calloc(1, n)
#define kcalloc(n, s, g)	calloc(n, s)
#define kfree(p)		free(p)

static inline void *ftl_vzalloc(size_t len)
{
	return calloc(1, len ? len : 1);
}

static inline void ftl_vfree(void *p)
{
	free(p);
}

/* DMA buffer allocator with red zones and a registry (see user/kcompat.c). */
#define FTL_DMA_ALIGN	64
void *ftl_dma_alloc(size_t len);
void ftl_dma_free(void *p);
bool ftl_dma_ok(const void *p, size_t len);
unsigned long ftl_dma_outstanding(void);

/* ---- byte order: byte-wise, never a wide load from a byte pointer ------- */
static inline u16 get_unaligned_le16(const void *p)
{
	const u8 *b = p;

	return (u16)(b[0] | (b[1] << 8));
}

static inline u32 get_unaligned_le32(const void *p)
{
	const u8 *b = p;

	return (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
}

static inline u64 get_unaligned_le64(const void *p)
{
	const u8 *b = p;

	return (u64)get_unaligned_le32(b) | ((u64)get_unaligned_le32(b + 4) << 32);
}

static inline void put_unaligned_le16(u16 v, void *p)
{
	u8 *b = p;

	b[0] = (u8)v;
	b[1] = (u8)(v >> 8);
}

static inline void put_unaligned_le32(u32 v, void *p)
{
	u8 *b = p;

	b[0] = (u8)v;
	b[1] = (u8)(v >> 8);
	b[2] = (u8)(v >> 16);
	b[3] = (u8)(v >> 24);
}

static inline void put_unaligned_le64(u64 v, void *p)
{
	put_unaligned_le32((u32)v, p);
	put_unaligned_le32((u32)(v >> 32), (u8 *)p + 4);
}

/* ---- misc -------------------------------------------------------------- */
u32 crc32_le(u32 crc, const void *p, size_t len);	/* same as lib/crc32.c */
u32 ftl_random_u32(void);
void sort(void *base, size_t num, size_t size,
	  int (*cmp)(const void *, const void *), void *swap_fn);
const void *memchr_inv(const void *start, int c, size_t bytes);

#define FTL_LZ4_WORKMEM_SIZE	(4096 * sizeof(u16))
int ftl_lz4_compress(const void *src, void *dst, int src_len, int dst_cap,
		     void *work);
int ftl_lz4_decompress(const void *src, void *dst, int src_len, int dst_cap);

static inline int ilog2(u32 v)
{
	return 31 - __builtin_clz(v);
}

static inline bool is_power_of_2(unsigned long n)
{
	return n != 0 && (n & (n - 1)) == 0;
}

#endif /* FTL_USER_KCOMPAT_H */
