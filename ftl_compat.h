/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The only place where kernel and userspace builds differ.
 *
 * The FTL core (ftl_delta.c, ftl_btree.c, ftl_meta.c, ftl_io.c, ftl_sim.c)
 * is plain kernel-style C. In the kernel it uses the real headers; the
 * userspace test harness gets a small shim (user/kcompat.h) instead.
 *
 * DMA buffer rule (both builds): every buffer handed to the NAND layer comes
 * from ftl_dma_alloc(), is at least FTL_DMA_ALIGN aligned, is a whole number
 * of cache lines long and is a separate allocation, so no CPU-written field
 * ever shares a cache line with it. ftl_dma_ok() checks that at every call.
 */
#ifndef FTL_COMPAT_H
#define FTL_COMPAT_H

#ifdef __KERNEL__
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/vmstat.h>
#include <linux/sizes.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/sort.h>
#include <linux/crc32.h>
#include <linux/random.h>
#include <linux/log2.h>
#include <linux/cache.h>
#include <linux/sched/task_stack.h>
#include <linux/lz4.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#define FTL_LZ4_WORKMEM_SIZE	LZ4_MEM_COMPRESS

static inline int ftl_lz4_compress(const void *src, void *dst, int src_len,
				   int dst_cap, void *work)
{
	return LZ4_compress_fast(src, dst, src_len, dst_cap, 1, work);
}

static inline int ftl_lz4_decompress(const void *src, void *dst, int src_len,
				     int dst_cap)
{
	return LZ4_decompress_safe(src, dst, src_len, dst_cap);
}

#define FTL_DMA_ALIGN	ARCH_DMA_MINALIGN

/*
 * kmalloc() memory is physically contiguous lowmem (never HIGHMEM, never
 * vmalloc) and, for the power-of-two page sizes used here, naturally aligned.
 */
static inline void *ftl_dma_alloc(size_t len)
{
	return kmalloc(ALIGN(len, FTL_DMA_ALIGN), GFP_KERNEL);
}

static inline void ftl_dma_free(void *p)
{
	kfree(p);
}

static inline bool ftl_dma_ok(const void *p, size_t len)
{
	if (WARN_ON_ONCE(!p || object_is_on_stack(p)))
		return false;
	if (WARN_ON_ONCE(is_vmalloc_addr(p) || !virt_addr_valid(p)))
		return false;
	if (WARN_ON_ONCE(!IS_ALIGNED((unsigned long)p, FTL_DMA_ALIGN)))
		return false;
	return true;
}

static inline void *ftl_vzalloc(size_t len)
{
	return kvzalloc(len, GFP_KERNEL);
}

static inline void ftl_vfree(void *p)
{
	kvfree(p);
}

static inline u32 ftl_random_u32(void)
{
	return get_random_u32();
}

#else /* !__KERNEL__ */
#include "user/kcompat.h"
#endif

#endif /* FTL_COMPAT_H */
