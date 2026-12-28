// SPDX-License-Identifier: GPL-2.0
/*
 * Sector-level data path (Format v4):
 *
 * - Multi-page write batching (up to FTL_WRITE_BATCH_MAX pages per program,
 *   hitting apple_mtd's batched apple_ppn_program()).
 * - Multi-page read batching (up to FTL_BATCH_PAGES consecutive pages per
 *   read, hitting apple_mtd's dual-bus concurrent CDMA apple_ppn_read_batch()).
 * - Adaptive sub-page LZ4 packing (FTL_CST_USER / FTL_CST_GC, up to 16
 *   compressed 4 KiB sectors per 16 KiB FTL_MAGIC_CDATA page).
 * - Compressed inline log flush (FTL_LOG_COMP_INLINE: packs multiple dirty
 *   sectors LZ4-compressed into one 16 KiB log page for 1-program fsyncs).
 * - Exact 2-bit per-LBA heat table + Hot/Cold dual user streams + H2FMI
 *   dual-bus twin-block striping (blk & 1).
 * - Zero-page elision (all-zero writes become trims / no-ops).
 */
#include "ftl_core.h"

/* ---- staging stream search & drop helpers -------------------------------- */

static int stream_find(const struct ftl_stream *s, u32 lba)
{
	u32 i;

	if (!s->nslots || lba < s->min_lba || lba > s->max_lba)
		return -1;
	for (i = 0; i < s->nslots; i++)
		if (s->slot[i].lba == lba)
			return (int)i;
	return -1;
}

static void cstream_page_reset(struct ftl_cpage *cp)
{
	cp->nslots = 0;
	cp->data_off = FTL_CDATA_HDR_SIZE;
	cp->min_lba = U32_MAX;
	cp->max_lba = 0;
}

static void cstream_reset_staged(struct ftl_cstream *cs)
{
	cs->cur_pg = 0;
	cs->nslots = 0;
	cs->min_lba = U32_MAX;
	cs->max_lba = 0;
	cstream_page_reset(&cs->pg[0]);
}

static bool cstream_find(const struct ftl_cstream *cs, u32 lba,
			 u32 *pg_out, u32 *sl_out)
{
	u32 p, i;

	if (!cs->nslots || lba < cs->min_lba || lba > cs->max_lba)
		return false;
	for (p = 0; p <= cs->cur_pg; p++) {
		const struct ftl_cpage *cp = &cs->pg[p];

		if (!cp->nslots || lba < cp->min_lba || lba > cp->max_lba)
			continue;
		for (i = 0; i < cp->nslots; i++) {
			if (cp->lba[i] == lba) {
				if (pg_out)
					*pg_out = p;
				if (sl_out)
					*sl_out = i;
				return true;
			}
		}
	}
	return false;
}

static void stream_drop_slot(struct ftl_stream *s, u32 sec, int idx)
{
	if (idx < 0 || (u32)idx >= s->nslots)
		return;
	s->nslots--;
	if (!s->nslots) {
		s->min_lba = U32_MAX;
		s->max_lba = 0;
		return;
	}
	if ((u32)idx != s->nslots) {
		s->slot[idx] = s->slot[s->nslots];
		memcpy(s->buf + (size_t)idx * sec,
		       s->buf + (size_t)s->nslots * sec, sec);
	}
}

/* Remove any staged copy of @lba from all user streams except @keep_sid. */
static void user_streams_drop(struct ftl *ftl, u32 lba, int keep_sid,
			      bool keep_cst)
{
	static const int usids[] = { FTL_ST_USER, FTL_ST_COLD, FTL_ST_COLD_B };
	u32 sec = ftl->geo.sec_size;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(usids); i++) {
		int sid = usids[i];
		int idx;

		if (sid == keep_sid)
			continue;
		idx = stream_find(&ftl->st[sid], lba);
		if (idx >= 0)
			stream_drop_slot(&ftl->st[sid], sec, idx);
	}
	if (!keep_cst && ftl->cmax_slots) {
		struct ftl_cstream *cs = &ftl->cst[FTL_CST_USER];
		u32 p, sl;

		if (cstream_find(cs, lba, &p, &sl))
			cs->pg[p].lba[sl] = FTL_LBA_NONE;
	}
}

/* Read @lba from any active user staging buffer (raw or compressed). */
static bool user_streams_read(const struct ftl *ftl, u32 lba, void *dst)
{
	static const int usids[] = { FTL_ST_USER, FTL_ST_COLD, FTL_ST_COLD_B };
	u32 sec = ftl->geo.sec_size;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(usids); i++) {
		const struct ftl_stream *s = &ftl->st[usids[i]];
		int idx = stream_find(s, lba);

		if (idx >= 0) {
			memcpy(dst, s->buf + (size_t)idx * sec, sec);
			return true;
		}
	}
	if (ftl->cmax_slots) {
		const struct ftl_cstream *cs = &ftl->cst[FTL_CST_USER];
		u32 p, sl;

		if (cstream_find(cs, lba, &p, &sl)) {
			const struct ftl_cpage *cp = &cs->pg[p];
			const u8 *pbuf = cs->buf + (size_t)p * ftl->geo.page_size;
			u32 clen;
			u8 codec;

			if (ftl_codec_entry_ok(cp->sl_len[sl], sec, &clen, &codec) &&
			    ftl_decode_sector_codec(sec, pbuf + cp->sl_off[sl],
						    clen, codec, dst) == 0)
				return true;
		}
	}
	return false;
}

static bool user_streams_have(const struct ftl *ftl, u32 lba)
{
	if (stream_find(&ftl->st[FTL_ST_USER], lba) >= 0)
		return true;
	if (ftl->st[FTL_ST_COLD].nslots &&
	    stream_find(&ftl->st[FTL_ST_COLD], lba) >= 0)
		return true;
	if (ftl->st[FTL_ST_COLD_B].nslots &&
	    stream_find(&ftl->st[FTL_ST_COLD_B], lba) >= 0)
		return true;
	if (ftl->cmax_slots && ftl->cst[FTL_CST_USER].nslots &&
	    cstream_find(&ftl->cst[FTL_CST_USER], lba, NULL, NULL))
		return true;
	return false;
}

static bool user_streams_overlap(const struct ftl *ftl, u32 lo, u32 hi)
{
	static const int usids[] = { FTL_ST_USER, FTL_ST_COLD, FTL_ST_COLD_B };
	u32 i;

	for (i = 0; i < ARRAY_SIZE(usids); i++) {
		const struct ftl_stream *s = &ftl->st[usids[i]];

		if (s->nslots && s->min_lba <= hi && s->max_lba >= lo)
			return true;
	}
	if (ftl->cmax_slots) {
		const struct ftl_cstream *cs = &ftl->cst[FTL_CST_USER];

		if (cs->nslots && cs->min_lba <= hi && cs->max_lba >= lo)
			return true;
	}
	return false;
}

bool ftl_stream_pending(const struct ftl *ftl)
{
	int i;

	for (i = 0; i < FTL_NR_STREAMS; i++)
		if (ftl->st[i].nslots)
			return true;
	for (i = 0; i < FTL_NR_CSTREAMS; i++)
		if (ftl->cst[i].nslots)
			return true;
	return false;
}

/* ---- 2-bit per-LBA frequency-decayed heat table (11 KiB on iPad) --------- */

static inline u8 heat_get(const struct ftl *ftl, u32 lba)
{
	if (!ftl->heat || lba >= ftl->l2p_n)
		return 0;
	return (ftl->heat[lba >> 2] >> ((lba & 3U) * 2U)) & 3U;
}

static inline void heat_bump(struct ftl *ftl, u32 lba)
{
	u32 sh;
	u8 cur;

	if (!ftl->heat || lba >= ftl->l2p_n)
		return;
	sh = (lba & 3U) * 2U;
	cur = (ftl->heat[lba >> 2] >> sh) & 3U;
	if (cur < 3U)
		ftl->heat[lba >> 2] = (u8)((ftl->heat[lba >> 2] & ~(3U << sh)) |
					   ((cur + 1U) << sh));
	if (++ftl->heat_writes >= ftl->user_sectors) {
		size_t bytes = DIV_ROUND_UP(ftl->l2p_n, 4);
		size_t i;

		ftl->heat_writes = 0;
		for (i = 0; i < bytes; i++)
			ftl->heat[i] = (u8)((ftl->heat[i] >> 1) & 0x55U);
	}
}

/* ---- Memgraph compact compressed inline arena (512 slots in 256 KiB) ----- */

static inline u32 ic_hslot(u32 ppa)
{
	return ((ppa * 0x9e3779b1U) >> 22) & FTL_IC_HMASK;
}

void ftl_ic_reset(struct ftl *ftl)
{
	u32 i;

	if (!ftl->ic_ppa)
		return;
	memset(ftl->ic_hash, 0, sizeof(u32) * FTL_IC_HSIZE);
	for (i = 0; i < FTL_IC_SLOTS; i++) {
		ftl->ic_ppa[i] = FTL_PPA_NONE;
		ftl->ic_off[i] = 0;
		ftl->ic_len[i] = 0;
		ftl->ic_free[i] = (u16)(FTL_IC_SLOTS - 1 - i);
	}
	ftl->ic_nfree = FTL_IC_SLOTS;
	ftl->ic_arena_pos = 0;
}

void ftl_ic_invalidate(struct ftl *ftl, u32 ppa)
{
	u32 h, cur, next;

	if (!ftl->ic_ppa)
		return;
	h = ic_hslot(ppa);
	while (ftl->ic_hash[h]) {
		u32 idx = ftl->ic_hash[h] - 1;

		if (ftl->ic_ppa[idx] == ppa) {
			ftl->ic_ppa[idx] = FTL_PPA_NONE;
			ftl->ic_len[idx] = 0;
			ftl->ic_free[ftl->ic_nfree++] = (u16)idx;
			/* Backward-shift deletion preserves probe chains */
			cur = h;
			next = (cur + 1) & FTL_IC_HMASK;
			while (ftl->ic_hash[next]) {
				u32 nidx = ftl->ic_hash[next] - 1;
				u32 ideal = ic_hslot(ftl->ic_ppa[nidx]);

				if (((cur - ideal) & FTL_IC_HMASK) <
				    ((next - ideal) & FTL_IC_HMASK)) {
					ftl->ic_hash[cur] = ftl->ic_hash[next];
					cur = next;
				}
				next = (next + 1) & FTL_IC_HMASK;
			}
			ftl->ic_hash[cur] = 0;
			return;
		}
		h = (h + 1) & FTL_IC_HMASK;
	}
}

static void ic_insert_blob(struct ftl *ftl, u32 ppa, const u8 *blob,
			   u32 clen, u8 codec)
{
	u32 sec = ftl->geo.sec_size;
	u32 h, idx;

	if (!ftl->ic_ppa || !ftl->ic_nfree || !clen || clen > sec)
		return;
	if (ftl->ic_arena_pos + clen > ftl->ic_arena_size)
		return;

	h = ic_hslot(ppa);
	while (ftl->ic_hash[h]) {
		idx = ftl->ic_hash[h] - 1;
		if (ftl->ic_ppa[idx] == ppa) {
			ftl->ic_off[idx] = ftl->ic_arena_pos;
			ftl->ic_len[idx] = ftl_pack_clen(clen, codec);
			memcpy(ftl->ic_data + ftl->ic_arena_pos, blob, clen);
			ftl->ic_arena_pos += clen;
			if (clen < sec)
				ftl->stats.ic_arena_saved += sec - clen;
			return;
		}
		h = (h + 1) & FTL_IC_HMASK;
	}
	idx = ftl->ic_free[--ftl->ic_nfree];
	ftl->ic_ppa[idx] = ppa;
	ftl->ic_off[idx] = ftl->ic_arena_pos;
	ftl->ic_len[idx] = ftl_pack_clen(clen, codec);
	ftl->ic_hash[h] = idx + 1;
	memcpy(ftl->ic_data + ftl->ic_arena_pos, blob, clen);
	ftl->ic_arena_pos += clen;
	if (clen < sec)
		ftl->stats.ic_arena_saved += sec - clen;
}

static void ic_insert(struct ftl *ftl, u32 ppa, const void *src)
{
	u32 sec = ftl->geo.sec_size;
	u32 clen = sec;
	u8 codec = FTL_CODEC_RAW;
	const u8 *blob = src;

	if (!ftl->ic_ppa || !ftl->ic_nfree)
		return;
	/* FalkorDB adaptive threshold: always run ultra-fast CONST/ZTRIM (~2 us),
	 * only invoke full LZ4 inside ic_insert() once the arena passes 50% fill. */
	if ((ftl->par.cascade_codec || ftl->lz4_work) && ftl->comp_tmp) {
		u32 max_c = sec - (sec >> 3);
		void *use_lz4 = (ftl->ic_arena_pos >= (ftl->ic_arena_size >> 1)) ?
				ftl->lz4_work : NULL;

		if (ftl_encode_sector_cascade(sec, ftl->par.cascade_codec, src,
					      ftl->comp_tmp, max_c,
					      use_lz4, &clen,
					      &codec) == 0) {
			blob = ftl->comp_tmp;
		} else {
			clen = sec;
			codec = FTL_CODEC_RAW;
			blob = src;
		}
	}
	ic_insert_blob(ftl, ppa, blob, clen, codec);
}

static int ic_find_ro(const struct ftl *ftl, u32 ppa)
{
	u32 h;

	if (!ftl->ic_ppa)
		return -1;
	h = ic_hslot(ppa);
	while (ftl->ic_hash[h]) {
		u32 idx = ftl->ic_hash[h] - 1;

		if (ftl->ic_ppa[idx] == ppa)
			return (int)idx;
		h = (h + 1) & FTL_IC_HMASK;
	}
	return -1;
}

static bool ic_read_idx(const struct ftl *ftl, int idx, void *dst)
{
	u32 sec = ftl->geo.sec_size, clen;
	u8 codec;

	if (idx < 0 || !ftl_codec_entry_ok(ftl->ic_len[idx], sec, &clen, &codec))
		return false;
	return ftl_decode_sector_codec(sec, ftl->ic_data + ftl->ic_off[idx],
				       clen, codec, dst) == 0;
}

static bool ic_read(const struct ftl *ftl, u32 ppa, void *dst)
{
	int idx = ic_find_ro(ftl, ppa);

	if (idx < 0)
		return false;
	return ic_read_idx(ftl, idx, dst);
}

static u32 log_live_sectors(const struct ftl *ftl)
{
	u32 i, sum = 0;

	for (i = 0; i < ftl->log.nblocks; i++)
		sum += ftl->bi[ftl->log.blocks[i]].valid;
	return sum;
}

static u32 inline_live_cap(const struct ftl *ftl)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 blks = ftl->reserve > 5 ? 2 : 1;
	u32 cap = blks * (g->ppb - 1) * g->spp;

	if (ftl->ic_ppa && cap > FTL_IC_SLOTS)
		cap = FTL_IC_SLOTS;
	return cap;
}

bool ftl_need_commit(const struct ftl *ftl)
{
	return ftl->md.n >= ftl->md_hiwat || ftl->log.need_commit ||
	       ftl->log.nblocks >= ftl->par.log_max_blocks ||
	       (ftl->par.inline_defer &&
		log_live_sectors(ftl) >= inline_live_cap(ftl));
}

/* ---- 8-slot Clock scan-resistant compressed-page cache (128 KiB) --------- */

/* ---- Hash-indexed Clock scan-resistant page cache ------------------------ */

static inline u32 cc_hslot(const struct ftl *ftl, u32 page)
{
	return ((page * 0x9e3779b1U) >> 16) & ftl->cc_hmask;
}

static void cc_hash_del(struct ftl *ftl, u32 page)
{
	u32 h, cur, next, mask = ftl->cc_hmask;

	if (!ftl->cc_hash || page == FTL_PPA_NONE)
		return;
	h = cc_hslot(ftl, page);
	while (ftl->cc_hash[h]) {
		u32 idx = ftl->cc_hash[h] - 1;

		if (ftl->cc[idx].page == page) {
			cur = h;
			next = (cur + 1) & mask;
			while (ftl->cc_hash[next]) {
				u32 nidx = ftl->cc_hash[next] - 1;
				u32 ideal = cc_hslot(ftl, ftl->cc[nidx].page);

				if (((cur - ideal) & mask) < ((next - ideal) & mask)) {
					ftl->cc_hash[cur] = ftl->cc_hash[next];
					cur = next;
				}
				next = (next + 1) & mask;
			}
			ftl->cc_hash[cur] = 0;
			return;
		}
		h = (h + 1) & mask;
	}
}

static void cc_hash_ins(struct ftl *ftl, u32 page, u32 idx)
{
	u32 h = cc_hslot(ftl, page);

	while (ftl->cc_hash[h])
		h = (h + 1) & ftl->cc_hmask;
	ftl->cc_hash[h] = idx + 1;
}

static int cc_find_slot(const struct ftl *ftl, u32 page)
{
	u32 h;

	if (!ftl->cc || !ftl->cc_hash || page == FTL_PPA_NONE)
		return -1;
	h = cc_hslot(ftl, page);
	while (ftl->cc_hash[h]) {
		u32 idx = ftl->cc_hash[h] - 1;

		if (ftl->cc[idx].page == page)
			return (int)idx;
		h = (h + 1) & ftl->cc_hmask;
	}
	return -1;
}

void ftl_cc_reset(struct ftl *ftl)
{
	u32 i;

	if (!ftl->cc)
		return;
	if (ftl->cc_hash)
		memset(ftl->cc_hash, 0, sizeof(u32) * (ftl->cc_hmask + 1));
	for (i = 0; i < ftl->cc_n; i++) {
		ftl->cc[i].page = FTL_PPA_NONE;
		ftl->cc[i].ref = 0;
	}
	ftl->cc_hand = 0;
}

void ftl_cc_invalidate_page(struct ftl *ftl, u32 page)
{
	int idx = cc_find_slot(ftl, page);

	if (idx < 0)
		return;
	cc_hash_del(ftl, page);
	ftl->cc[idx].page = FTL_PPA_NONE;
	ftl->cc[idx].ref = 0;
}

void ftl_cc_invalidate_blk(struct ftl *ftl, u32 blk)
{
	u32 i, ppb = ftl->geo.ppb;

	if (!ftl->cc)
		return;
	for (i = 0; i < ftl->cc_n; i++) {
		if (ftl->cc[i].page != FTL_PPA_NONE &&
		    ftl->cc[i].page / ppb == blk) {
			cc_hash_del(ftl, ftl->cc[i].page);
			ftl->cc[i].page = FTL_PPA_NONE;
			ftl->cc[i].ref = 0;
		}
	}
}

static const u8 *cc_lookup_ro(const struct ftl *ftl, u32 page)
{
	int idx = cc_find_slot(ftl, page);

	if (idx < 0 || !ftl->cc[idx].data)
		return NULL;
	return ftl->cc[idx].data;
}

static const u8 *cc_lookup(struct ftl *ftl, u32 page)
{
	int idx = cc_find_slot(ftl, page);

	if (idx < 0 || !ftl->cc[idx].data)
		return NULL;
	if (ftl->cc[idx].ref < 2)
		ftl->cc[idx].ref = 1;
	ftl->stats.cc_hit++;
	return ftl->cc[idx].data;
}

const u8 *ftl_cc_lookup_pin(struct ftl *ftl, u32 page, u32 *slot_out)
{
	int idx = cc_find_slot(ftl, page);

	if (idx < 0 || !ftl->cc[idx].data)
		return NULL;
	ftl->cc[idx].ref = 2;
	ftl->stats.cc_hit++;
	if (slot_out)
		*slot_out = (u32)idx;
	return ftl->cc[idx].data;
}

void ftl_cc_unpin(struct ftl *ftl, u32 slot)
{
	if (ftl->cc && slot < ftl->cc_n && ftl->cc[slot].ref == 2)
		ftl->cc[slot].ref = 1;
}

static int cc_try_grow(struct ftl *ftl)
{
#ifdef __KERNEL__
	u32 i;
	unsigned int order;
	u8 *p;

	if (ftl->cc_used >= ftl->cc_n || ftl->cc_fixed >= ftl->cc_n)
		return -1;
	if (time_before(jiffies, ftl->cc_grow_after))
		return -1;
	if (global_zone_page_state(NR_FREE_PAGES) < (SZ_32M >> PAGE_SHIFT))
		return -1;
	order = get_order(ftl->geo.page_size);
	for (i = ftl->cc_fixed; i < ftl->cc_n; i++) {
		if (ftl->cc[i].data)
			continue;
		p = (u8 *)__get_free_pages(__GFP_RECLAIMABLE | __GFP_NOMEMALLOC |
					   __GFP_NOWARN, order);
		if (!p) {
			ftl->cc_grow_after = jiffies + 10 * HZ;
			return -1;
		}
		mod_node_page_state(page_pgdat(virt_to_page(p)),
				    NR_KERNEL_MISC_RECLAIMABLE, 1L << order);
		ftl->cc[i].data = p;
		ftl->cc[i].dyn = 1;
		ftl->cc[i].page = FTL_PPA_NONE;
		ftl->cc[i].ref = 0;
		ftl->cc_used++;
		return (int)i;
	}
#endif
	return -1;
}

void ftl_cc_insert(struct ftl *ftl, u32 page, const u8 *pg)
{
	int existing, victim = -1;
	u32 tries;

	if (!ftl->cc || !ftl->cc_n || page == FTL_PPA_NONE)
		return;
	existing = cc_find_slot(ftl, page);
	if (existing >= 0) {
		if (ftl->cc[existing].data) {
			memcpy(ftl->cc[existing].data, pg, ftl->geo.page_size);
			if (ftl->cc[existing].ref < 2)
				ftl->cc[existing].ref = 1;
		}
		return;
	}
	/* Prefer an already-allocated empty slot or grow a dynamic slot */
	for (tries = 0; tries < ftl->cc_n; tries++) {
		u32 idx = (ftl->cc_hand + tries) % ftl->cc_n;

		if (ftl->cc[idx].data && ftl->cc[idx].page == FTL_PPA_NONE) {
			victim = (int)idx;
			ftl->cc_hand = (idx + 1) % ftl->cc_n;
			break;
		}
	}
	if (victim < 0)
		victim = cc_try_grow(ftl);
	if (victim < 0) {
		for (tries = 0; tries < 2 * ftl->cc_n + 2; tries++) {
			u32 idx = ftl->cc_hand;

			ftl->cc_hand = (idx + 1) % ftl->cc_n;
			if (!ftl->cc[idx].data || ftl->cc[idx].ref == 2)
				continue;
			if (!ftl->cc[idx].ref) {
				victim = (int)idx;
				break;
			}
			ftl->cc[idx].ref = 0;
		}
	}
	if (victim < 0)
		return;
	if (ftl->cc[victim].page != FTL_PPA_NONE)
		cc_hash_del(ftl, ftl->cc[victim].page);
	memcpy(ftl->cc[victim].data, pg, ftl->geo.page_size);
	ftl->cc[victim].page = page;
	ftl->cc[victim].ref = 1;
	cc_hash_ins(ftl, page, (u32)victim);
}

unsigned long ftl_cc_count_reclaimable(const struct ftl *ftl)
{
	if (!ftl || !ftl->cc || ftl->cc_used <= ftl->cc_fixed)
		return 0;
	return ftl->cc_used - ftl->cc_fixed;
}

unsigned long ftl_cc_shrink(struct ftl *ftl, unsigned long nr_to_scan)
{
	unsigned long freed = 0;
#ifdef __KERNEL__
	u32 i;
	unsigned int order;

	if (!ftl || !ftl->cc || ftl->cc_used <= ftl->cc_fixed)
		return 0;
	order = get_order(ftl->geo.page_size);
	for (i = ftl->cc_fixed; i < ftl->cc_n && freed < nr_to_scan; i++) {
		if (!ftl->cc[i].data || !ftl->cc[i].dyn || ftl->cc[i].ref == 2)
			continue;
		if (ftl->cc[i].page != FTL_PPA_NONE) {
			cc_hash_del(ftl, ftl->cc[i].page);
			ftl->cc[i].page = FTL_PPA_NONE;
		}
		mod_node_page_state(page_pgdat(virt_to_page(ftl->cc[i].data)),
				    NR_KERNEL_MISC_RECLAIMABLE, -(1L << order));
		free_pages((unsigned long)ftl->cc[i].data, order);
		ftl->cc[i].data = NULL;
		ftl->cc[i].dyn = 0;
		ftl->cc[i].ref = 0;
		ftl->cc_used--;
		freed++;
	}
	if (freed)
		ftl->cc_grow_after = jiffies + 10 * HZ;
#else
	(void)ftl;
	(void)nr_to_scan;
#endif
	return freed;
}

/* ---- DuckDB cascading codecs + CDATA / inline-log decoders --------------- */

static void ftl_stat_codec(struct ftl *ftl, u8 codec)
{
	switch (codec) {
	case FTL_CODEC_CONST:
		ftl->stats.codec_const++;
		break;
	case FTL_CODEC_ZTRIM:
		ftl->stats.codec_ztrim++;
		break;
	case FTL_CODEC_LZ4:
		ftl->stats.codec_lz4++;
		break;
	case FTL_CODEC_RAW:
		ftl->stats.codec_raw++;
		break;
	default:
		break;
	}
}

/*
 * Thread-safe DuckDB cascading sector encoder (pure function: uses only
 * caller-supplied @dst and @lz4_work so Core 0 and Core 1 can run it in
 * parallel during morsel write pipelining).
 */
int ftl_encode_sector_cascade(u32 sec, bool cascade, const u8 *src, u8 *dst,
			      u32 dst_cap, void *lz4_work, u32 *out_len,
			      u8 *out_codec)
{
	u32 max_cap = min_t(u32, dst_cap, FTL_CLEN_MASK);
	u32 zt_lead = 0, zt_mid = sec;
	bool zt_ok = false;

	if (!max_cap)
		return -ENOSPC;

	if (cascade) {
		/* 1. Constant-fill 1-byte codec (0x00, 0xff, any repeated byte) */
		if (!memchr_inv(src, src[0], sec)) {
			dst[0] = src[0];
			*out_len = 1;
			*out_codec = FTL_CODEC_CONST;
			return 0;
		}

		/* 2. Zero-trim codec: 32-byte (8-word L1 cache line) unrolled scan */
		if (sec >= 64 &&
		    (get_unaligned_le32(src) == 0 ||
		     get_unaligned_le32(src + sec - 4) == 0)) {
			u32 lead = 0, end = sec, mid;

			while (lead + 32 <= sec &&
			       (get_unaligned_le32(src + lead) |
				get_unaligned_le32(src + lead + 4) |
				get_unaligned_le32(src + lead + 8) |
				get_unaligned_le32(src + lead + 12) |
				get_unaligned_le32(src + lead + 16) |
				get_unaligned_le32(src + lead + 20) |
				get_unaligned_le32(src + lead + 24) |
				get_unaligned_le32(src + lead + 28)) == 0)
				lead += 32;
			while (lead + 4 <= sec && get_unaligned_le32(src + lead) == 0)
				lead += 4;
			while (lead < sec && src[lead] == 0)
				lead++;
			while (end >= lead + 32 &&
			       (get_unaligned_le32(src + end - 32) |
				get_unaligned_le32(src + end - 28) |
				get_unaligned_le32(src + end - 24) |
				get_unaligned_le32(src + end - 20) |
				get_unaligned_le32(src + end - 16) |
				get_unaligned_le32(src + end - 12) |
				get_unaligned_le32(src + end - 8) |
				get_unaligned_le32(src + end - 4)) == 0)
				end -= 32;
			while (end >= lead + 4 && get_unaligned_le32(src + end - 4) == 0)
				end -= 4;
			while (end > lead && src[end - 1] == 0)
				end--;
			mid = end - lead;
			if (mid > 0 && 2U + mid <= max_cap && mid < sec - (sec >> 3)) {
				zt_lead = lead;
				zt_mid = mid;
				zt_ok = true;
				/* >= 75% zero (<= 1 KiB payload): skip LZ4 completely! */
				if (mid <= (sec >> 2)) {
					put_unaligned_le16((u16)lead, dst);
					memcpy(dst + 2, src + lead, mid);
					*out_len = 2U + mid;
					*out_codec = FTL_CODEC_ZTRIM;
					return 0;
				}
			}
		}
	}

	/* 3. Standard LZ4 block compression */
	if (lz4_work) {
		int clen = ftl_lz4_compress(src, dst, (int)sec, (int)max_cap,
					    lz4_work);
		if (clen > 0 && (!zt_ok || (u32)clen < 2U + zt_mid)) {
			*out_len = (u32)clen;
			*out_codec = FTL_CODEC_LZ4;
			return 0;
		}
	}

	/* 4. Fallback to ZTRIM if LZ4 failed or didn't beat ZTRIM size */
	if (zt_ok) {
		put_unaligned_le16((u16)zt_lead, dst);
		memcpy(dst + 2, src + zt_lead, zt_mid);
		*out_len = 2U + zt_mid;
		*out_codec = FTL_CODEC_ZTRIM;
		return 0;
	}
	return -ENOSPC;
}

int ftl_decode_sector_codec(u32 sec, const u8 *src, u32 clen, u8 codec,
			    void *dst)
{
	int dec;

	switch (codec) {
	case FTL_CODEC_LZ4:
		dec = ftl_lz4_decompress(src, dst, (int)clen, (int)sec);
		return dec == (int)sec ? 0 : -EUCLEAN;
	case FTL_CODEC_CONST:
		if (clen != 1)
			return -EUCLEAN;
		memset(dst, src[0], sec);
		return 0;
	case FTL_CODEC_ZTRIM: {
		u32 lead, mid;

		if (clen < 3 || clen > sec)
			return -EUCLEAN;
		lead = get_unaligned_le16(src);
		mid = clen - 2;
		if (lead > sec || mid > sec - lead)
			return -EUCLEAN;
		if (lead)
			memset(dst, 0, lead);
		memcpy((u8 *)dst + lead, src + 2, mid);
		if (lead + mid < sec)
			memset((u8 *)dst + lead + mid, 0, sec - lead - mid);
		return 0;
	}
	case FTL_CODEC_RAW:
		if (clen != sec)
			return -EUCLEAN;
		memcpy(dst, src, sec);
		return 0;
	default:
		return -EUCLEAN;
	}
}

int ftl_cdata_decode_slot(const struct ftl *ftl, const u8 *pg, u32 slot,
			  void *dst)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 nslots, off, clen;
	u16 raw_clen;
	u8 codec;

	if (get_unaligned_le32(pg + FTL_H_MAGIC) != FTL_MAGIC_CDATA ||
	    get_unaligned_le32(pg + FTL_H_VOL) != ftl->vol_id)
		return -EUCLEAN;
	nslots = get_unaligned_le32(pg + FTL_H_W0) & 0xffffU;
	if (slot >= nslots || nslots > FTL_COMP_MAX_SLOTS)
		return -EUCLEAN;
	off = get_unaligned_le16(pg + FTL_HDR_SIZE + slot * 4);
	raw_clen = get_unaligned_le16(pg + FTL_HDR_SIZE + slot * 4 + 2);
	if (!ftl_codec_entry_ok(raw_clen, g->sec_size, &clen, &codec) ||
	    off < FTL_CDATA_HDR_SIZE || off + clen > g->page_size)
		return -EUCLEAN;
	return ftl_decode_sector_codec(g->sec_size, pg + off, clen, codec, dst);
}

int ftl_log_decode_comp_inline(const struct ftl *ftl, const u8 *pg, u32 nent,
			       u32 k, u32 slot, void *dst)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 tbl_off = FTL_HDR_SIZE + nent * FTL_LOG_ENT_SIZE;
	u32 pay_start = tbl_off + k * 4;
	u32 off, clen;
	u16 raw_clen;
	u8 codec;

	if (slot >= k || k > FTL_COMP_MAX_SLOTS || pay_start > g->page_size)
		return -EUCLEAN;
	off = get_unaligned_le16(pg + tbl_off + slot * 4);
	raw_clen = get_unaligned_le16(pg + tbl_off + slot * 4 + 2);
	if (!ftl_codec_entry_ok(raw_clen, g->sec_size, &clen, &codec) ||
	    off < pay_start || off + clen > g->page_size)
		return -EUCLEAN;
	return ftl_decode_sector_codec(g->sec_size, pg + off, clen, codec, dst);
}

/* ---- raw data streams (multi-page batch capable) ------------------------- */

static bool sid_is_user_stream(int sid)
{
	return sid == FTL_ST_USER || sid == FTL_ST_COLD || sid == FTL_ST_COLD_B;
}

/* Last page of a full data block: the reverse map GC uses. */
static void stream_close_block(struct ftl *ftl, int sid)
{
	struct ftl_stream *s = &ftl->st[sid];
	const struct ftl_geo *g = &ftl->geo;
	u32 n = (g->ppb - 1) * g->spp, i;
	u8 *pg = ftl->pg_a;

	memset(pg, 0, g->page_size);
	ftl_hdr_init(ftl, pg, FTL_MAGIC_SUM, ftl->sb_seq, s->blk, n, (u32)sid);
	for (i = 0; i < n; i++)
		put_unaligned_le32(s->p2l[i], pg + FTL_HDR_SIZE + 4 * i);
	ftl_hdr_seal(ftl, pg);
	if (ftl_nand_prog(ftl, ftl_blk_page(ftl, s->blk, g->ppb - 1), pg) < 0) {
		/* data is intact; GC falls back to a tree walk for this block */
		ftl->stats.prog_fail++;
		ftl->bi[s->blk].flags |= FTL_BF_RETIRE;
	} else {
		ftl->stats.prog_sum++;
	}
	ftl_blk_set_state(ftl, s->blk, FTL_BS_CLOSED);
	s->blk = FTL_BLK_NONE;
}

static int stream_open_block(struct ftl *ftl, int sid, bool reserve)
{
	struct ftl_stream *s = &ftl->st[sid];
	u32 i, n = (ftl->geo.ppb - 1) * ftl->geo.spp;
	int ret;

	if (sid == FTL_ST_WL) {
		ret = ftl_blk_alloc_worn(ftl, FTL_BS_OPEN, FTL_BK_DATA, true, &s->blk);
	} else if (ftl->par.dualbus && sid == FTL_ST_COLD) {
		ret = ftl_blk_alloc_bus(ftl, FTL_BS_OPEN, FTL_BK_DATA, reserve, 0, &s->blk);
	} else if (ftl->par.dualbus && sid == FTL_ST_COLD_B) {
		ret = ftl_blk_alloc_bus(ftl, FTL_BS_OPEN, FTL_BK_DATA, reserve, 1, &s->blk);
	} else {
		ret = ftl_blk_alloc(ftl, FTL_BS_OPEN, FTL_BK_DATA, reserve, &s->blk);
	}
	if (ret) {
		s->blk = FTL_BLK_NONE;
		return ret;
	}
	s->next_page = 0;
	for (i = 0; i < n; i++)
		s->p2l[i] = FTL_LBA_NONE;
	return 0;
}

/* Program @npages contiguous pages from @buf into stream @sid's block. */
static int stream_write_pages(struct ftl *ftl, int sid, bool reserve,
			      const u8 *buf, u32 npages, u32 *pagep)
{
	struct ftl_stream *s = &ftl->st[sid];
	const struct ftl_geo *g = &ftl->geo;
	u32 page, tries = 0;
	int ret;

	for (;;) {
		if (s->blk == FTL_BLK_NONE || s->next_page + npages > g->ppb - 1) {
			if (s->blk != FTL_BLK_NONE)
				stream_close_block(ftl, sid);
			ret = stream_open_block(ftl, sid, reserve);
			if (ret)
				return ret;
		}
		page = ftl_blk_page(ftl, s->blk, s->next_page);
		ret = npages > 1 ? ftl_nand_prog_pages(ftl, page, npages, buf) :
				   ftl_nand_prog(ftl, page, buf);
		if (ret >= 0)
			break;
		ftl->stats.prog_fail++;
		ftl->bi[s->blk].flags |= FTL_BF_RETIRE;
		ftl_blk_set_state(ftl, s->blk, FTL_BS_CLOSED);	/* GC moves what it holds */
		s->blk = FTL_BLK_NONE;
		if (++tries > 4) {
			ftl_set_ro(ftl, ret, "data program");
			return ret;
		}
	}
	if (sid_is_user_stream(sid))
		ftl->stats.prog_data += npages;
	else
		ftl->stats.prog_gc += npages;
	*pagep = page;
	return 0;
}

/*
 * A user stream is about to open a block.  Its caller looked for free ones
 * (ftl_user_space_sid()), but a commit since then has taken what it needs: in a
 * small volume less than a block, with a tree of thousands of leaves a dozen
 * and more.  That must not turn into -ENOSPC for a write while there is enough
 * to collect.  GC may commit too, and it leaves entries in the log page: the
 * caller has to look at both again.  None of GC's buffers is the caller's.
 */
static int user_space_again(struct ftl *ftl)
{
	int ret;

	if (ftl->nfree > ftl->reserve)
		return 0;
	ftl->stats.late_gc++;
	ret = ftl_ensure_free(ftl);
	return ret == -ENOSPC && ftl->nfree > ftl->reserve ? 0 : ret;
}

/* How often a write looks again before it believes that there is no space. */
#define FTL_SPACE_TRIES		16

/* Program up to @max_slots slots from the front of @s and apply mappings. */
static int stream_program_chunk(struct ftl *ftl, int sid, u32 count)
{
	struct ftl_stream *s = &ftl->st[sid];
	const struct ftl_geo *g = &ftl->geo;
	u32 npages = DIV_ROUND_UP(count, g->spp);
	u32 pad_end = npages * g->spp;
	u64 commits = ftl->stats.commits;
	u32 i, page, tries;
	int ret;

	if (!count)
		return 0;
	for (tries = 0; ; tries++) {
		ret = ftl_log_make_room(ftl, count);
		if (ret)
			return ret;
		if (sid == FTL_ST_USER && ftl->stats.commits != commits)
			return 0;	/* it wrote them out; callers look at what is left */
		if (!sid_is_user_stream(sid) || ftl->nfree > ftl->reserve ||
		    (s->blk != FTL_BLK_NONE && s->next_page + npages <= g->ppb - 1) ||
		    tries == FTL_SPACE_TRIES)
			break;
		ret = user_space_again(ftl);
		if (ret)
			return ret;
	}
	for (i = count; i < pad_end; i++)
		memset(s->buf + (size_t)i * g->sec_size, 0, g->sec_size);

	ret = stream_write_pages(ftl, sid, !sid_is_user_stream(sid),
				 s->buf, npages, &page);
	if (ret)
		return ret;

	if (sid_is_user_stream(sid) && ftl->par.ext_log) {
		i = 0;
		while (i < count) {
			u32 lba0 = s->slot[i].lba;
			u32 ppa0 = (ftl_page_ppa(ftl, page + (i / g->spp)) | (i % g->spp));
			u32 run = 1;

			while (i + run < count &&
			       s->slot[i + run].lba == lba0 + run &&
			       (ftl_page_ppa(ftl, page + ((i + run) / g->spp)) |
				((i + run) % g->spp)) == ppa0 + run)
				run++;
			ret = ftl_map_apply_ext(ftl, lba0, ppa0, run,
						FTL_D_PUT, NULL);
			if (ret)
				goto fail;
			for (; run; run--, i++)
				s->p2l[s->next_page * g->spp + i] = s->slot[i].lba;
		}
	} else {
		for (i = 0; i < count; i++) {
			u32 lba = s->slot[i].lba;
			u32 ppa = ftl_page_ppa(ftl, page + (i / g->spp)) | (i % g->spp);
			u32 idx = s->next_page * g->spp + i;

			if (!sid_is_user_stream(sid)) {
				u32 cur;

				/* a newer write or trim since GC read it wins */
				ret = ftl_map_lookup(ftl, lba, &cur);
				if (ret)
					goto fail;
				if (cur != s->slot[i].old_ppa)
					continue;
				ret = ftl_map_update_known(ftl, lba, cur, ppa,
							   FTL_D_PUT, true);
			} else {
				ret = ftl_map_update(ftl, lba, ppa,
						     FTL_D_PUT, true);
			}
			if (ret)
				goto fail;
			s->p2l[idx] = lba;
		}
	}
	s->next_page += npages;
	if (count < s->nslots) {
		u32 rem = s->nslots - count;

		memmove(s->slot, s->slot + count, rem * sizeof(*s->slot));
		memmove(s->buf, s->buf + (size_t)count * g->sec_size,
			(size_t)rem * g->sec_size);
		s->nslots = rem;
	} else {
		s->nslots = 0;
		s->min_lba = U32_MAX;
		s->max_lba = 0;
	}
	if (ftl->par.dualbus && (sid == FTL_ST_COLD || sid == FTL_ST_COLD_B)) {
		ftl->cold_stripe_pgs += (u8)npages;
		if (ftl->cold_stripe_pgs >= FTL_COLD_STRIPE_PAGES) {
			ftl->cold_stripe_pgs = 0;
			ftl->cold_bus ^= 1;
		}
	}
	return 0;
fail:
	/* data is on flash but not mapped: the volume can no longer be trusted */
	ftl_set_ro(ftl, ret, "mapping update");
	return ret;
}

/* Program all staged pages in stream @sid and apply mappings. */
int ftl_stream_program(struct ftl *ftl, int sid)
{
	struct ftl_stream *s = &ftl->st[sid];
	const struct ftl_geo *g = &ftl->geo;
	int ret;

	if (!s->nslots)
		return 0;
	if (ftl->ro)
		return -EROFS;
	while (s->nslots) {
		u32 npages, avail_pgs, chunk;

		if (ftl_need_commit(ftl)) {
			ret = ftl_commit(ftl);
			if (ret)
				return ret;
			if (!s->nslots)
				break;
		}
		npages = DIV_ROUND_UP(s->nslots, g->spp);
		if (s->blk != FTL_BLK_NONE && s->next_page < g->ppb - 1) {
			avail_pgs = (g->ppb - 1) - s->next_page;
			if (avail_pgs < npages)
				chunk = avail_pgs * g->spp;
			else
				chunk = s->nslots;
		} else {
			chunk = s->nslots;
		}
		ret = stream_program_chunk(ftl, sid, chunk);
		if (ret)
			return ret;
	}
	return 0;
}

int ftl_stream_add(struct ftl *ftl, int sid, u32 lba, const void *src,
		   u32 old_ppa)
{
	struct ftl_stream *s = &ftl->st[sid];
	const struct ftl_geo *g = &ftl->geo;
	u32 sec = g->sec_size;
	u32 cap_slots = s->cap_pages * g->spp;
	int i, ret;

	if (sid_is_user_stream(sid)) {
		i = stream_find(s, lba);
		if (i >= 0) {
			memcpy(s->buf + (size_t)i * sec, src, sec);	/* coalesce */
			s->slot[i].logged = false;	/* inline copy is old now */
			return 0;
		}
	}
	if (s->nslots >= cap_slots) {
		ret = ftl_stream_program(ftl, sid);
		if (ret)
			return ret;
	}
	i = (int)s->nslots++;
	s->slot[i].lba = lba;
	s->slot[i].old_ppa = old_ppa;
	s->slot[i].logged = false;
	if (lba < s->min_lba)
		s->min_lba = lba;
	if (lba > s->max_lba)
		s->max_lba = lba;
	memcpy(s->buf + (size_t)i * sec, src, sec);
	if (s->nslots >= cap_slots)
		return ftl_stream_program(ftl, sid);
	return 0;
}

/* ---- compressed sub-page packing streams (FTL_MAGIC_CDATA) --------------- */

static void cstream_close_block(struct ftl *ftl, int csid, u32 lane)
{
	struct ftl_cstream *cs = &ftl->cst[csid];
	const struct ftl_geo *g = &ftl->geo;
	u32 n = (g->ppb - 1) * ftl->cmax_slots, i;
	u32 blk = cs->blk[lane];
	u8 *pg = ftl->pg_a;

	memset(pg, 0, g->page_size);
	ftl_hdr_init(ftl, pg, FTL_MAGIC_SUM, ftl->sb_seq, blk, n,
		     (u32)(FTL_NR_STREAMS + csid));
	for (i = 0; i < n; i++)
		put_unaligned_le32(cs->p2l[lane][i], pg + FTL_HDR_SIZE + 4 * i);
	ftl_hdr_seal(ftl, pg);
	if (ftl_nand_prog(ftl, ftl_blk_page(ftl, blk, g->ppb - 1), pg) < 0) {
		ftl->stats.prog_fail++;
		ftl->bi[blk].flags |= FTL_BF_RETIRE;
	} else {
		ftl->stats.prog_sum++;
	}
	ftl_blk_set_state(ftl, blk, FTL_BS_CLOSED);
	cs->blk[lane] = FTL_BLK_NONE;
}

static int cstream_open_block(struct ftl *ftl, int csid, u32 lane, bool reserve)
{
	struct ftl_cstream *cs = &ftl->cst[csid];
	u32 i, n = (ftl->geo.ppb - 1) * ftl->cmax_slots;
	int ret;

	if (cs->active_lanes == 2) {
		ret = ftl_blk_alloc_bus(ftl, FTL_BS_OPEN, FTL_BK_CDATA,
					reserve, (int)lane, &cs->blk[lane]);
	} else if (ftl->par.dualbus && csid == FTL_CST_USER) {
		ret = ftl_blk_alloc_bus(ftl, FTL_BS_OPEN, FTL_BK_CDATA,
					reserve, cs->lane_toggle, &cs->blk[lane]);
		if (!ret)
			cs->lane_toggle ^= 1;
	} else {
		ret = ftl_blk_alloc(ftl, FTL_BS_OPEN, FTL_BK_CDATA,
				    reserve, &cs->blk[lane]);
	}
	if (ret) {
		cs->blk[lane] = FTL_BLK_NONE;
		return ret;
	}
	cs->next_page[lane] = 0;
	for (i = 0; i < n; i++)
		cs->p2l[lane][i] = FTL_LBA_NONE;
	return 0;
}

int ftl_cstream_program(struct ftl *ftl, int csid)
{
	struct ftl_cstream *cs = &ftl->cst[csid];
	const struct ftl_geo *g = &ftl->geo;
	bool reserve = (csid != FTL_CST_USER);
	u32 p, i, rem = 0, looked = 0;
	int ret;

	if (!cs->nslots)
		return 0;
	if (ftl->ro)
		return -EROFS;

	/* Compact live pages and prepare each page's slot table in-place */
	for (p = 0; p <= cs->cur_pg; p++) {
		struct ftl_cpage *src = &cs->pg[p];
		u32 live_cnt = 0;
		u8 *pbuf;

		for (i = 0; i < src->nslots; i++)
			if (src->lba[i] != FTL_LBA_NONE)
				live_cnt++;
		if (!live_cnt)
			continue;
		if (rem != p) {
			cs->pg[rem] = *src;
			memmove(cs->buf + (size_t)rem * g->page_size,
				cs->buf + (size_t)p * g->page_size,
				g->page_size);
		}
		pbuf = cs->buf + (size_t)rem * g->page_size;
		if (cs->pg[rem].data_off < g->page_size)
			memset(pbuf + cs->pg[rem].data_off, 0,
			       g->page_size - cs->pg[rem].data_off);
		memset(pbuf, 0, FTL_CDATA_HDR_SIZE);
		for (i = 0; i < cs->pg[rem].nslots; i++) {
			put_unaligned_le16(cs->pg[rem].sl_off[i],
					   pbuf + FTL_HDR_SIZE + i * 4);
			put_unaligned_le16(cs->pg[rem].sl_len[i],
					   pbuf + FTL_HDR_SIZE + i * 4 + 2);
		}
		rem++;
	}
	if (!rem) {
		cstream_reset_staged(cs);
		return 0;
	}

	/* Keep cs metadata consistent with compacted pages before any I/O */
	cs->cur_pg = rem - 1;
	cs->nslots = 0;
	for (p = 0; p < rem; p++)
		cs->nslots += cs->pg[p].nslots;

	while (rem > 0) {
		u32 max_blk_pgs = g->ppb - 1;
		u32 lanes = cs->active_lanes;
		u32 max_per_lane[2], used[2];
		u8 p_lane[FTL_WRITE_BATCH_MAX];
		u32 p_off[FTL_WRITE_BATCH_MAX];
		u32 pvec[FTL_WRITE_BATCH_MAX];
		u32 chunk, chunk_slots, l, tries = 0;
		bool open;

		/* If only 1 free block above reserve remains and both twin lanes
		 * would need a fresh open block, gracefully fall back to lane 0. */
		if (lanes == 2 && !reserve) {
			bool need0 = (cs->blk[0] == FTL_BLK_NONE ||
				      cs->next_page[0] >= max_blk_pgs);
			bool need1 = (cs->blk[1] == FTL_BLK_NONE ||
				      cs->next_page[1] >= max_blk_pgs);

			if (need0 && need1 && ftl->nfree <= ftl->reserve + 1)
				lanes = 1;
		}
assign_lanes:
		used[0] = 0;
		used[1] = 0;
		for (l = 0; l < lanes; l++) {
			if (cs->blk[l] != FTL_BLK_NONE &&
			    cs->next_page[l] < max_blk_pgs)
				max_per_lane[l] = max_blk_pgs - cs->next_page[l];
			else
				max_per_lane[l] = max_blk_pgs;
		}
		chunk = 0;
		chunk_slots = 0;
		for (p = 0; p < rem; p++) {
			u8 ln = (lanes == 2) ?
				(u8)((cs->lane_toggle + p) & 1U) : 0;

			if (used[ln] >= max_per_lane[ln])
				break;
			p_lane[p] = ln;
			p_off[p] = used[ln]++;
			chunk_slots += cs->pg[p].nslots;
			chunk++;
		}

		if (ftl_need_commit(ftl) || ftl->md.n + chunk_slots >= ftl->md.max) {
			ret = ftl_commit(ftl);
			if (ret)
				return ret;
			goto assign_lanes;
		}
		{
			u64 commits = ftl->stats.commits;

			ret = ftl_log_make_room(ftl, chunk_slots);
			if (ret)
				return ret;
			if (ftl->stats.commits != commits)
				goto assign_lanes;
		}
		open = false;
		for (l = 0; l < lanes; l++)
			open |= used[l] && (cs->blk[l] == FTL_BLK_NONE ||
					    cs->next_page[l] + used[l] > max_blk_pgs);
		if (!reserve && open && ftl->nfree <= ftl->reserve &&
		    looked < FTL_SPACE_TRIES) {
			ret = user_space_again(ftl);
			if (ret)
				return ret;
			looked++;
			continue;	/* the same pages, all decisions again */
		}
		looked = 0;

		for (;;) {
			for (l = 0; l < lanes; l++) {
				if (!used[l])
					continue;
				if (cs->blk[l] == FTL_BLK_NONE ||
				    cs->next_page[l] + used[l] > max_blk_pgs) {
					if (cs->blk[l] != FTL_BLK_NONE)
						cstream_close_block(ftl, csid, l);
					ret = cstream_open_block(ftl, csid, l,
								 reserve);
					if (ret) {
						if (ret == -ENOSPC && lanes == 2 &&
						    l == 1 &&
						    cs->blk[0] != FTL_BLK_NONE) {
							lanes = 1;
							goto assign_lanes;
						}
						return ret;
					}
				}
			}
			for (p = 0; p < chunk; p++) {
				u8 *pbuf = cs->buf + (size_t)p * g->page_size;
				const struct ftl_cpage *cp = &cs->pg[p];
				u8 ln = p_lane[p];
				u32 blk = cs->blk[ln];

				pvec[p] = ftl_blk_page(ftl, blk,
						       cs->next_page[ln] + p_off[p]);
				ftl_hdr_init(ftl, pbuf, FTL_MAGIC_CDATA,
					     ftl->sb_seq,
					     cp->nslots | (blk << 16),
					     cp->data_off,
					     ftl->par.fast_cksum ? 1U : 0U);
				if (ftl->par.fast_cksum)
					ftl_cdata_seal_fast(ftl, pbuf, cp->data_off);
				else
					ftl_hdr_seal(ftl, pbuf);
			}
			if (chunk > 1) {
				if (used[0] && used[1])
					ret = ftl_nand_prog_pages_vec(ftl, pvec,
								      chunk, cs->buf);
				else
					ret = ftl_nand_prog_pages(ftl, pvec[0],
								  chunk, cs->buf);
			} else {
				ret = ftl_nand_prog(ftl, pvec[0], cs->buf);
			}
			if (ret >= 0)
				break;
			ftl->stats.prog_fail++;
			for (l = 0; l < lanes; l++) {
				if (!used[l] || cs->blk[l] == FTL_BLK_NONE)
					continue;
				ftl->bi[cs->blk[l]].flags |= FTL_BF_RETIRE;
				ftl_blk_set_state(ftl, cs->blk[l], FTL_BS_CLOSED);
				cs->blk[l] = FTL_BLK_NONE;
			}
			if (++tries > 4) {
				ftl_set_ro(ftl, ret, "cdata program");
				return ret;
			}
		}

		if (csid == FTL_CST_USER)
			ftl->stats.prog_data += chunk;
		else
			ftl->stats.prog_gc += chunk;
		ftl->stats.comp_pages += chunk;
		if (ftl->par.fast_cksum)
			ftl->stats.fast_cksum_pages += chunk;

		for (p = 0; p < chunk; p++) {
			const struct ftl_cpage *cp = &cs->pg[p];
			u8 ln = p_lane[p];
			u32 blk = cs->blk[ln];
			u32 ppage = pvec[p];
			u32 p2l_base = (cs->next_page[ln] + p_off[p]) * ftl->cmax_slots;

			ftl->bi[blk].total_slots += cp->nslots;
			if (csid == FTL_CST_USER && ftl->par.ext_log) {
				i = 0;
				while (i < cp->nslots) {
					u32 lba0, ppa0, run = 1;

					if (cp->lba[i] == FTL_LBA_NONE) {
						i++;
						continue;
					}
					lba0 = cp->lba[i];
					ppa0 = ftl_comp_ppa(ppage, i);
					while (i + run < cp->nslots &&
					       cp->lba[i + run] == lba0 + run)
						run++;
					ret = ftl_map_apply_ext(ftl, lba0, ppa0,
								run, FTL_D_PUT,
								NULL);
					if (ret)
						goto fail;
					for (; run; run--, i++)
						cs->p2l[ln][p2l_base + i] = cp->lba[i];
				}
			} else {
				for (i = 0; i < cp->nslots; i++) {
					u32 lba = cp->lba[i];
					u32 ppa = ftl_comp_ppa(ppage, i);

					if (lba == FTL_LBA_NONE)
						continue;
					if (csid != FTL_CST_USER) {
						u32 cur;

						ret = ftl_map_lookup(ftl, lba, &cur);
						if (ret)
							goto fail;
						if (cur != cp->old_ppa[i])
							continue;
						ret = ftl_map_update_known(ftl, lba,
									   cur, ppa,
									   FTL_D_PUT,
									   true);
					} else {
						ret = ftl_map_update(ftl, lba, ppa,
								     FTL_D_PUT, true);
					}
					if (ret)
						goto fail;
					cs->p2l[ln][p2l_base + i] = lba;
				}
			}
		}

		for (l = 0; l < lanes; l++)
			cs->next_page[l] += used[l];
		if (lanes == 2)
			cs->lane_toggle = (u8)((cs->lane_toggle + chunk) & 1U);

		if (chunk < rem) {
			u32 left = rem - chunk;

			memmove(&cs->pg[0], &cs->pg[chunk],
				left * sizeof(cs->pg[0]));
			memmove(cs->buf,
				cs->buf + (size_t)chunk * g->page_size,
				(size_t)left * g->page_size);
			rem = left;
			cs->cur_pg = rem - 1;
			cs->nslots = 0;
			for (p = 0; p < rem; p++)
				cs->nslots += cs->pg[p].nslots;
		} else {
			rem = 0;
		}
	}

	cstream_reset_staged(cs);
	return 0;
fail:
	ftl_set_ro(ftl, ret, "cdata mapping update");
	return ret;
}

int ftl_cstream_add_raw(struct ftl *ftl, int csid, u32 lba, const u8 *cdata,
			u32 clen, u8 codec, u32 old_ppa)
{
	struct ftl_cstream *cs = &ftl->cst[csid];
	const struct ftl_geo *g = &ftl->geo;
	struct ftl_cpage *cp;
	u8 *pbuf;
	u32 idx;
	int ret;

	if (!ftl->cmax_slots || !clen || FTL_CDATA_HDR_SIZE + clen > g->page_size)
		return -EINVAL;
	if (csid == FTL_CST_USER) {
		u32 op, osl;

		if (cstream_find(cs, lba, &op, &osl))
			cs->pg[op].lba[osl] = FTL_LBA_NONE;
	}
	cp = &cs->pg[cs->cur_pg];
	if (cp->nslots >= ftl->cmax_slots || cp->data_off + clen > g->page_size) {
		if (cs->cur_pg + 1 < cs->cap_pages) {
			cs->cur_pg++;
			cp = &cs->pg[cs->cur_pg];
			cstream_page_reset(cp);
		} else {
			ret = ftl_cstream_program(ftl, csid);
			if (ret)
				return ret;
			cp = &cs->pg[cs->cur_pg];
		}
	}
	idx = cp->nslots++;
	cs->nslots++;
	cp->lba[idx] = lba;
	cp->old_ppa[idx] = old_ppa;
	cp->sl_off[idx] = (u16)cp->data_off;
	cp->sl_len[idx] = ftl_pack_clen(clen, codec);
	if (lba < cp->min_lba)
		cp->min_lba = lba;
	if (lba > cp->max_lba)
		cp->max_lba = lba;
	if (lba < cs->min_lba)
		cs->min_lba = lba;
	if (lba > cs->max_lba)
		cs->max_lba = lba;
	pbuf = cs->buf + (size_t)cs->cur_pg * g->page_size;
	memcpy(pbuf + cp->data_off, cdata, clen);
	cp->data_off += clen;
	if (cp->nslots >= ftl->cmax_slots) {
		if (cs->cur_pg + 1 < cs->cap_pages) {
			cs->cur_pg++;
			cstream_page_reset(&cs->pg[cs->cur_pg]);
		} else {
			return ftl_cstream_program(ftl, csid);
		}
	}
	return 0;
}

/* ---- block-layer facing entry points (ftl->lock held) --------------------- */

/*
 * Before the pages staged in @sid (and the sector about to join them) are
 * programmed: room for a new block, unless all of them fit into the open one.
 */
static int ftl_user_space_sid(struct ftl *ftl, int sid)
{
	const struct ftl_stream *s = &ftl->st[sid];
	u32 npages = min_t(u32, DIV_ROUND_UP(s->nslots + 1, ftl->geo.spp),
			   s->cap_pages);

	if (s->blk != FTL_BLK_NONE && s->next_page + npages <= ftl->geo.ppb - 1)
		return 0;
	return ftl_ensure_free(ftl);
}

static int write_raw_sector(struct ftl *ftl, u32 lba, const void *src,
			    bool is_seq_cold, bool hint_hot)
{
	const struct ftl_geo *g = &ftl->geo;
	int sid = FTL_ST_USER, ret;

	/* Hot/Cold + Dual-Bus stream selection */
	if (ftl->par.hotcold && is_seq_cold && !hint_hot &&
	    heat_get(ftl, lba) <= 1 && !ftl_md_find(&ftl->md, lba) &&
	    ftl->nfree > ftl->reserve + 3) {
		sid = (ftl->par.dualbus && ftl->cold_bus) ? FTL_ST_COLD_B :
							    FTL_ST_COLD;
		ftl->stats.cold_writes++;
	} else {
		ftl->stats.hot_writes++;
	}

	user_streams_drop(ftl, lba, sid, false);
	if (ftl->st[sid].nslots + 1 >= ftl->st[sid].cap_pages * g->spp) {
		ret = ftl_user_space_sid(ftl, sid);
		if (ret)
			return ret;
	}
	return ftl_stream_add(ftl, sid, lba, src, FTL_PPA_NONE);
}

static bool cstream_needs_block(const struct ftl *ftl,
				const struct ftl_cstream *cs, u32 npages)
{
	u32 l, per_lane = (cs->active_lanes == 2) ?
			  DIV_ROUND_UP(npages, 2) : npages;

	for (l = 0; l < cs->active_lanes; l++) {
		if (cs->blk[l] == FTL_BLK_NONE ||
		    cs->next_page[l] + per_lane > ftl->geo.ppb - 1)
			return true;
	}
	return false;
}

static int stage_compressed_sector(struct ftl *ftl, u32 lba, const u8 *cdata,
				   u32 clen, u8 codec)
{
	const struct ftl_geo *g = &ftl->geo;
	struct ftl_cstream *cs = &ftl->cst[FTL_CST_USER];
	const struct ftl_cpage *cp = &cs->pg[cs->cur_pg];
	int ret;

	user_streams_drop(ftl, lba, -1, true);
	if (cs->cur_pg + 1 >= cs->cap_pages &&
	    (cp->nslots >= ftl->cmax_slots ||
	     cp->data_off + clen > g->page_size ||
	     cp->nslots + 1 >= ftl->cmax_slots) &&
	    cstream_needs_block(ftl, cs, cs->cap_pages)) {
		ret = ftl_ensure_free(ftl);
		if (ret)
			return ret;
	}
	ftl->stats.comp_secs++;
	ftl->stats.comp_raw_bytes += g->sec_size;
	ftl->stats.comp_bytes += clen;
	ftl_stat_codec(ftl, codec);
	return ftl_cstream_add_raw(ftl, FTL_CST_USER, lba, cdata, clen, codec,
				   FTL_PPA_NONE);
}

static int write_one_sector(struct ftl *ftl, u32 lba, const void *src,
			    bool is_seq_cold, bool hint_hot)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 sec = g->sec_size;
	int ret;

	if (ftl->ro)
		return -EROFS;
	if (lba >= ftl->user_sectors)
		return -EINVAL;
	ftl->stats.user_writes++;

	/* Zero-page elision: all-zero sectors map to unmapped (reads back 0) */
	if (ftl->par.zero_elide && !memchr_inv(src, 0, sec)) {
		u32 cur;

		user_streams_drop(ftl, lba, -1, false);
		ret = ftl_map_lookup(ftl, lba, &cur);
		if (ret)
			return ret;
		ftl->stats.zero_elided++;
		if (cur != FTL_PPA_NONE)
			return ftl_trim(ftl, lba, 1);
		return 0;
	}

	heat_bump(ftl, lba);

	/* Adaptive sub-page cascading codec / LZ4 packing for non-hot/bulk data */
	if (ftl->cmax_slots && ftl->lz4_work && !hint_hot) {
		u32 max_clen = sec - (sec >> 3); /* >= 12.5% savings */
		u32 clen = 0;
		u8 codec = FTL_CODEC_LZ4;

		if (ftl_encode_sector_cascade(sec, ftl->par.cascade_codec, src,
					      ftl->comp_tmp, max_clen,
					      ftl->lz4_work, &clen,
					      &codec) == 0)
			return stage_compressed_sector(ftl, lba, ftl->comp_tmp,
						       clen, codec);
	}
	return write_raw_sector(ftl, lba, src, is_seq_cold, hint_hot);
}

/*
 * Write a sector already pre-encoded on the companion CPU core (morsel write
 * pipelining). If @cdata is NULL the companion core determined it was
 * incompressible; if @cdata is non-NULL and @codec == FTL_CODEC_CONST with
 * cdata[0] == 0 and zero_elide is on, we elide it as a trim in O(1)!
 */
int ftl_write_precompressed(struct ftl *ftl, u32 lba, const u8 *raw,
			    const u8 *cdata, u32 clen, u8 codec,
			    bool is_seq_cold, bool hint_hot)
{
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return -EROFS;
	if (lba >= ftl->user_sectors)
		return -EINVAL;
	ftl->stats.user_writes++;

	if (ftl->par.zero_elide &&
	    ((cdata && codec == FTL_CODEC_CONST && clen == 1 && cdata[0] == 0) ||
	     (!cdata && !memchr_inv(raw, 0, ftl->geo.sec_size)))) {
		u32 cur;

		user_streams_drop(ftl, lba, -1, false);
		ret = ftl_map_lookup(ftl, lba, &cur);
		if (ret)
			return ret;
		ftl->stats.zero_elided++;
		if (cur != FTL_PPA_NONE)
			return ftl_trim(ftl, lba, 1);
		return 0;
	}

	heat_bump(ftl, lba);

	if (cdata && clen && ftl->cmax_slots && !hint_hot)
		return stage_compressed_sector(ftl, lba, cdata, clen, codec);
	return write_raw_sector(ftl, lba, raw, is_seq_cold, hint_hot);
}

int ftl_write_sector(struct ftl *ftl, u32 lba, const void *src)
{
	lockdep_assert_held(&ftl->lock);
	return write_one_sector(ftl, lba, src, false, false);
}

int ftl_write_sectors(struct ftl *ftl, u32 lba, u32 n, const void *src,
		      bool is_seq_cold, bool hint_hot)
{
	const u8 *p = src;
	u32 sec = ftl->geo.sec_size, i;
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (lba >= ftl->user_sectors || n > ftl->user_sectors - lba)
		return -EINVAL;
	if (n >= ftl->geo.spp && !hint_hot)
		is_seq_cold = true;
	for (i = 0; i < n; i++) {
		ret = write_one_sector(ftl, lba + i, p + (size_t)i * sec,
				       is_seq_cold, hint_hot);
		if (ret)
			return ret;
	}
	return 0;
}

/* ---- reads (multi-page batch + compressed sub-page + L2P fast path) ------ */

/* Read a full NAND page into ftl->pg_b, reusing the cached page when possible. */
static int read_data_page_cached(struct ftl *ftl, u32 page)
{
	int ret;

	if (ftl->pg_b_page == page)
		return 0;
	ret = ftl_nand_read(ftl, page, 0, ftl->pg_b, ftl->geo.page_size);
	if (ret < 0)
		return -EIO;
	ftl->pg_b_page = page;
	return 0;
}

/*
 * Scan-resistant Clock lookup/fill for single-page reads.
 * Always reads through DMA-aligned ftl->pg_b and copies into cc.
 */
static int cc_read_page(struct ftl *ftl, u32 page, const u8 **out_pg)
{
	const u8 *hit;
	int ret;

	if (ftl->cc && ftl->cc_n) {
		hit = cc_lookup(ftl, page);
		if (hit) {
			*out_pg = hit;
			return 0;
		}
		ret = read_data_page_cached(ftl, page);
		if (ret < 0)
			return ret;
		ftl_cc_insert(ftl, page, ftl->pg_b);
		ftl->stats.cc_miss++;
		*out_pg = ftl->pg_b;
		return 0;
	}
	ret = read_data_page_cached(ftl, page);
	if (ret < 0)
		return ret;
	*out_pg = ftl->pg_b;
	return 0;
}

static int read_log_inline_sector(struct ftl *ftl, u32 ppa, void *dst)
{
	u32 page = ftl_ppa_page(ftl, ppa);
	int ret;

	if (ic_read(ftl, ppa, dst))
		return 0;
	ret = read_data_page_cached(ftl, page);
	if (ret < 0)
		return -EIO;
	if (ftl_ppa_is_comp(ppa)) {
		u32 w1 = get_unaligned_le32(ftl->pg_b + FTL_H_W1);
		u32 nent = w1 & FTL_LOG_NENT_MASK;
		u32 k = (w1 >> FTL_LOG_INLINE_SHIFT) & FTL_LOG_NINLINE_MASK;

		return ftl_log_decode_comp_inline(ftl, ftl->pg_b, nent, k,
						  ftl_ppa_slot(ftl, ppa), dst);
	}
	memcpy(dst, ftl->pg_b + ftl_ppa_slot(ftl, ppa) * ftl->geo.sec_size,
	       ftl->geo.sec_size);
	return 0;
}

int ftl_read_sector(struct ftl *ftl, u32 lba, void *dst)
{
	u32 sec = ftl->geo.sec_size, ppa;
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (lba >= ftl->user_sectors)
		return -EINVAL;
	ftl->stats.user_reads++;
	if (user_streams_read(ftl, lba, dst))
		return 0;
	ret = ftl_map_lookup(ftl, lba, &ppa);
	if (ret)
		return ret;
	if (ppa == FTL_PPA_NONE) {
		memset(dst, 0, sec);
		return 0;
	}
	if (ftl->bi[ftl_ppa_blk(ftl, ppa)].state == FTL_BS_LOG)
		return read_log_inline_sector(ftl, ppa, dst);
	if (ftl_ppa_is_comp(ppa)) {
		const u8 *cpg;

		ret = cc_read_page(ftl, ftl_ppa_page(ftl, ppa), &cpg);
		if (ret < 0)
			return -EIO;
		return ftl_cdata_decode_slot(ftl, cpg,
					     ftl_ppa_slot(ftl, ppa), dst);
	}
	{
		const u8 *pg;

		ret = cc_read_page(ftl, ftl_ppa_page(ftl, ppa), &pg);
		if (ret < 0)
			return -EIO;
		memcpy(dst, pg + ftl_ppa_slot(ftl, ppa) * sec, sec);
		return 0;
	}
}

/*
 * Direct-sink multi-page extent-aware read (SQLite zero-copy / mmap style):
 *  - Uses O(1) flat L2P mirror when active.
 *  - Coalesces up to FTL_BATCH_PAGES consecutive raw OR compressed NAND pages
 *    into a single ftl_nand_read_pages() call (apple_ppn_read_batch()).
 *  - LZ4-decompresses compressed sectors directly into sink->map_sec() (the
 *    bio page itself!) with zero intermediate bounce buffer or extra memcpy.
 */
static int emit_comp_slot_to_sink(struct ftl *ftl, const u8 *cpg, u32 slot,
				  const struct ftl_read_sink *sink)
{
	u8 *direct = sink->map_sec ? sink->map_sec(sink->ctx) : NULL;
	int ret;

	if (direct) {
		ret = ftl_cdata_decode_slot(ftl, cpg, slot, direct);
		sink->unmap_sec(sink->ctx);
		return ret;
	}
	ret = ftl_cdata_decode_slot(ftl, cpg, slot, ftl->comp_tmp);
	if (ret)
		return ret;
	return sink->copy_out(sink->ctx, ftl->comp_tmp, ftl->geo.sec_size, false);
}

/*
 * Can @lba be read in one batch with compressed sectors before it?  Only from a
 * packed data page: the log keeps compressed sectors too, laid out differently.
 */
static bool in_cdata_page(const struct ftl *ftl, u32 lba)
{
	u32 ppa = ftl->l2p[lba];

	return ppa != FTL_PPA_NONE && ftl_ppa_is_comp(ppa) &&
	       ftl->bi[ftl_ppa_blk(ftl, ppa)].state != FTL_BS_LOG &&
	       !user_streams_have(ftl, lba);
}

/*
 * Where @lba is on the flash, for a read that collects its pages from many
 * requests first: in a data page, or nowhere (FTL_PPA_NONE: zeroes).  False:
 * it is in RAM or in the log, so ftl_read_sectors_sink() has to read it.
 */
bool ftl_read_where(const struct ftl *ftl, u32 lba, u32 *ppa)
{
	if (!ftl->l2p || lba >= ftl->l2p_n || lba >= ftl->user_sectors ||
	    user_streams_have(ftl, lba))
		return false;
	*ppa = ftl->l2p[lba];
	return *ppa == FTL_PPA_NONE ||
	       ftl->bi[ftl_ppa_blk(ftl, *ppa)].state != FTL_BS_LOG;
}

/* One sector out of @pg, the flash page that @ppa is in.  Needs no lock. */
int ftl_read_decode(const struct ftl *ftl, u32 ppa, const u8 *pg, void *dst)
{
	u32 sec = ftl->geo.sec_size;

	if (ftl_ppa_is_comp(ppa))
		return ftl_cdata_decode_slot(ftl, pg, ftl_ppa_slot(ftl, ppa), dst);
	memcpy(dst, pg + ftl_ppa_slot(ftl, ppa) * sec, sec);
	return 0;
}

int ftl_read_sectors_sink(struct ftl *ftl, u32 lba, u32 n,
			  const struct ftl_read_sink *sink)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 sec = g->sec_size;
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (lba >= ftl->user_sectors || n > ftl->user_sectors - lba)
		return -EINVAL;
	while (n) {
		u32 ppa = FTL_PPA_NONE, ext_len = 0, run, j;
		u64 next_key = FTL_KEY_END;

		if (user_streams_have(ftl, lba)) {
			u8 *direct = sink->map_sec ? sink->map_sec(sink->ctx) : NULL;

			if (direct) {
				bool ok = user_streams_read(ftl, lba, direct);

				sink->unmap_sec(sink->ctx);
				if (ok) {
					ftl->stats.user_reads++;
					lba++;
					n--;
					continue;
				}
			} else if (user_streams_read(ftl, lba, ftl->comp_tmp)) {
				ret = sink->copy_out(sink->ctx, ftl->comp_tmp, sec, false);
				if (ret)
					return ret;
				ftl->stats.user_reads++;
				lba++;
				n--;
				continue;
			}
		}
		if (ftl->l2p && lba < ftl->l2p_n) {
			ppa = ftl->l2p[lba];
			if (ppa == FTL_PPA_NONE) {
				/* FalkorDB L1 presence bitmap: skip 32 zeroes per u32 load! */
				u32 skip = ftl_l2p_skip_unmapped(ftl, lba, n);

				if (!skip)
					skip = 1;
				if (skip > 1 && user_streams_overlap(ftl, lba, lba + skip - 1)) {
					u32 k = 1;

					while (k < skip && !user_streams_have(ftl, lba + k))
						k++;
					skip = k;
				}
				ret = sink->copy_out(sink->ctx, NULL, skip * sec, true);
				if (ret)
					return ret;
				ftl->stats.user_reads += skip;
				lba += skip;
				n -= skip;
				continue;
			}
			ext_len = 1;
		} else {
			struct ftl_delta *e = ftl_md_find(&ftl->md, lba);

			if (e && e->type != FTL_D_TOUCH) {
				if (e->type == FTL_D_TRIM) {
					ret = sink->copy_out(sink->ctx, NULL, sec, true);
					if (ret)
						return ret;
					ftl->stats.user_reads++;
					lba++;
					n--;
					continue;
				}
				ppa = e->ppa;
				ext_len = 1;
			} else {
				ret = ftl_btree_lookup_extent(ftl, lba, &ppa,
							      &ext_len, &next_key);
				if (ret)
					return ret;
				if (ppa == FTL_PPA_NONE) {
					u32 skip = n;

					if (next_key < (u64)lba + skip)
						skip = (u32)(next_key - lba);
					if (!skip)
						skip = 1;
					for (j = 0; j < skip; j++) {
						struct ftl_delta *ne;

						if (user_streams_have(ftl, lba + j))
							break;
						ne = ftl_md_find(&ftl->md, lba + j);
						if (ne && ne->type == FTL_D_PUT)
							break;
					}
					if (!j)
						j = 1;
					ret = sink->copy_out(sink->ctx, NULL, j * sec, true);
					if (ret)
						return ret;
					ftl->stats.user_reads += j;
					lba += j;
					n -= j;
					continue;
				}
			}
		}

		/* Log-resident inline sector (raw or compressed) */
		if (ftl->bi[ftl_ppa_blk(ftl, ppa)].state == FTL_BS_LOG) {
			u8 *direct = sink->map_sec ? sink->map_sec(sink->ctx) : NULL;

			if (direct) {
				ret = read_log_inline_sector(ftl, ppa, direct);
				sink->unmap_sec(sink->ctx);
				if (ret)
					return ret;
			} else {
				ret = read_log_inline_sector(ftl, ppa, ftl->comp_tmp);
				if (ret)
					return ret;
				ret = sink->copy_out(sink->ctx, ftl->comp_tmp, sec, false);
				if (ret)
					return ret;
			}
			ftl->stats.user_reads++;
			lba++;
			n--;
			continue;
		}

		/* Compressed sub-page sector(s) (FTL_MAGIC_CDATA) with dual-bus scatter-gather */
		if (ftl_ppa_is_comp(ppa)) {
			if (ftl->rbuf && ftl->rbuf_pages >= 2 &&
			    (ftl->ops->read_pages_vec || ftl->ops->read_pages) &&
			    ftl->l2p && lba < ftl->l2p_n && n >= 2) {
				u32 pg_vec[16];
				u32 pg0 = ftl_ppa_page(ftl, ppa);
				u32 blk0 = pg0 / g->ppb;
				u32 npgs = 1, max_pg = pg0;
				u32 max_span = sink->pipe_cdata_batch ?
					       16U : min_t(u32, 16U, ftl->rbuf_pages);
				bool use_vec = (ftl->ops->read_pages_vec != NULL);
				bool mono = true;
				u32 k = 1;

				pg_vec[0] = pg0;
				while (k < n) {
					u32 npg;

					if (!in_cdata_page(ftl, lba + k))
						break;
					npg = ftl_ppa_page(ftl, ftl->l2p[lba + k]);
					if (use_vec) {
						if (npg != pg_vec[npgs - 1]) {
							u32 m, found = npgs;

							for (m = 0; m < npgs; m++) {
								if (pg_vec[m] == npg) {
									found = m;
									break;
								}
							}
							if (found < npgs) {
								if (npgs > ftl->rbuf_pages)
									break;
								mono = false;
							} else if (npgs < max_span) {
								pg_vec[npgs++] = npg;
							} else {
								break;
							}
						}
					} else {
						if (npg / g->ppb != blk0 ||
						    npg < pg0 || npg >= pg0 + max_span ||
						    npg > max_pg + 1)
							break;
						if (npg < max_pg)
							mono = false;
						if (npg > max_pg) {
							max_pg = npg;
							pg_vec[npgs++] = npg;
						}
					}
					k++;
				}
				if (npgs >= 2) {
					if (sink->pipe_cdata_batch && mono &&
					    (npgs > ftl->rbuf_pages || k >= 16)) {
						ret = sink->pipe_cdata_batch(sink->ctx, ftl,
									     lba, k, pg_vec,
									     npgs);
						if (!ret) {
							ftl->stats.user_reads += k;
							lba += k;
							n -= k;
							continue;
						}
						if (ret != -EAGAIN)
							return ret;
					}
					if (npgs > ftl->rbuf_pages) {
						/* Trim to rbuf_pages if pipeline didn't run */
						npgs = ftl->rbuf_pages;
						k = 0;
						while (k < n) {
							u32 npg, m;
							bool in_vec = false;

							if (!in_cdata_page(ftl, lba + k))
								break;
							npg = ftl_ppa_page(ftl, ftl->l2p[lba + k]);
							for (m = 0; m < npgs; m++) {
								if (pg_vec[m] == npg) {
									in_vec = true;
									break;
								}
							}
							if (!in_vec)
								break;
							k++;
						}
					}
					ret = use_vec ?
					      ftl_nand_read_pages_vec(ftl, pg_vec, npgs,
								      ftl->rbuf) :
					      ftl_nand_read_pages(ftl, pg0, npgs,
								  ftl->rbuf);
					if (ret < 0)
						return -EIO;
					{
						u32 p_idx = 0;

						for (j = 0; j < k; j++) {
							u32 np = ftl->l2p[lba + j];
							u32 npg = ftl_ppa_page(ftl, np);
							const u8 *cpg;

							if (pg_vec[p_idx] != npg) {
								u32 m;

								for (m = 0; m < npgs; m++) {
									if (pg_vec[m] == npg) {
										p_idx = m;
										break;
									}
								}
							}
							cpg = ftl->rbuf +
							      (size_t)p_idx * g->page_size;
							ret = emit_comp_slot_to_sink(ftl, cpg,
										     ftl_ppa_slot(ftl, np),
										     sink);
							if (ret)
								return ret;
						}
					}
					memcpy(ftl->pg_b,
					       ftl->rbuf + (size_t)(npgs - 1) * g->page_size,
					       g->page_size);
					ftl->pg_b_page = pg_vec[npgs - 1];
					ftl->stats.user_reads += k;
					lba += k;
					n -= k;
					continue;
				}
			}
			{
				const u8 *cpg;

				ret = cc_read_page(ftl, ftl_ppa_page(ftl, ppa), &cpg);
				if (ret < 0)
					return -EIO;
				ret = emit_comp_slot_to_sink(ftl, cpg,
							     ftl_ppa_slot(ftl, ppa), sink);
				if (ret)
					return ret;
			}
			ftl->stats.user_reads++;
			lba++;
			n--;
			continue;
		}

		/* Multi-page batch read path for contiguous raw NAND pages */
		if (ftl->rbuf && ftl->rbuf_pages >= 2 && ftl->ops->read_pages &&
		    n >= 2 * g->spp && ftl_ppa_slot(ftl, ppa) == 0 &&
		    ftl->l2p && lba < ftl->l2p_n) {
			u32 max_secs = min_t(u32, n, ftl->rbuf_pages * g->spp);
			u32 pg0 = ftl_ppa_page(ftl, ppa);
			u32 blk0 = pg0 / g->ppb;
			u32 k = 1;

			while (k < max_secs) {
				u32 np = ftl->l2p[lba + k];

				if (np != ppa + k || ftl_ppa_is_comp(np) ||
				    ftl_ppa_blk(ftl, np) != blk0 ||
				    user_streams_have(ftl, lba + k))
					break;
				k++;
			}
			if (k >= 2 * g->spp) {
				u32 npgs = k / g->spp;
				u32 secs = npgs * g->spp;

				ret = ftl_nand_read_pages(ftl, pg0, npgs, ftl->rbuf);
				if (ret < 0)
					return -EIO;
				ret = sink->copy_out(sink->ctx, ftl->rbuf,
						     secs * sec, false);
				if (ret)
					return ret;
				ftl->stats.user_reads += secs;
				lba += secs;
				n -= secs;
				continue;
			}
		}

		/* Single raw NAND page coalescing (up to spp sectors) */
		run = min_t(u32, n, g->spp - ftl_ppa_slot(ftl, ppa));
		if (ftl->l2p && lba < ftl->l2p_n) {
			for (j = 1; j < run; j++) {
				if (ftl->l2p[lba + j] != ppa + j ||
				    user_streams_have(ftl, lba + j))
					break;
			}
			run = j;
		} else {
			if (ext_len > 1)
				run = min_t(u32, run, ext_len);
			else
				run = 1;
			for (j = 1; j < run; j++) {
				struct ftl_delta *ne;

				if (user_streams_have(ftl, lba + j))
					break;
				ne = ftl_md_find(&ftl->md, lba + j);
				if (ne && ne->type != FTL_D_TOUCH)
					break;
			}
			run = j;
		}
		{
			const u8 *pg;

			ret = cc_read_page(ftl, ftl_ppa_page(ftl, ppa), &pg);
			if (ret < 0)
				return -EIO;
			ret = sink->copy_out(sink->ctx,
					     pg + ftl_ppa_slot(ftl, ppa) * sec,
					     run * sec, false);
			if (ret)
				return ret;
		}
		ftl->stats.user_reads += run;
		lba += run;
		n -= run;
	}
	return 0;
}

struct flat_sink_ctx {
	u8 *out;
	u32 sec;
};

static int flat_sink_copy(void *ctx, const void *src, u32 bytes, bool zero)
{
	struct flat_sink_ctx *fc = ctx;

	if (zero)
		memset(fc->out, 0, bytes);
	else
		memcpy(fc->out, src, bytes);
	fc->out += bytes;
	return 0;
}

static u8 *flat_sink_map_sec(void *ctx)
{
	struct flat_sink_ctx *fc = ctx;
	u8 *p = fc->out;

	fc->out += fc->sec;
	return p;
}

static void flat_sink_unmap_sec(void *ctx)
{
	(void)ctx;
}

int ftl_read_sectors(struct ftl *ftl, u32 lba, u32 n, void *dst)
{
	struct flat_sink_ctx fc = { .out = dst, .sec = ftl->geo.sec_size };
	const struct ftl_read_sink sink = {
		.ctx = &fc,
		.copy_out = flat_sink_copy,
		.map_sec = flat_sink_map_sec,
		.unmap_sec = flat_sink_unmap_sec,
	};

	return ftl_read_sectors_sink(ftl, lba, n, &sink);
}

/*
 * Memgraph-inspired MVCC lock-free RAM snapshot read:
 * Invoked under down_read(&ftl->mvcc_sem) ONLY while ftl->mvcc_active is true
 * (during ftl_commit() Phase 2 or ftl_pre_erase_one() when l2p[], cc[], ic[],
 * st[], and cst[] are completely immutable). Performs ZERO writes to @ftl and
 * ZERO NAND I/O; returns 0 if all @n sectors were served directly from RAM,
 * or -EAGAIN if any sector requires NAND (leaving @sink completely untouched).
 */
int ftl_read_mvcc_ram(const struct ftl *ftl, u32 lba, u32 n,
		      const struct ftl_read_sink *sink)
{
	u32 sec = ftl->geo.sec_size, i;

	if (!ftl->l2p || lba >= ftl->user_sectors || n > ftl->user_sectors - lba ||
	    lba + n > ftl->l2p_n || !sink->map_sec || !sink->unmap_sec)
		return -EAGAIN;

	/* Pass 1: confirm 100% RAM hit before mutating the caller's bio sink */
	for (i = 0; i < n; i++) {
		u32 ppa;

		if (user_streams_have(ftl, lba + i))
			continue;
		ppa = ftl->l2p[lba + i];
		if (ppa == FTL_PPA_NONE)
			continue;
		if (ftl->bi[ftl_ppa_blk(ftl, ppa)].state == FTL_BS_LOG) {
			if (ic_find_ro(ftl, ppa) < 0)
				return -EAGAIN;
			continue;
		}
		if (ftl_ppa_is_comp(ppa)) {
			if (!cc_lookup_ro(ftl, ftl_ppa_page(ftl, ppa)))
				return -EAGAIN;
			continue;
		}
		return -EAGAIN;
	}

	/* Pass 2: decode every sector directly into bio pages with zero lock wait */
	for (i = 0; i < n; i++) {
		u8 *direct = sink->map_sec(sink->ctx);
		u32 ppa;
		int ret = 0;

		if (!direct)
			return -EIO;
		if (user_streams_have(ftl, lba + i)) {
			if (!user_streams_read(ftl, lba + i, direct))
				ret = -EUCLEAN;
		} else {
			ppa = ftl->l2p[lba + i];
			if (ppa == FTL_PPA_NONE) {
				memset(direct, 0, sec);
			} else if (ftl->bi[ftl_ppa_blk(ftl, ppa)].state == FTL_BS_LOG) {
				if (!ic_read(ftl, ppa, direct))
					ret = -EUCLEAN;
			} else {
				const u8 *cpg = cc_lookup_ro(ftl, ftl_ppa_page(ftl, ppa));

				if (!cpg)
					ret = -EUCLEAN;
				else
					ret = ftl_cdata_decode_slot(ftl, cpg,
								    ftl_ppa_slot(ftl, ppa),
								    direct);
			}
		}
		sink->unmap_sec(sink->ctx);
		if (ret)
			return ret;
	}
	return 0;
}

/* ---- trim (with extent delta log + L2P fast path) ------------------------ */

int ftl_trim(struct ftl *ftl, u32 lba, u32 n)
{
	u32 end;
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return -EROFS;
	if (lba >= ftl->user_sectors || n > ftl->user_sectors - lba)
		return -EINVAL;
	for (end = lba + n; lba < end; ) {
		u32 cur = FTL_PPA_NONE, ext_len = 0;
		u64 next_key = FTL_KEY_END;

		user_streams_drop(ftl, lba, -1, false);
		if (ftl->l2p && lba < ftl->l2p_n) {
			cur = ftl->l2p[lba];
			if (cur == FTL_PPA_NONE) {
				/* FalkorDB L1 presence bitmap + zone-map overlap check */
				u32 skip = ftl_l2p_skip_unmapped(ftl, lba, end - lba);

				if (!skip)
					skip = 1;
				if (skip > 1 && user_streams_overlap(ftl, lba, lba + skip - 1)) {
					u32 k;

					for (k = 1; k < skip; k++)
						user_streams_drop(ftl, lba + k, -1, false);
				}
				ftl->stats.user_trims += skip;
				lba += skip;
				continue;
			}
			if (ftl->par.ext_log) {
				u32 run = 1, max_r = min_t(u32, end - lba, FTL_EXT_LEN_MASK);

				while (run < max_r && ftl->l2p[lba + run] != FTL_PPA_NONE) {
					user_streams_drop(ftl, lba + run, -1, false);
					run++;
				}
				if (ftl_need_commit(ftl) || ftl->md.n + run >= ftl->md.max) {
					ret = ftl_commit(ftl);
					if (ret)
						return ret;
				}
				ret = ftl_map_apply_ext(ftl, lba, 0, run,
							FTL_D_TRIM, NULL);
				if (ret)
					return ret;
				ftl->stats.user_trims += run;
				lba += run;
				continue;
			}
			ftl->stats.user_trims++;
			if (ftl_need_commit(ftl)) {
				ret = ftl_commit(ftl);
				if (ret)
					return ret;
				/* Commit evacuates inline log-resident sectors to new PPAs. */
				cur = ftl->l2p[lba];
				if (cur == FTL_PPA_NONE) {
					lba++;
					continue;
				}
			}
			ret = ftl_map_update_known(ftl, lba, cur, FTL_PPA_NONE,
						   FTL_D_TRIM, true);
			if (ret)
				return ret;
			lba++;
			continue;
		}

		/* Non-L2P fallback path */
		ftl->stats.user_trims++;
		{
			struct ftl_delta *e = ftl_md_find(&ftl->md, lba);

			if (e && e->type != FTL_D_TOUCH) {
				cur = e->type == FTL_D_PUT ? e->ppa : FTL_PPA_NONE;
				if (cur == FTL_PPA_NONE) {
					lba++;
					continue;
				}
				if (ftl_need_commit(ftl)) {
					ret = ftl_commit(ftl);
					if (ret)
						return ret;
					ret = ftl_map_lookup(ftl, lba, &cur);
					if (ret)
						return ret;
					if (cur == FTL_PPA_NONE) {
						lba++;
						continue;
					}
				}
				ret = ftl_map_update_known(ftl, lba, cur, FTL_PPA_NONE,
							   FTL_D_TRIM, true);
				if (ret)
					return ret;
				lba++;
				continue;
			}
		}
		ret = ftl_btree_lookup_extent(ftl, lba, &cur, &ext_len, &next_key);
		if (ret)
			return ret;
		if (cur == FTL_PPA_NONE) {
			u32 limit = next_key < end ? (u32)next_key : end;

			if (!ftl->md.n && !ftl_stream_pending(ftl)) {
				if (limit > lba + 1)
					ftl->stats.user_trims += limit - lba - 1;
				lba = limit;
				continue;
			}
			lba++;
			while (lba < limit) {
				struct ftl_delta *e;

				if (user_streams_have(ftl, lba))
					break;
				e = ftl_md_find(&ftl->md, lba);
				if (e && e->type == FTL_D_PUT)
					break;
				ftl->stats.user_trims++;
				lba++;
			}
			continue;
		}
		while (ext_len && lba < end) {
			u64 commits = ftl->stats.commits;
			u32 old_ppa = cur;

			if (ftl_need_commit(ftl)) {
				ret = ftl_commit(ftl);
				if (ret)
					return ret;
				break;
			}
			ret = ftl_map_update_known(ftl, lba, old_ppa, FTL_PPA_NONE,
						   FTL_D_TRIM, true);
			if (ret)
				return ret;
			lba++;
			cur++;
			ext_len--;
			if (!ext_len || lba >= end)
				break;
			if (user_streams_have(ftl, lba) ||
			    ftl->stats.commits != commits)
				break;
			{
				struct ftl_delta *e = ftl_md_find(&ftl->md, lba);

				if (e && e->type != FTL_D_TOUCH)
					break;
			}
			ftl->stats.user_trims++;
		}
	}
	return 0;
}

/* ---- inline flush (v3 raw + v4 LZ4-compressed inline log flush) ---------- */

enum { FI_DONE, FI_SKIP, FI_REGULAR };

/*
 * Format v4 compressed inline flush: LZ4-compresses all unlogged sectors in
 * FTL_ST_USER (up to 16 sectors = 64 KiB!) into one single 16 KiB log page.
 * Layout in log page:
 *   [header 32B] [log entries: need * 16B] [slot table: k * 4B (le16 off, le16 clen)] [LZ4 blobs...]
 */
static int flush_inline_comp(struct ftl *ftl, u32 k)
{
	struct ftl_stream *s = &ftl->st[FTL_ST_USER];
	struct ftl_log *l = &ftl->log;
	const struct ftl_geo *g = &ftl->geo;
	u32 sec = g->sec_size;
	u32 need_ent = l->nent + (l->need_ckpt_ref && !l->nent) + k + 1;
	u32 tbl_off = FTL_HDR_SIZE + need_ent * FTL_LOG_ENT_SIZE;
	u32 pay_off = tbl_off + k * 4;
	u32 cur_off = pay_off;
	u16 offs[FTL_COMP_MAX_SLOTS], lens[FTL_COMP_MAX_SLOTS];
	u32 i, idx = 0, page, raw_used = 0;
	int ret;

	if (!ftl->par.comp_inline || !ftl->lz4_work || !k || k > FTL_COMP_MAX_SLOTS)
		return FI_REGULAR;
	if (pay_off >= g->page_size)
		return FI_REGULAR;

	/* Dry-pack cascading-codec blobs directly into l->buf[pay_off..page_size] */
	for (i = 0; i < s->nslots; i++) {
		u32 avail, clen = 0;
		u8 codec = FTL_CODEC_LZ4;
		const u8 *src_sec = s->buf + (size_t)i * sec;

		if (s->slot[i].logged)
			continue;
		if (cur_off >= g->page_size) {
			memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
			return FI_REGULAR;
		}
		avail = g->page_size - cur_off;
		if (ftl_encode_sector_cascade(sec, ftl->par.cascade_codec,
					      src_sec, l->buf + cur_off,
					      min_t(u32, avail, sec - 1),
					      ftl->lz4_work, &clen,
					      &codec) == 0) {
			offs[idx] = (u16)cur_off;
			lens[idx] = ftl_pack_clen(clen, codec);
			cur_off += clen;
			idx++;
		} else if (ftl->par.cascade_codec && avail >= sec &&
			   raw_used + 1 < g->spp) {
			/* Mixed compressible + raw tail still fits in ONE log page! */
			memcpy(l->buf + cur_off, src_sec, sec);
			offs[idx] = (u16)cur_off;
			lens[idx] = ftl_pack_clen(sec, FTL_CODEC_RAW);
			cur_off += sec;
			raw_used++;
			idx++;
		} else {
			memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
			return FI_REGULAR;
		}
	}

	/* Only prefer compressed inline over raw inline if k >= spp OR we save space */
	if (k < g->spp && cur_off - pay_off >= k * sec) {
		memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
		return FI_REGULAR;
	}

	ret = ftl_log_reserve_page(ftl, &page);
	if (ret == -ENOSPC) {
		memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
		return FI_REGULAR;
	}
	if (ret) {
		memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
		return ret;
	}

	/* Write slot table */
	for (i = 0; i < k; i++) {
		put_unaligned_le16(offs[i], l->buf + tbl_off + i * 4);
		put_unaligned_le16(lens[i], l->buf + tbl_off + i * 4 + 2);
		ftl_stat_codec(ftl, ftl_unpack_codec(lens[i]));
	}
	idx = 0;
	for (i = 0; i < s->nslots; i++) {
		if (s->slot[i].logged)
			continue;
		ret = ftl_map_update(ftl, s->slot[i].lba,
				     ftl_comp_ppa(page, idx), FTL_D_PUT, true);
		if (ret) {
			ftl_set_ro(ftl, ret, "comp inline mapping update");
			return ret;
		}
		idx++;
	}
	ret = ftl_log_append(ftl, FTL_D_BARRIER, 0, 0, ++ftl->epoch);
	if (ret)
		return ret;
	l->ninline = k;
	l->comp_inline = true;
	ret = ftl_log_sync(ftl);
	if (ret)
		return ret;
	if (ftl->par.inline_defer) {
		if (s->nslots) {
			idx = 0;
			for (i = 0; i < s->nslots; i++) {
				if (s->slot[i].logged)
					continue;
				ic_insert(ftl, ftl_comp_ppa(page, idx),
					  s->buf + (size_t)i * sec);
				idx++;
			}
			s->nslots = 0;
			s->min_lba = U32_MAX;
			s->max_lba = 0;
		}
	} else {
		for (i = 0; i < s->nslots; i++)
			s->slot[i].logged = true;
	}
	return FI_DONE;
}

/*
 * Flush a partial (or multi-sector compressible) user page as inline data of
 * the log page.
 */
static int flush_inline(struct ftl *ftl)
{
	struct ftl_stream *s = &ftl->st[FTL_ST_USER];
	struct ftl_log *l = &ftl->log;
	const struct ftl_geo *g = &ftl->geo;
	u32 i, j, k = 0, room, need, page, base;
	int ret;

	for (i = 0; i < s->nslots; i++)
		k += !s->slot[i].logged;
	if (!k)
		return FI_SKIP;
	if (ftl->par.no_inline || g->spp < 2 || ftl_need_commit(ftl))
		return FI_REGULAR;

	/* Fast path: when k < spp and raw v3 inline already fits in 1 log page,
	 * skip compression CPU completely (same 1 NAND program, ~200 us faster!). */
	if (k < g->spp) {
		room = ((g->spp - k) * g->sec_size - FTL_HDR_SIZE) / FTL_LOG_ENT_SIZE;
		need = l->nent + (l->need_ckpt_ref && !l->nent) + k + 1;
		if (need <= room)
			goto raw_inline;
	}

	/* Try v4/v6 compressed inline flush when k >= spp (saves 1..4 NAND progs!)
	 * or when raw inline ran out of log-entry room. */
	if (ftl->par.comp_inline && k <= FTL_COMP_MAX_SLOTS) {
		ret = flush_inline_comp(ftl, k);
		if (ret != FI_REGULAR)
			return ret;
	}

	/* If write_batch staged full page(s) + partial tail and compressed inline
	 * could not fit all k sectors, program only the full page(s) first so the
	 * 1..(spp-1) partial tail still uses inline flush (saves 1 NAND program!). */
	if (k >= g->spp && (s->nslots % g->spp) != 0 && s->nslots > g->spp) {
		u32 full_slots = (s->nslots / g->spp) * g->spp;

		ret = ftl_user_space_sid(ftl, FTL_ST_USER);
		if (ret)
			return ret;
		/* GC in there may have committed, which writes out what is staged */
		full_slots = (s->nslots / g->spp) * g->spp;
		ret = stream_program_chunk(ftl, FTL_ST_USER, full_slots);
		if (ret)
			return ret;
		k = 0;
		for (i = 0; i < s->nslots; i++)
			k += !s->slot[i].logged;
		if (!k)
			return FI_SKIP;
		if (ftl_need_commit(ftl))
			return FI_REGULAR;
	}

	/* Raw v3 inline flush requires k < spp */
	if (k >= g->spp)
		return FI_REGULAR;
	/* entries must end before the first inline slot */
	room = ((g->spp - k) * g->sec_size - FTL_HDR_SIZE) / FTL_LOG_ENT_SIZE;
	need = l->nent + (l->need_ckpt_ref && !l->nent) + k + 1;
	if (need > room)
		return FI_REGULAR;
raw_inline:
	ret = ftl_log_reserve_page(ftl, &page);
	if (ret == -ENOSPC)
		return FI_REGULAR;
	if (ret)
		return ret;
	base = ftl_page_ppa(ftl, page);
	j = g->spp - k;
	for (i = 0; i < s->nslots; i++) {
		if (s->slot[i].logged)
			continue;
		memcpy(l->buf + (size_t)j * g->sec_size,
		       s->buf + (size_t)i * g->sec_size, g->sec_size);
		ret = ftl_map_update(ftl, s->slot[i].lba, base | j, FTL_D_PUT, true);
		if (ret) {
			ftl_set_ro(ftl, ret, "inline mapping update");
			return ret;
		}
		j++;
	}
	ret = ftl_log_append(ftl, FTL_D_BARRIER, 0, 0, ++ftl->epoch);
	if (ret)
		return ret;
	l->ninline = k;
	l->comp_inline = false;
	ret = ftl_log_sync(ftl);	/* programs @page; on failure: commits */
	if (ret)
		return ret;
	if (ftl->par.inline_defer) {
		if (s->nslots) {
			j = g->spp - k;
			for (i = 0; i < s->nslots; i++) {
				if (s->slot[i].logged)
					continue;
				ic_insert(ftl, base | j,
					  s->buf + (size_t)i * g->sec_size);
				j++;
			}
			s->nslots = 0;
			s->min_lba = U32_MAX;
			s->max_lba = 0;
		}
	} else {
		for (i = 0; i < s->nslots; i++)	/* none left if it committed */
			s->slot[i].logged = true;
	}
	return FI_DONE;
}

/*
 * Unified compressed-inline WAL flush: folds already-compressed live blobs
 * from FTL_CST_USER (pg[0]) together with any unlogged raw sectors from
 * FTL_ST_USER into ONE single 16 KiB FTL_LOG_COMP_INLINE WAL page.
 * Cuts small compressible fsyncs from 2-3 NAND programs down to 1!
 */
static int flush_inline_comp_unified(struct ftl *ftl)
{
	struct ftl_cstream *cs = &ftl->cst[FTL_CST_USER];
	struct ftl_cpage *cp = &cs->pg[0];
	struct ftl_stream *s = &ftl->st[FTL_ST_USER];
	struct ftl_log *l = &ftl->log;
	const struct ftl_geo *g = &ftl->geo;
	u32 sec = g->sec_size;
	u32 k_cst = 0, k_raw = 0, k, i, idx = 0, page, raw_used = 0;
	u32 need_ent, tbl_off, pay_off, cur_off;
	u16 offs[FTL_COMP_MAX_SLOTS], lens[FTL_COMP_MAX_SLOTS];
	bool committed;
	int ret;

	if (!ftl->par.comp_inline || ftl->par.no_inline || !ftl->lz4_work ||
	    g->spp < 2 || ftl_need_commit(ftl) || !ftl->cmax_slots ||
	    !cs->nslots || cs->cur_pg != 0)
		return FI_REGULAR;

	for (i = 0; i < cp->nslots; i++)
		if (cp->lba[i] != FTL_LBA_NONE)
			k_cst++;
	for (i = 0; i < s->nslots; i++)
		if (!s->slot[i].logged)
			k_raw++;
	k = k_cst + k_raw;
	if (!k_cst || k > FTL_COMP_MAX_SLOTS)
		return FI_REGULAR;

	need_ent = l->nent + (l->need_ckpt_ref && !l->nent) + k + 1;
	tbl_off = FTL_HDR_SIZE + need_ent * FTL_LOG_ENT_SIZE;
	pay_off = tbl_off + k * 4;
	if (pay_off >= g->page_size)
		return FI_REGULAR;
	cur_off = pay_off;

	/* 1. Copy already-compressed blobs from FTL_CST_USER (zero recompression) */
	for (i = 0; i < cp->nslots; i++) {
		u32 clen;
		u8 codec;

		if (cp->lba[i] == FTL_LBA_NONE)
			continue;
		if (!ftl_codec_entry_ok(cp->sl_len[i], sec, &clen, &codec) ||
		    cur_off + clen > g->page_size) {
			memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
			return FI_REGULAR;
		}
		memcpy(l->buf + cur_off, cs->buf + cp->sl_off[i], clen);
		offs[idx] = (u16)cur_off;
		lens[idx] = cp->sl_len[i];
		cur_off += clen;
		idx++;
	}

	/* 2. Compress any unlogged FTL_ST_USER sectors into remaining space */
	for (i = 0; i < s->nslots; i++) {
		u32 avail, clen = 0;
		u8 codec = FTL_CODEC_LZ4;
		const u8 *src_sec = s->buf + (size_t)i * sec;

		if (s->slot[i].logged)
			continue;
		if (cur_off >= g->page_size) {
			memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
			return FI_REGULAR;
		}
		avail = g->page_size - cur_off;
		if (ftl_encode_sector_cascade(sec, ftl->par.cascade_codec,
					      src_sec, l->buf + cur_off,
					      min_t(u32, avail, sec - 1),
					      ftl->lz4_work, &clen,
					      &codec) == 0) {
			offs[idx] = (u16)cur_off;
			lens[idx] = ftl_pack_clen(clen, codec);
			cur_off += clen;
			idx++;
		} else if (ftl->par.cascade_codec && avail >= sec &&
			   raw_used + 1 < g->spp) {
			memcpy(l->buf + cur_off, src_sec, sec);
			offs[idx] = (u16)cur_off;
			lens[idx] = ftl_pack_clen(sec, FTL_CODEC_RAW);
			cur_off += sec;
			raw_used++;
			idx++;
		} else {
			memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
			return FI_REGULAR;
		}
	}

	ret = ftl_log_reserve_page(ftl, &page);
	if (ret == -ENOSPC) {
		memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
		return FI_REGULAR;
	}
	if (ret) {
		memset(l->buf + tbl_off, 0, g->page_size - tbl_off);
		return ret;
	}

	for (i = 0; i < k; i++) {
		put_unaligned_le16(offs[i], l->buf + tbl_off + i * 4);
		put_unaligned_le16(lens[i], l->buf + tbl_off + i * 4 + 2);
		if (i >= k_cst)
			ftl_stat_codec(ftl, ftl_unpack_codec(lens[i]));
	}
	idx = 0;
	for (i = 0; i < cp->nslots; i++) {
		if (cp->lba[i] == FTL_LBA_NONE)
			continue;
		ret = ftl_map_update(ftl, cp->lba[i],
				     ftl_comp_ppa(page, idx), FTL_D_PUT, true);
		if (ret) {
			ftl_set_ro(ftl, ret, "unified comp inline mapping update");
			return ret;
		}
		idx++;
	}
	for (i = 0; i < s->nslots; i++) {
		if (s->slot[i].logged)
			continue;
		ret = ftl_map_update(ftl, s->slot[i].lba,
				     ftl_comp_ppa(page, idx), FTL_D_PUT, true);
		if (ret) {
			ftl_set_ro(ftl, ret, "unified comp inline mapping update");
			return ret;
		}
		idx++;
	}
	ret = ftl_log_append(ftl, FTL_D_BARRIER, 0, 0, ++ftl->epoch);
	if (ret)
		return ret;
	l->ninline = k;
	l->comp_inline = true;
	ret = ftl_log_sync(ftl);
	if (ret)
		return ret;

	/* If ftl_log_sync() hit a program failure and committed, md.n is now 0
	 * and ftl_evacuate_log_data() already moved all live sectors out. */
	committed = (ftl->md.n == 0);
	if (!committed && ftl->par.inline_defer) {
		idx = 0;
		for (i = 0; i < cp->nslots; i++) {
			u32 clen;
			u8 codec;

			if (cp->lba[i] == FTL_LBA_NONE)
				continue;
			if (ftl_codec_entry_ok(cp->sl_len[i], sec, &clen, &codec))
				ic_insert_blob(ftl, ftl_comp_ppa(page, idx),
					       cs->buf + cp->sl_off[i], clen, codec);
			idx++;
		}
		if (s->nslots) {
			for (i = 0; i < s->nslots; i++) {
				if (s->slot[i].logged)
					continue;
				ic_insert(ftl, ftl_comp_ppa(page, idx),
					  s->buf + (size_t)i * sec);
				idx++;
			}
			s->nslots = 0;
			s->min_lba = U32_MAX;
			s->max_lba = 0;
		}
	} else if (!committed) {
		for (i = 0; i < s->nslots; i++)
			s->slot[i].logged = true;
	}
	cstream_reset_staged(cs);
	return FI_DONE;
}

/* REQ_PREFLUSH / FUA: everything written so far becomes durable. */
int ftl_flush(struct ftl *ftl)
{
	static const int cold_sids[] = { FTL_ST_COLD, FTL_ST_COLD_B };
	u32 i;
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return ftl->ro_err ? ftl->ro_err : -EROFS;
	ftl->stats.flushes++;

	/* Flush cold/compressed bulk streams first */
	for (i = 0; i < ARRAY_SIZE(cold_sids); i++) {
		int sid = cold_sids[i];

		if (ftl->st[sid].nslots) {
			ret = ftl_user_space_sid(ftl, sid);
			if (ret)
				return ret;
			ret = ftl_stream_program(ftl, sid);
			if (ret)
				return ret;
		}
	}
	if (ftl->cmax_slots && ftl->cst[FTL_CST_USER].nslots) {
		ret = flush_inline_comp_unified(ftl);
		if (ret < 0)
			return ret;
		if (ret == FI_DONE)
			return 0;
	}
	if (ftl->cmax_slots && ftl->cst[FTL_CST_USER].nslots) {
		struct ftl_cstream *cs = &ftl->cst[FTL_CST_USER];

		if (cstream_needs_block(ftl, cs, cs->cur_pg + 1)) {
			ret = ftl_ensure_free(ftl);
			if (ret)
				return ret;
		}
		ret = ftl_cstream_program(ftl, FTL_CST_USER);
		if (ret)
			return ret;
	}

	if (ftl->st[FTL_ST_USER].nslots) {
		ret = flush_inline(ftl);
		if (ret < 0)
			return ret;
		if (ret == FI_DONE)
			return 0;
		if (ret == FI_REGULAR) {
			ret = ftl_user_space_sid(ftl, FTL_ST_USER);
			if (ret)
				return ret;
			ret = ftl_stream_program(ftl, FTL_ST_USER);
			if (ret)
				return ret;
		}
	}
	if (ftl->log.need_commit)
		return ftl_commit(ftl);
	if (!ftl->log.nent)
		return 0;	/* nothing new since the last sync */
	ret = ftl_log_append(ftl, FTL_D_BARRIER, 0, 0, ++ftl->epoch);
	if (ret)
		return ret;
	return ftl_log_sync(ftl);
}

/*
 * SQLite WAL2-inspired cooperative pre-evacuation: moves up to @max_pages
 * full pages of cached log-resident inline sectors into FTL_ST_USER in
 * background slices so a later ftl_commit() has near-zero evacuation work.
 */
int ftl_pre_evacuate_step(struct ftl *ftl, u32 max_pages)
{
	struct ftl_stream *s = &ftl->st[FTL_ST_USER];
	const struct ftl_geo *g = &ftl->geo;
	u32 moved = 0, limit = max_pages * g->spp, i;
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (!ftl->par.inline_defer || !ftl->ic_ppa || ftl->ro || !max_pages)
		return 0;
	if (s->nslots)
		return 0;	/* don't mix with active foreground staging */
	for (i = 0; i < ftl->md.n && moved < limit; i++) {
		const struct ftl_delta *e = &ftl->md.ent[i];

		if (e->type != FTL_D_PUT ||
		    ftl->bi[ftl_ppa_blk(ftl, e->ppa)].state != FTL_BS_LOG)
			continue;
		if (user_streams_have(ftl, e->lba))
			continue;
		if (s->nslots + 1 >= s->cap_pages * g->spp) {
			u64 commits = ftl->stats.commits;

			ret = ftl_user_space_sid(ftl, FTL_ST_USER);
			if (ret)
				return ret;
			if (ftl->stats.commits != commits)
				break;	/* it moved everything; @e is gone */
		}
		if (!ic_read(ftl, e->ppa, ftl->comp_tmp))
			continue;
		ret = ftl_stream_add(ftl, FTL_ST_USER, e->lba, ftl->comp_tmp,
				     FTL_PPA_NONE);
		if (ret)
			return ret;
		moved++;
	}
	if (s->nslots) {
		ret = ftl_user_space_sid(ftl, FTL_ST_USER);
		if (ret)
			return ret;
		ret = ftl_stream_program(ftl, FTL_ST_USER);
		if (ret)
			return ret;
	}
	if (moved)
		ftl->stats.pre_evac_pages += DIV_ROUND_UP(moved, g->spp);
	return 0;
}

static inline bool ftl_bg_should_yield(const struct ftl *ftl)
{
	return ftl->should_yield && ftl->should_yield(ftl->yield_ctx);
}

/*
 * Background work (flush worker): cooperative pre-evacuation, commit at the
 * watermarks, incremental partial-block GC (auto_vacuum=INCREMENTAL), scrub/
 * retired blocks, static wear levelling, and background pre-erase pool.
 * FalkorDB inter-stage yield gate: drops out immediately between stages if a
 * foreground bio arrives so background maintenance never chains into a stall.
 */
int ftl_maintain(struct ftl *ftl, bool idle)
{
	u32 b, rounds;
	int ret = 0;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro || !ftl->mounted)
		return 0;
	if (ftl->par.inline_defer &&
	    log_live_sectors(ftl) >= inline_live_cap(ftl) / 2 &&
	    !ftl_need_commit(ftl)) {
		ret = ftl_pre_evacuate_step(ftl, 2);
		if (ret || ftl_bg_should_yield(ftl))
			return ret;
	}
	if (ftl_need_commit(ftl)) {
		ret = ftl_commit(ftl);
		if (ret || ftl_bg_should_yield(ftl))
			return ret;
	}
	if (ftl->par.inc_gc) {
		if (ftl->gc_cur.active || ftl->nfree <= ftl->reserve + 4) {
			ret = ftl_gc_step(ftl, idle ? 16 : 8);
			if (ret)
				return ret == -ENOSPC ? 0 : ret;
			if (ftl_bg_should_yield(ftl))
				return 0;
		}
	} else {
		for (rounds = 0; rounds < 2 && ftl->nfree <= ftl->reserve + 4; rounds++) {
			ret = ftl_gc_one(ftl);
			if (ret)
				return ret == -ENOSPC ? 0 : ret;
			if (ftl_bg_should_yield(ftl))
				return 0;
		}
	}
	for (b = 0; b < ftl->geo.nblocks; b++) {
		if (ftl->bi[b].state == FTL_BS_CLOSED &&
		    (ftl->bi[b].flags & (FTL_BF_SCRUB | FTL_BF_RETIRE)) &&
		    !(ftl->bi[b].flags & FTL_BF_NOGC)) {
			ret = ftl_gc_block(ftl, b);
			if (ret || ftl_bg_should_yield(ftl))
				return ret;
			break;
		}
	}
	if (!ret && (idle || ftl->wl_erases >= FTL_WL_INTERVAL)) {
		ftl->wl_erases = 0;
		ret = ftl_wear_level(ftl, ftl->par.wl_spread);
		if (ret || ftl_bg_should_yield(ftl))
			return ret;
	}
	if (!ret && idle)
		ftl_pre_erase_one(ftl);
	return ret;
}

/* Write the staged user page(s) during a commit: reserve allowed, no log. */
static int evac_write_pages(struct ftl *ftl)
{
	struct ftl_stream *s = &ftl->st[FTL_ST_USER];
	const struct ftl_geo *g = &ftl->geo;
	int ret;

	while (s->nslots) {
		u32 npages = DIV_ROUND_UP(s->nslots, g->spp);
		u32 chunk = s->nslots, avail_pgs, pad_end, j, page;

		if (s->blk != FTL_BLK_NONE && s->next_page < g->ppb - 1) {
			avail_pgs = (g->ppb - 1) - s->next_page;
			if (avail_pgs < npages) {
				npages = avail_pgs;
				chunk = avail_pgs * g->spp;
			}
		}
		pad_end = npages * g->spp;
		for (j = chunk; j < pad_end; j++)
			memset(s->buf + (size_t)j * g->sec_size, 0, g->sec_size);
		ret = stream_write_pages(ftl, FTL_ST_USER, true, s->buf,
					 npages, &page);
		if (ret)
			return ret;
		for (j = 0; j < chunk; j++) {
			u32 ppa = ftl_page_ppa(ftl, page + (j / g->spp)) | (j % g->spp);

			ret = ftl_map_update_nolog(ftl, s->slot[j].lba, ppa);
			if (ret)
				return ret;
			s->p2l[s->next_page * g->spp + j] = s->slot[j].lba;
		}
		ftl->stats.evac_pages += npages;
		s->next_page += npages;
		if (chunk < s->nslots) {
			u32 rem = s->nslots - chunk;

			memmove(s->slot, s->slot + chunk, rem * sizeof(*s->slot));
			memmove(s->buf, s->buf + (size_t)chunk * g->sec_size,
				(size_t)rem * g->sec_size);
			s->nslots = rem;
		} else {
			s->nslots = 0;
			s->min_lba = U32_MAX;
			s->max_lba = 0;
		}
	}
	return 0;
}

/* Program batched evacuated FTL_MAGIC_CDATA pages across both buses during commit. */
static int evac_write_cpages(struct ftl *ftl)
{
	struct ftl_cstream *cs = &ftl->cst[FTL_CST_USER];
	const struct ftl_geo *g = &ftl->geo;
	u32 rem = 0, p, i;
	int ret;

	for (p = 0; p <= ftl->evac_cur_pg && p < FTL_EVAC_BATCH; p++) {
		struct ftl_cpage *ecp = &ftl->evac_cp[p];
		u8 *buf;

		if (!ecp->nslots)
			continue;
		if (rem != p) {
			ftl->evac_cp[rem] = *ecp;
			memmove(ftl->evac_cbuf + (size_t)rem * g->page_size,
				ftl->evac_cbuf + (size_t)p * g->page_size,
				g->page_size);
		}
		buf = ftl->evac_cbuf + (size_t)rem * g->page_size;
		for (i = 0; i < ftl->evac_cp[rem].nslots; i++) {
			put_unaligned_le16(ftl->evac_cp[rem].sl_off[i],
					   buf + FTL_HDR_SIZE + i * 4);
			put_unaligned_le16(ftl->evac_cp[rem].sl_len[i],
					   buf + FTL_HDR_SIZE + i * 4 + 2);
		}
		if (ftl->evac_cp[rem].nslots < FTL_COMP_MAX_SLOTS)
			memset(buf + FTL_HDR_SIZE + ftl->evac_cp[rem].nslots * 4, 0,
			       (FTL_COMP_MAX_SLOTS - ftl->evac_cp[rem].nslots) * 4);
		if (!ftl->par.fast_cksum && ftl->evac_cp[rem].data_off < g->page_size)
			memset(buf + ftl->evac_cp[rem].data_off, 0,
			       g->page_size - ftl->evac_cp[rem].data_off);
		rem++;
	}
	if (!rem) {
		ftl->evac_cur_pg = 0;
		ftl->evac_cp[0].nslots = 0;
		ftl->evac_cp[0].data_off = FTL_CDATA_HDR_SIZE;
		return 0;
	}

	while (rem > 0) {
		u32 max_blk_pgs = g->ppb - 1;
		u32 lanes = (cs->active_lanes == 2 && cs->p2l[1] &&
			     (cs->blk[1] != FTL_BLK_NONE || ftl->nfree > 6)) ? 2 : 1;
		u32 max_per_lane[2], used[2];
		u8 p_lane[FTL_EVAC_BATCH];
		u32 p_off[FTL_EVAC_BATCH];
		u32 pvec[FTL_EVAC_BATCH];
		u32 chunk, l, tries = 0;

evac_assign_lanes:
		used[0] = 0;
		used[1] = 0;
		for (l = 0; l < lanes; l++) {
			if (cs->blk[l] != FTL_BLK_NONE &&
			    cs->next_page[l] < max_blk_pgs)
				max_per_lane[l] = max_blk_pgs - cs->next_page[l];
			else
				max_per_lane[l] = max_blk_pgs;
		}
		chunk = 0;
		for (p = 0; p < rem; p++) {
			u8 ln = (lanes == 2) ? (u8)((cs->lane_toggle + p) & 1U) : 0;

			if (used[ln] >= max_per_lane[ln])
				break;
			p_lane[p] = ln;
			p_off[p] = used[ln]++;
			chunk++;
		}

		for (;;) {
			for (l = 0; l < lanes; l++) {
				if (!used[l])
					continue;
				if (cs->blk[l] == FTL_BLK_NONE ||
				    cs->next_page[l] + used[l] > max_blk_pgs) {
					if (cs->blk[l] != FTL_BLK_NONE)
						cstream_close_block(ftl, FTL_CST_USER, l);
					ret = cstream_open_block(ftl, FTL_CST_USER, l, true);
					if (ret) {
						if (ret == -ENOSPC && lanes == 2 &&
						    l == 1 && cs->blk[0] != FTL_BLK_NONE) {
							lanes = 1;
							goto evac_assign_lanes;
						}
						return ret;
					}
				}
			}
			for (p = 0; p < chunk; p++) {
				u8 *buf = ftl->evac_cbuf + (size_t)p * g->page_size;
				const struct ftl_cpage *ecp = &ftl->evac_cp[p];
				u8 ln = p_lane[p];
				u32 blk = cs->blk[ln];

				pvec[p] = ftl_blk_page(ftl, blk,
						       cs->next_page[ln] + p_off[p]);
				ftl_hdr_init(ftl, buf, FTL_MAGIC_CDATA, ftl->sb_seq,
					     ecp->nslots | (blk << 16), ecp->data_off,
					     ftl->par.fast_cksum ? 1U : 0U);
				if (ftl->par.fast_cksum)
					ftl_cdata_seal_fast(ftl, buf, ecp->data_off);
				else
					ftl_hdr_seal(ftl, buf);
			}
			if (chunk > 1) {
				if (used[0] && used[1])
					ret = ftl_nand_prog_pages_vec(ftl, pvec, chunk,
								      ftl->evac_cbuf);
				else
					ret = ftl_nand_prog_pages(ftl, pvec[0], chunk,
								  ftl->evac_cbuf);
			} else {
				ret = ftl_nand_prog(ftl, pvec[0], ftl->evac_cbuf);
			}
			if (ret >= 0)
				break;
			ftl->stats.prog_fail++;
			for (l = 0; l < lanes; l++) {
				if (!used[l] || cs->blk[l] == FTL_BLK_NONE)
					continue;
				ftl->bi[cs->blk[l]].flags |= FTL_BF_RETIRE;
				ftl_blk_set_state(ftl, cs->blk[l], FTL_BS_CLOSED);
				cs->blk[l] = FTL_BLK_NONE;
			}
			if (++tries > 4) {
				ftl_set_ro(ftl, ret, "evac cdata program");
				return ret;
			}
		}

		ftl->stats.prog_data += chunk;
		ftl->stats.comp_pages += chunk;
		ftl->stats.evac_pages += chunk;
		if (ftl->par.fast_cksum)
			ftl->stats.fast_cksum_pages += chunk;

		for (p = 0; p < chunk; p++) {
			const struct ftl_cpage *ecp = &ftl->evac_cp[p];
			u8 ln = p_lane[p];
			u32 blk = cs->blk[ln];
			u32 ppage = pvec[p];
			u32 p2l_base = (cs->next_page[ln] + p_off[p]) * ftl->cmax_slots;

			ftl->bi[blk].total_slots += ecp->nslots;
			for (i = 0; i < ecp->nslots; i++) {
				u32 ppa = ftl_comp_ppa(ppage, i);

				ret = ftl_map_update_nolog(ftl, ecp->lba[i], ppa);
				if (ret)
					return ret;
				cs->p2l[ln][p2l_base + i] = ecp->lba[i];
			}
		}
		for (l = 0; l < lanes; l++)
			cs->next_page[l] += used[l];
		if (lanes == 2)
			cs->lane_toggle = (u8)((cs->lane_toggle + chunk) & 1U);

		if (chunk < rem) {
			u32 left = rem - chunk;

			memmove(&ftl->evac_cp[0], &ftl->evac_cp[chunk],
				left * sizeof(ftl->evac_cp[0]));
			memmove(ftl->evac_cbuf,
				ftl->evac_cbuf + (size_t)chunk * g->page_size,
				(size_t)left * g->page_size);
			rem = left;
		} else {
			rem = 0;
		}
	}

	ftl->evac_cur_pg = 0;
	ftl->evac_cp[0].nslots = 0;
	ftl->evac_cp[0].data_off = FTL_CDATA_HDR_SIZE;
	return 0;
}

static int evac_stage_comp(struct ftl *ftl, u32 lba, const u8 *blob,
			   u32 clen, u8 codec)
{
	struct ftl_cpage *ecp = &ftl->evac_cp[ftl->evac_cur_pg];
	const struct ftl_geo *g = &ftl->geo;
	u32 idx;
	int ret;

	if (!ecp->nslots)
		ecp->data_off = FTL_CDATA_HDR_SIZE;
	if (ecp->nslots >= ftl->cmax_slots ||
	    ecp->data_off + clen > g->page_size) {
		if (ftl->evac_cur_pg + 1 < FTL_EVAC_BATCH) {
			ftl->evac_cur_pg++;
			ecp = &ftl->evac_cp[ftl->evac_cur_pg];
			ecp->nslots = 0;
			ecp->data_off = FTL_CDATA_HDR_SIZE;
		} else {
			ret = evac_write_cpages(ftl);
			if (ret)
				return ret;
			ecp = &ftl->evac_cp[0];
		}
	}
	idx = ecp->nslots++;
	ecp->lba[idx] = lba;
	ecp->sl_off[idx] = (u16)ecp->data_off;
	ecp->sl_len[idx] = ftl_pack_clen(clen, codec);
	memcpy(ftl->evac_cbuf + (size_t)ftl->evac_cur_pg * g->page_size + ecp->data_off,
	       blob, clen);
	ecp->data_off += clen;
	return 0;
}

static int evac_stage_raw(struct ftl *ftl, u32 lba, const void *raw,
			  bool use_comp)
{
	struct ftl_stream *s = &ftl->st[FTL_ST_USER];
	const struct ftl_geo *g = &ftl->geo;
	u32 sec = g->sec_size;
	u32 cap_slots = s->cap_pages * g->spp;
	u32 j;
	int ret;

	if (use_comp && ftl->evac_comp_tmp && (ftl->par.cascade_codec || ftl->lz4_work)) {
		u32 clen = 0;
		u8 codec = FTL_CODEC_LZ4;

		if (ftl_encode_sector_cascade(sec, ftl->par.cascade_codec, raw,
					      ftl->evac_comp_tmp, sec - (sec >> 3),
					      ftl->lz4_work, &clen,
					      &codec) == 0)
			return evac_stage_comp(ftl, lba, ftl->evac_comp_tmp, clen,
					       codec);
	}
	if (s->nslots >= cap_slots) {
		ret = evac_write_pages(ftl);
		if (ret)
			return ret;
	}
	j = s->nslots++;
	s->slot[j].lba = lba;
	s->slot[j].old_ppa = FTL_PPA_NONE;
	s->slot[j].logged = false;
	if (lba < s->min_lba)
		s->min_lba = lba;
	if (lba > s->max_lba)
		s->max_lba = lba;
	memcpy(s->buf + (size_t)j * sec, raw, sec);
	return 0;
}

/*
 * Commit, before the sweep: nothing the tree is about to point at may live in
 * a log block, since those are released once the superblock is durable.
 * Caller sorted memdelta by LBA so evacuated sectors pack into contiguous
 * extents automatically.
 *
 * When compression is enabled (v6), already-compressed WAL blobs are copied
 * straight into FTL_BK_CDATA without decompressing/recompressing, cutting
 * fsync-storm commit evacuation pages by ~2x+.
 */
int ftl_evacuate_log_data(struct ftl *ftl)
{
	struct ftl_stream *s = &ftl->st[FTL_ST_USER];
	const struct ftl_geo *g = &ftl->geo;
	u32 sec = g->sec_size;
	u32 cap_slots = s->cap_pages * g->spp;
	bool use_comp = ftl->cmax_slots && ftl->evac_cbuf &&
			ftl->cst[FTL_CST_USER].p2l[0] &&
			(ftl->cst[FTL_CST_USER].blk[0] != FTL_BLK_NONE ||
			 ftl->nfree > 4);
	bool need = false;
	u32 i, cached_page = FTL_PPA_NONE;
	int ret;

	ftl->evac_cur_pg = 0;
	ftl->evac_cp[0].nslots = 0;
	ftl->evac_cp[0].data_off = FTL_CDATA_HDR_SIZE;

	for (i = 0; i < ftl->md.n; i++) {
		const struct ftl_delta *e = &ftl->md.ent[i];
		u32 pg, slot;
		int ic_idx;

		if (e->type != FTL_D_PUT ||
		    ftl->bi[ftl_ppa_blk(ftl, e->ppa)].state != FTL_BS_LOG)
			continue;
		need = true;
		if (stream_find(s, e->lba) >= 0)
			continue;
		if (ftl->cmax_slots && ftl->cst[FTL_CST_USER].nslots) {
			struct ftl_cstream *cs = &ftl->cst[FTL_CST_USER];
			u32 cp_i, sl_i;

			if (cstream_find(cs, e->lba, &cp_i, &sl_i)) {
				struct ftl_cpage *cp = &cs->pg[cp_i];
				const u8 *pbuf = cs->buf + (size_t)cp_i * g->page_size;
				u32 clen;
				u8 codec;

				if (ftl_codec_entry_ok(cp->sl_len[sl_i], sec,
						       &clen, &codec)) {
					if (use_comp && codec != FTL_CODEC_RAW) {
						ret = evac_stage_comp(ftl, e->lba,
								      pbuf + cp->sl_off[sl_i],
								      clen, codec);
						if (ret)
							return ret;
						cp->lba[sl_i] = FTL_LBA_NONE;
						continue;
					}
					if (s->nslots >= cap_slots) {
						ret = evac_write_pages(ftl);
						if (ret)
							return ret;
					}
					if (ftl_decode_sector_codec(sec,
								    pbuf + cp->sl_off[sl_i],
								    clen, codec,
								    s->buf + (size_t)s->nslots * sec) == 0) {
						u32 j = s->nslots++;

						s->slot[j].lba = e->lba;
						s->slot[j].old_ppa = FTL_PPA_NONE;
						s->slot[j].logged = false;
						if (e->lba < s->min_lba)
							s->min_lba = e->lba;
						if (e->lba > s->max_lba)
							s->max_lba = e->lba;
						cp->lba[sl_i] = FTL_LBA_NONE;
						continue;
					}
				}
			}
		}
		ic_idx = ic_find_ro(ftl, e->ppa);
		if (ic_idx >= 0) {
			u32 clen;
			u8 codec;

			if (ftl_codec_entry_ok(ftl->ic_len[ic_idx], sec,
					       &clen, &codec)) {
				const u8 *iblob = ftl->ic_data + ftl->ic_off[ic_idx];

				if (use_comp && codec != FTL_CODEC_RAW) {
					ret = evac_stage_comp(ftl, e->lba, iblob,
							      clen, codec);
					if (ret)
						return ret;
					continue;
				}
				if (codec == FTL_CODEC_RAW && clen == sec) {
					ret = evac_stage_raw(ftl, e->lba, iblob,
							     use_comp);
					if (ret)
						return ret;
					continue;
				}
				if (s->nslots >= cap_slots) {
					ret = evac_write_pages(ftl);
					if (ret)
						return ret;
				}
				if (ftl_decode_sector_codec(sec, iblob, clen, codec,
							    s->buf + (size_t)s->nslots * sec) == 0) {
					u32 j = s->nslots++;

					s->slot[j].lba = e->lba;
					s->slot[j].old_ppa = FTL_PPA_NONE;
					s->slot[j].logged = false;
					if (e->lba < s->min_lba)
						s->min_lba = e->lba;
					if (e->lba > s->max_lba)
						s->max_lba = e->lba;
					continue;
				}
			}
		}
		pg = ftl_ppa_page(ftl, e->ppa);
		slot = ftl_ppa_slot(ftl, e->ppa);
		if (pg != cached_page) {
			ret = ftl_nand_read(ftl, pg, 0, ftl->pg_b, g->page_size);
			if (ret < 0)
				return -EIO;
			cached_page = pg;
		}
		if (ftl_ppa_is_comp(e->ppa)) {
			u32 w1 = get_unaligned_le32(ftl->pg_b + FTL_H_W1);
			u32 nent = w1 & FTL_LOG_NENT_MASK;
			u32 k = (w1 >> FTL_LOG_INLINE_SHIFT) & FTL_LOG_NINLINE_MASK;
			u32 tbl_off = FTL_HDR_SIZE + nent * FTL_LOG_ENT_SIZE;
			u32 pay_start = tbl_off + k * 4;

			if (slot >= k || k > FTL_COMP_MAX_SLOTS ||
			    pay_start > g->page_size)
				return -EUCLEAN;
			if (use_comp) {
				u32 off = get_unaligned_le16(ftl->pg_b + tbl_off + slot * 4);
				u16 raw_clen = get_unaligned_le16(ftl->pg_b + tbl_off + slot * 4 + 2);
				u32 clen;
				u8 codec;

				if (!ftl_codec_entry_ok(raw_clen, sec, &clen, &codec) ||
				    off < pay_start || off + clen > g->page_size)
					return -EUCLEAN;
				if (codec != FTL_CODEC_RAW) {
					ret = evac_stage_comp(ftl, e->lba,
							      ftl->pg_b + off,
							      clen, codec);
					if (ret)
						return ret;
					continue;
				}
				ret = evac_stage_raw(ftl, e->lba, ftl->pg_b + off,
						     use_comp);
				if (ret)
					return ret;
				continue;
			}
			if (s->nslots >= cap_slots) {
				ret = evac_write_pages(ftl);
				if (ret)
					return ret;
			}
			ret = ftl_log_decode_comp_inline(ftl, ftl->pg_b, nent, k,
							 slot,
							 s->buf + (size_t)s->nslots * sec);
			if (ret)
				return ret;
			{
				u32 j = s->nslots++;

				s->slot[j].lba = e->lba;
				s->slot[j].old_ppa = FTL_PPA_NONE;
				s->slot[j].logged = false;
				if (e->lba < s->min_lba)
					s->min_lba = e->lba;
				if (e->lba > s->max_lba)
					s->max_lba = e->lba;
			}
		} else {
			ret = evac_stage_raw(ftl, e->lba,
					     ftl->pg_b + (size_t)slot * sec,
					     use_comp);
			if (ret)
				return ret;
		}
	}
	if (ftl->evac_cur_pg || ftl->evac_cp[0].nslots) {
		ret = evac_write_cpages(ftl);
		if (ret)
			return ret;
	}
	if (need && s->nslots)
		return evac_write_pages(ftl);
	return 0;
}
