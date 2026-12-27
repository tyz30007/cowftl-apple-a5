// SPDX-License-Identifier: GPL-2.0
/*
 * cowftl kernel glue: a bio-based disk on top of an MTD device.
 *
 * Load:   modprobe cowftl mtd=<name|index> [format=<same name>] [ro=1]
 * Disk:   /dev/cowftl0, logical block = the volume's sector size (4096 by
 *         default, chosen at format, read back from the superblock), volatile write
 *         cache with FUA: data is durable after REQ_PREFLUSH / REQ_FUA, or at
 *         the latest writeback_ms after it was written.
 *
 * Bio-based rather than blk-mq for one reason: blk-mq splits a
 * REQ_PREFLUSH | REQ_FUA write (every ext4 journal commit) into a flush and a
 * FUA write, and a driver cannot tell that flush from a standalone one, so it
 * costs two FTL flushes. Here the bio arrives whole and costs one: its data is
 * staged after every write completed before it, and ftl_flush() makes all of
 * them durable together. That is safe because mappings are logged in the
 * order the writes were staged and a log page is what makes them durable, so
 * this write can never be durable while an earlier one is not.
 *
 * Context rules
 *  - submit_bio() runs in the submission path: it only queues the bio on a
 *    spinlock-protected list and kicks the worker. No sleeping, no FTL work.
 *  - All FTL work (I/O, flush, commit, GC, merges) runs in one ordered
 *    WQ_MEM_RECLAIM workqueue under ftl->lock, inside memalloc_noio_save()
 *    so reclaim can never recurse into this device. The FTL itself allocates
 *    nothing after mount.
 *  - Bio pages may be HIGHMEM: data is copied through kmap_local_page() into
 *    and out of the FTL's own kmalloc() DMA buffers; MTD never sees a bio page.
 *
 * The raw page layer is the MTD API. On the iPad that is apple_mtd on
 * apple_ppn (registers, CDMA, ECC status, bad-block table); cowftl does not
 * touch the controller, so there is never a second driver on it.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/ioprio.h>
#include <linux/backing-dev.h>
#include <linux/shrinker.h>
#include <linux/mtd/mtd.h>
#if __has_include(<linux/mtd/apple_mtd.h>)
#include <linux/mtd/apple_mtd.h>
#define COWFTL_HAVE_APPLE_MTD 1
#endif
#include <linux/workqueue.h>
#include <linux/highmem.h>
#include <linux/sched/mm.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/jiffies.h>
#include <linux/completion.h>
#include "ftl_core.h"

static char *p_mtd;
module_param_named(mtd, p_mtd, charp, 0444);
MODULE_PARM_DESC(mtd, "MTD device name or number to put the FTL on");

static char *p_format;
module_param_named(format, p_format, charp, 0444);
MODULE_PARM_DESC(format, "Format if there is no valid volume: must repeat the MTD name");

static bool p_ro;
module_param_named(ro, p_ro, bool, 0444);
MODULE_PARM_DESC(ro, "Export the disk read-only");

static unsigned int p_sec_size;
module_param_named(sec_size, p_sec_size, uint, 0444);
MODULE_PARM_DESC(sec_size, "Logical block size for format (default min(4096, page)); an existing volume keeps its own");

static unsigned int p_memdelta = 16384;
module_param_named(memdelta_max, p_memdelta, uint, 0444);
MODULE_PARM_DESC(memdelta_max, "RAM delta entries before a batched commit");

static unsigned int p_op = 7;
module_param_named(op_percent, p_op, uint, 0444);
MODULE_PARM_DESC(op_percent, "Over-provisioning percent (format only)");

static unsigned int p_writeback_ms = 5000;
module_param_named(writeback_ms, p_writeback_ms, uint, 0644);
MODULE_PARM_DESC(writeback_ms, "Max age of unflushed writes before a background flush");

static unsigned int p_node_cap;
module_param_named(node_cap, p_node_cap, uint, 0444);
MODULE_PARM_DESC(node_cap, "B-tree fan-out override (testing, format only)");

static unsigned int p_wl_spread;
module_param_named(wl_spread, p_wl_spread, uint, 0444);
MODULE_PARM_DESC(wl_spread, "Static wear levelling: relocate the least-worn closed block once the erase-count spread exceeds this (0 = 64)");

static int p_ra_kb = -1;
module_param_named(read_ahead_kb, p_ra_kb, int, 0444);
MODULE_PARM_DESC(read_ahead_kb, "Read-ahead of /dev/cowftl0 at load (-1 = one NAND page, the default; sysfs can change it later)");

static bool p_inline = true;
module_param_named(inline_flush, p_inline, bool, 0444);
MODULE_PARM_DESC(inline_flush, "A flush with a partial data page puts it in the log page (one program instead of two)");

static bool p_inline_defer = true;
module_param_named(inline_defer, p_inline_defer, bool, 0444);
MODULE_PARM_DESC(inline_defer, "Keep inline-flushed sectors log-resident until overwritten or commit-evacuated (avoids data-page rewrites)");

static bool p_l2p = true;
module_param_named(l2p, p_l2p, bool, 0444);
MODULE_PARM_DESC(l2p, "Keep exact in-RAM flat L2P mirror (eliminates B-tree reads on I/O & GC)");

static bool p_compress = true;
module_param_named(compress, p_compress, bool, 0444);
MODULE_PARM_DESC(compress, "v4: adaptive sub-page LZ4 data packing (up to 16 sectors per 16 KiB page)");

static bool p_comp_inline = true;
module_param_named(comp_inline, p_comp_inline, bool, 0444);
MODULE_PARM_DESC(comp_inline, "v4: LZ4-compressed inline log flush (1-program fsyncs up to 16 sectors)");

static bool p_ext_log = true;
module_param_named(ext_log, p_ext_log, bool, 0444);
MODULE_PARM_DESC(ext_log, "v4: extent-encoded delta log entries (16 B per contiguous run)");

static bool p_hotcold = true;
module_param_named(hotcold, p_hotcold, bool, 0444);
MODULE_PARM_DESC(hotcold, "2-bit per-LBA heat table + hot/cold dual user write streams");

static bool p_dualbus = true;
module_param_named(dualbus, p_dualbus, bool, 0444);
MODULE_PARM_DESC(dualbus, "H2FMI dual-bus twin-block striping (blk & 1 opposite-bus pairing)");

static bool p_cbw_gc = true;
module_param_named(cbw_gc, p_cbw_gc, bool, 0444);
MODULE_PARM_DESC(cbw_gc, "Invalidation-age Cost-Benefit-Wear GC victim selection");

static bool p_zero_elide = true;
module_param_named(zero_elide, p_zero_elide, bool, 0444);
MODULE_PARM_DESC(zero_elide, "Elide all-zero sector writes via trim");

static bool p_pre_erase = true;
module_param_named(pre_erase, p_pre_erase, bool, 0444);
MODULE_PARM_DESC(pre_erase, "Background pre-erase pool for free blocks");

static unsigned int p_write_batch = FTL_WRITE_BATCH_MAX;
module_param_named(write_batch, p_write_batch, uint, 0444);
MODULE_PARM_DESC(write_batch, "Pages per batched user/cold program (1..4, default 4)");

static bool p_fast_cksum = true;
module_param_named(fast_cksum, p_fast_cksum, bool, 0444);
MODULE_PARM_DESC(fast_cksum, "v5: SQLite WAL payload-only fast checksum on log & compressed pages");

static bool p_varint_leaves = true;
module_param_named(varint_leaves, p_varint_leaves, bool, 0444);
MODULE_PARM_DESC(varint_leaves, "v5: SQLite delta-varint B-tree leaves with restart points");

static bool p_inc_gc = true;
module_param_named(inc_gc, p_inc_gc, bool, 0444);
MODULE_PARM_DESC(inc_gc, "v5: SQLite incremental partial-block GC (yields to foreground I/O)");

static bool p_cascade_codec = true;
module_param_named(cascade_codec, p_cascade_codec, bool, 0444);
MODULE_PARM_DESC(cascade_codec, "v6: DuckDB cascading CONST/ZTRIM/LZ4/RAW codecs");

static bool p_cdata_cache = true;
module_param_named(cdata_cache, p_cdata_cache, bool, 0444);
MODULE_PARM_DESC(cdata_cache, "v6: scan-resistant Clock page cache");

static unsigned int p_cdata_cache_pages = 256;
module_param_named(cdata_cache_pages, p_cdata_cache_pages, uint, 0444);
MODULE_PARM_DESC(cdata_cache_pages, "Max NAND pages in cowftl shrinker-backed page cache (default 256 = 4 MiB)");

static bool p_morsel = true;
module_param_named(morsel, p_morsel, bool, 0444);
MODULE_PARM_DESC(morsel, "v6: DuckDB dual-core morsel-driven ping-pong read/write pipelining");

static bool p_gather = true;
module_param_named(gather, p_gather, bool, 0644);
MODULE_PARM_DESC(gather, "Read the flash pages of all waiting requests in one batch, and unpack it while the next is read (default Y; can be changed while mounted)");

static unsigned int p_user_sectors;
module_param_named(user_sectors, p_user_sectors, uint, 0444);
MODULE_PARM_DESC(user_sectors, "Exported size override in sectors (testing, format only)");

#define COWFTL_COALESCE_MAX	8
#define COWFTL_COALESCE_SECS	128	/* up to 512 KiB coalesced read */
#define COWFTL_READ_MORSEL_PGS	4	/* 64 KiB compressed ping-pong morsel */
#define COWFTL_WRITE_MORSEL_SECS 16	/* 64 KiB write pre-compress morsel */

struct cowftl_rdec_job {
	struct ftl *ftl;
	const u8 *buf;
	const u32 *pg_vec;
	u32 npgs;
	u32 lba_start;
	u32 nsecs;
	struct page **pages;
	u32 *offs;
	int err;
};

/*
 * A batch of flash pages for all the read requests that were waiting.  Bigger
 * than any one of them needs, so that both NAND buses have work: a request of a
 * boot is two or three pages, and a page takes a bus about 1 ms.
 */
#define COWFTL_GATHER_PGS	16	/* what apple_mtd reads at once */
#define COWFTL_GATHER_SECS	256
#define COWFTL_GATHER_REQS	128
#define COWFTL_GATHER_UNIT	16	/* sectors one core unpacks before it looks for more */
#define COWFTL_GATHER_UNITS	(COWFTL_GATHER_REQS + COWFTL_GATHER_SECS / COWFTL_GATHER_UNIT)
#define COWFTL_GATHER_LOOK	128	/* waiting requests looked at for one batch */
#define COWFTL_GATHER_PASS	4	/* batches the oldest request may be passed over */

struct cowftl_gsec {
	struct page *page;	/* where it goes */
	u32 off;
	u32 ppa;		/* FTL_PPA_NONE: zeroes */
	u32 pg;			/* index into the batch's flash pages */
};

struct cowftl_greq {
	struct bio *bio;
	atomic_t left;		/* units not unpacked yet */
	int err;
};

struct cowftl_gunit {
	u16 req, first, n;
};

struct cowftl_gather {
	struct cowftl_dev *dev;
	struct work_struct work;
	u8 *buf;		/* the flash pages */
	u32 max_pgs, npgs, nsecs, nreqs, nunits;
	u32 bus_pgs[2];		/* of npgs: twin blocks are on different buses */
	atomic_t next;		/* unit to unpack next: whichever core is free takes it */
	u32 pgs[COWFTL_GATHER_PGS];
	u32 miss_pgs[COWFTL_GATHER_PGS];
	u32 hit_slot[COWFTL_GATHER_PGS];
	u8 miss_idx[COWFTL_GATHER_PGS];
	u8 hit_idx[COWFTL_GATHER_PGS];
	struct cowftl_gsec *secs;
	struct cowftl_greq *reqs;
	struct cowftl_gunit *units;
};

struct cowftl_wenc_job {
	u32 sec;
	u32 max_clen;
	bool cascade;
	u32 nsecs;
	struct page **pages;
	u32 *offs;
	u8 *out_buf;
	void *lz4_work;
	u32 clen[COWFTL_WRITE_MORSEL_SECS];
	u8 codec[COWFTL_WRITE_MORSEL_SECS];
	bool ok[COWFTL_WRITE_MORSEL_SECS];
};

struct cowftl_dev {
	struct mtd_info *mtd;
	struct ftl *ftl;
	struct gendisk *disk;
	struct workqueue_struct *wq;
	struct workqueue_struct *bg_wq;
	struct workqueue_struct *pipe_wq;
	struct work_struct io_work;
	struct delayed_work bg_work;
	struct work_struct rdec_work;
	struct completion rdec_done;
	struct cowftl_rdec_job rdec_job;
	struct work_struct wenc_work;
	struct completion wenc_done;
	struct cowftl_wenc_job wenc_job;
	atomic64_t mvcc_fast_reads;
	atomic_t fg_queued;		/* FalkorDB inter-stage bg yield flag */
	spinlock_t qlock;
	struct bio_list bios;
	unsigned long last_io;
	unsigned long dirty_since;
	bool dirty;
	bool bg_armed;
	bool stopping;
	u8 *sec_buf;		/* one sector, CPU-only write staging */
	u8 *rbuf2;		/* ping-pong DMA read morsel buffer (4 NAND pages) */
	void *lz4_work2;	/* companion core LZ4 workmem for parallel writes */
	u8 *wpipe_out[2];	/* double-buffered compressed write morsels */
	struct page **pipe_pages;	/* COWFTL_COALESCE_SECS bio page pointers */
	u32 *pipe_offs;			/* COWFTL_COALESCE_SECS bio page offsets */
	struct cowftl_gather *gather;	/* two: one is unpacked while the other is read */
	u32 gather_cur;
	u32 gather_passed;	/* batches made since the oldest request could have gone */
	struct shrinker *cc_shrinker;
	struct dentry *dbg;
};

static struct cowftl_dev *cowftl;

static int checkpoint_set(const char *val, const struct kernel_param *kp)
{
	int n, ret = kstrtoint(val, 0, &n);
	struct cowftl_dev *dev = cowftl;

	if (ret)
		return ret;
	if (!n)
		return 0;
	if (!dev || !dev->ftl)
		return -ENODEV;
	flush_workqueue(dev->wq);
	mutex_lock(&dev->ftl->lock);
	ret = ftl_flush(dev->ftl);
	if (!ret && (dev->ftl->md.n || dev->ftl->log.nent ||
		     dev->ftl->log.next_page || dev->ftl->log.nblocks > 1))
		ret = ftl_commit(dev->ftl);
	if (!ret)
		dev->dirty = false;
	mutex_unlock(&dev->ftl->lock);
	return ret;
}

static int checkpoint_get(char *buf, const struct kernel_param *kp)
{
	struct cowftl_dev *dev = cowftl;
	u32 md, nent, next_pg, nblks;
	u64 sb_seq;

	if (!dev || !dev->ftl)
		return sysfs_emit(buf, "none\n");
	mutex_lock(&dev->ftl->lock);
	md = dev->ftl->md.n;
	nent = dev->ftl->log.nent;
	next_pg = dev->ftl->log.next_page;
	nblks = dev->ftl->log.nblocks;
	sb_seq = dev->ftl->sb_seq;
	mutex_unlock(&dev->ftl->lock);
	return sysfs_emit(buf, "md=%u log_nent=%u log_pg=%u log_blks=%u sb_seq=%llu\n",
			  md, nent, next_pg, nblks, (unsigned long long)sb_seq);
}

static const struct kernel_param_ops checkpoint_ops = {
	.set = checkpoint_set,
	.get = checkpoint_get,
};
module_param_cb(checkpoint, &checkpoint_ops, NULL, 0600);
MODULE_PARM_DESC(checkpoint, "Write 1 to flush and commit the WAL cleanly (0-replay shutdown)");

/* ---- raw page layer: MTD ------------------------------------------------------ */

/*
 * Test-only power cut on a real MTD: "echo N > .../cut_after" makes the Nth
 * program or erase from now, and every NAND operation after it, fail without
 * reaching the flash, as if the power went between two operations. Only a
 * module reload brings the "power" back. A real cut can also tear the page
 * being programmed; cowftl_simmtd covers that, a real MTD cannot fake it.
 */
static atomic_t cut_left = ATOMIC_INIT(0);	/* 0: disarmed */
static atomic_t cut_dead = ATOMIC_INIT(0);

static int cut_set(const char *val, const struct kernel_param *kp)
{
	int n, ret = kstrtoint(val, 0, &n);

	if (ret)
		return ret;
	if (n < 0)
		return -EINVAL;
	atomic_set(&cut_left, n);
	if (n)
		pr_notice("cowftl: test power cut armed after %d program/erase ops\n", n);
	return 0;
}

static int cut_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d dead=%d\n", atomic_read(&cut_left), atomic_read(&cut_dead));
}

static const struct kernel_param_ops cut_ops = { .set = cut_set, .get = cut_get };
module_param_cb(cut_after, &cut_ops, NULL, 0644);
MODULE_PARM_DESC(cut_after, "Testing: the Nth program/erase from now and all NAND I/O after it fail (power cut)");

static bool mtdb_dead(void)
{
	return atomic_read(&cut_dead);
}

/* true when this program/erase is the one the test power cut stops */
static bool mtdb_cut(void)
{
	if (mtdb_dead())
		return true;
	if (atomic_read(&cut_left) > 0 && atomic_dec_and_test(&cut_left)) {
		atomic_set(&cut_dead, 1);
		pr_notice("cowftl: test power cut: NAND I/O fails from here until reload\n");
		return true;
	}
	return false;
}

static int mtdb_read(void *ctx, u32 page, u32 off, void *buf, u32 len)
{
	struct mtd_info *mtd = ctx;
	size_t retlen = 0;
	int ret;

	if (mtdb_dead())
		return -EIO;
	ret = mtd_read(mtd, (loff_t)page * mtd->writesize + off, len, &retlen, buf);
	if (ret == -EUCLEAN)
		return 1;	/* corrected: the FTL schedules a scrub */
	if (ret)
		return ret;
	return retlen == len ? 0 : -EIO;
}

static int mtdb_prog(void *ctx, u32 page, const void *buf)
{
	struct mtd_info *mtd = ctx;
	size_t retlen = 0;
	int ret;

	if (mtdb_cut())
		return -EIO;
	ret = mtd_write(mtd, (loff_t)page * mtd->writesize, mtd->writesize,
			&retlen, buf);
	if (ret)
		return ret;
	return retlen == mtd->writesize ? 0 : -EIO;
}

static int mtdb_erase(void *ctx, u32 blk)
{
	struct mtd_info *mtd = ctx;
	struct erase_info ei = {
		.addr = (loff_t)blk * mtd->erasesize,
		.len = mtd->erasesize,
	};

	if (mtdb_cut())
		return -EIO;
	return mtd_erase(mtd, &ei);
}

static int mtdb_isbad(void *ctx, u32 blk)
{
	struct mtd_info *mtd = ctx;

	if (mtdb_dead())
		return -EIO;
	return mtd_block_isbad(mtd, (loff_t)blk * mtd->erasesize);
}

static int mtdb_markbad(void *ctx, u32 blk)
{
	struct mtd_info *mtd = ctx;

	if (mtdb_dead())
		return -EIO;	/* a test cut must never mark a real block bad */
	return mtd_block_markbad(mtd, (loff_t)blk * mtd->erasesize);
}

static int mtdb_read_pages(void *ctx, u32 page, u32 npages, void *buf)
{
	struct mtd_info *mtd = ctx;
	size_t len = (size_t)npages * mtd->writesize;
	size_t retlen = 0;
	int ret;

	if (mtdb_dead())
		return -EIO;
	ret = mtd_read(mtd, (loff_t)page * mtd->writesize, len, &retlen, buf);
	if (ret == -EUCLEAN)
		return 1;
	if (ret)
		return ret;
	return retlen == len ? 0 : -EIO;
}

static int mtdb_prog_pages(void *ctx, u32 page, u32 npages, const void *buf)
{
	struct mtd_info *mtd = ctx;
	size_t len = (size_t)npages * mtd->writesize;
	size_t retlen = 0;
	int ret;

	if (mtdb_cut())
		return -EIO;
	ret = mtd_write(mtd, (loff_t)page * mtd->writesize, len, &retlen, buf);
	if (ret)
		return ret;
	return retlen == len ? 0 : -EIO;
}

static int mtdb_read_pages_vec(void *ctx, const u32 *pages, u32 npages, void *buf)
{
	struct mtd_info *mtd = ctx;
	u32 i;
	int ret, flips = 0;

	if (mtdb_dead())
		return -EIO;
#ifdef COWFTL_HAVE_APPLE_MTD
	ret = apple_mtd_read_batch(mtd, pages, npages, buf);
	if (ret != -EOPNOTSUPP)
		return ret;
#endif
	for (i = 0; i < npages; i++) {
		ret = mtdb_read(ctx, pages[i], 0,
				(u8 *)buf + (size_t)i * mtd->writesize,
				mtd->writesize);
		if (ret < 0)
			return ret;
		if (ret > flips)
			flips = ret;
	}
	return flips;
}

static int mtdb_prog_pages_vec(void *ctx, const u32 *pages, u32 npages,
			       const void *buf)
{
	struct mtd_info *mtd = ctx;
	u32 i;
	int ret;

	if (mtdb_cut())
		return -EIO;
#ifdef COWFTL_HAVE_APPLE_MTD
	ret = apple_mtd_prog_batch(mtd, pages, npages, buf);
	if (ret != -EOPNOTSUPP)
		return ret;
#endif
	for (i = 0; i < npages; i++) {
		ret = mtdb_prog(ctx, pages[i],
				(const u8 *)buf + (size_t)i * mtd->writesize);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static const struct ftl_nand_ops cowftl_mtd_ops = {
	.read = mtdb_read,
	.prog = mtdb_prog,
	.erase = mtdb_erase,
	.isbad = mtdb_isbad,
	.markbad = mtdb_markbad,
	.read_pages = mtdb_read_pages,
	.prog_pages = mtdb_prog_pages,
	.read_pages_vec = mtdb_read_pages_vec,
	.prog_pages_vec = mtdb_prog_pages_vec,
};

/* ---- request processing (worker) -------------------------------------------- */

/*
 * Zero-bounce direct-bio read path + DuckDB dual-core morsel pipelining +
 * queued read-bio coalescing (up to COWFTL_COALESCE_MAX contiguous read bios).
 */
struct bio_sink_ctx {
	struct cowftl_dev *dev;
	struct bio *bios[COWFTL_COALESCE_MAX];
	u32 nbios;
	u32 cur_bio;
	struct bvec_iter iter;
	struct bio_vec bv;
	u32 bv_off;
	u32 sec;
	bool have_bv;
	u8 *mapped;
	struct page *mapped_page;
};

static bool bio_sink_next_bv(struct bio_sink_ctx *sc)
{
	while (!sc->have_bv) {
		if (!sc->iter.bi_size) {
			if (++sc->cur_bio >= sc->nbios)
				return false;
			sc->iter = sc->bios[sc->cur_bio]->bi_iter;
			continue;
		}
		sc->bv = bio_iter_iovec(sc->bios[sc->cur_bio], sc->iter);
		bio_advance_iter_single(sc->bios[sc->cur_bio], &sc->iter,
					sc->bv.bv_len);
		sc->bv_off = 0;
		sc->have_bv = true;
	}
	return true;
}

static int bio_sink_copy(void *arg, const void *src, u32 bytes, bool zero)
{
	struct bio_sink_ctx *sc = arg;
	const u8 *in = src;
	u32 copied = 0;

	while (copied < bytes) {
		u32 n;
		u8 *p;

		if (!bio_sink_next_bv(sc))
			return -EIO;
		n = min(bytes - copied, sc->bv.bv_len - sc->bv_off);
		p = kmap_local_page(sc->bv.bv_page);
		if (zero)
			memset(p + sc->bv.bv_offset + sc->bv_off, 0, n);
		else
			memcpy(p + sc->bv.bv_offset + sc->bv_off, in + copied, n);
		flush_dcache_page(sc->bv.bv_page);
		kunmap_local(p);
		copied += n;
		sc->bv_off += n;
		if (sc->bv_off == sc->bv.bv_len)
			sc->have_bv = false;
	}
	return 0;
}

static u8 *bio_sink_map_sec(void *arg)
{
	struct bio_sink_ctx *sc = arg;

	if (!bio_sink_next_bv(sc))
		return NULL;
	/* Direct kmap fast path when the current bio_vec holds a whole sector */
	if (sc->bv.bv_len - sc->bv_off < sc->sec)
		return NULL;
	sc->mapped_page = sc->bv.bv_page;
	sc->mapped = kmap_local_page(sc->mapped_page);
	return sc->mapped + sc->bv.bv_offset + sc->bv_off;
}

static void bio_sink_unmap_sec(void *arg)
{
	struct bio_sink_ctx *sc = arg;

	if (!sc->mapped)
		return;
	flush_dcache_page(sc->mapped_page);
	kunmap_local(sc->mapped);
	sc->mapped = NULL;
	sc->mapped_page = NULL;
	sc->bv_off += sc->sec;
	if (sc->bv_off == sc->bv.bv_len)
		sc->have_bv = false;
}

static int decode_morsel_direct(const struct cowftl_rdec_job *job)
{
	const struct ftl *ftl = job->ftl;
	u32 page_size = ftl->geo.page_size;
	u32 p_idx = 0, i;

	for (i = 0; i < job->nsecs; i++) {
		u32 np = ftl->l2p[job->lba_start + i];
		u32 npg = ftl_ppa_page(ftl, np);
		const u8 *cpg;
		u8 *dst;
		int ret;

		if (job->pg_vec[p_idx] != npg) {
			u32 k;

			for (k = p_idx + 1; k < job->npgs; k++) {
				if (job->pg_vec[k] == npg) {
					p_idx = k;
					break;
				}
			}
			if (job->pg_vec[p_idx] != npg) {
				for (k = 0; k < p_idx; k++) {
					if (job->pg_vec[k] == npg) {
						p_idx = k;
						break;
					}
				}
			}
			if (job->pg_vec[p_idx] != npg)
				return -EIO;
		}
		cpg = job->buf + (size_t)p_idx * page_size;
		dst = kmap_local_page(job->pages[i]);
		ret = ftl_cdata_decode_slot(ftl, cpg, ftl_ppa_slot(ftl, np),
					    dst + job->offs[i]);
		flush_dcache_page(job->pages[i]);
		kunmap_local(dst);
		if (ret)
			return ret;
	}
	return 0;
}

/* Companion CPU worker: decompresses morsel m while Core 0 reads morsel m+1 */
static void cowftl_rdec_work(struct work_struct *work)
{
	struct cowftl_dev *dev = container_of(work, struct cowftl_dev, rdec_work);

	dev->rdec_job.err = decode_morsel_direct(&dev->rdec_job);
	complete(&dev->rdec_done);
}

/* Companion CPU worker: pre-compresses write morsel m+1 while Core 0 programs m */
static void cowftl_wenc_work(struct work_struct *work)
{
	struct cowftl_dev *dev = container_of(work, struct cowftl_dev, wenc_work);
	struct cowftl_wenc_job *job = &dev->wenc_job;
	u32 i;

	for (i = 0; i < job->nsecs; i++) {
		const u8 *src = kmap_local_page(job->pages[i]);
		u32 clen = 0;
		u8 codec = FTL_CODEC_LZ4;
		int rc;

		rc = ftl_encode_sector_cascade(job->sec, job->cascade,
					       src + job->offs[i],
					       job->out_buf + (size_t)i * job->sec,
					       job->max_clen, job->lz4_work,
					       &clen, &codec);
		kunmap_local(src);
		if (!rc) {
			job->clen[i] = clen;
			job->codec[i] = codec;
			job->ok[i] = true;
		} else {
			job->clen[i] = 0;
			job->codec[i] = FTL_CODEC_LZ4;
			job->ok[i] = false;
		}
	}
	complete(&dev->wenc_done);
}

static u32 morsel_advance_secs(const struct ftl *ftl, u32 lba0, u32 s_end,
			       u32 count, const u32 *pg_vec, u32 cur_idx,
			       u32 cur_cnt)
{
	u32 p_cur = cur_idx;
	u32 p_end = cur_idx + cur_cnt;

	while (s_end < count) {
		u32 npg = ftl_ppa_page(ftl, ftl->l2p[lba0 + s_end]);

		while (p_cur < p_end && pg_vec[p_cur] != npg)
			p_cur++;
		if (p_cur >= p_end)
			break;
		s_end++;
	}
	return s_end;
}

/*
 * Dual-core compressed batch reader (DuckDB morsel pipeline + dual-bus vec):
 * - For 2..rbuf_pages (e.g. 128-256 KiB bios): issues ONE full single
 *   dual-bus apple_ppn_read_batch() (zero extra PPN command overhead!) and
 *   splits LZ4/ZTRIM/CONST decompression 50/50 across Core 0 + Core 1!
 * - For > rbuf_pages (e.g. 9..16 pages on coalesced reads): ping-pongs
 *   4-page dual-bus CDMA reads on Core 0 against Core 1 decompression, and
 *   splits the final morsel across both cores.
 */
static int bio_pipe_cdata_batch(void *arg, struct ftl *ftl, u32 lba0, u32 count,
				const u32 *pg_vec, u32 npgs)
{
	struct bio_sink_ctx *sc = arg;
	struct cowftl_dev *dev = sc->dev;
	struct bio_sink_ctx probe;
	u8 *bufs[2];
	u32 morsel_pgs, cur_idx, cur_cnt, cur_buf = 0;
	u32 s_start = 0, s_end = 0, i;
	int ret;

	if (!p_morsel || !dev->pipe_wq || !dev->rbuf2 || !dev->pipe_pages ||
	    count > COWFTL_COALESCE_SECS || npgs < 2)
		return -EAGAIN;

	/* Verify every sector fits in one aligned bio_vec without advancing sc yet */
	probe = *sc;
	for (i = 0; i < count; i++) {
		if (!bio_sink_next_bv(&probe) ||
		    probe.bv.bv_len - probe.bv_off < probe.sec)
			return -EAGAIN;
		dev->pipe_pages[i] = probe.bv.bv_page;
		dev->pipe_offs[i] = probe.bv.bv_offset + probe.bv_off;
		probe.bv_off += probe.sec;
		if (probe.bv_off == probe.bv.bv_len)
			probe.have_bv = false;
	}

	/* Single full dual-bus NAND batch + dual-core parallel decode */
	if (npgs <= ftl->rbuf_pages) {
		u32 half = count >> 1;
		struct cowftl_rdec_job local_job;

		ret = ftl_nand_read_pages_vec(ftl, pg_vec, npgs, ftl->rbuf);
		if (ret < 0)
			return -EIO;
		if (count >= 16) {
			dev->rdec_job.ftl = ftl;
			dev->rdec_job.buf = ftl->rbuf;
			dev->rdec_job.pg_vec = pg_vec;
			dev->rdec_job.npgs = npgs;
			dev->rdec_job.lba_start = lba0 + half;
			dev->rdec_job.nsecs = count - half;
			dev->rdec_job.pages = &dev->pipe_pages[half];
			dev->rdec_job.offs = &dev->pipe_offs[half];
			dev->rdec_job.err = 0;

			reinit_completion(&dev->rdec_done);
			queue_work(dev->pipe_wq, &dev->rdec_work);

			local_job.ftl = ftl;
			local_job.buf = ftl->rbuf;
			local_job.pg_vec = pg_vec;
			local_job.npgs = npgs;
			local_job.lba_start = lba0;
			local_job.nsecs = half;
			local_job.pages = dev->pipe_pages;
			local_job.offs = dev->pipe_offs;
			ret = decode_morsel_direct(&local_job);

			wait_for_completion(&dev->rdec_done);
			ftl->stats.morsel_overlaps++;
			if (ret)
				return ret;
			if (dev->rdec_job.err)
				return dev->rdec_job.err;
		} else {
			local_job.ftl = ftl;
			local_job.buf = ftl->rbuf;
			local_job.pg_vec = pg_vec;
			local_job.npgs = npgs;
			local_job.lba_start = lba0;
			local_job.nsecs = count;
			local_job.pages = dev->pipe_pages;
			local_job.offs = dev->pipe_offs;
			ret = decode_morsel_direct(&local_job);
			if (ret)
				return ret;
		}
		memcpy(ftl->pg_b, ftl->rbuf + (size_t)(npgs - 1) * ftl->geo.page_size,
		       ftl->geo.page_size);
		ftl->pg_b_page = pg_vec[npgs - 1];
		*sc = probe;
		return 0;
	}

	/* Large coalesced span (> rbuf_pages): 4-page dual-bus ping-pong morsel pipeline */
	morsel_pgs = min_t(u32, COWFTL_READ_MORSEL_PGS, ftl->rbuf_pages);
	bufs[0] = ftl->rbuf;
	bufs[1] = dev->rbuf2;

	cur_idx = 0;
	cur_cnt = min_t(u32, morsel_pgs, npgs);
	ret = ftl_nand_read_pages_vec(ftl, &pg_vec[cur_idx], cur_cnt, bufs[0]);
	if (ret < 0)
		return -EIO;
	s_end = morsel_advance_secs(ftl, lba0, s_end, count, pg_vec,
				    cur_idx, cur_cnt);

	while (cur_idx + cur_cnt < npgs) {
		u32 next_idx = cur_idx + cur_cnt;
		u32 next_cnt = min_t(u32, morsel_pgs, npgs - next_idx);
		int rd_ret;

		dev->rdec_job.ftl = ftl;
		dev->rdec_job.buf = bufs[cur_buf];
		dev->rdec_job.pg_vec = &pg_vec[cur_idx];
		dev->rdec_job.npgs = cur_cnt;
		dev->rdec_job.lba_start = lba0 + s_start;
		dev->rdec_job.nsecs = s_end - s_start;
		dev->rdec_job.pages = &dev->pipe_pages[s_start];
		dev->rdec_job.offs = &dev->pipe_offs[s_start];
		dev->rdec_job.err = 0;

		reinit_completion(&dev->rdec_done);
		queue_work(dev->pipe_wq, &dev->rdec_work);

		rd_ret = ftl_nand_read_pages_vec(ftl, &pg_vec[next_idx], next_cnt,
						 bufs[cur_buf ^ 1]);
		wait_for_completion(&dev->rdec_done);
		ftl->stats.morsel_overlaps++;

		if (dev->rdec_job.err)
			return dev->rdec_job.err;
		if (rd_ret < 0)
			return -EIO;

		cur_buf ^= 1;
		cur_idx = next_idx;
		cur_cnt = next_cnt;
		s_start = s_end;
		s_end = morsel_advance_secs(ftl, lba0, s_end, count, pg_vec,
					    cur_idx, cur_cnt);
	}

	/* Decode final morsel (split across both cores if >= 16 sectors) */
	if (s_end - s_start >= 16) {
		u32 rem = s_end - s_start;
		u32 half = rem >> 1;
		struct cowftl_rdec_job local_job;

		dev->rdec_job.ftl = ftl;
		dev->rdec_job.buf = bufs[cur_buf];
		dev->rdec_job.pg_vec = &pg_vec[cur_idx];
		dev->rdec_job.npgs = cur_cnt;
		dev->rdec_job.lba_start = lba0 + s_start + half;
		dev->rdec_job.nsecs = rem - half;
		dev->rdec_job.pages = &dev->pipe_pages[s_start + half];
		dev->rdec_job.offs = &dev->pipe_offs[s_start + half];
		dev->rdec_job.err = 0;

		reinit_completion(&dev->rdec_done);
		queue_work(dev->pipe_wq, &dev->rdec_work);

		local_job.ftl = ftl;
		local_job.buf = bufs[cur_buf];
		local_job.pg_vec = &pg_vec[cur_idx];
		local_job.npgs = cur_cnt;
		local_job.lba_start = lba0 + s_start;
		local_job.nsecs = half;
		local_job.pages = &dev->pipe_pages[s_start];
		local_job.offs = &dev->pipe_offs[s_start];
		ret = decode_morsel_direct(&local_job);

		wait_for_completion(&dev->rdec_done);
		ftl->stats.morsel_overlaps++;
		if (ret)
			return ret;
		if (dev->rdec_job.err)
			return dev->rdec_job.err;
	} else {
		dev->rdec_job.ftl = ftl;
		dev->rdec_job.buf = bufs[cur_buf];
		dev->rdec_job.pg_vec = &pg_vec[cur_idx];
		dev->rdec_job.npgs = cur_cnt;
		dev->rdec_job.lba_start = lba0 + s_start;
		dev->rdec_job.nsecs = s_end - s_start;
		dev->rdec_job.pages = &dev->pipe_pages[s_start];
		dev->rdec_job.offs = &dev->pipe_offs[s_start];
		ret = decode_morsel_direct(&dev->rdec_job);
		if (ret)
			return ret;
	}

	/* Preserve last page in pg_b for sequential boundary continuation */
	memcpy(ftl->pg_b, bufs[cur_buf] + (size_t)(cur_cnt - 1) * ftl->geo.page_size,
	       ftl->geo.page_size);
	ftl->pg_b_page = pg_vec[npgs - 1];
	*sc = probe;
	return 0;
}

static int cowftl_read_bios(struct cowftl_dev *dev, struct bio **bios, u32 nbios)
{
	struct ftl *ftl = dev->ftl;
	u32 sec = ftl->geo.sec_size;
	u32 sec_shift = ilog2(sec);
	u32 lba = bios[0]->bi_iter.bi_sector >> (sec_shift - SECTOR_SHIFT);
	u32 nsecs = 0, i;
	struct bio_sink_ctx sc = {
		.dev = dev,
		.nbios = nbios,
		.cur_bio = 0,
		.iter = bios[0]->bi_iter,
		.sec = sec,
	};
	const struct ftl_read_sink sink = {
		.ctx = &sc,
		.copy_out = bio_sink_copy,
		.map_sec = bio_sink_map_sec,
		.unmap_sec = bio_sink_unmap_sec,
		.pipe_cdata_batch = (p_morsel && dev->pipe_wq && dev->rbuf2) ?
				    bio_pipe_cdata_batch : NULL,
	};

	for (i = 0; i < nbios; i++) {
		if (bios[i]->bi_iter.bi_size & (sec - 1))
			return -EIO;
		sc.bios[i] = bios[i];
		nsecs += bios[i]->bi_iter.bi_size >> sec_shift;
	}
	return ftl_read_sectors_sink(ftl, lba, nsecs, &sink);
}

static int cowftl_read_bio(struct cowftl_dev *dev, struct bio *bio)
{
	return cowftl_read_bios(dev, &bio, 1);
}

/*
 * Dual-core morsel write pre-compression: for multi-sector (>= 16) non-hot write
 * bio(s) when compression is active, overlap Core 1 cascading encoding of morsel
 * m+1 with Core 0 staging & 4-page batched NAND programming of morsel m.
 */
static int cowftl_write_bios_morsel(struct cowftl_dev *dev, struct bio **bios,
				    u32 nbios, u32 lba, bool is_seq_cold,
				    bool hint_hot)
{
	struct ftl *ftl = dev->ftl;
	u32 sec = ftl->geo.sec_size;
	u32 sec_shift = ilog2(sec);
	u32 nsecs = 0, bi, idx = 0, pos = 0, chunk, next_cnt = 0;
	u32 cur_buf = 0;
	bool inflight = false;
	int ret = 0;

	if (!p_morsel || !dev->pipe_wq || !dev->lz4_work2 ||
	    !dev->wpipe_out[0] || !dev->wpipe_out[1] || !dev->pipe_pages ||
	    !ftl->cmax_slots || hint_hot || !nbios)
		return -EAGAIN;

	for (bi = 0; bi < nbios; bi++) {
		if (!bios[bi]->bi_iter.bi_size ||
		    (bios[bi]->bi_iter.bi_size & (sec - 1)))
			return -EAGAIN;
		nsecs += bios[bi]->bi_iter.bi_size >> sec_shift;
	}
	if (nsecs < 16 || nsecs > COWFTL_COALESCE_SECS)
		return -EAGAIN;

	for (bi = 0; bi < nbios; bi++) {
		struct bvec_iter iter;
		struct bio_vec bv;

		bio_for_each_segment(bv, bios[bi], iter) {
			u32 off = 0;

			if (bv.bv_len < sec || (bv.bv_len & (sec - 1)))
				return -EAGAIN;
			while (off < bv.bv_len) {
				dev->pipe_pages[idx] = bv.bv_page;
				dev->pipe_offs[idx] = bv.bv_offset + off;
				idx++;
				off += sec;
			}
		}
	}
	if (idx != nsecs)
		return -EAGAIN;

	chunk = min_t(u32, COWFTL_WRITE_MORSEL_SECS, nsecs >> 1);
	if (chunk < 4)
		chunk = 4;

	/* Kick Core 1 on morsel 1 while Core 0 encodes + stages morsel 0 */
	if (chunk < nsecs) {
		next_cnt = min_t(u32, COWFTL_WRITE_MORSEL_SECS, nsecs - chunk);
		dev->wenc_job.sec = sec;
		dev->wenc_job.max_clen = sec - (sec >> 3);
		dev->wenc_job.cascade = ftl->par.cascade_codec;
		dev->wenc_job.nsecs = next_cnt;
		dev->wenc_job.pages = &dev->pipe_pages[chunk];
		dev->wenc_job.offs = &dev->pipe_offs[chunk];
		dev->wenc_job.out_buf = dev->wpipe_out[0];
		dev->wenc_job.lz4_work = dev->lz4_work2;
		reinit_completion(&dev->wenc_done);
		queue_work(dev->pipe_wq, &dev->wenc_work);
		inflight = true;
	}

	/* Core 0 handles morsel 0 directly */
	for (pos = 0; pos < chunk; pos++) {
		u8 *p = kmap_local_page(dev->pipe_pages[pos]);

		ret = ftl_write_sectors(ftl, lba + pos, 1,
					p + dev->pipe_offs[pos],
					is_seq_cold, hint_hot);
		kunmap_local(p);
		if (ret) {
			if (inflight)
				wait_for_completion(&dev->wenc_done);
			return ret;
		}
	}

	while (inflight) {
		u32 ready_pos = pos;
		u32 ready_cnt = next_cnt;
		u32 ready_clen[COWFTL_WRITE_MORSEL_SECS];
		u8 ready_codec[COWFTL_WRITE_MORSEL_SECS];
		bool ready_ok[COWFTL_WRITE_MORSEL_SECS];
		u8 *ready_buf = dev->wpipe_out[cur_buf];
		u32 i;

		wait_for_completion(&dev->wenc_done);
		ftl->stats.morsel_overlaps++;
		for (i = 0; i < ready_cnt; i++) {
			ready_clen[i] = dev->wenc_job.clen[i];
			ready_codec[i] = dev->wenc_job.codec[i];
			ready_ok[i] = dev->wenc_job.ok[i];
		}

		pos += ready_cnt;
		if (pos < nsecs) {
			cur_buf ^= 1;
			next_cnt = min_t(u32, COWFTL_WRITE_MORSEL_SECS, nsecs - pos);
			dev->wenc_job.sec = sec;
			dev->wenc_job.max_clen = sec - (sec >> 3);
			dev->wenc_job.cascade = ftl->par.cascade_codec;
			dev->wenc_job.nsecs = next_cnt;
			dev->wenc_job.pages = &dev->pipe_pages[pos];
			dev->wenc_job.offs = &dev->pipe_offs[pos];
			dev->wenc_job.out_buf = dev->wpipe_out[cur_buf];
			dev->wenc_job.lz4_work = dev->lz4_work2;
			reinit_completion(&dev->wenc_done);
			queue_work(dev->pipe_wq, &dev->wenc_work);
			inflight = true;
		} else {
			inflight = false;
		}

		for (i = 0; i < ready_cnt; i++) {
			u8 *raw = kmap_local_page(dev->pipe_pages[ready_pos + i]);

			ret = ftl_write_precompressed(ftl, lba + ready_pos + i,
						      raw + dev->pipe_offs[ready_pos + i],
						      ready_ok[i] ?
						      ready_buf + (size_t)i * sec : NULL,
						      ready_clen[i], ready_codec[i],
						      is_seq_cold, hint_hot);
			kunmap_local(raw);
			if (ret) {
				if (inflight)
					wait_for_completion(&dev->wenc_done);
				return ret;
			}
		}
	}
	return 0;
}

static int cowftl_rw(struct cowftl_dev *dev, struct bio *bio, bool write)
{
	struct ftl *ftl = dev->ftl;
	u32 sec = ftl->geo.sec_size;
	u32 lba = bio->bi_iter.bi_sector >> (ilog2(sec) - SECTOR_SHIFT);
	bool hint_hot = ((bio->bi_opf & (REQ_FUA | REQ_PREFLUSH)) != 0) ||
			((bio->bi_opf & REQ_META) != 0 &&
			 bio->bi_iter.bi_size <= ftl->geo.page_size);
	bool is_seq_cold = (bio->bi_iter.bi_size >= ftl->geo.page_size) && !hint_hot;
	struct bvec_iter iter;
	struct bio_vec bv;
	u32 fill = 0;
	int ret;

	if (!write)
		return cowftl_read_bio(dev, bio);

	if (p_morsel && dev->pipe_wq && ftl->cmax_slots && !hint_hot &&
	    bio->bi_iter.bi_size >= 16U * sec &&
	    !(bio->bi_iter.bi_size & (sec - 1))) {
		ret = cowftl_write_bios_morsel(dev, &bio, 1, lba, is_seq_cold,
					       hint_hot);
		if (ret != -EAGAIN)
			return ret;
	}

	bio_for_each_segment(bv, bio, iter) {
		u32 done = 0;

		/* Fast zero-bounce path when bio segment is full sector-aligned */
		if (!fill && (bv.bv_len >= sec) && ((bv.bv_len & (sec - 1)) == 0)) {
			u32 nsecs = bv.bv_len / sec;
			u8 *p = kmap_local_page(bv.bv_page);

			ret = ftl_write_sectors(ftl, lba, nsecs,
						p + bv.bv_offset,
						is_seq_cold, hint_hot);
			kunmap_local(p);
			if (ret)
				return ret;
			lba += nsecs;
			continue;
		}
		while (done < bv.bv_len) {
			u32 n = min(bv.bv_len - done, sec - fill);
			u8 *p;

			p = kmap_local_page(bv.bv_page);
			memcpy(dev->sec_buf + fill, p + bv.bv_offset + done, n);
			kunmap_local(p);
			fill += n;
			done += n;
			if (fill == sec) {
				ret = ftl_write_sectors(ftl, lba, 1, dev->sec_buf,
							is_seq_cold, hint_hot);
				if (ret)
					return ret;
				lba++;
				fill = 0;
			}
		}
	}
	return fill ? -EIO : 0;
}

static blk_status_t cowftl_do_bio(struct cowftl_dev *dev, struct bio *bio,
				  bool defer_flush)
{
	struct ftl *ftl = dev->ftl;
	u32 shift = ilog2(ftl->geo.sec_size) - SECTOR_SHIFT;
	int ret = 0;

	switch (bio_op(bio)) {
	case REQ_OP_READ:
		ret = cowftl_rw(dev, bio, false);
		break;
	case REQ_OP_WRITE:
		/* an empty write is a plain REQ_PREFLUSH */
		if (bio->bi_iter.bi_size) {
			ret = cowftl_rw(dev, bio, true);
			if (!ret && !dev->dirty) {
				dev->dirty = true;
				dev->dirty_since = jiffies;
			}
		}
		/* PREFLUSH, FUA or both: one flush after staging (see the top) */
		if (!ret && !defer_flush && (bio->bi_opf & (REQ_PREFLUSH | REQ_FUA))) {
			ret = ftl_flush(ftl);
			if (!ret)
				dev->dirty = false;
		}
		break;
	case REQ_OP_DISCARD:
	case REQ_OP_WRITE_ZEROES:
		/* unmapped sectors read back as zeroes */
		ret = ftl_trim(ftl, bio->bi_iter.bi_sector >> shift,
			       bio->bi_iter.bi_size >> ilog2(ftl->geo.sec_size));
		break;
	default:
		return BLK_STS_NOTSUPP;
	}
	dev->last_io = jiffies;
	return errno_to_blk_status(ret);
}

static bool cowftl_bios_aligned(struct bio **bios, u32 nbios, u32 sec)
{
	u32 i;

	for (i = 0; i < nbios; i++) {
		struct bvec_iter iter;
		struct bio_vec bv;

		bio_for_each_segment(bv, bios[i], iter) {
			if (bv.bv_len < sec || (bv.bv_len & (sec - 1)))
				return false;
		}
	}
	return true;
}

static int cowftl_read_bios_mvcc(struct cowftl_dev *dev, struct bio **bios,
				 u32 nbios)
{
	const struct ftl *ftl = dev->ftl;
	u32 sec = ftl->geo.sec_size;
	u32 sec_shift = ilog2(sec);
	u32 lba = bios[0]->bi_iter.bi_sector >> (sec_shift - SECTOR_SHIFT);
	u32 nsecs = 0, i;
	struct bio_sink_ctx sc = {
		.dev = dev,
		.nbios = nbios,
		.cur_bio = 0,
		.iter = bios[0]->bi_iter,
		.sec = sec,
	};
	const struct ftl_read_sink sink = {
		.ctx = &sc,
		.copy_out = bio_sink_copy,
		.map_sec = bio_sink_map_sec,
		.unmap_sec = bio_sink_unmap_sec,
	};

	for (i = 0; i < nbios; i++) {
		sc.bios[i] = bios[i];
		nsecs += bios[i]->bi_iter.bi_size >> sec_shift;
	}
	return ftl_read_mvcc_ram(ftl, lba, nsecs, &sink);
}

/*
 * Process queued bios with group-commit flush coalescing: if multiple queued
 * write bios request REQ_PREFLUSH/REQ_FUA, stage all of their data first and
 * run a single ftl_flush() before completing the group.
 */
/*
 * The block layer splits a large bio and chains the parts to the rest of it,
 * and a part that failed leaves its error in the rest's bi_status.  So never
 * store a success there: it would hide the error, and fsync would report data
 * as written that is not.
 */
static void cowftl_end_bio(struct bio *bio, blk_status_t sts)
{
	if (sts)
		bio->bi_status = sts;
	bio_endio(bio);
}

/* ---- reads collected from all waiting requests ----------------------------- */

/*
 * Unpack what is left of a batch.  Runs on the companion core, and on the
 * worker's too when that has nothing to read; each takes the next unit until
 * there is none.  A request is completed with its last unit.  Needs no lock:
 * the pages are in the batch's own buffer, and where the sectors are in them was
 * looked up under ftl->lock.
 */
static void gather_unpack(struct cowftl_gather *g)
{
	const struct ftl *ftl = g->dev->ftl;
	u32 sec = ftl->geo.sec_size, u;

	while ((u = (u32)atomic_inc_return(&g->next) - 1) < g->nunits) {
		const struct cowftl_gunit *un = &g->units[u];
		struct cowftl_greq *rq = &g->reqs[un->req];
		u32 i;

		for (i = un->first; i < (u32)un->first + un->n; i++) {
			const struct cowftl_gsec *gs = &g->secs[i];
			const u8 *pg = g->buf + (size_t)gs->pg * ftl->geo.page_size;
			u8 *dst = kmap_local_page(gs->page);
			int ret = 0;

			if (gs->ppa == FTL_PPA_NONE)
				memset(dst + gs->off, 0, sec);
			else
				ret = ftl_read_decode(ftl, gs->ppa, pg, dst + gs->off);
			flush_dcache_page(gs->page);
			kunmap_local(dst);
			if (ret)
				WRITE_ONCE(rq->err, ret);
		}
		/* full barrier: whoever is last sees every core's err and data */
		if (atomic_dec_and_test(&rq->left))
			cowftl_end_bio(rq->bio, errno_to_blk_status(READ_ONCE(rq->err)));
	}
}

static void cowftl_gather_work(struct work_struct *work)
{
	gather_unpack(container_of(work, struct cowftl_gather, work));
}

/*
 * Add a request to the batch.  False, with the batch as it was: it doesn't fit,
 * or it has to be read the ordinary way (a sector in RAM or in the log, a
 * buffer that isn't made of whole sectors).
 */
static bool gather_add(struct cowftl_gather *g, struct bio *bio)
{
	const struct ftl *ftl = g->dev->ftl;
	u32 sec = ftl->geo.sec_size, nsecs = bio->bi_iter.bi_size / sec;
	u32 lba = bio->bi_iter.bi_sector >> (ilog2(sec) - SECTOR_SHIFT);
	u32 npgs = g->npgs, n = g->nsecs, left, u;
	u32 bus_pgs[2] = { g->bus_pgs[0], g->bus_pgs[1] };
	struct bvec_iter iter;
	struct bio_vec bv;

	if (!nsecs || bio->bi_iter.bi_size & (sec - 1) ||
	    g->nreqs == COWFTL_GATHER_REQS || nsecs > COWFTL_GATHER_SECS - n ||
	    lba >= ftl->user_sectors || nsecs > ftl->user_sectors - lba)
		return false;
	bio_for_each_segment(bv, bio, iter) {
		u32 o;

		if (bv.bv_len & (sec - 1))
			return false;
		for (o = 0; o < bv.bv_len; o += sec, lba++, n++) {
			struct cowftl_gsec *gs = &g->secs[n];
			u32 page, k;

			if (!ftl_read_where(ftl, lba, &gs->ppa))
				return false;
			gs->page = bv.bv_page;
			gs->off = bv.bv_offset + o;
			gs->pg = 0;
			if (gs->ppa == FTL_PPA_NONE)
				continue;
			page = ftl_ppa_page(ftl, gs->ppa);
			/* the last one, mostly; a page is read once however many want it */
			for (k = npgs; k > 0 && g->pgs[k - 1] != page; k--)
				;
			if (!k) {
				/*
				 * The batch takes as long as the bus with more
				 * pages: keep them even, except for a request
				 * that is alone in it.
				 */
				u32 bus = page / ftl->geo.ppb & 1;

				if (npgs == g->max_pgs ||
				    (g->nreqs && bus_pgs[bus] >= g->max_pgs / 2))
					return false;
				bus_pgs[bus]++;
				g->pgs[npgs++] = page;
				k = npgs;
			}
			gs->pg = k - 1;
		}
	}
	g->reqs[g->nreqs].bio = bio;
	g->reqs[g->nreqs].err = 0;
	left = 0;
	for (u = g->nsecs; u < n; u += COWFTL_GATHER_UNIT, left++)
		g->units[g->nunits++] = (struct cowftl_gunit){
			.req = g->nreqs, .first = u,
			.n = min_t(u32, COWFTL_GATHER_UNIT, n - u),
		};
	atomic_set(&g->reqs[g->nreqs].left, left);
	g->nreqs++;
	g->npgs = npgs;
	g->bus_pgs[0] = bus_pgs[0];
	g->bus_pgs[1] = bus_pgs[1];
	g->nsecs = n;
	return true;
}

static void gather_reset(struct cowftl_gather *g)
{
	g->npgs = g->nsecs = g->nreqs = g->nunits = 0;
	g->bus_pgs[0] = g->bus_pgs[1] = 0;
}

/*
 * Somebody is waiting for this one: directories, inodes and block maps, and
 * every reader that hasn't put itself into the idle class (as one that reads
 * ahead for later should).
 */
static bool read_urgent(const struct bio *bio)
{
	return bio->bi_opf & (REQ_META | REQ_PRIO) ||
	       IOPRIO_PRIO_CLASS(bio->bi_ioprio) != IOPRIO_CLASS_IDLE;
}

/* Move what fits from the reads at the head of @batch into @g; the others stay, in their order. */
static void gather_fill(struct cowftl_gather *g, struct bio_list *batch, bool urgent_only)
{
	struct bio_list stay;
	struct bio *bio;
	u32 look = COWFTL_GATHER_LOOK;

	bio_list_init(&stay);
	while (look-- && g->npgs < g->max_pgs && (bio = bio_list_peek(batch)) &&
	       bio_op(bio) == REQ_OP_READ) {
		bio_list_pop(batch);
		if ((urgent_only && !read_urgent(bio)) || !gather_add(g, bio))
			bio_list_add(&stay, bio);
	}
	bio_list_merge_head(batch, &stay);
}

/*
 * Read the flash pages of as many of the reads at the head of @batch as one
 * batch holds.  False: the first of them is not for this, nothing was done.
 * Reads change places with reads only, never with a write or a flush.
 */
static bool cowftl_gather_reads(struct cowftl_dev *dev, struct bio_list *batch)
{
	struct cowftl_gather *g = &dev->gather[dev->gather_cur];
	struct ftl *ftl = dev->ftl;
	struct bio *oldest = bio_list_peek(batch), *bio;
	bool more, urgent = false;
	int ret = 0;
	u32 i;

	/* Its last batch may still be unpacked.  Not under the lock: nothing here needs it yet. */
	flush_work(&g->work);
	if (!mutex_trylock(&ftl->lock)) {
		/* a commit is running: the ordinary way may find the data in RAM */
		if (smp_load_acquire(&ftl->mvcc_active))
			return false;
		mutex_lock(&ftl->lock);
	}
	gather_reset(g);
	if (!gather_add(g, oldest)) {
		mutex_unlock(&ftl->lock);
		return false;
	}
	gather_reset(g);

	/* what came in while the last batch was read */
	spin_lock_irq(&dev->qlock);
	bio_list_merge(batch, &dev->bios);
	bio_list_init(&dev->bios);
	atomic_set(&dev->fg_queued, 0);
	spin_unlock_irq(&dev->qlock);

	if (!read_urgent(oldest) && dev->gather_passed < COWFTL_GATHER_PASS) {
		bio = oldest->bi_next;
		for (; bio && bio_op(bio) == REQ_OP_READ && !urgent; bio = bio->bi_next)
			urgent = read_urgent(bio);
	}
	if (urgent)
		gather_fill(g, batch, true);
	gather_fill(g, batch, false);
	dev->gather_passed = bio_list_peek(batch) == oldest ? dev->gather_passed + 1 : 0;

	if (g->nreqs == 1 && g->npgs == 1 && bio_list_empty(batch)) {
		/* One page and nobody else waiting: the ordinary way keeps such pages (cc). */
		bio_list_add_head(batch, g->reqs[0].bio);
		mutex_unlock(&ftl->lock);
		return false;
	}
	if (g->npgs) {
		u32 nmiss = 0, nhit = 0, k;
		u32 pg_sz = ftl->geo.page_size;

		if (ftl->cc && ftl->cc_n) {
			for (i = 0; i < g->npgs; i++) {
				u32 sl = 0;

				if (ftl_cc_lookup_pin(ftl, g->pgs[i], &sl)) {
					g->hit_idx[nhit] = (u8)i;
					g->hit_slot[nhit++] = sl;
				} else {
					g->miss_pgs[nmiss] = g->pgs[i];
					g->miss_idx[nmiss++] = (u8)i;
				}
			}
			if (nmiss) {
				ret = ftl_nand_read_pages_vec(ftl, g->miss_pgs, nmiss, g->buf);
				if (ret >= 0) {
					for (k = nmiss; k-- > 0; ) {
						u32 midx = g->miss_idx[k];
						u8 *dst = g->buf + (size_t)midx * pg_sz;

						if (midx != k)
							memmove(dst, g->buf + (size_t)k * pg_sz, pg_sz);
						ftl_cc_insert(ftl, g->miss_pgs[k], dst);
					}
					ftl->stats.cc_miss += nmiss;
				}
			}
			for (k = 0; k < nhit; k++) {
				u32 sl = g->hit_slot[k];

				if (ret >= 0 && ftl->cc[sl].data)
					memcpy(g->buf + (size_t)g->hit_idx[k] * pg_sz,
					       ftl->cc[sl].data, pg_sz);
				ftl_cc_unpin(ftl, sl);
			}
		} else {
			ret = ftl_nand_read_pages_vec(ftl, g->pgs, g->npgs, g->buf);
		}
	}
	ftl->stats.gathers++;
	ftl->stats.gather_pgs += g->npgs;
	ftl->stats.gather_reqs += g->nreqs;
	ftl->stats.gather_secs += g->nsecs;
	if (ret < 0) {
		/* One bad page must not fail the others' requests: each on its own. */
		ftl->stats.gather_redo++;
		for (i = 0; i < g->nreqs; i++) {
			struct bio *b = g->reqs[i].bio;

			cowftl_end_bio(b, errno_to_blk_status(cowftl_read_bios(dev, &b, 1)));
		}
		dev->last_io = jiffies;
		mutex_unlock(&ftl->lock);
		return true;
	}
	ftl->stats.user_reads += g->nsecs;
	dev->last_io = jiffies;
	mutex_unlock(&ftl->lock);

	atomic_set(&g->next, 0);
	more = !bio_list_empty(batch) || atomic_read(&dev->fg_queued);
	if (more || g->nunits > 1) {
		queue_work(dev->pipe_wq, &g->work);
		dev->gather_cur ^= 1;
	}
	if (!more)
		gather_unpack(g);
	return true;
}

static void cowftl_io_work(struct work_struct *work)
{
	struct cowftl_dev *dev = container_of(work, struct cowftl_dev, io_work);
	unsigned int noio = memalloc_noio_save();
	bool did_io = false;

	for (;;) {
		struct bio_list batch;
		struct bio_list pending_flush;
		struct bio *bio;

		bio_list_init(&batch);
		bio_list_init(&pending_flush);

		spin_lock_irq(&dev->qlock);
		bio_list_merge(&batch, &dev->bios);
		bio_list_init(&dev->bios);
		atomic_set(&dev->fg_queued, 0);
		spin_unlock_irq(&dev->qlock);
		if (bio_list_empty(&batch))
			break;

		did_io = true;
		while ((bio = bio_list_pop(&batch)) != NULL) {
			bool is_flush_wr = bio_op(bio) == REQ_OP_WRITE &&
					   (bio->bi_opf & (REQ_PREFLUSH | REQ_FUA));

			/* If a non-write arrives while flushes are queued, flush first */
			if (!bio_list_empty(&pending_flush) && bio_op(bio) != REQ_OP_WRITE) {
				int fret;
				blk_status_t fsts;
				struct bio *fb;

				mutex_lock(&dev->ftl->lock);
				fret = ftl_flush(dev->ftl);
				if (!fret)
					dev->dirty = false;
				mutex_unlock(&dev->ftl->lock);
				fsts = errno_to_blk_status(fret);
				while ((fb = bio_list_pop(&pending_flush)) != NULL) {
					cowftl_end_bio(fb, fsts);
				}
			}

			/* Queued Read-Bio Coalescing: merge adjacent REQ_OP_READ bios
			 * into a single ftl_read_sectors_sink() batch / morsel run. */
			if (bio_op(bio) == REQ_OP_READ && bio->bi_iter.bi_size &&
			    !(bio->bi_iter.bi_size & (dev->ftl->geo.sec_size - 1))) {
				struct bio *rbios[COWFTL_COALESCE_MAX];
				u32 sec = dev->ftl->geo.sec_size;
				u32 sec_shift = ilog2(sec);
				u32 nb = 1, tot = bio->bi_iter.bi_size >> sec_shift;
				sector_t end_sec = bio_end_sector(bio);
				blk_status_t rsts;
				u32 bi;
				int rret;

				if (dev->gather && READ_ONCE(p_gather)) {
					bio_list_add_head(&batch, bio);
					if (cowftl_gather_reads(dev, &batch)) {
						cond_resched();
						continue;
					}
					bio_list_pop(&batch);
				}
				rbios[0] = bio;
				while (nb < COWFTL_COALESCE_MAX && !bio_list_empty(&batch)) {
					struct bio *nxt = bio_list_peek(&batch);
					u32 nsecs;

					if (bio_op(nxt) != REQ_OP_READ ||
					    !nxt->bi_iter.bi_size ||
					    (nxt->bi_iter.bi_size & (sec - 1)) ||
					    nxt->bi_iter.bi_sector != end_sec)
						break;
					nsecs = nxt->bi_iter.bi_size >> sec_shift;
					if (tot + nsecs > COWFTL_COALESCE_SECS)
						break;
					bio_list_pop(&batch);
					rbios[nb++] = nxt;
					tot += nsecs;
					end_sec = bio_end_sector(nxt);
				}
				if (!mutex_trylock(&dev->ftl->lock)) {
					if (smp_load_acquire(&dev->ftl->mvcc_active) &&
					    cowftl_bios_aligned(rbios, nb, sec)) {
						down_read(&dev->ftl->mvcc_sem);
						if (READ_ONCE(dev->ftl->mvcc_active))
							rret = cowftl_read_bios_mvcc(dev, rbios, nb);
						else
							rret = -EAGAIN;
						up_read(&dev->ftl->mvcc_sem);
						if (!rret) {
							atomic64_inc(&dev->mvcc_fast_reads);
							for (bi = 0; bi < nb; bi++) {
								cowftl_end_bio(rbios[bi], BLK_STS_OK);
							}
							cond_resched();
							continue;
						}
					}
					mutex_lock(&dev->ftl->lock);
				}
				if (nb > 1)
					dev->ftl->stats.bio_coalesced += nb - 1;
				rret = cowftl_read_bios(dev, rbios, nb);
				dev->last_io = jiffies;
				mutex_unlock(&dev->ftl->lock);
				rsts = errno_to_blk_status(rret);
				for (bi = 0; bi < nb; bi++)
					cowftl_end_bio(rbios[bi], rsts);
				cond_resched();
				continue;
			}

			/* Queued Write-Bio Coalescing: merge adjacent non-flush, non-meta
			 * REQ_OP_WRITE bios into one dual-core morsel + batched cdata run. */
			if (bio_op(bio) == REQ_OP_WRITE && !is_flush_wr &&
			    !(bio->bi_opf & REQ_META) && bio->bi_iter.bi_size &&
			    !(bio->bi_iter.bi_size & (dev->ftl->geo.sec_size - 1)) &&
			    !bio_list_empty(&batch)) {
				struct bio *wbios[COWFTL_COALESCE_MAX];
				u32 sec = dev->ftl->geo.sec_size;
				u32 sec_shift = ilog2(sec);
				u32 nb = 1, tot = bio->bi_iter.bi_size >> sec_shift;
				sector_t end_sec = bio_end_sector(bio);

				wbios[0] = bio;
				while (nb < COWFTL_COALESCE_MAX && !bio_list_empty(&batch)) {
					struct bio *nxt = bio_list_peek(&batch);
					u32 nsecs;

					if (bio_op(nxt) != REQ_OP_WRITE ||
					    (nxt->bi_opf & (REQ_PREFLUSH | REQ_FUA | REQ_META)) ||
					    !nxt->bi_iter.bi_size ||
					    (nxt->bi_iter.bi_size & (sec - 1)) ||
					    nxt->bi_iter.bi_sector != end_sec)
						break;
					nsecs = nxt->bi_iter.bi_size >> sec_shift;
					if (tot + nsecs > COWFTL_COALESCE_SECS)
						break;
					bio_list_pop(&batch);
					wbios[nb++] = nxt;
					tot += nsecs;
					end_sec = bio_end_sector(nxt);
				}
				if (nb > 1) {
					u32 lba = wbios[0]->bi_iter.bi_sector >>
						  (sec_shift - SECTOR_SHIFT);
					blk_status_t wsts;
					u32 bi;
					int wret;

					mutex_lock(&dev->ftl->lock);
					dev->ftl->stats.bio_coalesced += nb - 1;
					wret = cowftl_write_bios_morsel(dev, wbios, nb,
									lba, true, false);
					if (wret == -EAGAIN) {
						wret = 0;
						for (bi = 0; bi < nb && !wret; bi++)
							wret = cowftl_rw(dev, wbios[bi], true);
					}
					if (!wret && !dev->dirty) {
						dev->dirty = true;
						dev->dirty_since = jiffies;
					}
					dev->last_io = jiffies;
					mutex_unlock(&dev->ftl->lock);
					wsts = errno_to_blk_status(wret);
					for (bi = 0; bi < nb; bi++)
						cowftl_end_bio(wbios[bi], wsts);
					cond_resched();
					continue;
				}
			}

			mutex_lock(&dev->ftl->lock);
			if (is_flush_wr) {
				blk_status_t sts = cowftl_do_bio(dev, bio, true);

				mutex_unlock(&dev->ftl->lock);
				if (sts)
					cowftl_end_bio(bio, sts);
				else
					bio_list_add(&pending_flush, bio);
			} else {
				blk_status_t sts = cowftl_do_bio(dev, bio, false);

				mutex_unlock(&dev->ftl->lock);
				cowftl_end_bio(bio, sts);
			}
			cond_resched();
		}

		if (!bio_list_empty(&pending_flush)) {
			int fret;
			blk_status_t fsts;
			struct bio *fb;
			u32 drained = 0;

			/* Adaptive group-commit: drain any newly arrived write bios
			 * so concurrent fsyncs share a single ftl_flush(). */
			spin_lock_irq(&dev->qlock);
			while (drained < 16 && !bio_list_empty(&dev->bios) &&
			       bio_op(bio_list_peek(&dev->bios)) == REQ_OP_WRITE) {
				bio_list_add(&batch, bio_list_pop(&dev->bios));
				drained++;
			}
			spin_unlock_irq(&dev->qlock);
			while ((fb = bio_list_pop(&batch)) != NULL) {
				bool is_fwr = (fb->bi_opf & (REQ_PREFLUSH | REQ_FUA)) != 0;
				blk_status_t sts;

				mutex_lock(&dev->ftl->lock);
				sts = cowftl_do_bio(dev, fb, is_fwr);
				mutex_unlock(&dev->ftl->lock);
				if (is_fwr && !sts)
					bio_list_add(&pending_flush, fb);
				else
					cowftl_end_bio(fb, sts);
			}

			mutex_lock(&dev->ftl->lock);
			fret = ftl_flush(dev->ftl);
			if (!fret)
				dev->dirty = false;
			mutex_unlock(&dev->ftl->lock);
			fsts = errno_to_blk_status(fret);
			while ((fb = bio_list_pop(&pending_flush)) != NULL) {
				cowftl_end_bio(fb, fsts);
			}
		}
	}
	if (did_io && !READ_ONCE(dev->stopping) && !READ_ONCE(dev->bg_armed)) {
		WRITE_ONCE(dev->bg_armed, true);
		queue_delayed_work(dev->bg_wq, &dev->bg_work, msecs_to_jiffies(250));
	}
	memalloc_noio_restore(noio);
}

/* Submission path: split to the limits, queue and kick, nothing else. */
static void cowftl_submit_bio(struct bio *bio)
{
	struct cowftl_dev *dev = bio->bi_bdev->bd_disk->private_data;
	unsigned long flags;

	bio = bio_split_to_limits(bio);
	if (!bio)
		return;
	spin_lock_irqsave(&dev->qlock, flags);
	bio_list_add(&dev->bios, bio);
	atomic_inc(&dev->fg_queued);
	spin_unlock_irqrestore(&dev->qlock, flags);
	queue_work(dev->wq, &dev->io_work);
}

static bool cowftl_bg_should_yield(void *ctx)
{
	struct cowftl_dev *dev = ctx;

	return atomic_read(&dev->fg_queued) > 0;
}

static const struct block_device_operations cowftl_fops = {
	.owner = THIS_MODULE,
	.submit_bio = cowftl_submit_bio,
};

/* ---- background: writeback timer, commits, GC, scrub, wear levelling -------- */

static void cowftl_bg_work(struct work_struct *work)
{
	struct cowftl_dev *dev = container_of(to_delayed_work(work),
					      struct cowftl_dev, bg_work);
	unsigned int noio = memalloc_noio_save();
	bool idle = time_after(jiffies, dev->last_io + HZ);
	bool short_idle = time_after(jiffies, dev->last_io + msecs_to_jiffies(250));
	bool fg_waiting;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dev->qlock, flags);
	fg_waiting = !bio_list_empty(&dev->bios);
	spin_unlock_irqrestore(&dev->qlock, flags);
	if (fg_waiting && !dev->ftl->gc_cur.active) {
		/* Yield immediately to queued foreground I/O (SQLite cooperative bg) */
		if (!READ_ONCE(dev->stopping))
			queue_delayed_work(dev->bg_wq, &dev->bg_work, msecs_to_jiffies(50));
		memalloc_noio_restore(noio);
		return;
	}

	mutex_lock(&dev->ftl->lock);
	if (dev->dirty &&
	    time_after(jiffies, dev->dirty_since + msecs_to_jiffies(p_writeback_ms))) {
		if (!ftl_flush(dev->ftl))
			dev->dirty = false;
	}
	/* Predictive idle-window maintenance: if the host paused >=250 ms and
	 * memdelta or log blocks are building pressure, commit/GC proactively
	 * before the next fsync burst hits a synchronous commit stall. */
	if (!idle && short_idle &&
	    (dev->ftl->md.n >= (dev->ftl->md.max >> 1) ||
	     dev->ftl->log.nblocks >= 2 ||
	     dev->ftl->nfree <= dev->ftl->reserve + 3))
		idle = true;
	ret = ftl_maintain(dev->ftl, idle);
	if (ret && ret != -EROFS)
		pr_warn("cowftl: background maintenance: %d\n", ret);
	{
		struct ftl *ftl = dev->ftl;
		bool more = dev->dirty || ftl_need_commit(ftl) ||
			    ftl->gc_cur.active ||
			    ftl->nfree <= ftl->reserve + 4 || !idle;

		if (!READ_ONCE(dev->stopping) && more) {
			unsigned long delay = ftl->gc_cur.active ?
					      msecs_to_jiffies(25) :
					      msecs_to_jiffies(250);
			queue_delayed_work(dev->bg_wq, &dev->bg_work, delay);
		} else {
			WRITE_ONCE(dev->bg_armed, false);
		}
	}
	mutex_unlock(&dev->ftl->lock);
	memalloc_noio_restore(noio);
}

/* ---- debugfs ---------------------------------------------------------------- */

static int stats_show(struct seq_file *m, void *v)
{
	struct cowftl_dev *dev = m->private;
	struct ftl *ftl = dev->ftl;
	const struct ftl_stats *s = &ftl->stats;
	u32 b, nbad = 0, ec_min = U32_MAX, ec_max = 0, wear_blk, wear_cold, wear_hi;

	mutex_lock(&ftl->lock);
	for (b = 0; b < ftl->geo.nblocks; b++) {
		if (ftl->bi[b].state == FTL_BS_BAD) {
			nbad++;
			continue;
		}
		ec_min = min(ec_min, ftl->bi[b].ec);
		ec_max = max(ec_max, ftl->bi[b].ec);
	}
	seq_printf(m, "geometry: page %u ppb %u blocks %u sector %u (spp %u)\n",
		   ftl->geo.page_size, ftl->geo.ppb, ftl->geo.nblocks,
		   ftl->geo.sec_size, ftl->geo.spp);
	seq_printf(m, "volume: %08x sectors %u ro %d sb_seq %llu depth %u root %#x\n",
		   ftl->vol_id, ftl->user_sectors, ftl->ro,
		   (unsigned long long)ftl->sb_seq, ftl->depth, ftl->root);
	seq_printf(m, "blocks: free %u reserve %u bad %u ec %u..%u\n",
		   ftl->nfree, ftl->reserve, nbad, ec_min, ec_max);
	seq_printf(m, "memdelta: %u/%u epoch %llu committed %llu log blocks %u\n",
		   ftl->md.n, ftl->md.max, (unsigned long long)ftl->epoch,
		   (unsigned long long)ftl->committed_epoch, ftl->log.nblocks);
	seq_printf(m, "user: reads %llu writes %llu trims %llu flushes %llu\n",
		   s->user_reads, s->user_writes, s->user_trims, s->flushes);
	seq_printf(m, "prog: data %llu gc %llu node %llu log %llu super %llu ec %llu sum %llu fail %llu\n",
		   s->prog_data, s->prog_gc, s->prog_node, s->prog_log,
		   s->prog_super, s->prog_ec, s->prog_sum, s->prog_fail);
	seq_printf(m, "inline: log pages %llu (comp %llu) sectors %llu, commit moves %llu pages (inline_flush %d)\n",
		   s->log_inline, s->comp_inline_pages, s->inline_secs,
		   s->evac_pages, !ftl->par.no_inline);
	seq_printf(m, "v4: l2p %u batch_rd %llu/%llu batch_wr %llu/%llu pre_erase %llu (%u ready) zero_elide %llu\n",
		   ftl->l2p_n, s->batch_reads, s->batch_read_pgs,
		   s->batch_progs, s->batch_prog_pgs,
		   s->pre_erases, ftl->nerased, s->zero_elided);
	seq_printf(m, "comp: pages %llu secs %llu raw %llu B -> %llu B | ext_log %llu ents (%llu secs) | hot %llu cold %llu\n",
		   s->comp_pages, s->comp_secs, s->comp_raw_bytes, s->comp_bytes,
		   s->ext_log_ents, s->ext_log_secs,
		   s->hot_writes, s->cold_writes);
	seq_printf(m, "v5: vnode %llu fast_cksum %llu gc_steps %llu pre_evac %llu (gc_active %d)\n",
		   s->vnode_pages, s->fast_cksum_pages, s->gc_steps,
		   s->pre_evac_pages, ftl->gc_cur.active);
	seq_printf(m, "v6: codecs const %llu ztrim %llu lz4 %llu raw %llu | cc hit %llu miss %llu | coalesce %llu morsel %llu | ic_saved %llu B mvcc_rd %lld\n",
		   s->codec_const, s->codec_ztrim, s->codec_lz4, s->codec_raw,
		   s->cc_hit, s->cc_miss, s->bio_coalesced, s->morsel_overlaps,
		   s->ic_arena_saved, (long long)atomic64_read(&dev->mvcc_fast_reads));
	seq_printf(m, "gather: batches %llu pages %llu requests %llu sectors %llu one by one again %llu (gather %d, up to %u pages)\n",
		   s->gathers, s->gather_pgs, s->gather_reqs, s->gather_secs,
		   s->gather_redo, dev->gather && p_gather,
		   dev->gather ? dev->gather[0].max_pgs : 0);
	seq_printf(m, "erases %llu (fail %llu) commits %llu gc data %llu node %llu moved %llu walk_p2l %llu\n",
		   s->erases, s->erase_fail, s->commits, s->gc_data_blocks,
		   s->gc_node_blocks, s->gc_moved, s->walk_p2l);
	seq_printf(m, "replayed %llu barriers %llu scrub %llu ncache hit %llu miss %llu late gc %llu\n",
		   s->replayed, s->log_barriers, s->scrub_marks, s->nc_hit, s->nc_miss,
		   s->late_gc);
	seq_printf(m, "free-block markers %llu, bad blocks kept from the EC table %llu, found later %llu\n",
		   s->prog_mark, s->bad_kept, s->bad_found);
	wear_cold = wear_hi = 0;
	ftl_wear_range(ftl, &wear_blk, &wear_cold, &wear_hi);
	seq_printf(m, "wear levelling: %llu blocks moved, spread limit %u, closed ec %u..%u\n",
		   s->wl_moves, ftl->par.wl_spread, wear_cold, wear_hi);
	mutex_unlock(&ftl->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(stats);

/* Full invariant check: tree structure and exact live-unit accounting. */
static int check_show(struct seq_file *m, void *v)
{
	struct cowftl_dev *dev = m->private;
	u32 keys = 0;
	int tree, counts;

	mutex_lock(&dev->ftl->lock);
	tree = ftl_btree_check(dev->ftl, &keys);
	counts = ftl_check_counts(dev->ftl);
	mutex_unlock(&dev->ftl->lock);
	seq_printf(m, "tree %s (%d), %u keys; counts %s (%d)\n",
		   tree ? "BAD" : "ok", tree, keys, counts ? "BAD" : "ok", counts);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(check);

/* ---- setup -------------------------------------------------------------------- */

static struct mtd_info *cowftl_get_mtd(const char *name)
{
	unsigned int num;

	if (!kstrtouint(name, 0, &num))
		return get_mtd_device(NULL, num);
	return get_mtd_device_nm(name);
}

static int cowftl_open_ftl(struct cowftl_dev *dev)
{
	struct mtd_info *mtd = dev->mtd;
	struct ftl_params par = {
		.memdelta_max = p_memdelta,
		.op_percent = p_op,
		.node_cap = p_node_cap,
		.user_sectors = p_user_sectors,
		.wl_spread = p_wl_spread,
		.write_batch = p_write_batch,
		.no_inline = !p_inline,
		.inline_defer = p_inline_defer,
		.mark_free = true,
		.no_l2p = !p_l2p,
		.compress = p_compress,
		.comp_inline = p_comp_inline,
		.ext_log = p_ext_log,
		.hotcold = p_hotcold,
		.dualbus = p_dualbus,
		.cbw_gc = p_cbw_gc,
		.zero_elide = p_zero_elide,
		.pre_erase = p_pre_erase,
		.fast_cksum = p_fast_cksum,
		.varint_leaves = p_varint_leaves,
		.inc_gc = p_inc_gc,
		.cascade_codec = p_cascade_codec,
		.cdata_cache = p_cdata_cache,
		.cdata_cache_pages = p_cdata_cache_pages,
	};
	struct ftl_geo geo;
	u32 sec;
	int ret;

	/* the iPad's UBI root and boot slot: never, whatever the parameters say */
	if (!strcmp(mtd->name, "apple-nand") || !strcmp(mtd->name, "apple-nand-reserved")) {
		pr_err("cowftl: %s is the iPad's UBI root or boot slot: refusing it (use apple-nand-raw)\n",
		       mtd->name);
		return -EPERM;
	}

	if (mtd->type != MTD_NANDFLASH && mtd->type != MTD_MLCNANDFLASH) {
		pr_err("cowftl: %s is not NAND (type %u)\n", mtd->name, mtd->type);
		return -EINVAL;
	}
	if (mtd->type == MTD_MLCNANDFLASH)
		pr_warn("cowftl: %s is MLC: paired-page loss on power cut is not covered\n",
			mtd->name);
	if (!p_ro && !(mtd->flags & MTD_WRITEABLE)) {
		pr_err("cowftl: %s is read-only\n", mtd->name);
		return -EROFS;
	}
	/* an existing volume decides its sector size; format uses the param */
	ret = ftl_peek_sec_size(&cowftl_mtd_ops, mtd, mtd->writesize,
				mtd->erasesize / mtd->writesize, &sec);
	if (ret == -ENODATA)
		sec = p_sec_size ? p_sec_size : min_t(u32, 4096, mtd->writesize);
	else if (ret)
		return ret;
	else if (p_sec_size && p_sec_size != sec)
		pr_warn("cowftl: volume has %u-byte sectors, ignoring sec_size=%u\n",
			sec, p_sec_size);
	if (sec > PAGE_SIZE) {
		pr_err("cowftl: sector size %u > PAGE_SIZE\n", sec);
		return -EINVAL;
	}
	ret = ftl_geo_init(&geo, mtd->writesize, mtd->erasesize / mtd->writesize,
			   mtd_div_by_eb(mtd->size, mtd), sec);
	if (ret) {
		pr_err("cowftl: unsupported geometry: page %u, block %u, size %llu\n",
		       mtd->writesize, mtd->erasesize, (unsigned long long)mtd->size);
		return ret;
	}
	dev->ftl = ftl_create(&geo, &cowftl_mtd_ops, mtd, &par);
	if (!dev->ftl)
		return -ENOMEM;
	dev->ftl->should_yield = cowftl_bg_should_yield;
	dev->ftl->yield_ctx = dev;

	mutex_lock(&dev->ftl->lock);
	ret = ftl_mount(dev->ftl);
	if (ret == -ENODATA && p_format && sysfs_streq(p_format, mtd->name)) {
		pr_notice("cowftl: formatting %s\n", mtd->name);
		ret = ftl_format(dev->ftl);
	} else if (ret == -ENODATA) {
		pr_err("cowftl: no cowftl volume on %s (load with format=%s to create one)\n",
		       mtd->name, mtd->name);
	}
	mutex_unlock(&dev->ftl->lock);
	return ret;
}

static int cowftl_add_disk(struct cowftl_dev *dev)
{
	struct ftl *ftl = dev->ftl;
	u32 sec = ftl->geo.sec_size;
	struct queue_limits lim = {
		.logical_block_size = sec,
		.physical_block_size = sec,
		.io_min = ftl->geo.page_size,
		.max_hw_sectors = 512,		/* 256 KiB per request */
		.max_hw_discard_sectors = 2048,	/* 1 MiB: bounded work per request */
		.discard_granularity = sec,
		.max_write_zeroes_sectors = 2048,
		.features = BLK_FEAT_WRITE_CACHE | BLK_FEAT_FUA,
	};
	int ret;

	dev->disk = blk_alloc_disk(&lim, NUMA_NO_NODE);
	if (IS_ERR(dev->disk)) {
		ret = PTR_ERR(dev->disk);
		dev->disk = NULL;
		return ret;
	}
	dev->disk->fops = &cowftl_fops;
	dev->disk->private_data = dev;
	snprintf(dev->disk->disk_name, sizeof(dev->disk->disk_name), "cowftl0");
	set_capacity(dev->disk, (sector_t)ftl->user_sectors << (ilog2(sec) - SECTOR_SHIFT));
	if (p_ro || ftl->ro)
		set_disk_ro(dev->disk, true);
	ret = add_disk(dev->disk);
	if (ret) {
		put_disk(dev->disk);
		dev->disk = NULL;
		return ret;
	}
	/*
	 * The block layer's default read-ahead is 128 KiB. A page fault in a
	 * big shared library then reads up to 8 NAND pages around it, most of
	 * them never used (an app start read 1,730 pages with it, 1,191 with
	 * one NAND page). The UBIFS root has none at all.
	 */
	if (p_ra_kb >= 0)
		dev->disk->bdi->ra_pages = ((u32)p_ra_kb << 10) >> PAGE_SHIFT;
	else
		dev->disk->bdi->ra_pages = max_t(u32, 1, ftl->geo.page_size >> PAGE_SHIFT);
	return 0;
}

static void gather_free(struct cowftl_dev *dev)
{
	u32 i;

	if (!dev->gather)
		return;
	for (i = 0; i < 2; i++) {
		ftl_dma_free(dev->gather[i].buf);
		kvfree(dev->gather[i].secs);
		kfree(dev->gather[i].reqs);
		kfree(dev->gather[i].units);
	}
	kfree(dev->gather);
	dev->gather = NULL;
}

/* Both batches' memory.  Without it reads go the ordinary way. */
static void gather_alloc(struct cowftl_dev *dev)
{
	u32 i, pgs;

	dev->gather = kcalloc(2, sizeof(*dev->gather), GFP_KERNEL);
	if (!dev->gather)
		return;
	for (i = 0; i < 2; i++) {
		struct cowftl_gather *g = &dev->gather[i];

		g->dev = dev;
		INIT_WORK(&g->work, cowftl_gather_work);
		/* 256 KiB in one piece may be too much to ask for */
		for (pgs = COWFTL_GATHER_PGS; pgs >= 4 && !g->buf; pgs /= 2) {
			size_t len = (size_t)pgs * dev->ftl->geo.page_size;

			g->buf = kmalloc(ALIGN(len, FTL_DMA_ALIGN), GFP_KERNEL | __GFP_NOWARN);
			g->max_pgs = pgs;
		}
		g->secs = kvcalloc(COWFTL_GATHER_SECS, sizeof(*g->secs), GFP_KERNEL);
		g->reqs = kcalloc(COWFTL_GATHER_REQS, sizeof(*g->reqs), GFP_KERNEL);
		g->units = kcalloc(COWFTL_GATHER_UNITS, sizeof(*g->units), GFP_KERNEL);
		if (!g->buf || !g->secs || !g->reqs || !g->units) {
			pr_warn("cowftl: no memory to read requests together\n");
			gather_free(dev);
			return;
		}
	}
}

static unsigned long cowftl_cc_count(struct shrinker *s,
				     struct shrink_control *sc)
{
	struct cowftl_dev *dev = s->private_data;

	return ftl_cc_count_reclaimable(dev->ftl);
}

static unsigned long cowftl_cc_scan(struct shrinker *s,
				    struct shrink_control *sc)
{
	struct cowftl_dev *dev = s->private_data;
	unsigned long freed;

	if (!mutex_trylock(&dev->ftl->lock))
		return SHRINK_STOP;
	freed = ftl_cc_shrink(dev->ftl, sc->nr_to_scan);
	mutex_unlock(&dev->ftl->lock);
	return freed;
}

static void cowftl_free(struct cowftl_dev *dev)
{
	if (dev->cc_shrinker) {
		shrinker_free(dev->cc_shrinker);
		dev->cc_shrinker = NULL;
	}
	if (dev->bg_wq)
		destroy_workqueue(dev->bg_wq);
	if (dev->wq)
		destroy_workqueue(dev->wq);
	if (dev->pipe_wq)
		destroy_workqueue(dev->pipe_wq);
	ftl_dma_free(dev->rbuf2);
	gather_free(dev);	/* after pipe_wq, which unpacks from it */
	kvfree(dev->lz4_work2);
	kvfree(dev->wpipe_out[0]);
	kvfree(dev->wpipe_out[1]);
	kfree(dev->pipe_pages);
	kfree(dev->pipe_offs);
	ftl_destroy(dev->ftl);
	kfree(dev->sec_buf);
	if (dev->mtd)
		put_mtd_device(dev->mtd);
	kfree(dev);
}

static int __init cowftl_init(void)
{
	struct cowftl_dev *dev;
	int ret;

	if (!p_mtd) {
		pr_err("cowftl: mtd=<name|number> is required\n");
		return -EINVAL;
	}
	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;
	spin_lock_init(&dev->qlock);
	bio_list_init(&dev->bios);
	INIT_WORK(&dev->io_work, cowftl_io_work);
	INIT_DELAYED_WORK(&dev->bg_work, cowftl_bg_work);
	INIT_WORK(&dev->rdec_work, cowftl_rdec_work);
	init_completion(&dev->rdec_done);
	INIT_WORK(&dev->wenc_work, cowftl_wenc_work);
	init_completion(&dev->wenc_done);
	dev->last_io = jiffies;

	dev->mtd = cowftl_get_mtd(p_mtd);
	if (IS_ERR(dev->mtd)) {
		ret = PTR_ERR(dev->mtd);
		dev->mtd = NULL;
		pr_err("cowftl: no MTD device %s (%d)\n", p_mtd, ret);
		goto err;
	}
	dev->sec_buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	dev->wq = alloc_ordered_workqueue("cowftl", WQ_MEM_RECLAIM);
	dev->bg_wq = alloc_ordered_workqueue("cowftl-bg", WQ_MEM_RECLAIM);
	if (!dev->sec_buf || !dev->wq || !dev->bg_wq) {
		ret = -ENOMEM;
		goto err;
	}
	ret = cowftl_open_ftl(dev);
	if (ret)
		goto err;
	if (p_morsel) {
		u32 sec = dev->ftl->geo.sec_size;

		dev->pipe_wq = alloc_workqueue("cowftl-pipe",
					       WQ_UNBOUND | WQ_MEM_RECLAIM, 2);
		dev->rbuf2 = ftl_dma_alloc((size_t)COWFTL_READ_MORSEL_PGS *
					   dev->ftl->geo.page_size);
		dev->lz4_work2 = kvzalloc(FTL_LZ4_WORKMEM_SIZE, GFP_KERNEL);
		dev->wpipe_out[0] = kvzalloc((size_t)COWFTL_WRITE_MORSEL_SECS * sec,
					     GFP_KERNEL);
		dev->wpipe_out[1] = kvzalloc((size_t)COWFTL_WRITE_MORSEL_SECS * sec,
					     GFP_KERNEL);
		dev->pipe_pages = kcalloc(COWFTL_COALESCE_SECS,
					  sizeof(*dev->pipe_pages), GFP_KERNEL);
		dev->pipe_offs = kcalloc(COWFTL_COALESCE_SECS,
					 sizeof(*dev->pipe_offs), GFP_KERNEL);
		if (!dev->pipe_wq || !dev->rbuf2 || !dev->lz4_work2 ||
		    !dev->wpipe_out[0] || !dev->wpipe_out[1] ||
		    !dev->pipe_pages || !dev->pipe_offs) {
			pr_warn("cowftl: morsel pipeline buffers unavailable, running single-core\n");
			if (dev->pipe_wq) {
				destroy_workqueue(dev->pipe_wq);
				dev->pipe_wq = NULL;
			}
		}
	}
	if (dev->pipe_wq && dev->ftl->l2p)
		gather_alloc(dev);
	if (dev->ftl->cc && dev->ftl->cc_n > dev->ftl->cc_fixed) {
		dev->cc_shrinker = shrinker_alloc(0, "cowftl-cdata-cache");
		if (dev->cc_shrinker) {
			dev->cc_shrinker->count_objects = cowftl_cc_count;
			dev->cc_shrinker->scan_objects = cowftl_cc_scan;
			dev->cc_shrinker->seeks = 0;
			dev->cc_shrinker->batch = 32;
			dev->cc_shrinker->private_data = dev;
			shrinker_register(dev->cc_shrinker);
		}
	}
	ret = cowftl_add_disk(dev);
	if (ret)
		goto err_unmount;

	dev->dbg = debugfs_create_dir("cowftl", NULL);
	debugfs_create_file("stats", 0444, dev->dbg, dev, &stats_fops);
	debugfs_create_file("check", 0400, dev->dbg, dev, &check_fops);
	WRITE_ONCE(dev->bg_armed, true);
	queue_delayed_work(dev->bg_wq, &dev->bg_work, msecs_to_jiffies(250));
	cowftl = dev;
	pr_info("cowftl: %s -> %s, %llu MiB, %u-byte sectors\n", dev->mtd->name,
		dev->disk->disk_name,
		((unsigned long long)dev->ftl->user_sectors * dev->ftl->geo.sec_size) >> 20,
		dev->ftl->geo.sec_size);
	return 0;

err_unmount:
	mutex_lock(&dev->ftl->lock);
	ftl_unmount(dev->ftl);
	mutex_unlock(&dev->ftl->lock);
err:
	cowftl_free(dev);
	return ret;
}

static void __exit cowftl_exit(void)
{
	struct cowftl_dev *dev = cowftl;
	int ret;

	debugfs_remove_recursive(dev->dbg);
	del_gendisk(dev->disk);		/* no new bios after this */
	WRITE_ONCE(dev->stopping, true);
	cancel_delayed_work_sync(&dev->bg_work);
	flush_workqueue(dev->wq);	/* completes the queued ones */
	if (dev->pipe_wq)
		flush_workqueue(dev->pipe_wq);	/* and the reads it was still unpacking */
	mutex_lock(&dev->ftl->lock);
	ret = ftl_unmount(dev->ftl);
	mutex_unlock(&dev->ftl->lock);
	if (ret)
		pr_err("cowftl: final commit failed (%d)\n", ret);
	put_disk(dev->disk);
	cowftl_free(dev);
}

module_init(cowftl_init);
module_exit(cowftl_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Batched delta-logged copy-on-write B-tree FTL");
