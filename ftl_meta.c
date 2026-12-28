// SPDX-License-Identifier: GPL-2.0
/*
 * Space management, ping-pong superblock commit, mount and
 * crash recovery, garbage collection.
 *
 * Durable state = newest valid superblock (root_ppa, committed_epoch, log
 * tail) + the delta log chain behind its tail. A commit makes RAM durable in
 * this order: sweep memdelta into new CoW nodes, write the erase-count (EC)
 * table pages, then append one superblock page to the current anchor block.
 * The anchors are the first two good blocks of 0..7; when one fills, the
 * other is erased and used (ping-pong), and the first commit after every
 * mount always switches anchors so nothing is ever appended behind a page
 * that might be torn.
 *
 * Nothing about free space is persisted. Mount replays the log into
 * memdelta, then walks the committed tree once, counting live node pages and
 * every leaf entry memdelta does not override, adds the replayed PUTs, treats
 * every block with no live content as free, and commits once (fresh log
 * block, other anchor). A block that was open
 * when power failed is simply closed: it is never programmed again before an
 * erase.
 *
 * Erase safety: a data block is released only after the log entries that
 * emptied it are durable, and a node block only after the commit that
 * superseded its nodes. Released blocks are erased when they are allocated.
 */
#include "ftl_core.h"

/* ---- page headers --------------------------------------------------------- */

static u32 crc_page(const u8 *pg, u32 page_size)
{
	static const u8 zero[4];
	u32 c;

	c = crc32_le(~0U, pg, FTL_H_CRC);
	c = crc32_le(c, zero, sizeof(zero));
	c = crc32_le(c, pg + FTL_H_CRC + 4, page_size - FTL_H_CRC - 4);
	return ~c;
}

static u32 page_crc(const struct ftl *ftl, const u8 *pg)
{
	return crc_page(pg, ftl->geo.page_size);
}

void ftl_hdr_init(const struct ftl *ftl, u8 *pg, u32 magic, u64 seq,
		  u32 w0, u32 w1, u32 w2)
{
	put_unaligned_le32(magic, pg + FTL_H_MAGIC);
	put_unaligned_le32(0, pg + FTL_H_CRC);
	put_unaligned_le32(ftl->vol_id, pg + FTL_H_VOL);
	put_unaligned_le32(w0, pg + FTL_H_W0);
	put_unaligned_le64(seq, pg + FTL_H_SEQ);
	put_unaligned_le32(w1, pg + FTL_H_W1);
	put_unaligned_le32(w2, pg + FTL_H_W2);
}

void ftl_hdr_seal(const struct ftl *ftl, u8 *pg)
{
	put_unaligned_le32(page_crc(ftl, pg), pg + FTL_H_CRC);
}

static bool hdr_valid(const struct ftl *ftl, const u8 *pg, u32 magic,
		      bool check_vol)
{
	if (get_unaligned_le32(pg + FTL_H_MAGIC) != magic)
		return false;
	if (check_vol && get_unaligned_le32(pg + FTL_H_VOL) != ftl->vol_id)
		return false;
	return get_unaligned_le32(pg + FTL_H_CRC) == page_crc(ftl, pg);
}

bool ftl_hdr_check(const struct ftl *ftl, const u8 *pg, u32 magic)
{
	return hdr_valid(ftl, pg, magic, true);
}

/*
 * SQLite WAL-inspired 2-word cumulative checksum (byte-wise safe via
 * get_unaligned_le32, zero-gap skipping): ~6x faster than table-driven CRC32
 * on ARMv7 Cortex-A9 (which has no hardware CRC32 instruction), and skips
 * unused zero padding in the middle/tail of log & compressed pages.
 */
static void wal_cksum_span(u32 *s0p, u32 *s1p, const u8 *p, u32 len)
{
	u32 s0 = *s0p, s1 = *s1p, i;

	for (i = 0; i + 16 <= len; i += 16) {
		s0 += get_unaligned_le32(p + i) + s1;
		s1 += get_unaligned_le32(p + i + 4) + s0;
		s0 += get_unaligned_le32(p + i + 8) + s1;
		s1 += get_unaligned_le32(p + i + 12) + s0;
	}
	for (; i + 8 <= len; i += 8) {
		s0 += get_unaligned_le32(p + i) + s1;
		s1 += get_unaligned_le32(p + i + 4) + s0;
	}
	if (i + 4 <= len) {
		s0 += get_unaligned_le32(p + i) + s1;
		s1 += s0;
		i += 4;
	}
	for (; i < len; i++) {
		s0 += p[i] + s1;
		s1 += s0;
	}
	*s0p = s0;
	*s1p = s1;
}

static u32 wal_cksum_hdr_start(const u8 *pg, u32 *s0p, u32 *s1p)
{
	u32 s0 = get_unaligned_le32(pg + FTL_H_VOL) ^ 0x57414c35U;
	u32 s1 = get_unaligned_le32(pg + FTL_H_W0) ^
		 (u32)get_unaligned_le64(pg + FTL_H_SEQ);

	/* Hash header with CRC field (offset 4..7) treated as zero */
	s0 += get_unaligned_le32(pg + FTL_H_MAGIC) + s1;
	s1 += s0;	/* zero CRC slot */
	wal_cksum_span(&s0, &s1, pg + FTL_H_VOL, FTL_HDR_SIZE - FTL_H_VOL);
	*s0p = s0;
	*s1p = s1;
	return 0;
}

static u32 wal_cksum_finish(u32 s0, u32 s1)
{
	return (s0 ^ s1) ^ ((s0 >> 16) | (s1 << 16));
}

static u32 log_wal_cksum(const struct ftl *ftl, const u8 *pg, u32 nent, u32 k,
			 bool comp_inline, u32 comp_end)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 s0, s1, ent_bytes = nent * FTL_LOG_ENT_SIZE;

	wal_cksum_hdr_start(pg, &s0, &s1);
	if (ent_bytes && FTL_HDR_SIZE + ent_bytes <= g->page_size)
		wal_cksum_span(&s0, &s1, pg + FTL_HDR_SIZE, ent_bytes);
	if (k) {
		if (comp_inline) {
			u32 tbl_off = FTL_HDR_SIZE + ent_bytes;

			if (comp_end > tbl_off && comp_end <= g->page_size)
				wal_cksum_span(&s0, &s1, pg + tbl_off,
					       comp_end - tbl_off);
		} else if (k < g->spp) {
			u32 inl_off = (g->spp - k) * g->sec_size;

			wal_cksum_span(&s0, &s1, pg + inl_off,
				       g->page_size - inl_off);
		}
	}
	return wal_cksum_finish(s0, s1);
}

void ftl_log_seal_fast(const struct ftl *ftl, u8 *pg, u32 nent, u32 k,
		       bool comp_inline, u32 comp_end)
{
	u32 c = log_wal_cksum(ftl, pg, nent, k, comp_inline, comp_end);

	put_unaligned_le32(c, pg + FTL_H_CRC);
}

bool ftl_log_check(const struct ftl *ftl, const u8 *pg)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 w1, nent, k, comp_end = 0;
	bool comp_inline;

	if (get_unaligned_le32(pg + FTL_H_MAGIC) != FTL_MAGIC_LOG ||
	    get_unaligned_le32(pg + FTL_H_VOL) != ftl->vol_id)
		return false;
	w1 = get_unaligned_le32(pg + FTL_H_W1);
	if (!(w1 & FTL_LOG_FAST_CKSUM))
		return get_unaligned_le32(pg + FTL_H_CRC) == page_crc(ftl, pg);
	nent = w1 & FTL_LOG_NENT_MASK;
	comp_inline = (w1 & FTL_LOG_COMP_INLINE) != 0;
	k = (w1 >> FTL_LOG_INLINE_SHIFT) & FTL_LOG_NINLINE_MASK;
	if (FTL_HDR_SIZE + (u64)nent * FTL_LOG_ENT_SIZE > g->page_size)
		return false;
	if (comp_inline && k) {
		u32 tbl_off = FTL_HDR_SIZE + nent * FTL_LOG_ENT_SIZE;
		u32 i;

		if (k > FTL_COMP_MAX_SLOTS || tbl_off + k * 4 > g->page_size)
			return false;
		comp_end = tbl_off + k * 4;
		for (i = 0; i < k; i++) {
			u32 off = get_unaligned_le16(pg + tbl_off + i * 4);
			u16 raw_clen = get_unaligned_le16(pg + tbl_off + i * 4 + 2);
			u32 clen;

			if (!ftl_codec_entry_ok(raw_clen, g->sec_size, &clen, NULL) ||
			    off < tbl_off + k * 4 || off + clen > g->page_size)
				return false;
			if (off + clen > comp_end)
				comp_end = off + clen;
		}
	}
	return get_unaligned_le32(pg + FTL_H_CRC) ==
	       log_wal_cksum(ftl, pg, nent, k, comp_inline, comp_end);
}

void ftl_cdata_seal_fast(const struct ftl *ftl, u8 *pg, u32 data_off)
{
	u32 s0, s1;

	wal_cksum_hdr_start(pg, &s0, &s1);
	if (data_off > FTL_HDR_SIZE && data_off <= ftl->geo.page_size)
		wal_cksum_span(&s0, &s1, pg + FTL_HDR_SIZE,
			       data_off - FTL_HDR_SIZE);
	put_unaligned_le32(wal_cksum_finish(s0, s1), pg + FTL_H_CRC);
}

bool ftl_cdata_check(const struct ftl *ftl, const u8 *pg)
{
	u32 data_off, s0, s1;

	if (get_unaligned_le32(pg + FTL_H_MAGIC) != FTL_MAGIC_CDATA ||
	    get_unaligned_le32(pg + FTL_H_VOL) != ftl->vol_id)
		return false;
	if (get_unaligned_le32(pg + FTL_H_W2) != 1U)
		return get_unaligned_le32(pg + FTL_H_CRC) == page_crc(ftl, pg);
	data_off = get_unaligned_le32(pg + FTL_H_W1);
	if (data_off < FTL_CDATA_HDR_SIZE || data_off > ftl->geo.page_size)
		return false;
	wal_cksum_hdr_start(pg, &s0, &s1);
	wal_cksum_span(&s0, &s1, pg + FTL_HDR_SIZE, data_off - FTL_HDR_SIZE);
	return get_unaligned_le32(pg + FTL_H_CRC) == wal_cksum_finish(s0, s1);
}

/* ---- raw page layer wrappers ---------------------------------------------- */

int ftl_nand_read(struct ftl *ftl, u32 page, u32 off, void *buf, u32 len)
{
	int ret;

	if (!ftl_dma_ok(buf, len) || off + len > ftl->geo.page_size)
		return -EINVAL;
	if (buf == ftl->pg_b)
		ftl->pg_b_page = FTL_PPA_NONE;
	ret = ftl->ops->read(ftl->ctx, page, off, buf, len);
	ftl->stats.reads++;
	if (ret > 0) {
		u32 blk = page / ftl->geo.ppb;

		if (!(ftl->bi[blk].flags & FTL_BF_SCRUB)) {
			ftl->bi[blk].flags |= FTL_BF_SCRUB;
			ftl->stats.scrub_marks++;
		}
		ret = 0;
	}
	return ret;
}

int ftl_nand_read_pages(struct ftl *ftl, u32 page, u32 npages, void *buf)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 i;
	int ret;

	if (!npages)
		return 0;
	if (npages == 1 || !ftl->ops->read_pages) {
		for (i = 0; i < npages; i++) {
			ret = ftl_nand_read(ftl, page + i, 0,
					    (u8 *)buf + (size_t)i * g->page_size,
					    g->page_size);
			if (ret < 0)
				return ret;
		}
		return 0;
	}
	if (!ftl_dma_ok(buf, (size_t)npages * g->page_size))
		return -EINVAL;
	ret = ftl->ops->read_pages(ftl->ctx, page, npages, buf);
	ftl->stats.reads += npages;
	ftl->stats.batch_reads++;
	ftl->stats.batch_read_pgs += npages;
	if (ret > 0) {
		for (i = 0; i < npages; i++) {
			u32 blk = (page + i) / g->ppb;

			if (blk < g->nblocks && !(ftl->bi[blk].flags & FTL_BF_SCRUB)) {
				ftl->bi[blk].flags |= FTL_BF_SCRUB;
				ftl->stats.scrub_marks++;
			}
		}
		ret = 0;
	}
	return ret;
}

/*
 * A page of a batch was corrected, and the driver doesn't say which.  Read them
 * once more one by one, so that only its block is marked to be rewritten: the
 * pages of a batch can be from as many blocks.  If one of these blocks is marked
 * already, it is taken to be that one; should there be another besides, it shows
 * when the marked one has been rewritten.
 */
static int vec_find_corrected(struct ftl *ftl, const u32 *pages, u32 npages, u8 *buf)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 i;
	int ret = 0;

	for (i = 0; i < npages; i++)
		if (ftl->bi[pages[i] / g->ppb].flags & FTL_BF_SCRUB)
			return 0;
	for (i = 0; i < npages && ret >= 0; i++)
		ret = ftl_nand_read(ftl, pages[i], 0, buf + (size_t)i * g->page_size,
				    g->page_size);
	return ret;
}

int ftl_nand_read_pages_vec(struct ftl *ftl, const u32 *pages, u32 npages,
			    void *buf)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 i;
	int ret;

	if (!npages)
		return 0;
	if (npages == 1 || !ftl->ops->read_pages_vec) {
		for (i = 0; i < npages; i++) {
			ret = ftl_nand_read(ftl, pages[i], 0,
					    (u8 *)buf + (size_t)i * g->page_size,
					    g->page_size);
			if (ret < 0)
				return ret;
		}
		return 0;
	}
	if (!ftl_dma_ok(buf, (size_t)npages * g->page_size))
		return -EINVAL;
	ret = ftl->ops->read_pages_vec(ftl->ctx, pages, npages, buf);
	ftl->stats.reads += npages;
	ftl->stats.batch_reads++;
	ftl->stats.batch_read_pgs += npages;
	return ret > 0 ? vec_find_corrected(ftl, pages, npages, buf) : ret;
}

int ftl_nand_prog(struct ftl *ftl, u32 page, const void *buf)
{
	if (!ftl_dma_ok(buf, ftl->geo.page_size))
		return -EINVAL;
	if (ftl->pg_b_page == page)
		ftl->pg_b_page = FTL_PPA_NONE;
	ftl_cc_invalidate_page(ftl, page);
	return ftl->ops->prog(ftl->ctx, page, buf);
}

int ftl_nand_prog_pages(struct ftl *ftl, u32 page, u32 npages, const void *buf)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 i;
	int ret;

	if (!npages)
		return 0;
	if (npages == 1 || !ftl->ops->prog_pages) {
		for (i = 0; i < npages; i++) {
			ret = ftl_nand_prog(ftl, page + i,
					    (const u8 *)buf + (size_t)i * g->page_size);
			if (ret < 0)
				return ret;
		}
		return 0;
	}
	if (!ftl_dma_ok(buf, (size_t)npages * g->page_size))
		return -EINVAL;
	if (ftl->pg_b_page >= page && ftl->pg_b_page < page + npages)
		ftl->pg_b_page = FTL_PPA_NONE;
	for (i = 0; i < npages; i++)
		ftl_cc_invalidate_page(ftl, page + i);
	ret = ftl->ops->prog_pages(ftl->ctx, page, npages, buf);
	if (ret >= 0) {
		ftl->stats.batch_progs++;
		ftl->stats.batch_prog_pgs += npages;
	}
	return ret;
}

int ftl_nand_prog_pages_vec(struct ftl *ftl, const u32 *pages, u32 npages,
			    const void *buf)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 i;
	int ret;

	if (!npages)
		return 0;
	if (npages == 1 || !ftl->ops->prog_pages_vec) {
		for (i = 0; i < npages; i++) {
			ret = ftl_nand_prog(ftl, pages[i],
					    (const u8 *)buf + (size_t)i * g->page_size);
			if (ret < 0)
				return ret;
		}
		return 0;
	}
	if (!ftl_dma_ok(buf, (size_t)npages * g->page_size))
		return -EINVAL;
	for (i = 0; i < npages; i++) {
		if (ftl->pg_b_page == pages[i])
			ftl->pg_b_page = FTL_PPA_NONE;
		ftl_cc_invalidate_page(ftl, pages[i]);
	}
	ret = ftl->ops->prog_pages_vec(ftl->ctx, pages, npages, buf);
	if (ret >= 0) {
		ftl->stats.batch_progs++;
		ftl->stats.batch_prog_pgs += npages;
	}
	return ret;
}

int ftl_nand_erase(struct ftl *ftl, u32 blk)
{
	int ret;

	ftl_nc_invalidate_blk(ftl, blk);
	if (!ftl->mvcc_active)
		ftl_cc_invalidate_blk(ftl, blk);
	if (ftl->pg_b_page != FTL_PPA_NONE &&
	    ftl->pg_b_page / ftl->geo.ppb == blk)
		ftl->pg_b_page = FTL_PPA_NONE;
	ret = ftl->ops->erase(ftl->ctx, blk);
	ftl->stats.erases++;
	ftl->bi[blk].ec++;
	ftl->wl_erases++;
	return ret;
}

/*
 * Memgraph-inspired MVCC read-safe window: during immutable commit phases
 * (ftl_btree_flush .. write_super) and free-block pre-erases, l2p[], cc[],
 * st[], cst[], and ic_data are completely immutable. Readers under mvcc_sem
 * can serve RAM-cached hits without blocking behind 25-60 ms durability work.
 */
void ftl_mvcc_enter(struct ftl *ftl)
{
	lockdep_assert_held(&ftl->lock);
	smp_store_release(&ftl->mvcc_active, true);
}

void ftl_mvcc_exit(struct ftl *ftl)
{
	lockdep_assert_held(&ftl->lock);
	if (!ftl->mvcc_active)
		return;
	WRITE_ONCE(ftl->mvcc_active, false);
	/* Drain any in-flight MVCC RAM readers before mutating md/ic/bi */
	down_write(&ftl->mvcc_sem);
	up_write(&ftl->mvcc_sem);
}

void ftl_set_ro(struct ftl *ftl, int err, const char *why)
{
	if (ftl->ro)
		return;
	pr_err("going read-only after %s failure (%d)\n", why, err);
	ftl->ro = true;
	ftl->ro_err = err;
}

/* ---- blocks ----------------------------------------------------------------- */

static bool blk_isbad(struct ftl *ftl, u32 blk)
{
	return ftl->ops->isbad && ftl->ops->isbad(ftl->ctx, blk) > 0;
}

static void blk_mark_bad(struct ftl *ftl, u32 blk)
{
	if (ftl->ops->markbad)
		ftl->ops->markbad(ftl->ctx, blk);
	ftl_blk_set_state(ftl, blk, FTL_BS_BAD);
	ftl->bi[blk].kind = FTL_BK_NONE;
	ftl->bi[blk].valid = 0;
	pr_warn("block %u marked bad\n", blk);
}

static int blk_alloc(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		     bool worn, int prefer_bus, u32 *out)
{
	u32 w, b, best, best_bus, best_erased, best_erased_bus;
	u32 i, failures = 0, suspect[3];
	u32 slack = max_t(u32, ftl->par.wl_spread / 4, 4U);
	int ret;

	for (;;) {
		if (!ftl->nfree ||
		    (!may_use_reserve && ftl->nfree <= ftl->reserve))
			return -ENOSPC;
		best = FTL_BLK_NONE;
		best_bus = FTL_BLK_NONE;
		best_erased = FTL_BLK_NONE;
		best_erased_bus = FTL_BLK_NONE;
		/* FalkorDB bitmask frontier: visit ONLY free/erased blocks */
		for (w = 0; w < ftl->blk_bmap_words; w++) {
			u32 m = ftl->bmap_free[w] | ftl->bmap_erased[w];

			while (m) {
				u32 tz = (u32)__builtin_ctz(m);
				u8 st;

				m &= m - 1;
				b = (w << 5) | tz;
				st = ftl->bi[b].state;
				if (best == FTL_BLK_NONE ||
				    (worn ? ftl->bi[b].ec > ftl->bi[best].ec :
					    ftl->bi[b].ec < ftl->bi[best].ec))
					best = b;
				if (prefer_bus >= 0 && (int)(b & 1U) == prefer_bus) {
					if (best_bus == FTL_BLK_NONE ||
					    (worn ? ftl->bi[b].ec > ftl->bi[best_bus].ec :
						    ftl->bi[b].ec < ftl->bi[best_bus].ec))
						best_bus = b;
				}
				if (!worn && st == FTL_BS_ERASED) {
					if (best_erased == FTL_BLK_NONE ||
					    ftl->bi[b].ec < ftl->bi[best_erased].ec)
						best_erased = b;
					if (prefer_bus >= 0 && (int)(b & 1U) == prefer_bus &&
					    (best_erased_bus == FTL_BLK_NONE ||
					     ftl->bi[b].ec < ftl->bi[best_erased_bus].ec))
						best_erased_bus = b;
				}
			}
		}
		if (WARN_ON(best == FTL_BLK_NONE))
			return -ENOSPC;
		/* Prefer an already pre-erased block (and matching bus) within wear slack */
		if (!worn && best_erased_bus != FTL_BLK_NONE &&
		    ftl->bi[best_erased_bus].ec <= ftl->bi[best].ec + slack) {
			best = best_erased_bus;
		} else if (!worn && best_erased != FTL_BLK_NONE &&
			   prefer_bus < 0 &&
			   ftl->bi[best_erased].ec <= ftl->bi[best].ec + slack) {
			best = best_erased;
		} else if (best_bus != FTL_BLK_NONE &&
			   (worn ? ftl->bi[best_bus].ec + slack >= ftl->bi[best].ec :
				   ftl->bi[best_bus].ec <= ftl->bi[best].ec + slack)) {
			best = best_bus;
		} else if (!worn && best_erased != FTL_BLK_NONE &&
			   ftl->bi[best_erased].ec <= ftl->bi[best].ec + slack) {
			best = best_erased;
		}

		ftl->nfree--;
		/* went bad after the last commit that could say so: see scan_blocks() */
		if (ftl->bi[best].state != FTL_BS_ERASED && blk_isbad(ftl, best)) {
			ftl_blk_set_state(ftl, best, FTL_BS_BAD);
			ftl->bi[best].kind = FTL_BK_NONE;
			ftl->stats.bad_found++;
			continue;
		}
		if (ftl->bi[best].state == FTL_BS_ERASED) {
			ftl->nerased--;
			for (i = 0; i < failures; i++)
				blk_mark_bad(ftl, suspect[i]);
			ftl_blk_set_state(ftl, best, state);
			ftl->bi[best].kind = kind;
			ftl->bi[best].valid = 0;
			ftl->bi[best].total_slots = 0;
			ftl->bi[best].min_lba = U32_MAX;
			ftl->bi[best].max_lba = 0;
			ftl->bi[best].last_inval_epoch = ftl->epoch;
			ftl->bi[best].flags = 0;
			*out = best;
			return 0;
		}
		ret = ftl_nand_erase(ftl, best);
		if (ret) {
			ftl->stats.erase_fail++;
			ftl_blk_set_state(ftl, best, FTL_BS_BAD);	/* RAM only, for now */
			suspect[failures++] = best;
			if (failures == ARRAY_SIZE(suspect)) {
				for (i = 0; i < failures; i++) {
					ftl_blk_set_state(ftl, suspect[i], FTL_BS_FREE);
					ftl->nfree++;
				}
				ftl_set_ro(ftl, ret, "repeated erase");
				return ret;
			}
			continue;
		}
		/* this erase worked, so the earlier failures were the blocks */
		for (i = 0; i < failures; i++)
			blk_mark_bad(ftl, suspect[i]);
		ftl_blk_set_state(ftl, best, state);
		ftl->bi[best].kind = kind;
		ftl->bi[best].valid = 0;
		ftl->bi[best].total_slots = 0;
		ftl->bi[best].min_lba = U32_MAX;
		ftl->bi[best].max_lba = 0;
		ftl->bi[best].last_inval_epoch = ftl->epoch;
		ftl->bi[best].flags = 0;
		*out = best;
		return 0;
	}
}

int ftl_blk_alloc(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		  u32 *out)
{
	return blk_alloc(ftl, state, kind, may_use_reserve, false, -1, out);
}

int ftl_blk_alloc_bus(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		      int prefer_bus, u32 *out)
{
	return blk_alloc(ftl, state, kind, may_use_reserve, false, prefer_bus, out);
}

int ftl_blk_alloc_worn(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		       u32 *out)
{
	return blk_alloc(ftl, state, kind, may_use_reserve, true, -1, out);
}

int ftl_pre_erase_one(struct ftl *ftl)
{
	u32 w, b, best = FTL_BLK_NONE, best_any = FTL_BLK_NONE;
	u32 bus_cnt[2] = { 0, 0 };
	int want_bus = -1, ret;

	if (!ftl->par.pre_erase || ftl->ro || ftl->nerased >= 4 ||
	    ftl->nfree <= ftl->reserve + 2)
		return 0;
	for (w = 0; w < ftl->blk_bmap_words; w++) {
		u32 m = ftl->bmap_erased[w];

		while (m) {
			b = (w << 5) | (u32)__builtin_ctz(m);
			m &= m - 1;
			bus_cnt[b & 1U]++;
		}
	}
	if (ftl->par.dualbus && bus_cnt[0] != bus_cnt[1])
		want_bus = (bus_cnt[0] < bus_cnt[1]) ? 0 : 1;
	for (w = 0; w < ftl->blk_bmap_words; w++) {
		u32 m = ftl->bmap_free[w];

		while (m) {
			b = (w << 5) | (u32)__builtin_ctz(m);
			m &= m - 1;
			if (best_any == FTL_BLK_NONE || ftl->bi[b].ec < ftl->bi[best_any].ec)
				best_any = b;
			if (want_bus >= 0 && (int)(b & 1U) != want_bus)
				continue;
			if (best == FTL_BLK_NONE || ftl->bi[b].ec < ftl->bi[best].ec)
				best = b;
		}
	}
	if (best == FTL_BLK_NONE)
		best = best_any;
	if (best == FTL_BLK_NONE)
		return 0;
	if (blk_isbad(ftl, best))
		return 0;	/* blk_alloc() takes it out when it gets there */
	ftl_cc_invalidate_blk(ftl, best);
	ftl_mvcc_enter(ftl);
	ret = ftl_nand_erase(ftl, best);
	ftl_mvcc_exit(ftl);
	if (ret) {
		ftl->stats.erase_fail++;
		return 0;	/* leave FTL_BS_FREE; foreground alloc handles bad-block rules */
	}
	ftl_blk_set_state(ftl, best, FTL_BS_ERASED);
	ftl->nerased++;
	ftl->stats.pre_erases++;
	return 0;
}

void ftl_blk_release(struct ftl *ftl, u32 blk)
{
	struct ftl_blkinfo *bi = &ftl->bi[blk];

	WARN_ON(bi->valid);
	ftl_cc_invalidate_blk(ftl, blk);
	if (bi->flags & FTL_BF_RETIRE) {
		blk_mark_bad(ftl, blk);
		return;
	}
	ftl_blk_set_state(ftl, blk, FTL_BS_FREE);
	bi->kind = FTL_BK_NONE;
	bi->valid = 0;
	bi->total_slots = 0;
	bi->min_lba = U32_MAX;
	bi->max_lba = 0;
	bi->flags = 0;
	ftl->nfree++;
}

void ftl_valid_inc(struct ftl *ftl, u32 ppa)
{
	ftl->bi[ftl_ppa_blk(ftl, ppa)].valid++;
}

void ftl_valid_dec(struct ftl *ftl, u32 ppa)
{
	struct ftl_blkinfo *bi = &ftl->bi[ftl_ppa_blk(ftl, ppa)];

	if (bi->state == FTL_BS_LOG)
		ftl_ic_invalidate(ftl, ppa);
	bi->last_inval_epoch = ftl->epoch;
	if (!WARN_ON(!bi->valid))
		bi->valid--;
}

int ftl_node_page_alloc(struct ftl *ftl, u32 *page)
{
	int ret;

	if (ftl->nst_blk == FTL_BLK_NONE || ftl->nst_next_page >= ftl->geo.ppb) {
		if (ftl->nst_blk != FTL_BLK_NONE)
			ftl_blk_set_state(ftl, ftl->nst_blk, FTL_BS_CLOSED);
		ret = ftl_blk_alloc(ftl, FTL_BS_OPEN, FTL_BK_NODE, true,
				    &ftl->nst_blk);
		if (ret) {
			ftl->nst_blk = FTL_BLK_NONE;
			return ret;
		}
		ftl->nst_next_page = 0;
	}
	*page = ftl_blk_page(ftl, ftl->nst_blk, ftl->nst_next_page++);
	return 0;
}

/* ---- commit --------------------------------------------------------------- */

static u32 ec_per_page(const struct ftl *ftl)
{
	return (ftl->geo.page_size - FTL_HDR_SIZE) / 4;
}

/* Write a metadata page into the node stream (retrying past bad pages). */
static int meta_page_write(struct ftl *ftl, const u8 *pg, u32 *ppa)
{
	u32 page;
	int ret = -EIO, tries;

	for (tries = 0; tries < 4; tries++) {
		ret = ftl_node_page_alloc(ftl, &page);
		if (ret)
			return ret;
		ret = ftl_nand_prog(ftl, page, pg);
		if (ret >= 0) {
			*ppa = ftl_page_ppa(ftl, page);
			ftl_valid_inc(ftl, *ppa);
			return 0;
		}
		ftl->stats.prog_fail++;
		ftl->bi[ftl->nst_blk].flags |= FTL_BF_RETIRE;
		ftl->nst_next_page = ftl->geo.ppb;
	}
	return ret;
}

static int write_ec_pages(struct ftl *ftl, u64 seq)
{
	u32 per = ec_per_page(ftl);
	u32 n = DIV_ROUND_UP(ftl->geo.nblocks, per);
	u32 newp[FTL_MAX_EC_PAGES];
	u32 i, j;
	int ret;

	for (i = 0; i < n; i++) {
		u32 first = i * per;
		u32 cnt = min_t(u32, per, ftl->geo.nblocks - first);
		u8 *pg = ftl->pg_a;

		memset(pg, 0, ftl->geo.page_size);
		ftl_hdr_init(ftl, pg, FTL_MAGIC_EC, seq, first, cnt, 0);
		for (j = 0; j < cnt; j++)
			put_unaligned_le32((ftl->bi[first + j].ec & ~FTL_EC_BAD) |
					   (ftl->bi[first + j].state == FTL_BS_BAD ?
					    FTL_EC_BAD : 0),
					   pg + FTL_HDR_SIZE + 4 * j);
		ftl_hdr_seal(ftl, pg);
		ret = meta_page_write(ftl, pg, &newp[i]);
		if (ret)
			return ret;
		ftl->stats.prog_ec++;
	}
	for (i = 0; i < ftl->nr_ec_pages; i++)
		if (ftl->ec_ppa[i] != FTL_PPA_NONE)
			ftl_valid_dec(ftl, ftl->ec_ppa[i]);
	for (i = 0; i < n; i++)
		ftl->ec_ppa[i] = newp[i];
	ftl->nr_ec_pages = n;
	return 0;
}

static void build_super(struct ftl *ftl, u8 *pg, u64 seq)
{
	const struct ftl_log *l = &ftl->log;
	u32 i;

	memset(pg, 0, ftl->geo.page_size);
	ftl_hdr_init(ftl, pg, FTL_MAGIC_SUPER, seq, FTL_FORMAT_VERSION, 0, 0);
	put_unaligned_le32(ftl->geo.page_size, pg + FTL_SB_PAGE_SIZE);
	put_unaligned_le32(ftl->geo.ppb, pg + FTL_SB_PPB);
	put_unaligned_le32(ftl->geo.nblocks, pg + FTL_SB_NBLOCKS);
	put_unaligned_le32(ftl->geo.sec_size, pg + FTL_SB_SEC_SIZE);
	put_unaligned_le32(ftl->user_sectors, pg + FTL_SB_USER_SECTORS);
	put_unaligned_le32(ftl->root, pg + FTL_SB_ROOT);
	put_unaligned_le32(ftl->depth, pg + FTL_SB_DEPTH);
	put_unaligned_le32(ftl->node_cap, pg + FTL_SB_NODE_CAP);
	put_unaligned_le64(ftl->epoch, pg + FTL_SB_COMMITTED);
	put_unaligned_le32(ftl_log_tail_ppa(ftl), pg + FTL_SB_LOG_TAIL);
	put_unaligned_le32(l->next_blk, pg + FTL_SB_LOG_NEXT_BLK);
	put_unaligned_le64(l->seq, pg + FTL_SB_LOG_TAIL_SEQ);
	put_unaligned_le32(l->prev_ppa, pg + FTL_SB_LOG_TAIL_PREV);
	put_unaligned_le32(ftl->anchor[0], pg + FTL_SB_ANCHOR0);
	put_unaligned_le32(ftl->anchor[1], pg + FTL_SB_ANCHOR1);
	put_unaligned_le32(ftl->nr_ec_pages, pg + FTL_SB_NR_EC);
	for (i = 0; i < FTL_MAX_EC_PAGES; i++)
		put_unaligned_le32(i < ftl->nr_ec_pages ? ftl->ec_ppa[i] : FTL_PPA_NONE,
				   pg + FTL_SB_EC_PPA + 4 * i);
	ftl_hdr_seal(ftl, pg);
}

/*
 * Erase the other anchor now if the current one is full, so that erase is in
 * the EC table this commit writes (write_super would do it after the table).
 * The current anchor keeps the newest valid superblock until the new one is
 * programmed, so a cut in between finds that one, as before. On failure
 * write_super retries the erase.
 */
static void prepare_anchor(struct ftl *ftl)
{
	u32 other = ftl->sb_cur ^ 1;

	if (ftl->sb_next_page < ftl->geo.ppb)
		return;
	if (ftl_nand_erase(ftl, ftl->anchor[other]))
		return;
	ftl->sb_cur = other;
	ftl->sb_next_page = 0;
}

/* Append the superblock to the current anchor; switch anchors when full. */
static int write_super(struct ftl *ftl, u64 seq)
{
	u32 page;
	int ret = -EIO, tries;

	build_super(ftl, ftl->pg_a, seq);
	for (tries = 0; tries < 3; tries++) {
		if (ftl->sb_next_page >= ftl->geo.ppb) {
			u32 other = ftl->sb_cur ^ 1;

			/* the current anchor still holds the newest valid copy */
			ret = ftl_nand_erase(ftl, ftl->anchor[other]);
			if (ret)
				continue;
			ftl->sb_cur = other;
			ftl->sb_next_page = 0;
		}
		page = ftl_blk_page(ftl, ftl->anchor[ftl->sb_cur],
				    ftl->sb_next_page++);
		ret = ftl_nand_prog(ftl, page, ftl->pg_a);
		if (ret >= 0) {
			ftl->sb_ppa = ftl_page_ppa(ftl, page);
			ftl->stats.prog_super++;
			return 0;
		}
		ftl->stats.prog_fail++;
		ftl->sb_next_page = ftl->geo.ppb;
	}
	return ret;
}

/*
 * Make everything in memdelta durable: batched CoW sweep, EC table, then the
 * superblock. Pending (unwritten) log entries are dropped: the tree now holds
 * them. On any failure the volume goes read-only with RAM still consistent
 * (root only changes once the whole sweep succeeded, memdelta is kept).
 */
int ftl_commit(struct ftl *ftl)
{
	u64 seq = ftl->sb_seq + 1;
	bool sorted = false;
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return -EROFS;

	/* Sort memdelta before evacuating log-resident inline data so evacuated
	 * sectors land in LBA order and coalesce into contiguous B-tree extents. */
	if (ftl->md.n > 1)
		ftl_md_sort(&ftl->md);
	ret = ftl_evacuate_log_data(ftl);
	if (ret)
		goto fail;
	ftl->log.nent = 0;
	ftl->log.ninline = 0;
	ftl->log.comp_inline = false;
	memset(ftl->log.buf, 0, ftl->geo.page_size);
	if (ftl->log.next_blk == FTL_BLK_NONE) {
		ret = ftl_blk_alloc(ftl, FTL_BS_LOG, FTL_BK_NONE, true,
				    &ftl->log.next_blk);
		if (ret)
			goto fail;
	}

	ftl_md_sort_only(&ftl->md);
	sorted = true;
	ftl_mvcc_enter(ftl);
	ret = ftl_btree_flush(ftl, ftl->md.ent, ftl->md.n, seq);
	if (ret)
		goto fail;
	prepare_anchor(ftl);
	ret = write_ec_pages(ftl, seq);
	if (ret)
		goto fail;
	ret = write_super(ftl, seq);
	if (ret)
		goto fail;
	ftl_mvcc_exit(ftl);

	ftl->sb_seq = seq;
	ftl->committed_epoch = ftl->epoch;
	ftl_md_reset(&ftl->md);
	ftl_ic_reset(ftl);
	ftl_log_after_commit(ftl);
	ftl->log.need_ckpt_ref = true;
	ftl->stats.commits++;
	return 0;
fail:
	ftl_mvcc_exit(ftl);
	if (sorted)
		ftl_md_rebuild_hash(&ftl->md);
	ftl_set_ro(ftl, ret, "commit");
	return ret;
}

/* ---- sizing ----------------------------------------------------------------- */

/*
 * Exported size: what is left after the anchors, a reserve big enough for the
 * worst-case commit plus GC working blocks, room for the tree (with garbage
 * headroom), the log budget and the open blocks, minus op_percent.
 */
static int size_volume(struct ftl *ftl, u32 good, u32 *user)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 units = (g->ppb - 1) * g->spp;
	u32 half = max_t(u32, 2, ftl->node_cap / 2);
	u32 want = ftl->par.user_sectors;
	u32 guess = want ? want : good * units;
	u32 i, leaves, commit_pages, nodes, overhead, data_blocks = 0;

	for (i = 0; i < 4; i++) {
		leaves = DIV_ROUND_UP(guess, half) + 1;
		commit_pages = 2 * min_t(u32, ftl->md.max, leaves) +
			       2 * FTL_MAX_TREE_DEPTH + FTL_MAX_EC_PAGES + 8;
		ftl->reserve = DIV_ROUND_UP(commit_pages, g->ppb) + 4;
		nodes = DIV_ROUND_UP(leaves + leaves / 4 + 4, g->ppb) * 2 + 1;
		/* + open blocks (log cur/next; user, GC, WL and node streams) +
		 * spares for blocks that go bad in service */
		overhead = ftl->reserve + nodes + ftl->par.log_max_blocks + 2 + 4 +
			   good / 50 + 2;
		data_blocks = good > overhead ? good - overhead : 0;
		if (want)
			break;
		guess = data_blocks * units / 100 * (100 - ftl->par.op_percent);
	}
	if (want && (u64)data_blocks * units < want)
		return -ENOSPC;
	if (!guess || data_blocks < 4)
		return -ENOSPC;
	*user = guess;
	return 0;
}

/* ---- create / destroy --------------------------------------------------------- */

int ftl_geo_init(struct ftl_geo *geo, u32 page_size, u32 ppb, u32 nblocks,
		 u32 sec_size)
{
	if (!is_power_of_2(page_size) || !is_power_of_2(sec_size) ||
	    sec_size < 512 || sec_size > page_size || page_size < 512 ||
	    page_size / sec_size > FTL_MAX_SPP || ppb < 4 ||
	    nblocks < FTL_ANCHOR_SCAN + 8)
		return -EINVAL;
	geo->page_size = page_size;
	geo->ppb = ppb;
	geo->nblocks = nblocks;
	geo->sec_size = sec_size;
	geo->spp = page_size / sec_size;
	geo->sec_shift = ilog2(geo->spp);
	/* ppa must fit in 32 bits with FTL_PPA_NONE left over */
	if ((u64)nblocks * ppb * geo->spp >= FTL_PPA_NONE)
		return -EINVAL;
	/* one summary page must hold the lba of every data slot */
	if ((u64)(ppb - 1) * geo->spp * 4 > page_size - FTL_HDR_SIZE)
		return -EINVAL;
	return 0;
}

struct ftl *ftl_create(const struct ftl_geo *geo, const struct ftl_nand_ops *ops,
		       void *ctx, const struct ftl_params *par)
{
	struct ftl *ftl;
	u32 min_md, i;

	ftl = ftl_vzalloc(sizeof(*ftl));
	if (!ftl)
		return NULL;
	ftl->geo = *geo;
	ftl->ops = ops;
	ftl->ctx = ctx;
	if (par)
		ftl->par = *par;
	if (!ftl->par.memdelta_max)
		ftl->par.memdelta_max = 16384;
	if (!ftl->par.ncache)
		ftl->par.ncache = ftl->par.no_l2p ? 32 : 16;
	if (!ftl->par.log_max_blocks)
		ftl->par.log_max_blocks = 8;
	ftl->par.log_max_blocks = min_t(u32, ftl->par.log_max_blocks,
					FTL_MAX_LOG_BLOCKS - 2);
	if (ftl->par.op_percent > 50)
		ftl->par.op_percent = 50;
	if (!ftl->par.wl_spread)
		ftl->par.wl_spread = FTL_WL_SPREAD_DEFAULT;
	if (ftl->par.write_batch > FTL_WRITE_BATCH_MAX)
		ftl->par.write_batch = FTL_WRITE_BATCH_MAX;
	mutex_init(&ftl->lock);
	init_rwsem(&ftl->mvcc_sem);

	/* Compute compressed sub-page capacity (requires >= 4 KiB page and
	 * summary page big enough to hold (ppb - 1) * cmax_slots LBAs). */
	if (ftl->par.compress && geo->page_size >= 4096 && geo->sec_size >= 1024) {
		u32 max_by_sum = (geo->page_size - FTL_HDR_SIZE) / (4U * (geo->ppb - 1));

		ftl->cmax_slots = min_t(u32, FTL_COMP_MAX_SLOTS, max_by_sum);
		if (ftl->cmax_slots <= geo->spp)
			ftl->cmax_slots = 0;
	}

	ftl->node_cap = (geo->page_size - FTL_HDR_SIZE) / FTL_NODE_ENT_SIZE;
	if (ftl->par.node_cap && ftl->par.node_cap < ftl->node_cap)
		ftl->node_cap = max_t(u32, 4, ftl->par.node_cap);
	/* GC must be able to relocate a full block without a commit */
	min_md = 2 * geo->ppb * max(geo->spp, ftl->cmax_slots) + 64;
	ftl->par.memdelta_max = max(ftl->par.memdelta_max, min_md);
	ftl->md_hiwat = ftl->par.memdelta_max -
			geo->ppb * max(geo->spp, ftl->cmax_slots) -
			2 * max(geo->spp, ftl->cmax_slots);
	ftl->nc_n = ftl->par.ncache;
	if (DIV_ROUND_UP(geo->nblocks, ec_per_page(ftl)) > FTL_MAX_EC_PAGES)
		goto err;

	if (ftl_md_init(&ftl->md, ftl->par.memdelta_max))
		goto err;
	if (ftl_log_init(ftl))
		goto err;
	if (ftl_btree_init(ftl))
		goto err;
	ftl->bi = ftl_vzalloc(sizeof(*ftl->bi) * geo->nblocks);
	ftl->blk_bmap_words = DIV_ROUND_UP(geo->nblocks, 32);
	ftl->bmap_free = ftl_vzalloc(sizeof(u32) * ftl->blk_bmap_words);
	ftl->bmap_erased = ftl_vzalloc(sizeof(u32) * ftl->blk_bmap_words);
	ftl->bmap_closed = ftl_vzalloc(sizeof(u32) * ftl->blk_bmap_words);
	ftl->gc_pg_words = DIV_ROUND_UP(geo->ppb, 32);
	ftl->gc_live_pgs = ftl_vzalloc(sizeof(u32) * ftl->gc_pg_words);
	ftl->pg_a = ftl_dma_alloc(geo->page_size);
	ftl->pg_b = ftl_dma_alloc(geo->page_size);
	ftl->gc_pg = ftl_dma_alloc(geo->page_size);
	ftl->evac_cbuf = ftl_dma_alloc((size_t)FTL_EVAC_BATCH * geo->page_size);
	ftl->evac_comp_tmp = ftl_vzalloc(geo->sec_size + 64);
	ftl->gc_p2l = ftl_vzalloc(sizeof(u32) * geo->ppb *
				  max(geo->spp, FTL_COMP_MAX_SLOTS));
	if (!ftl->bi || !ftl->bmap_free || !ftl->bmap_erased || !ftl->bmap_closed ||
	    !ftl->gc_live_pgs || !ftl->pg_a || !ftl->pg_b || !ftl->gc_pg ||
	    !ftl->evac_cbuf || !ftl->evac_comp_tmp || !ftl->gc_p2l)
		goto err;
	if (ops && ops->read_pages) {
		u32 bp;

		for (bp = FTL_BATCH_PAGES; bp >= 2; bp >>= 1) {
			ftl->rbuf = ftl_dma_alloc((size_t)bp * geo->page_size);
			if (ftl->rbuf) {
				ftl->rbuf_pages = bp;
				break;
			}
		}
	}
	ftl->comp_tmp = ftl_vzalloc(geo->sec_size + 256);
	if (!ftl->comp_tmp)
		goto err;
	if (ftl->cmax_slots || ftl->par.comp_inline) {
		ftl->lz4_work = ftl_vzalloc(FTL_LZ4_WORKMEM_SIZE);
		if (!ftl->lz4_work)
			goto err;
	}
	if (ftl->par.inline_defer) {
		u32 arena_sz = min_t(u32, FTL_IC_ARENA_SIZE,
				     (u32)FTL_IC_SLOTS * geo->sec_size);

		ftl->ic_ppa = ftl_vzalloc(sizeof(u32) * FTL_IC_SLOTS);
		ftl->ic_off = ftl_vzalloc(sizeof(u32) * FTL_IC_SLOTS);
		ftl->ic_len = ftl_vzalloc(sizeof(u16) * FTL_IC_SLOTS);
		ftl->ic_hash = ftl_vzalloc(sizeof(u32) * FTL_IC_HSIZE);
		ftl->ic_free = ftl_vzalloc(sizeof(u16) * FTL_IC_SLOTS);
		ftl->ic_data = ftl_vzalloc(arena_sz);
		ftl->ic_arena_size = arena_sz;
		if (!ftl->ic_ppa || !ftl->ic_off || !ftl->ic_len ||
		    !ftl->ic_hash || !ftl->ic_free || !ftl->ic_data)
			goto err;
		ftl_ic_reset(ftl);
	}
	if (ftl->par.cdata_cache) {
		u32 cc_n = ftl->par.cdata_cache_pages ?
			   ftl->par.cdata_cache_pages : FTL_CC_SLOTS;
		u32 hsz = 16;

		if (cc_n < FTL_CC_SLOTS)
			cc_n = FTL_CC_SLOTS;
		if (cc_n > 1024U)
			cc_n = 1024U;
		while (hsz < cc_n * 2U)
			hsz <<= 1;
		ftl->cc = ftl_vzalloc(sizeof(*ftl->cc) * cc_n);
		ftl->cc_hash = ftl_vzalloc(sizeof(u32) * hsz);
		if (!ftl->cc || !ftl->cc_hash)
			goto err;
		ftl->cc_n = cc_n;
		ftl->cc_hmask = hsz - 1U;
#ifdef __KERNEL__
		if (geo->page_size >= PAGE_SIZE && is_power_of_2(geo->page_size))
			ftl->cc_fixed = min_t(u32, FTL_CC_SLOTS, cc_n);
		else
			ftl->cc_fixed = cc_n;
#else
		ftl->cc_fixed = cc_n;
#endif
		for (i = 0; i < ftl->cc_n; i++)
			ftl->cc[i].page = FTL_PPA_NONE;
		for (i = 0; i < ftl->cc_fixed; i++) {
			ftl->cc[i].data = ftl_vzalloc(geo->page_size);
			if (!ftl->cc[i].data)
				goto err;
		}
		ftl->cc_used = ftl->cc_fixed;
	}
	for (i = 0; i < FTL_NR_STREAMS; i++) {
		u32 cap = 1;

		if (ftl->par.write_batch > 1 &&
		    (i == FTL_ST_USER || i == FTL_ST_COLD || i == FTL_ST_COLD_B))
			cap = ftl->par.write_batch;
		ftl->st[i].cap_pages = cap;
		ftl->st[i].buf = ftl_dma_alloc((size_t)cap * geo->page_size);
		ftl->st[i].p2l = ftl_vzalloc(sizeof(u32) * (geo->ppb - 1) * geo->spp);
		if (!ftl->st[i].buf || !ftl->st[i].p2l)
			goto err;
		ftl->st[i].blk = FTL_BLK_NONE;
		ftl->st[i].min_lba = U32_MAX;
		ftl->st[i].max_lba = 0;
	}
	for (i = 0; i < FTL_NR_CSTREAMS; i++) {
		u32 cap = 1, l;
		u8 lanes = 1;

		ftl->cst[i].blk[0] = FTL_BLK_NONE;
		ftl->cst[i].blk[1] = FTL_BLK_NONE;
		ftl->cst[i].next_page[0] = 0;
		ftl->cst[i].next_page[1] = 0;
		ftl->cst[i].cap_pages = 1;
		ftl->cst[i].cur_pg = 0;
		ftl->cst[i].nslots = 0;
		ftl->cst[i].min_lba = U32_MAX;
		ftl->cst[i].max_lba = 0;
		ftl->cst[i].active_lanes = 1;
		ftl->cst[i].lane_toggle = 0;
		ftl->cst[i].pg[0].nslots = 0;
		ftl->cst[i].pg[0].data_off = FTL_CDATA_HDR_SIZE;
		ftl->cst[i].pg[0].min_lba = U32_MAX;
		ftl->cst[i].pg[0].max_lba = 0;
		if (!ftl->cmax_slots)
			continue;
		if (ftl->par.write_batch > 1)
			cap = min_t(u32, ftl->par.write_batch, FTL_WRITE_BATCH_MAX);
		if (i == FTL_CST_USER && ftl->par.dualbus &&
		    ops && ops->prog_pages_vec)
			lanes = 2;
		ftl->cst[i].cap_pages = cap;
		ftl->cst[i].active_lanes = lanes;
		ftl->cst[i].buf = ftl_dma_alloc((size_t)cap * geo->page_size);
		if (!ftl->cst[i].buf)
			goto err;
		for (l = 0; l < lanes; l++) {
			ftl->cst[i].p2l[l] = ftl_vzalloc(sizeof(u32) * (geo->ppb - 1) *
							 ftl->cmax_slots);
			if (!ftl->cst[i].p2l[l])
				goto err;
		}
	}
	ftl->nst_blk = FTL_BLK_NONE;
	ftl->root = FTL_PPA_NONE;
	ftl->pg_b_page = FTL_PPA_NONE;
	return ftl;
err:
	ftl_destroy(ftl);
	return NULL;
}

int ftl_l2p_alloc(struct ftl *ftl, u32 sectors)
{
	u32 i;

	if (!ftl->par.no_l2p && sectors && sectors <= FTL_L2P_MAX_SECTORS) {
		u32 bwords = DIV_ROUND_UP(sectors, 32);

		if (ftl->l2p_n != sectors) {
			ftl_vfree(ftl->l2p);
			ftl_vfree(ftl->l2p_bmap);
			ftl->l2p = ftl_vzalloc(sizeof(u32) * sectors);
			ftl->l2p_bmap = ftl_vzalloc(sizeof(u32) * bwords);
			if (!ftl->l2p || !ftl->l2p_bmap) {
				ftl_vfree(ftl->l2p);
				ftl_vfree(ftl->l2p_bmap);
				ftl->l2p = NULL;
				ftl->l2p_bmap = NULL;
				ftl->l2p_n = 0;
				return -ENOMEM;
			}
			ftl->l2p_n = sectors;
		} else if (ftl->l2p_bmap) {
			memset(ftl->l2p_bmap, 0, sizeof(u32) * bwords);
		}
		for (i = 0; i < sectors; i++)
			ftl->l2p[i] = FTL_PPA_NONE;
	} else {
		ftl_vfree(ftl->l2p);
		ftl_vfree(ftl->l2p_bmap);
		ftl->l2p = NULL;
		ftl->l2p_bmap = NULL;
		ftl->l2p_n = 0;
	}
	if (ftl->par.hotcold && sectors && sectors <= FTL_L2P_MAX_SECTORS) {
		size_t hbytes = DIV_ROUND_UP(sectors, 4);

		ftl_vfree(ftl->heat);
		ftl->heat = ftl_vzalloc(hbytes);
		if (!ftl->heat)
			return -ENOMEM;
		ftl->heat_writes = 0;
	} else {
		ftl_vfree(ftl->heat);
		ftl->heat = NULL;
	}
	return 0;
}

void ftl_destroy(struct ftl *ftl)
{
	u32 i;

	if (!ftl)
		return;
	for (i = 0; i < FTL_NR_CSTREAMS; i++) {
		ftl_dma_free(ftl->cst[i].buf);
		ftl_vfree(ftl->cst[i].p2l[0]);
		ftl_vfree(ftl->cst[i].p2l[1]);
	}
	for (i = 0; i < FTL_NR_STREAMS; i++) {
		ftl_dma_free(ftl->st[i].buf);
		ftl_vfree(ftl->st[i].p2l);
	}
	if (ftl->cc) {
#ifdef __KERNEL__
		unsigned int cc_order = (ftl->geo.page_size >= PAGE_SIZE) ?
					get_order(ftl->geo.page_size) : 0;
#endif
		for (i = 0; i < ftl->cc_n; i++) {
			if (!ftl->cc[i].data)
				continue;
#ifdef __KERNEL__
			if (ftl->cc[i].dyn) {
				mod_node_page_state(
					page_pgdat(virt_to_page(ftl->cc[i].data)),
					NR_KERNEL_MISC_RECLAIMABLE,
					-(1L << cc_order));
				free_pages((unsigned long)ftl->cc[i].data, cc_order);
			} else {
				ftl_vfree(ftl->cc[i].data);
			}
#else
			ftl_vfree(ftl->cc[i].data);
#endif
		}
		ftl_vfree(ftl->cc_hash);
		ftl_vfree(ftl->cc);
	}
	ftl_vfree(ftl->heat);
	ftl_vfree(ftl->l2p_bmap);
	ftl_vfree(ftl->l2p);
	ftl_vfree(ftl->comp_tmp);
	ftl_vfree(ftl->lz4_work);
	ftl_dma_free(ftl->rbuf);
	ftl_vfree(ftl->ic_ppa);
	ftl_vfree(ftl->ic_off);
	ftl_vfree(ftl->ic_len);
	ftl_vfree(ftl->ic_hash);
	ftl_vfree(ftl->ic_free);
	ftl_vfree(ftl->ic_data);
	ftl_vfree(ftl->gc_live_pgs);
	ftl_vfree(ftl->gc_p2l);
	ftl_vfree(ftl->bmap_closed);
	ftl_vfree(ftl->bmap_erased);
	ftl_vfree(ftl->bmap_free);
	ftl_dma_free(ftl->pg_a);
	ftl_dma_free(ftl->pg_b);
	ftl_dma_free(ftl->gc_pg);
	ftl_dma_free(ftl->evac_cbuf);
	ftl_vfree(ftl->evac_comp_tmp);
	ftl_vfree(ftl->bi);
	ftl_btree_free(ftl);
	ftl_log_free(ftl);
	ftl_md_free(&ftl->md);
	mutex_destroy(&ftl->lock);
	ftl_vfree(ftl);
}

static void reset_ram_state(struct ftl *ftl)
{
	u32 i;

	memset(ftl->bi, 0, sizeof(*ftl->bi) * ftl->geo.nblocks);
	memset(ftl->bmap_free, 0, sizeof(u32) * ftl->blk_bmap_words);
	memset(ftl->bmap_erased, 0, sizeof(u32) * ftl->blk_bmap_words);
	memset(ftl->bmap_closed, 0, sizeof(u32) * ftl->blk_bmap_words);
	memset(ftl->gc_live_pgs, 0, sizeof(u32) * ftl->gc_pg_words);
	for (i = 0; i < ftl->geo.nblocks; i++)
		ftl->bi[i].min_lba = U32_MAX;
	ftl->nerased = 0;
	ftl_md_reset(&ftl->md);
	ftl_ic_reset(ftl);
	ftl_cc_reset(ftl);
	for (i = 0; i < ftl->nc_n; i++)
		ftl->nc[i].ppa = FTL_PPA_NONE;
	for (i = 0; i < FTL_NR_STREAMS; i++) {
		ftl->st[i].blk = FTL_BLK_NONE;
		ftl->st[i].nslots = 0;
		ftl->st[i].min_lba = U32_MAX;
		ftl->st[i].max_lba = 0;
	}
	for (i = 0; i < FTL_NR_CSTREAMS; i++) {
		ftl->cst[i].blk[0] = FTL_BLK_NONE;
		ftl->cst[i].blk[1] = FTL_BLK_NONE;
		ftl->cst[i].next_page[0] = 0;
		ftl->cst[i].next_page[1] = 0;
		ftl->cst[i].cur_pg = 0;
		ftl->cst[i].nslots = 0;
		ftl->cst[i].min_lba = U32_MAX;
		ftl->cst[i].max_lba = 0;
		ftl->cst[i].lane_toggle = 0;
		ftl->cst[i].pg[0].nslots = 0;
		ftl->cst[i].pg[0].data_off = FTL_CDATA_HDR_SIZE;
		ftl->cst[i].pg[0].min_lba = U32_MAX;
		ftl->cst[i].pg[0].max_lba = 0;
	}
	ftl->cold_bus = 0;
	ftl->cold_stripe_pgs = 0;
	memset(&ftl->gc_cur, 0, sizeof(ftl->gc_cur));
	ftl->nst_blk = FTL_BLK_NONE;
	ftl->nst_next_page = 0;
	ftl->log.nent = 0;
	ftl->log.nblocks = 0;
	ftl->log.cur_blk = FTL_BLK_NONE;
	ftl->log.next_blk = FTL_BLK_NONE;
	ftl->log.next_page = 0;
	ftl->log.need_commit = false;
	ftl->log.need_ckpt_ref = false;
	ftl->log.comp_inline = false;
	memset(ftl->log.buf, 0, ftl->geo.page_size);
	for (i = 0; i < FTL_MAX_EC_PAGES; i++)
		ftl->ec_ppa[i] = FTL_PPA_NONE;
	ftl->nr_ec_pages = 0;
	ftl->root = FTL_PPA_NONE;
	ftl->pg_b_page = FTL_PPA_NONE;
	ftl->depth = 0;
	ftl->ro = false;
	ftl->ro_err = 0;
	ftl->mounted = false;
	memset(&ftl->stats, 0, sizeof(ftl->stats));
}

/*
 * Bad blocks; every good block in 0..7 is reserved for the anchors.  A mount
 * asks the driver about those only (@all is false).  An answer can cost a
 * flash read (on the iPad 1 ms, 3 s for a volume of 3000 blocks), and the
 * erase-count table has known the bad blocks since the format.  Any other
 * block is asked about when it is taken into use: blk_alloc().
 */
static int scan_blocks(struct ftl *ftl, bool all)
{
	u32 b, na = 0;

	for (b = 0; b < ftl->geo.nblocks; b++) {
		if ((all || b < FTL_ANCHOR_SCAN) && blk_isbad(ftl, b)) {
			ftl_blk_set_state(ftl, b, FTL_BS_BAD);
			continue;
		}
		if (b < FTL_ANCHOR_SCAN) {
			ftl_blk_set_state(ftl, b, FTL_BS_ANCHOR);
			if (na < 2)
				ftl->anchor[na++] = b;
			continue;
		}
		ftl_blk_set_state(ftl, b, FTL_BS_FREE);
	}
	return na == 2 ? 0 : -ENODEV;
}

/* Blocks that can hold data: all but the anchors and the bad ones. */
static u32 count_good(const struct ftl *ftl)
{
	u32 b, n = 0;

	for (b = FTL_ANCHOR_SCAN; b < ftl->geo.nblocks; b++)
		n += ftl->bi[b].state != FTL_BS_BAD;
	return n;
}

/*
 * Before an ftl exists: find a valid superblock and report the sector size
 * it was formatted with. Sector size is immutable across a volume's lifetime
 * and superblocks are appended from page 0, so checking page 0 of each anchor
 * block is sufficient (at most FTL_ANCHOR_SCAN reads instead of scanning
 * every appended superblock). Returns -ENODATA when there is none.
 */
int ftl_peek_sec_size(const struct ftl_nand_ops *ops, void *ctx, u32 page_size,
		      u32 ppb, u32 *sec_size)
{
	u8 *pg = ftl_dma_alloc(page_size);
	u64 best_seq = 0;
	u32 b;
	int ret = -ENODATA;

	if (!pg)
		return -ENOMEM;
	for (b = 0; b < FTL_ANCHOR_SCAN; b++) {
		if (ops->isbad && ops->isbad(ctx, b) > 0)
			continue;
		if (ops->read(ctx, b * ppb, 0, pg, page_size) < 0 ||
		    get_unaligned_le32(pg + FTL_H_MAGIC) != FTL_MAGIC_SUPER ||
		    get_unaligned_le32(pg + FTL_H_CRC) != crc_page(pg, page_size))
			continue;
		if (ret || get_unaligned_le64(pg + FTL_H_SEQ) > best_seq) {
			best_seq = get_unaligned_le64(pg + FTL_H_SEQ);
			*sec_size = get_unaligned_le32(pg + FTL_SB_SEC_SIZE);
			ret = 0;
		}
	}
	ftl_dma_free(pg);
	return ret;
}

/* ---- format ------------------------------------------------------------------- */

/*
 * Never format over UBI: a block whose page 0 holds a UBI erase-counter
 * header means this is somebody's UBI device (on the iPad: the root), not a
 * raw region. The region has to be erased explicitly first.
 */
static int check_not_ubi(struct ftl *ftl)
{
	u32 b;

	for (b = 0; b < ftl->geo.nblocks; b++) {
		if (ftl->bi[b].state == FTL_BS_BAD)
			continue;
		if (ftl_nand_read(ftl, b * ftl->geo.ppb, 0, ftl->pg_a,
				  ftl->geo.page_size) < 0)
			continue;	/* torn or unreadable: not a UBI header */
		if (get_unaligned_le32(ftl->pg_a) == FTL_UBI_EC_MAGIC) {
			pr_err("block %u holds a UBI header: refusing to format over UBI (erase the region first)\n",
			       b);
			return -EEXIST;
		}
	}
	return 0;
}

/*
 * After the format commit: erase every free block and put a marker page in
 * its page 0. The allocator erases before every use anyway; what this buys is
 * that no block of the volume reads blank. On the iPad that makes a kernel
 * without the raw split (whose UBI guard samples page 0 across the whole
 * area) refuse to write, instead of UBI taking blank blocks of this volume.
 * A cut in here leaves a valid volume with some blocks unmarked.
 */
static int mark_free_blocks(struct ftl *ftl)
{
	u32 b;
	int ret;

	for (b = 0; b < ftl->geo.nblocks; b++) {
		u8 *pg = ftl->pg_a;

		if (ftl->bi[b].state != FTL_BS_FREE)
			continue;
		ret = ftl_nand_erase(ftl, b);
		if (!ret) {
			memset(pg, 0xff, ftl->geo.page_size);
			ftl_hdr_init(ftl, pg, FTL_MAGIC_FREE, ftl->sb_seq, b, 0, 0);
			ftl_hdr_seal(ftl, pg);
			ret = ftl_nand_prog(ftl, b * ftl->geo.ppb, pg);
		}
		if (ret) {
			pr_err("marking free block %u failed (%d)\n", b, ret);
			return ret;
		}
		ftl->stats.prog_mark++;
	}
	return 0;
}

int ftl_format(struct ftl *ftl)
{
	u32 good, b;
	int ret;

	lockdep_assert_held(&ftl->lock);
	reset_ram_state(ftl);
	ret = scan_blocks(ftl, true);
	if (ret)
		return ret;
	good = count_good(ftl);
	ret = check_not_ubi(ftl);
	if (ret)
		return ret;
	ret = size_volume(ftl, good, &ftl->user_sectors);
	if (ret)
		return ret;
	ret = ftl_l2p_alloc(ftl, ftl->user_sectors);
	if (ret)
		return ret;
	ftl->vol_id = ftl_random_u32() | 1;
	ftl->nfree = good;
	/* no stale superblock may survive in the anchor area */
	for (b = 0; b < FTL_ANCHOR_SCAN; b++) {
		if (ftl->bi[b].state != FTL_BS_ANCHOR)
			continue;
		ret = ftl_nand_erase(ftl, b);
		if (ret && (b == ftl->anchor[0] || b == ftl->anchor[1]))
			return ret;
	}
	ftl->epoch = 0;
	ftl->committed_epoch = 0;
	ftl->sb_seq = 0;
	ftl->sb_cur = 0;
	ftl->sb_next_page = 0;
	ftl->log.seq = 1;
	ftl->log.prev_ppa = FTL_PPA_NONE;
	ret = ftl_log_open_fresh(ftl);
	if (ret)
		return ret;
	ret = ftl_commit(ftl);
	if (ret)
		return ret;
	if (ftl->par.mark_free) {
		ret = mark_free_blocks(ftl);
		if (ret)
			return ret;
	}
	ftl->mounted = true;
	pr_info("formatted: %u sectors of %u bytes, vol %08x, reserve %u blocks\n",
		ftl->user_sectors, ftl->geo.sec_size, ftl->vol_id, ftl->reserve);
	return 0;
}

/* ---- mount -------------------------------------------------------------------- */

struct sb_found {
	u64 seq;
	u32 page;
	u32 anchor_idx;
};

static int find_super(struct ftl *ftl, struct sb_found *best)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 b;
	int ret;

	best->seq = 0;
	best->page = FTL_PPA_NONE;
	best->anchor_idx = 0;
	for (b = 0; b < FTL_ANCHOR_SCAN; b++) {
		u32 lo, hi, page;
		u64 seq;

		if (ftl->bi[b].state != FTL_BS_ANCHOR)
			continue;
		/* Superblocks are appended from page 0 without gaps: check page 0
		 * first (1 read for empty spares), then binary-search for the tip. */
		page = ftl_blk_page(ftl, b, 0);
		ret = ftl_nand_read(ftl, page, 0, ftl->pg_b, g->page_size);
		if (ret < 0 || !hdr_valid(ftl, ftl->pg_b, FTL_MAGIC_SUPER, false))
			continue;
		lo = 0;
		hi = g->ppb;
		seq = get_unaligned_le64(ftl->pg_b + FTL_H_SEQ);
		while (lo + 1 < hi) {
			u32 mid = lo + (hi - lo) / 2;
			u32 mpage = ftl_blk_page(ftl, b, mid);

			ret = ftl_nand_read(ftl, mpage, 0, ftl->pg_b, g->page_size);
			if (ret >= 0 && hdr_valid(ftl, ftl->pg_b, FTL_MAGIC_SUPER, false)) {
				lo = mid;
				page = mpage;
				seq = get_unaligned_le64(ftl->pg_b + FTL_H_SEQ);
			} else {
				hi = mid;
			}
		}
		if (best->page == FTL_PPA_NONE || seq > best->seq) {
			best->seq = seq;
			best->page = page;
			best->anchor_idx = b;
		}
	}
	if (best->page == FTL_PPA_NONE)
		return -ENODATA;
	ret = ftl_nand_read(ftl, best->page, 0, ftl->pg_a, g->page_size);
	return ret < 0 ? ret : 0;
}

static int load_ec_pages(struct ftl *ftl)
{
	u32 i, j;

	for (i = 0; i < ftl->nr_ec_pages; i++) {
		const u8 *pg = ftl->pg_b;
		u32 first, cnt;

		if (ftl->ec_ppa[i] == FTL_PPA_NONE ||
		    ftl_ppa_blk(ftl, ftl->ec_ppa[i]) >= ftl->geo.nblocks)
			return -EUCLEAN;
		ftl_valid_inc(ftl, ftl->ec_ppa[i]);
		ftl->bi[ftl_ppa_blk(ftl, ftl->ec_ppa[i])].kind = FTL_BK_NODE;
		if (ftl_nand_read(ftl, ftl_ppa_page(ftl, ftl->ec_ppa[i]), 0,
				  ftl->pg_b, ftl->geo.page_size) < 0 ||
		    !ftl_hdr_check(ftl, pg, FTL_MAGIC_EC)) {
			pr_warn("erase-count page %u unreadable, wear data lost\n", i);
			/* it also said which blocks are bad: ask the driver */
			first = i * ec_per_page(ftl);
			for (j = 0; j < ec_per_page(ftl) && first + j < ftl->geo.nblocks; j++)
				if (ftl->bi[first + j].state == FTL_BS_FREE &&
				    blk_isbad(ftl, first + j))
					ftl_blk_set_state(ftl, first + j, FTL_BS_BAD);
			continue;
		}
		first = get_unaligned_le32(pg + FTL_H_W0);
		cnt = get_unaligned_le32(pg + FTL_H_W1);
		for (j = 0; j < cnt && first + j < ftl->geo.nblocks; j++) {
			struct ftl_blkinfo *bi = &ftl->bi[first + j];
			u32 v = get_unaligned_le32(pg + FTL_HDR_SIZE + 4 * j);

			bi->ec = max(bi->ec, v & ~FTL_EC_BAD);
			/* marked bad by this FTL earlier (only ever a free block) */
			if ((v & FTL_EC_BAD) && bi->state == FTL_BS_FREE) {
				ftl_blk_set_state(ftl, first + j, FTL_BS_BAD);
				ftl->stats.bad_kept++;
			}
		}
	}
	return 0;
}

static int mount_walk_fn(struct ftl *ftl, void *arg, u32 level, u32 node,
			 u32 key, u32 val)
{
	struct ftl_delta *e;
	u32 blk;

	if (key == FTL_LBA_NONE && val == FTL_PPA_NONE) {
		blk = ftl_ppa_blk(ftl, node);
		ftl->bi[blk].valid++;
		ftl->bi[blk].kind = FTL_BK_NODE;
		return 0;
	}
	e = ftl_md_find(&ftl->md, key);
	if (e && e->type != FTL_D_TOUCH)
		return 0;	/* superseded since the commit: not live */
	blk = ftl_ppa_blk(ftl, val);
	if (key >= ftl->user_sectors || blk >= ftl->geo.nblocks ||
	    ftl->bi[blk].state == FTL_BS_ANCHOR || ftl->bi[blk].state == FTL_BS_BAD ||
	    ftl->bi[blk].kind == FTL_BK_NODE)
		return -EUCLEAN;
	ftl->bi[blk].valid++;
	ftl->bi[blk].kind = ftl_ppa_is_comp(val) ? FTL_BK_CDATA : FTL_BK_DATA;
	if (key < ftl->bi[blk].min_lba)
		ftl->bi[blk].min_lba = key;
	if (key > ftl->bi[blk].max_lba)
		ftl->bi[blk].max_lba = key;
	ftl_l2p_set(ftl, key, val);
	return 0;
}

int ftl_mount(struct ftl *ftl)
{
	const struct ftl_geo *g = &ftl->geo;
	struct sb_found sb;
	const u8 *p = ftl->pg_a;
	u32 good, b, i, tail, tail_prev, next_blk;
	u64 tail_seq;
	int ret;

	lockdep_assert_held(&ftl->lock);
	reset_ram_state(ftl);
	ret = scan_blocks(ftl, false);
	if (ret)
		return ret;
	ret = find_super(ftl, &sb);
	if (ret)
		return ret;

	if (get_unaligned_le32(p + FTL_H_W0) == 1) {
		pr_err("format v1 volume (one leaf entry per sector): this build reads v%u (extents) only, reformat\n",
		       FTL_FORMAT_VERSION);
		return -EINVAL;
	}
	if (get_unaligned_le32(p + FTL_H_W0) < FTL_FORMAT_MIN ||
	    get_unaligned_le32(p + FTL_H_W0) > FTL_FORMAT_VERSION ||
	    get_unaligned_le32(p + FTL_SB_PAGE_SIZE) != g->page_size ||
	    get_unaligned_le32(p + FTL_SB_PPB) != g->ppb ||
	    get_unaligned_le32(p + FTL_SB_NBLOCKS) != g->nblocks ||
	    get_unaligned_le32(p + FTL_SB_SEC_SIZE) != g->sec_size) {
		pr_err("superblock geometry/version mismatch\n");
		return -EINVAL;
	}
	ftl->vol_id = get_unaligned_le32(p + FTL_H_VOL);
	ftl->sb_seq = sb.seq;
	ftl->sb_ppa = ftl_page_ppa(ftl, sb.page);
	ftl->user_sectors = get_unaligned_le32(p + FTL_SB_USER_SECTORS);
	ftl->root = get_unaligned_le32(p + FTL_SB_ROOT);
	ftl->depth = get_unaligned_le32(p + FTL_SB_DEPTH);
	ftl->node_cap = get_unaligned_le32(p + FTL_SB_NODE_CAP);
	ftl->committed_epoch = get_unaligned_le64(p + FTL_SB_COMMITTED);
	ftl->epoch = ftl->committed_epoch;
	tail = get_unaligned_le32(p + FTL_SB_LOG_TAIL);
	next_blk = get_unaligned_le32(p + FTL_SB_LOG_NEXT_BLK);
	tail_seq = get_unaligned_le64(p + FTL_SB_LOG_TAIL_SEQ);
	tail_prev = get_unaligned_le32(p + FTL_SB_LOG_TAIL_PREV);
	ftl->anchor[0] = get_unaligned_le32(p + FTL_SB_ANCHOR0);
	ftl->anchor[1] = get_unaligned_le32(p + FTL_SB_ANCHOR1);
	ftl->nr_ec_pages = get_unaligned_le32(p + FTL_SB_NR_EC);
	if (ftl->depth > FTL_MAX_TREE_DEPTH || ftl->nr_ec_pages > FTL_MAX_EC_PAGES ||
	    ftl->node_cap < 4 ||
	    ftl->node_cap > (g->page_size - FTL_HDR_SIZE) / FTL_NODE_ENT_SIZE ||
	    ftl->anchor[0] >= FTL_ANCHOR_SCAN || ftl->anchor[1] >= FTL_ANCHOR_SCAN ||
	    ftl->anchor[0] == ftl->anchor[1] ||
	    (ftl->depth && ftl_ppa_blk(ftl, ftl->root) >= g->nblocks) ||
	    ftl_ppa_page(ftl, tail) / g->ppb >= g->nblocks) {
		pr_err("superblock fields out of range\n");
		return -EUCLEAN;
	}
	if (ftl_wcap_leaf(ftl->node_cap, ftl->md.max) > ftl->wcap0 ||
	    ftl_wcap_inner(ftl->node_cap, ftl->md.max) > ftl->wcap) {
		pr_err("node_cap %u does not fit this build's buffers\n", ftl->node_cap);
		return -EINVAL;
	}
	for (i = 0; i < FTL_MAX_EC_PAGES; i++)
		ftl->ec_ppa[i] = get_unaligned_le32(p + FTL_SB_EC_PPA + 4 * i);
	for (i = 0; i < 2; i++)
		if (ftl->bi[ftl->anchor[i]].state != FTL_BS_ANCHOR)
			return -EUCLEAN;
	ftl->sb_cur = sb.anchor_idx == ftl->anchor[1] ? 1 : 0;
	ftl->sb_next_page = g->ppb;	/* next commit erases and uses the other */

	ret = load_ec_pages(ftl);
	if (ret)
		return ret;
	ret = ftl_l2p_alloc(ftl, ftl->user_sectors);
	if (ret)
		return ret;
	/* everything since the commit, into memdelta (no tree reads) */
	ftl->replaying = true;
	ret = ftl_log_replay(ftl, tail, tail_seq, tail_prev, next_blk);
	ftl->replaying = false;
	if (ret)
		return ret;
	/*
	 * Exact live counts (and in-RAM L2P mirror) in one in-order walk:
	 * every node page, every leaf entry memdelta does not override, then
	 * every replayed PUT.
	 */
	ret = ftl_btree_walk(ftl, mount_walk_fn, NULL);
	if (ret) {
		pr_err("tree walk failed (%d)\n", ret);
		return ret;
	}
	for (i = 0; i < ftl->md.n; i++) {
		const struct ftl_delta *e = &ftl->md.ent[i];

		if (e->type == FTL_D_TRIM) {
			ftl_l2p_set(ftl, e->lba, FTL_PPA_NONE);
			continue;
		}
		if (e->type != FTL_D_PUT)
			continue;
		if (ftl->bi[ftl_ppa_blk(ftl, e->ppa)].kind == FTL_BK_NODE)
			return -EUCLEAN;
		ftl_valid_inc(ftl, e->ppa);
		{
			u32 pblk = ftl_ppa_blk(ftl, e->ppa);

			if (e->lba < ftl->bi[pblk].min_lba)
				ftl->bi[pblk].min_lba = e->lba;
			if (e->lba > ftl->bi[pblk].max_lba)
				ftl->bi[pblk].max_lba = e->lba;
			/* inline data in a log block: the recovery commit moves it */
			if (ftl->bi[pblk].state != FTL_BS_LOG)
				ftl->bi[pblk].kind =
					ftl_ppa_is_comp(e->ppa) ? FTL_BK_CDATA : FTL_BK_DATA;
		}
		ftl_l2p_set(ftl, e->lba, e->ppa);
	}

	ftl->nfree = 0;
	for (b = 0; b < g->nblocks; b++) {
		struct ftl_blkinfo *bi = &ftl->bi[b];

		if (bi->state != FTL_BS_FREE)
			continue;
		if (bi->valid) {
			ftl_blk_set_state(ftl, b, FTL_BS_CLOSED);	/* open ones are crash-closed */
		} else {
			bi->kind = FTL_BK_NONE;
			ftl->nfree++;
		}
	}
	/* size_volume() only recomputes the reserve here */
	i = ftl->par.user_sectors;
	ftl->par.user_sectors = ftl->user_sectors;
	good = count_good(ftl);
	size_volume(ftl, good, &b);
	ftl->par.user_sectors = i;

	/* new log after the replayed one; tail block may hold a torn page */
	ret = ftl_log_open_fresh(ftl);
	if (ret)
		return ret;
	ret = ftl_commit(ftl);
	if (ret)
		return ret;
	ftl->mounted = true;
	pr_info("mounted vol %08x: sb %llu, depth %u, %u free blocks, %llu replayed\n",
		ftl->vol_id, (unsigned long long)ftl->sb_seq, ftl->depth,
		ftl->nfree, (unsigned long long)ftl->stats.replayed);
	return 0;
}

int ftl_unmount(struct ftl *ftl)
{
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (!ftl->mounted)
		return 0;
	ret = ftl_flush(ftl);
	if (!ret)
		ret = ftl_commit(ftl);
	ftl->mounted = false;
	return ret;
}

/* ---- garbage collection ------------------------------------------------------- */

static u32 blk_units(const struct ftl *ftl, u32 blk)
{
	const struct ftl_blkinfo *bi = &ftl->bi[blk];

	if (bi->kind == FTL_BK_DATA)
		return (ftl->geo.ppb - 1) * ftl->geo.spp;
	if (bi->kind == FTL_BK_CDATA)
		return bi->total_slots ? bi->total_slots :
		       max_t(u32, bi->valid, (ftl->geo.ppb - 1) * ftl->geo.spp);
	return ftl->geo.ppb;
}

/*
 * Victim selection:
 *   - Retired / scrub blocks and already-empty (valid == 0) blocks always win.
 *   - When cbw_gc is enabled and not in emergency free-space pressure, use
 *     invalidation-age Cost-Benefit-Wear (CBW) via division-free u64
 *     cross-multiplication so hot blocks still losing sectors die to 0 first.
 *   - Otherwise greedy by live fraction with wear tie-break.
 */
static u32 pick_victim(struct ftl *ftl)
{
	u32 w, b, best = FTL_BLK_NONE, max_ec = 0;
	u64 best_score = ~0ULL;
	u64 best_num = 0;
	u32 best_den = 1;
	bool use_cbw = ftl->par.cbw_gc && ftl->nfree > ftl->reserve + 1;

	/* First pass over closed bitmask: urgent (retire/scrub/empty) blocks & max_ec */
	for (w = 0; w < ftl->blk_bmap_words; w++) {
		u32 m = ftl->bmap_closed[w];

		while (m) {
			const struct ftl_blkinfo *bi;

			b = (w << 5) | (u32)__builtin_ctz(m);
			m &= m - 1;
			bi = &ftl->bi[b];
			if (bi->ec > max_ec)
				max_ec = bi->ec;
			if (bi->flags & FTL_BF_NOGC)
				continue;
			if ((bi->flags & (FTL_BF_RETIRE | FTL_BF_SCRUB)) || !bi->valid) {
				u64 score = ((u64)(bi->flags & (FTL_BF_RETIRE | FTL_BF_SCRUB) ? 0 : 1) << 32) |
					    bi->ec;

				if (score < best_score) {
					best_score = score;
					best = b;
				}
			}
		}
	}
	if (best != FTL_BLK_NONE)
		return best;

	for (w = 0; w < ftl->blk_bmap_words; w++) {
		u32 m = ftl->bmap_closed[w];

		while (m) {
			const struct ftl_blkinfo *bi;
			u32 units;

			b = (w << 5) | (u32)__builtin_ctz(m);
			m &= m - 1;
			bi = &ftl->bi[b];
			if (bi->flags & FTL_BF_NOGC)
				continue;
			units = blk_units(ftl, b);
			if (bi->valid >= units)
				continue;	/* nothing to gain */
			if (use_cbw) {
				u32 dead = units - bi->valid;
				u32 age = (u32)min_t(u64,
						     ftl->epoch > bi->last_inval_epoch ?
						     ftl->epoch - bi->last_inval_epoch : 1ULL,
						     65536ULL);
				u32 wear = 32U + min_t(u32, max_ec > bi->ec ? max_ec - bi->ec : 0U, 64U);
				u64 num = (u64)dead * age * wear;
				u32 den = bi->valid + 16U;

				/* DuckDB zone-map fragmentation hint: modestly prefer scattered blocks */
				if (bi->min_lba <= bi->max_lba && bi->valid > 0 &&
				    (u64)(bi->max_lba - bi->min_lba) + 1ULL > (u64)bi->valid * 2ULL)
					num += num >> 2;

				if (best == FTL_BLK_NONE ||
				    num * best_den > best_num * den ||
				    (num * best_den == best_num * den && bi->ec < ftl->bi[best].ec)) {
					best = b;
					best_num = num;
					best_den = den;
				}
			} else {
				/* u32 math: no 64-bit division helpers on 32-bit ARM */
				u64 score = ((u64)(bi->valid * 1024U / units) << 32) | bi->ec;

				if (score < best_score) {
					best_score = score;
					best = b;
				}
			}
		}
	}
	return best;
}

static bool load_summary(struct ftl *ftl, u32 blk, u32 slots_per_pg)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 n = (g->ppb - 1) * slots_per_pg, i;
	const u8 *pg = ftl->pg_b;

	if (ftl_nand_read(ftl, ftl_blk_page(ftl, blk, g->ppb - 1), 0, ftl->pg_b,
			  g->page_size) < 0 ||
	    !ftl_hdr_check(ftl, pg, FTL_MAGIC_SUM) ||
	    get_unaligned_le32(pg + FTL_H_W0) != blk ||
	    get_unaligned_le32(pg + FTL_H_W1) != n)
		return false;
	for (i = 0; i < n; i++)
		ftl->gc_p2l[i] = get_unaligned_le32(pg + FTL_HDR_SIZE + 4 * i);
	for (; i < g->ppb * slots_per_pg; i++)
		ftl->gc_p2l[i] = FTL_LBA_NONE;
	return true;
}

static u32 p2l_index_stride(const struct ftl *ftl, u32 ppa, u32 slots_per_pg)
{
	return (ftl_ppa_page(ftl, ppa) % ftl->geo.ppb) * slots_per_pg +
	       ftl_ppa_slot(ftl, ppa);
}

struct p2l_walk_ctx {
	u32 victim;
	u32 stride;
};

static int p2l_walk_fn(struct ftl *ftl, void *arg, u32 level, u32 node,
		       u32 key, u32 val)
{
	const struct p2l_walk_ctx *ctx = arg;
	struct ftl_delta *e;

	if (key == FTL_LBA_NONE || ftl_ppa_blk(ftl, val) != ctx->victim)
		return 0;
	e = ftl_md_find(&ftl->md, key);
	if (e && e->type != FTL_D_TOUCH)
		return 0;	/* memdelta overrides this tree entry */
	ftl->gc_p2l[p2l_index_stride(ftl, val, ctx->stride)] = key;
	return 0;
}

/* No summary (block was open at a power cut): rebuild its reverse map. */
static int p2l_by_walk(struct ftl *ftl, u32 victim, u32 stride)
{
	struct p2l_walk_ctx ctx = { .victim = victim, .stride = stride };
	u32 i;
	int ret;

	for (i = 0; i < ftl->geo.ppb * stride; i++)
		ftl->gc_p2l[i] = FTL_LBA_NONE;
	if (ftl->l2p && ftl->l2p_n) {
		u32 lo = ftl->bi[victim].min_lba;
		u32 hi = ftl->bi[victim].max_lba;

		if (lo <= hi && lo < ftl->l2p_n) {
			if (hi >= ftl->l2p_n)
				hi = ftl->l2p_n - 1;
			for (i = lo; i <= hi; i++) {
				u32 ppa = ftl->l2p[i];

				if (ppa != FTL_PPA_NONE && ftl_ppa_blk(ftl, ppa) == victim)
					ftl->gc_p2l[p2l_index_stride(ftl, ppa, stride)] = i;
			}
		}
		ftl->stats.walk_p2l++;
		return 0;
	}
	ret = ftl_btree_walk(ftl, p2l_walk_fn, &ctx);
	if (ret)
		return ret;
	for (i = 0; i < ftl->md.n; i++) {
		const struct ftl_delta *e = &ftl->md.ent[i];

		if (e->type == FTL_D_PUT && ftl_ppa_blk(ftl, e->ppa) == victim)
			ftl->gc_p2l[p2l_index_stride(ftl, e->ppa, stride)] = e->lba;
	}
	ftl->stats.walk_p2l++;
	return 0;
}

/* FalkorDB GraphBLAS-style GC live-page frontier bitmask (16 B for 128 pages) */
static void gc_build_live_mask(struct ftl *ftl, u32 victim, u32 stride,
			       bool is_comp)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 pg, s;

	memset(ftl->gc_live_pgs, 0, sizeof(u32) * ftl->gc_pg_words);
	for (pg = 0; pg < g->ppb - 1; pg++) {
		u32 bpg = ftl_blk_page(ftl, victim, pg);

		for (s = 0; s < stride; s++) {
			u32 lba = ftl->gc_p2l[pg * stride + s];
			u32 ppa, cur;

			if (lba == FTL_LBA_NONE || lba >= ftl->user_sectors)
				continue;
			ppa = is_comp ? ftl_comp_ppa(bpg, s) :
					(ftl_page_ppa(ftl, bpg) | s);
			if (ftl_map_lookup(ftl, lba, &cur) == 0 && cur == ppa) {
				ftl->gc_live_pgs[pg >> 5] |= 1U << (pg & 31U);
				break;
			}
		}
	}
}

static inline bool gc_page_is_live_bit(const struct ftl *ftl, u32 pg)
{
	return (ftl->gc_live_pgs[pg >> 5] & (1U << (pg & 31U))) != 0;
}

static int gc_data_block(struct ftl *ftl, u32 victim, int sid)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 pg, s, rpg0 = 0, rcnt = 0;
	int ret;

	if (ftl->md.n + (g->ppb - 1) * g->spp + g->spp >= ftl->md.max) {
		ret = ftl_commit(ftl);
		if (ret)
			return ret;
	}
	if (!load_summary(ftl, victim, g->spp)) {
		ret = p2l_by_walk(ftl, victim, g->spp);
		if (ret)
			return ret;
	}
	gc_build_live_mask(ftl, victim, g->spp, false);
	for (pg = 0; pg < g->ppb - 1; pg++) {
		const u8 *pbuf = NULL;

		if (!gc_page_is_live_bit(ftl, pg))
			continue;
		for (s = 0; s < g->spp; s++) {
			u32 lba = ftl->gc_p2l[pg * g->spp + s];
			u32 ppa = ftl_page_ppa(ftl, ftl_blk_page(ftl, victim, pg)) | s;
			u32 cur;

			if (lba == FTL_LBA_NONE || lba >= ftl->user_sectors)
				continue;
			ret = ftl_map_lookup(ftl, lba, &cur);
			if (ret)
				return ret;
			if (cur != ppa)
				continue;	/* overwritten or trimmed since */
			if (!pbuf) {
				if (ftl->rbuf && ftl->rbuf_pages >= 2 &&
				    ftl->ops->read_pages) {
					if (pg < rpg0 || pg >= rpg0 + rcnt) {
						u32 want = 1;

						while (want < ftl->rbuf_pages &&
						       pg + want < g->ppb - 1 &&
						       gc_page_is_live_bit(ftl, pg + want))
							want++;
						if (want >= 2 &&
						    ftl_nand_read_pages(ftl,
							ftl_blk_page(ftl, victim, pg),
							want, ftl->rbuf) >= 0) {
							rpg0 = pg;
							rcnt = want;
						} else {
							rcnt = 0;
						}
					}
					if (pg >= rpg0 && pg < rpg0 + rcnt)
						pbuf = ftl->rbuf +
						       (size_t)(pg - rpg0) * g->page_size;
				}
				if (!pbuf) {
					ret = ftl_nand_read(ftl,
							    ftl_blk_page(ftl, victim, pg),
							    0, ftl->gc_pg, g->page_size);
					if (ret < 0) {
						pr_err("GC: unreadable page %u of block %u\n",
						       pg, victim);
						ftl->bi[victim].flags |= FTL_BF_NOGC;
						return ret;
					}
					pbuf = ftl->gc_pg;
				}
			}
			ret = ftl_stream_add(ftl, sid, lba,
					     pbuf + s * g->sec_size, ppa);
			if (ret)
				return ret;
			ftl->stats.gc_moved++;
		}
	}
	if (ftl->st[sid].nslots) {
		ret = ftl_stream_program(ftl, sid);
		if (ret)
			return ret;
	}
	/* the remaps must be durable before the block can be erased */
	ret = ftl_log_sync(ftl);
	if (ret)
		return ret;
	if (WARN_ON(ftl->bi[victim].valid)) {
		ftl->bi[victim].flags |= FTL_BF_NOGC;
		return -EUCLEAN;
	}
	ftl_blk_release(ftl, victim);
	ftl->stats.gc_data_blocks++;
	return 0;
}

/*
 * Verbatim GC for compressed data blocks (FTL_BK_CDATA): copies live
 * compressed blobs directly into FTL_CST_GC without decompressing/recompressing!
 */
static int gc_cdata_block(struct ftl *ftl, u32 victim, int sid)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 stride = ftl->cmax_slots ? ftl->cmax_slots : FTL_COMP_MAX_SLOTS;
	u32 pg, s;
	int ret;

	if (ftl->md.n + (g->ppb - 1) * stride + stride >= ftl->md.max) {
		ret = ftl_commit(ftl);
		if (ret)
			return ret;
	}
	if (!ftl->cmax_slots || !load_summary(ftl, victim, stride)) {
		ret = p2l_by_walk(ftl, victim, stride);
		if (ret)
			return ret;
	}
	for (pg = 0; pg < g->ppb - 1; pg++) {
		bool have_page = false;
		u32 nslots = 0;

		for (s = 0; s < stride; s++) {
			u32 lba = ftl->gc_p2l[pg * stride + s];
			u32 ppa = ftl_comp_ppa(ftl_blk_page(ftl, victim, pg), s);
			u32 cur;

			if (lba == FTL_LBA_NONE || lba >= ftl->user_sectors)
				continue;
			ret = ftl_map_lookup(ftl, lba, &cur);
			if (ret)
				return ret;
			if (cur != ppa)
				continue;
			if (!have_page) {
				ret = ftl_nand_read(ftl, ftl_blk_page(ftl, victim, pg),
						    0, ftl->gc_pg, g->page_size);
				if (ret < 0 || !ftl_cdata_check(ftl, ftl->gc_pg)) {
					pr_err("GC: unreadable cdata page %u of block %u\n",
					       pg, victim);
					ftl->bi[victim].flags |= FTL_BF_NOGC;
					return ret < 0 ? ret : -EUCLEAN;
				}
				nslots = get_unaligned_le32(ftl->gc_pg + FTL_H_W0) & 0xffffU;
				have_page = true;
			}
			if (s >= nslots) {
				ftl->bi[victim].flags |= FTL_BF_NOGC;
				return -EUCLEAN;
			}
			if (ftl->cmax_slots && sid != FTL_ST_WL) {
				u32 off = get_unaligned_le16(ftl->gc_pg + FTL_HDR_SIZE + s * 4);
				u16 raw_clen = get_unaligned_le16(ftl->gc_pg + FTL_HDR_SIZE + s * 4 + 2);
				u32 clen;
				u8 codec;

				if (!ftl_codec_entry_ok(raw_clen, g->sec_size, &clen, &codec) ||
				    off < FTL_CDATA_HDR_SIZE ||
				    off + clen > g->page_size) {
					ftl->bi[victim].flags |= FTL_BF_NOGC;
					return -EUCLEAN;
				}
				ret = ftl_cstream_add_raw(ftl, FTL_CST_GC, lba,
							  ftl->gc_pg + off, clen,
							  codec, ppa);
			} else {
				/* Fallback (e.g. WL stream or compression disabled): decompress */
				ret = ftl_cdata_decode_slot(ftl, ftl->gc_pg, s,
							    ftl->comp_tmp);
				if (ret < 0)
					return ret;
				ret = ftl_stream_add(ftl, sid, lba, ftl->comp_tmp, ppa);
			}
			if (ret)
				return ret;
			ftl->stats.gc_moved++;
		}
	}
	if (ftl->cmax_slots && sid != FTL_ST_WL && ftl->cst[FTL_CST_GC].nslots) {
		ret = ftl_cstream_program(ftl, FTL_CST_GC);
		if (ret)
			return ret;
	}
	if (ftl->st[sid].nslots) {
		ret = ftl_stream_program(ftl, sid);
		if (ret)
			return ret;
	}
	ret = ftl_log_sync(ftl);
	if (ret)
		return ret;
	if (WARN_ON(ftl->bi[victim].valid)) {
		ftl->bi[victim].flags |= FTL_BF_NOGC;
		return -EUCLEAN;
	}
	ftl_blk_release(ftl, victim);
	ftl->stats.gc_data_blocks++;
	return 0;
}

static int gc_node_block(struct ftl *ftl, u32 victim)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 pg;
	int ret;

	if (ftl->md.n + g->ppb + 8 >= ftl->md.max) {
		ret = ftl_commit(ftl);
		if (ret)
			return ret;
	}
	for (pg = 0; pg < g->ppb; pg++) {
		const u8 *p = ftl->pg_b;
		u32 page = ftl_blk_page(ftl, victim, pg);
		u32 w0, n, magic;
		bool live, is_vnode;

		if (ftl_nand_read(ftl, page, 0, ftl->pg_b, g->page_size) < 0)
			continue;
		magic = get_unaligned_le32(p + FTL_H_MAGIC);
		is_vnode = (magic == FTL_MAGIC_VNODE);
		if ((!is_vnode && magic != FTL_MAGIC_NODE) ||
		    !ftl_hdr_check(ftl, p, magic))
			continue;	/* EC pages are rewritten by every commit */
		w0 = get_unaligned_le32(p + FTL_H_W0);
		n = w0 >> 16;
		if (!n || n > (is_vnode ? FTL_VNODE_MAX_KEYS : ftl->node_cap))
			continue;
		ret = ftl_btree_node_live(ftl, ftl_page_ppa(ftl, page), w0 & 0xff,
					  get_unaligned_le32(p + FTL_HDR_SIZE), &live);
		if (ret)
			return ret;
		if (live) {
			ret = ftl_md_touch(ftl, get_unaligned_le32(p + FTL_HDR_SIZE));
			if (ret)
				return ret;
		}
	}
	ret = ftl_commit(ftl);	/* rewrites every touched path elsewhere */
	if (ret)
		return ret;
	if (WARN_ON(ftl->bi[victim].valid)) {
		ftl->bi[victim].flags |= FTL_BF_NOGC;
		return -EUCLEAN;
	}
	ftl_blk_release(ftl, victim);
	ftl->stats.gc_node_blocks++;
	return 0;
}

/* Relocate everything live in @victim (data goes to stream @sid), then free it. */
static int gc_block(struct ftl *ftl, u32 victim, int sid)
{
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return -EROFS;
	/* Cancel any incremental GC cursor so shared gc_p2l cannot collide */
	ftl->gc_cur.active = false;
	if (ftl->bi[victim].state != FTL_BS_CLOSED)
		return -EINVAL;
	if (!ftl->bi[victim].valid) {
		/* entries that emptied a data block must be durable first */
		if (ftl->bi[victim].kind == FTL_BK_DATA ||
		    ftl->bi[victim].kind == FTL_BK_CDATA) {
			ret = ftl_log_sync(ftl);
			if (ret)
				return ret;
		}
		ftl_blk_release(ftl, victim);
		return 0;
	}
	if (ftl->bi[victim].kind == FTL_BK_DATA)
		ret = gc_data_block(ftl, victim, sid);
	else if (ftl->bi[victim].kind == FTL_BK_CDATA)
		ret = gc_cdata_block(ftl, victim, sid);
	else
		ret = gc_node_block(ftl, victim);
	if (ret && ret != -EROFS && !ftl->ro)
		pr_warn("GC of block %u failed (%d)\n", victim, ret);
	return ret;
}

/*
 * SQLite auto_vacuum=INCREMENTAL-inspired partial-block GC: moves at most
 * @page_budget pages per call and yields cleanly so foreground reads/fsyncs
 * never stall for a full 128-page (~250 ms) block relocation.
 */
int ftl_gc_step(struct ftl *ftl, u32 page_budget)
{
	const struct ftl_geo *g = &ftl->geo;
	struct ftl_gc_cursor *c = &ftl->gc_cur;
	u32 end_pg, pg, s, rpg0 = 0, rcnt = 0;
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return -EROFS;
	if (!page_budget)
		page_budget = 8;

	if (!c->active) {
		u32 victim = pick_victim(ftl);
		u32 stride;

		if (victim == FTL_BLK_NONE)
			return -ENOSPC;
		if (!ftl->bi[victim].valid || ftl->bi[victim].kind == FTL_BK_NODE)
			return gc_block(ftl, victim, FTL_ST_GC);
		c->is_cdata = (ftl->bi[victim].kind == FTL_BK_CDATA);
		stride = c->is_cdata ?
			 (ftl->cmax_slots ? ftl->cmax_slots : FTL_COMP_MAX_SLOTS) :
			 g->spp;
		if (ftl->md.n + (g->ppb - 1) * stride + stride >= ftl->md.max) {
			ret = ftl_commit(ftl);
			if (ret)
				return ret;
			if (ftl->bi[victim].state != FTL_BS_CLOSED)
				return 0;
		}
		if ((c->is_cdata && !ftl->cmax_slots) ||
		    !load_summary(ftl, victim, stride)) {
			ret = p2l_by_walk(ftl, victim, stride);
			if (ret)
				return ret;
		}
		gc_build_live_mask(ftl, victim, stride, c->is_cdata);
		c->victim = victim;
		c->next_pg = 0;
		c->sid = FTL_ST_GC;
		c->active = true;
	}

	if (ftl->bi[c->victim].state != FTL_BS_CLOSED) {
		c->active = false;
		return 0;
	}

	end_pg = min_t(u32, g->ppb - 1, c->next_pg + page_budget);
	if (!c->is_cdata) {
		for (pg = c->next_pg; pg < end_pg && ftl->bi[c->victim].valid; pg++) {
			const u8 *pbuf = NULL;

			if (!gc_page_is_live_bit(ftl, pg))
				continue;
			for (s = 0; s < g->spp; s++) {
				u32 lba = ftl->gc_p2l[pg * g->spp + s];
				u32 ppa = ftl_page_ppa(ftl, ftl_blk_page(ftl, c->victim, pg)) | s;
				u32 cur;

				if (lba == FTL_LBA_NONE || lba >= ftl->user_sectors)
					continue;
				ret = ftl_map_lookup(ftl, lba, &cur);
				if (ret)
					goto abort_cur;
				if (cur != ppa)
					continue;
				if (!pbuf) {
					if (ftl->rbuf && ftl->rbuf_pages >= 2 &&
					    ftl->ops->read_pages) {
						if (pg < rpg0 || pg >= rpg0 + rcnt) {
							u32 want = 1;

							while (want < ftl->rbuf_pages &&
							       pg + want < end_pg &&
							       gc_page_is_live_bit(ftl, pg + want))
								want++;
							if (want >= 2 &&
							    ftl_nand_read_pages(ftl,
								ftl_blk_page(ftl, c->victim, pg),
								want, ftl->rbuf) >= 0) {
								rpg0 = pg;
								rcnt = want;
							} else {
								rcnt = 0;
							}
						}
						if (pg >= rpg0 && pg < rpg0 + rcnt)
							pbuf = ftl->rbuf +
							       (size_t)(pg - rpg0) * g->page_size;
					}
					if (!pbuf) {
						ret = ftl_nand_read(ftl,
								    ftl_blk_page(ftl, c->victim, pg),
								    0, ftl->gc_pg, g->page_size);
						if (ret < 0) {
							ftl->bi[c->victim].flags |= FTL_BF_NOGC;
							goto abort_cur;
						}
						pbuf = ftl->gc_pg;
					}
				}
				ret = ftl_stream_add(ftl, c->sid, lba,
						     pbuf + s * g->sec_size, ppa);
				if (ret)
					goto abort_cur;
				ftl->stats.gc_moved++;
			}
		}
	} else {
		u32 stride = ftl->cmax_slots ? ftl->cmax_slots : FTL_COMP_MAX_SLOTS;

		for (pg = c->next_pg; pg < end_pg && ftl->bi[c->victim].valid; pg++) {
			bool have_page = false;
			u32 nslots = 0;

			if (!gc_page_is_live_bit(ftl, pg))
				continue;

			for (s = 0; s < stride; s++) {
				u32 lba = ftl->gc_p2l[pg * stride + s];
				u32 ppa = ftl_comp_ppa(ftl_blk_page(ftl, c->victim, pg), s);
				u32 cur;

				if (lba == FTL_LBA_NONE || lba >= ftl->user_sectors)
					continue;
				ret = ftl_map_lookup(ftl, lba, &cur);
				if (ret)
					goto abort_cur;
				if (cur != ppa)
					continue;
				if (!have_page) {
					ret = ftl_nand_read(ftl,
							    ftl_blk_page(ftl, c->victim, pg),
							    0, ftl->gc_pg, g->page_size);
					if (ret < 0 || !ftl_cdata_check(ftl, ftl->gc_pg)) {
						ftl->bi[c->victim].flags |= FTL_BF_NOGC;
						ret = ret < 0 ? ret : -EUCLEAN;
						goto abort_cur;
					}
					nslots = get_unaligned_le32(ftl->gc_pg + FTL_H_W0) & 0xffffU;
					have_page = true;
				}
				if (s >= nslots) {
					ftl->bi[c->victim].flags |= FTL_BF_NOGC;
					ret = -EUCLEAN;
					goto abort_cur;
				}
				if (ftl->cmax_slots) {
					u32 off = get_unaligned_le16(ftl->gc_pg + FTL_HDR_SIZE + s * 4);
					u16 raw_clen = get_unaligned_le16(ftl->gc_pg + FTL_HDR_SIZE + s * 4 + 2);
					u32 clen;
					u8 codec;

					if (!ftl_codec_entry_ok(raw_clen, g->sec_size, &clen, &codec) ||
					    off < FTL_CDATA_HDR_SIZE ||
					    off + clen > g->page_size) {
						ftl->bi[c->victim].flags |= FTL_BF_NOGC;
						ret = -EUCLEAN;
						goto abort_cur;
					}
					ret = ftl_cstream_add_raw(ftl, FTL_CST_GC, lba,
								  ftl->gc_pg + off, clen,
								  codec, ppa);
				} else {
					ret = ftl_cdata_decode_slot(ftl, ftl->gc_pg, s,
								    ftl->comp_tmp);
					if (ret < 0)
						goto abort_cur;
					ret = ftl_stream_add(ftl, c->sid, lba,
							     ftl->comp_tmp, ppa);
				}
				if (ret)
					goto abort_cur;
				ftl->stats.gc_moved++;
			}
		}
	}

	c->next_pg = end_pg;
	ftl->stats.gc_steps++;
	if (c->next_pg < g->ppb - 1 && ftl->bi[c->victim].valid > 0)
		return 0;	/* pause & yield cleanly! */

	/* Victim finished: flush GC stream, sync log, release victim block */
	if (c->is_cdata && ftl->cmax_slots && ftl->cst[FTL_CST_GC].nslots) {
		ret = ftl_cstream_program(ftl, FTL_CST_GC);
		if (ret)
			goto abort_cur;
	}
	if (ftl->st[c->sid].nslots) {
		ret = ftl_stream_program(ftl, c->sid);
		if (ret)
			goto abort_cur;
	}
	ret = ftl_log_sync(ftl);
	if (ret)
		goto abort_cur;
	if (WARN_ON(ftl->bi[c->victim].valid)) {
		ftl->bi[c->victim].flags |= FTL_BF_NOGC;
		ret = -EUCLEAN;
		goto abort_cur;
	}
	ftl_blk_release(ftl, c->victim);
	ftl->stats.gc_data_blocks++;
	c->active = false;
	return 0;

abort_cur:
	c->active = false;
	return ret;
}

int ftl_gc_block(struct ftl *ftl, u32 victim)
{
	return gc_block(ftl, victim, FTL_ST_GC);
}

int ftl_gc_one(struct ftl *ftl)
{
	u32 victim = pick_victim(ftl);

	if (ftl->ro)
		return -EROFS;
	if (victim == FTL_BLK_NONE)
		return -ENOSPC;
	return ftl_gc_block(ftl, victim);
}

/* ---- wear levelling --------------------------------------------------------- */

/*
 * What static wear levelling compares: the least-worn block it may move (a
 * closed data or node block that is not NOGC) against the most worn usable
 * block. Anchor-area blocks are outside both: the spares are erased once at
 * format and never again.
 */
void ftl_wear_range(struct ftl *ftl, u32 *cold_blk, u32 *cold_ec, u32 *max_ec)
{
	u32 b, cold = FTL_BLK_NONE, hi = 0;

	for (b = 0; b < ftl->geo.nblocks; b++) {
		const struct ftl_blkinfo *bi = &ftl->bi[b];

		if (bi->state == FTL_BS_BAD || bi->state == FTL_BS_ANCHOR)
			continue;
		hi = max(hi, bi->ec);
		if (bi->state == FTL_BS_CLOSED && bi->kind != FTL_BK_NONE &&
		    !(bi->flags & FTL_BF_NOGC) &&
		    (cold == FTL_BLK_NONE || bi->ec < ftl->bi[cold].ec))
			cold = b;
	}
	*cold_blk = cold;
	*cold_ec = cold == FTL_BLK_NONE ? 0 : ftl->bi[cold].ec;
	*max_ec = hi;
}

/*
 * Static wear levelling: allocation already prefers the least-worn free
 * block, but cold data pins its blocks. When the spread between the most
 * worn usable block and the least worn closed block (data or tree nodes)
 * exceeds @spread, relocate that block: its data goes to the wear-levelling
 * stream, which writes into the most worn free block, and the freed block
 * rejoins the pool. One block per call, and only with free blocks to spare
 * beyond what GC and commits keep back.
 */
/*
 * A stream that rarely writes (GC when victims are already empty, the WL
 * stream once the spread is closed) can keep its open block for a long time,
 * and open blocks are outside wear levelling. Once such a block lags the most
 * worn by more than @spread, close it where it is: no summary page, so GC
 * rebuilds its reverse map by a tree walk, as for a block a power cut left
 * open. GC and WL program every staged page before returning, so outside
 * them these streams hold nothing in RAM; the user stream never idles long
 * while blocks are being erased.
 */
static bool seal_idle_streams(struct ftl *ftl, u32 spread, u32 max_ec)
{
	static const int sids[] = { FTL_ST_GC, FTL_ST_WL, FTL_ST_COLD, FTL_ST_COLD_B };
	bool sealed = false;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(sids); i++) {
		struct ftl_stream *s = &ftl->st[sids[i]];

		if (s->blk == FTL_BLK_NONE || s->nslots ||
		    max_ec - ftl->bi[s->blk].ec <= spread)
			continue;
		ftl_blk_set_state(ftl, s->blk, FTL_BS_CLOSED);
		s->blk = FTL_BLK_NONE;
		sealed = true;
	}
	for (i = 0; i < FTL_NR_CSTREAMS; i++) {
		struct ftl_cstream *cs = &ftl->cst[i];
		u32 l;

		if (cs->nslots)
			continue;
		for (l = 0; l < cs->active_lanes; l++) {
			if (cs->blk[l] == FTL_BLK_NONE ||
			    max_ec - ftl->bi[cs->blk[l]].ec <= spread)
				continue;
			ftl_blk_set_state(ftl, cs->blk[l], FTL_BS_CLOSED);
			cs->blk[l] = FTL_BLK_NONE;
			sealed = true;
		}
	}
	return sealed;
}

int ftl_wear_level(struct ftl *ftl, u32 spread)
{
	u32 cold, cold_ec, max_ec, rounds;
	int ret;

	ftl_wear_range(ftl, &cold, &cold_ec, &max_ec);
	if (seal_idle_streams(ftl, spread, max_ec))
		ftl_wear_range(ftl, &cold, &cold_ec, &max_ec);
	if (cold == FTL_BLK_NONE || max_ec - cold_ec <= spread)
		return 0;
	/* room for the move without touching what GC and commits keep back */
	for (rounds = 0; ftl->nfree <= ftl->reserve + 2; rounds++) {
		if (rounds == 4)
			return 0;
		ret = ftl_gc_one(ftl);
		if (ret)
			return ret == -ENOSPC ? 0 : ret;
		if (ftl->bi[cold].state != FTL_BS_CLOSED)
			return 0;	/* GC took the cold block itself */
	}
	ret = gc_block(ftl, cold, FTL_ST_WL);
	if (!ret)
		ftl->stats.wl_moves++;
	return ret;
}

/* Keep more than the reserve free before user data takes a new block. */
int ftl_ensure_free(struct ftl *ftl)
{
	u32 rounds = 0;
	int ret;

	while (ftl->nfree <= ftl->reserve + 1) {
		if (++rounds > 4 * ftl->geo.nblocks)
			return -ENOSPC;
		ret = ftl_gc_one(ftl);
		if (ret)
			return ret;
	}
	return 0;
}

/* ---- accounting self-check (tests) -------------------------------------------- */

static int count_walk_fn(struct ftl *ftl, void *arg, u32 level, u32 node,
			 u32 key, u32 val)
{
	u32 *cnt = arg;

	if (key == FTL_LBA_NONE && val == FTL_PPA_NONE)
		cnt[ftl_ppa_blk(ftl, node)]++;
	else
		cnt[ftl_ppa_blk(ftl, val)]++;
	return 0;
}

/*
 * Recount live units per block from the tree, memdelta and EC pages and
 * compare with the running counters. Returns the number of mismatching
 * blocks (0 = exact), or <0 on error.
 */
int ftl_check_counts(struct ftl *ftl)
{
	u32 *cnt, i, bad = 0;
	int ret;

	cnt = ftl_vzalloc(sizeof(u32) * ftl->geo.nblocks);
	if (!cnt)
		return -ENOMEM;
	ret = ftl_btree_walk(ftl, count_walk_fn, cnt);
	if (ret)
		goto out;
	for (i = 0; i < ftl->md.n; i++) {
		const struct ftl_delta *e = &ftl->md.ent[i];
		u32 tree;

		if (e->type == FTL_D_TOUCH)
			continue;
		ret = ftl_btree_lookup(ftl, e->lba, &tree);
		if (ret)
			goto out;
		if (tree != FTL_PPA_NONE)
			cnt[ftl_ppa_blk(ftl, tree)]--;
		if (e->type == FTL_D_PUT)
			cnt[ftl_ppa_blk(ftl, e->ppa)]++;
	}
	for (i = 0; i < ftl->nr_ec_pages; i++)
		cnt[ftl_ppa_blk(ftl, ftl->ec_ppa[i])]++;
	for (i = 0; i < ftl->geo.nblocks; i++) {
		bool bf = (ftl->bmap_free[i >> 5] & (1U << (i & 31U))) != 0;
		bool be = (ftl->bmap_erased[i >> 5] & (1U << (i & 31U))) != 0;
		bool bc = (ftl->bmap_closed[i >> 5] & (1U << (i & 31U))) != 0;

		if (cnt[i] != ftl->bi[i].valid) {
			if (bad < 8)
				pr_err("block %u: counted %u, tracked %u (state %u kind %u)\n",
				       i, cnt[i], ftl->bi[i].valid, ftl->bi[i].state,
				       ftl->bi[i].kind);
			bad++;
		}
		if (bf != (ftl->bi[i].state == FTL_BS_FREE) ||
		    be != (ftl->bi[i].state == FTL_BS_ERASED) ||
		    bc != (ftl->bi[i].state == FTL_BS_CLOSED)) {
			if (bad < 8)
				pr_err("block %u: state bmap mismatch (state %u)\n",
				       i, ftl->bi[i].state);
			bad++;
		}
	}
	/* Also verify the in-RAM flat L2P mirror + L1 presence bitmap against tree + memdelta */
	if (ftl->l2p && ftl->l2p_n) {
		for (i = 0; i < ftl->l2p_n; i++) {
			struct ftl_delta *e = ftl_md_find(&ftl->md, i);
			u32 want = FTL_PPA_NONE;
			bool bset;

			if (e && e->type == FTL_D_PUT) {
				want = e->ppa;
			} else if (e && e->type == FTL_D_TRIM) {
				want = FTL_PPA_NONE;
			} else {
				ret = ftl_btree_lookup(ftl, i, &want);
				if (ret)
					goto out;
			}
			bset = ftl->l2p_bmap &&
			       ((ftl->l2p_bmap[i >> 5] & (1U << (i & 31U))) != 0);
			if (ftl->l2p[i] != want || bset != (want != FTL_PPA_NONE)) {
				if (bad < 8)
					pr_err("l2p[%u]: %#x (bmap %d) != expected %#x\n",
					       i, ftl->l2p[i], bset, want);
				bad++;
			}
		}
	}
	ret = bad;
out:
	ftl_vfree(cnt);
	return ret;
}
