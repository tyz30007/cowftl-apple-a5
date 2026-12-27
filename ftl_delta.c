// SPDX-License-Identifier: GPL-2.0
/*
 * The memdelta (bounded RAM delta table) and the on-flash delta log.
 *
 * memdelta holds the newest (lba, ppa, epoch_seq, type) per lba since the last
 * commit. It is a fixed-size open-addressing hash over a dense entry array, so
 * the I/O path never allocates: overwrites and trims of the same lba coalesce
 * in place. At commit the array is sorted by lba and swept into the B-tree.
 *
 * Every mutation is also appended to the delta log: an append-only chain of
 * pages, each with (log_seq, entry_count, prev_log_ppa, next_log_blk, crc32).
 * Mount replays the chain from the superblock's tail while seq and prev match
 * and the CRC holds, so a torn last page simply ends the replay.
 *
 * Valid-sector accounting is exact: an update looks up the mapping it
 * replaces (memdelta first, then the tree) and moves one count from the old
 * block to the new one. GC relies on that to erase a block only at zero.
 * (Mount replays without lookups and counts afterwards, see ftl_mount().)
 */
#include "ftl_core.h"

/* ---- memdelta --------------------------------------------------------------- */

int ftl_md_init(struct ftl_memdelta *md, u32 max)
{
	u32 hsize = 2;

	while (hsize < max * 2)
		hsize <<= 1;
	md->ent = ftl_vzalloc(sizeof(*md->ent) * max);
	md->hash = ftl_vzalloc(sizeof(u32) * hsize);
	if (!md->ent || !md->hash) {
		ftl_md_free(md);
		return -ENOMEM;
	}
	md->max = max;
	md->n = 0;
	md->hmask = hsize - 1;
	md->hshift = 32 - ilog2(hsize);
	return 0;
}

void ftl_md_free(struct ftl_memdelta *md)
{
	ftl_vfree(md->ent);
	ftl_vfree(md->hash);
	md->ent = NULL;
	md->hash = NULL;
}

void ftl_md_reset(struct ftl_memdelta *md)
{
	md->n = 0;
	memset(md->hash, 0, sizeof(u32) * (md->hmask + 1));
}

static u32 md_slot(const struct ftl_memdelta *md, u32 lba)
{
	return (lba * 0x9e3779b1U) >> md->hshift;
}

struct ftl_delta *ftl_md_find(struct ftl_memdelta *md, u32 lba)
{
	u32 h = md_slot(md, lba);

	while (md->hash[h]) {
		struct ftl_delta *e = &md->ent[md->hash[h] - 1];

		if (e->lba == lba)
			return e;
		h = (h + 1) & md->hmask;
	}
	return NULL;
}

static void md_hash_insert(struct ftl_memdelta *md, u32 idx)
{
	u32 h = md_slot(md, md->ent[idx].lba);

	while (md->hash[h])
		h = (h + 1) & md->hmask;
	md->hash[h] = idx + 1;
}

static struct ftl_delta *md_append(struct ftl_memdelta *md, u32 lba)
{
	struct ftl_delta *e;

	if (WARN_ON(md->n >= md->max))
		return NULL;
	e = &md->ent[md->n];
	memset(e, 0, sizeof(*e));
	e->lba = lba;
	md_hash_insert(md, md->n);
	md->n++;
	return e;
}

static int md_cmp(const void *a, const void *b)
{
	const struct ftl_delta *x = a, *y = b;

	return x->lba < y->lba ? -1 : x->lba > y->lba;
}

/* Sort by lba without rebuilding the hash (commit resets memdelta right after). */
void ftl_md_sort_only(struct ftl_memdelta *md)
{
	sort(md->ent, md->n, sizeof(*md->ent), md_cmp, NULL);
}

void ftl_md_rebuild_hash(struct ftl_memdelta *md)
{
	u32 i;

	memset(md->hash, 0, sizeof(u32) * (md->hmask + 1));
	for (i = 0; i < md->n; i++)
		md_hash_insert(md, i);
}

/* Sort by lba for the batched sweep; the hash is rebuilt to match. */
void ftl_md_sort(struct ftl_memdelta *md)
{
	ftl_md_sort_only(md);
	ftl_md_rebuild_hash(md);
}

/* GC of node blocks: make the next sweep rewrite the path through lba. */
int ftl_md_touch(struct ftl *ftl, u32 lba)
{
	struct ftl_delta *e = ftl_md_find(&ftl->md, lba);

	if (e)
		return 0;	/* any entry already forces the rewrite */
	e = md_append(&ftl->md, lba);
	if (!e)
		return -ENOSPC;
	e->type = FTL_D_TOUCH;
	e->ppa = FTL_PPA_NONE;
	return 0;
}

/* Current mapping: in-RAM L2P mirror when active, else memdelta then tree. */
int ftl_map_lookup(struct ftl *ftl, u32 lba, u32 *ppa)
{
	struct ftl_delta *e;

	if (ftl->l2p && lba < ftl->l2p_n) {
		*ppa = ftl->l2p[lba];
		return 0;
	}
	e = ftl_md_find(&ftl->md, lba);
	if (e && e->type == FTL_D_PUT) {
		*ppa = e->ppa;
		return 0;
	}
	if (e && e->type == FTL_D_TRIM) {
		*ppa = FTL_PPA_NONE;
		return 0;
	}
	return ftl_btree_lookup(ftl, lba, ppa);
}

/* The mapping a PUT/TRIM of @lba replaces (L2P mirror, else memdelta/tree). */
static int map_old(struct ftl *ftl, u32 lba, struct ftl_delta *e, u32 *old)
{
	if (ftl->l2p && lba < ftl->l2p_n) {
		*old = ftl->l2p[lba];
		return 0;
	}
	if (e && e->type != FTL_D_TOUCH) {
		*old = e->type == FTL_D_PUT ? e->ppa : FTL_PPA_NONE;
		return 0;
	}
	return ftl_btree_lookup(ftl, lba, old);
}

/* RAM side of a mapping change: memdelta entry, L2P mirror, and live counts. */
static void map_apply(struct ftl *ftl, struct ftl_delta *e, u32 lba, u32 old,
		      u32 ppa, u8 type)
{
	if (!e)
		e = md_append(&ftl->md, lba);
	if (old != FTL_PPA_NONE)
		ftl_valid_dec(ftl, old);
	if (type == FTL_D_PUT) {
		struct ftl_blkinfo *bi = &ftl->bi[ftl_ppa_blk(ftl, ppa)];

		ftl_valid_inc(ftl, ppa);
		if (lba < bi->min_lba)
			bi->min_lba = lba;
		if (lba > bi->max_lba)
			bi->max_lba = lba;
		/* a log block holding inline data stays a log block */
		if (bi->kind == FTL_BK_NONE && bi->state != FTL_BS_LOG)
			bi->kind = ftl_ppa_is_comp(ppa) ? FTL_BK_CDATA : FTL_BK_DATA;
	}
	e->type = type;
	e->ppa = type == FTL_D_PUT ? ppa : FTL_PPA_NONE;
	ftl_l2p_set(ftl, lba, e->ppa);
}

/*
 * A PUT made durable by the commit in progress (its superblock), not by the
 * log: commit-time moves of inline data. Never touches the log, so nothing
 * here can reach ftl_commit() again.
 */
int ftl_map_update_nolog(struct ftl *ftl, u32 lba, u32 ppa)
{
	struct ftl_delta *e = ftl_md_find(&ftl->md, lba);
	u32 old;
	int ret;

	ret = map_old(ftl, lba, e, &old);
	if (ret)
		return ret;
	if (!e && ftl->md.n >= ftl->md.max)
		return -ENOSPC;
	map_apply(ftl, e, lba, old, ppa, FTL_D_PUT);
	return 0;
}

static int map_update_commit(struct ftl *ftl, struct ftl_delta *e, u32 lba,
			     u32 old, u32 ppa, u8 type, bool log)
{
	u64 epoch;
	int ret;

	if (!e && ftl->md.n >= ftl->md.max)
		return -ENOSPC;	/* callers commit before this can happen */

	if (log) {
		u64 commits = ftl->stats.commits;

		epoch = ftl->epoch + 1;
		ret = ftl_log_append(ftl, type, lba, ppa, epoch);
		if (ret)
			return ret;
		ftl->epoch = epoch;
		/* the append may have committed (log program failure) */
		e = ftl_md_find(&ftl->md, lba);
		if (ftl->stats.commits != commits) {
			/* ... and moved the sector, if it was live in the log */
			ret = map_old(ftl, lba, e, &old);
			if (ret)
				return ret;
		}
		if (!e && ftl->md.n >= ftl->md.max)
			return -ENOSPC;
	}
	map_apply(ftl, e, lba, old, ppa, type);
	return 0;
}

/*
 * Apply one PUT/TRIM when the caller already verified @old via ftl_map_lookup(),
 * avoiding a redundant B-tree descent (trim, GC).
 */
int ftl_map_update_known(struct ftl *ftl, u32 lba, u32 old, u32 ppa, u8 type,
			 bool log)
{
	struct ftl_delta *e = ftl_md_find(&ftl->md, lba);

	return map_update_commit(ftl, e, lba, old, ppa, type, log);
}

/*
 * Apply a contiguous run of PUTs or TRIMs with one extent delta-log entry
 * (FTL_D_PUT_EXT / FTL_D_TRIM_EXT) when ext_log is enabled. @olds may be NULL
 * (looked up via map_old).
 */
int ftl_map_apply_ext(struct ftl *ftl, u32 lba, u32 ppa, u32 len, u8 type,
		      const u32 *olds)
{
	u32 i;
	u64 epoch;
	int ret;

	if (!len)
		return 0;
	if (!ftl->par.ext_log || len == 1 || len > FTL_EXT_LEN_MASK) {
		for (i = 0; i < len; i++) {
			u32 cur_ppa = type == FTL_D_PUT ? ppa + i : FTL_PPA_NONE;

			if (olds)
				ret = ftl_map_update_known(ftl, lba + i, olds[i],
							   cur_ppa, type, true);
			else
				ret = ftl_map_update(ftl, lba + i, cur_ppa,
						     type, true);
			if (ret)
				return ret;
		}
		return 0;
	}
	if (ftl->md.n + len > ftl->md.max) {
		ret = ftl_commit(ftl);
		if (ret)
			return ret;
	}
	epoch = ftl->epoch + 1;
	ret = ftl_log_append_ext(ftl,
				 type == FTL_D_PUT ? FTL_D_PUT_EXT : FTL_D_TRIM_EXT,
				 lba, type == FTL_D_PUT ? ppa : 0, len, epoch);
	if (ret)
		return ret;
	ftl->epoch = epoch;
	for (i = 0; i < len; i++) {
		struct ftl_delta *e = ftl_md_find(&ftl->md, lba + i);
		u32 old;

		if (olds) {
			old = olds[i];
		} else {
			ret = map_old(ftl, lba + i, e, &old);
			if (ret)
				return ret;
		}
		if (!e && ftl->md.n >= ftl->md.max)
			return -ENOSPC;
		map_apply(ftl, e, lba + i, old,
			  type == FTL_D_PUT ? ppa + i : FTL_PPA_NONE,
			  type);
	}
	return 0;
}

/*
 * Apply one PUT/TRIM. With @log the entry gets a fresh epoch and goes to the
 * delta log first (so a failed log write leaves RAM untouched); replay passes
 * log=false and the epoch it read via ftl->epoch.
 */
int ftl_map_update(struct ftl *ftl, u32 lba, u32 ppa, u8 type, bool log)
{
	struct ftl_delta *e = ftl_md_find(&ftl->md, lba);
	u32 old;
	int ret;

	if (ftl->replaying) {
		/*
		 * Mount: no lookups (they would be random tree reads) and no
		 * counting; ftl_mount() counts everything in one tree walk that
		 * skips the entries memdelta overrides.
		 */
		if (!e)
			e = md_append(&ftl->md, lba);
		if (!e)
			return -ENOSPC;
		e->type = type;
		e->ppa = type == FTL_D_PUT ? ppa : FTL_PPA_NONE;
		return 0;
	}
	ret = map_old(ftl, lba, e, &old);
	if (ret)
		return ret;
	return map_update_commit(ftl, e, lba, old, ppa, type, log);
}

/* ---- delta log -------------------------------------------------------------- */

int ftl_log_init(struct ftl *ftl)
{
	struct ftl_log *l = &ftl->log;

	l->buf = ftl_dma_alloc(ftl->geo.page_size);
	if (!l->buf)
		return -ENOMEM;
	memset(l->buf, 0, ftl->geo.page_size);
	l->max_ent = (ftl->geo.page_size - FTL_HDR_SIZE) / FTL_LOG_ENT_SIZE;
	l->cur_blk = FTL_BLK_NONE;
	l->next_blk = FTL_BLK_NONE;
	l->next_page = 0;
	l->prev_ppa = FTL_PPA_NONE;
	l->seq = 1;
	return 0;
}

void ftl_log_free(struct ftl *ftl)
{
	ftl_dma_free(ftl->log.buf);
	ftl->log.buf = NULL;
}

static void log_list_add(struct ftl_log *l, u32 blk)
{
	u32 i;

	for (i = 0; i < l->nblocks; i++)
		if (l->blocks[i] == blk)
			return;
	if (!WARN_ON(l->nblocks >= ARRAY_SIZE(l->blocks)))
		l->blocks[l->nblocks++] = blk;
}

/* Move into the pre-allocated successor and pre-allocate the next one. */
static int log_switch(struct ftl *ftl)
{
	struct ftl_log *l = &ftl->log;
	int ret;

	if (l->nblocks >= ARRAY_SIZE(l->blocks) - 1)
		return -ENOSPC;	/* caller commits first */
	if (l->next_blk == FTL_BLK_NONE) {
		if (ftl->par.dualbus && l->cur_blk != FTL_BLK_NONE)
			ret = ftl_blk_alloc_bus(ftl, FTL_BS_LOG, FTL_BK_NONE,
						true, (int)((l->cur_blk & 1U) ^ 1U),
						&l->next_blk);
		else
			ret = ftl_blk_alloc(ftl, FTL_BS_LOG, FTL_BK_NONE, true,
					    &l->next_blk);
		if (ret)
			return ret;
	}
	l->cur_blk = l->next_blk;
	l->next_page = 0;
	log_list_add(l, l->cur_blk);
	l->next_blk = FTL_BLK_NONE;
	if (ftl->par.dualbus)
		return ftl_blk_alloc_bus(ftl, FTL_BS_LOG, FTL_BK_NONE, true,
					 (int)((l->cur_blk & 1U) ^ 1U),
					 &l->next_blk);
	return ftl_blk_alloc(ftl, FTL_BS_LOG, FTL_BK_NONE, true, &l->next_blk);
}

/* Program the pending log page (partial pages are fine: entry_count says). */
int ftl_log_sync(struct ftl *ftl)
{
	struct ftl_log *l = &ftl->log;
	const struct ftl_geo *g = &ftl->geo;
	u32 page;
	int ret;

	if (!l->nent)
		return 0;
	if (ftl->ro)
		return -EROFS;
	if (l->cur_blk == FTL_BLK_NONE || l->next_page >= g->ppb) {
		ret = log_switch(ftl);
		if (ret == -ENOSPC)
			return ftl_commit(ftl);	/* folds the entries instead */
		if (ret) {
			ftl_set_ro(ftl, ret, "log block allocation");
			return ret;
		}
	}
	page = ftl_blk_page(ftl, l->cur_blk, l->next_page);
	{
		u32 w1 = l->nent |
			 ((l->ninline & FTL_LOG_NINLINE_MASK) << FTL_LOG_INLINE_SHIFT) |
			 (l->comp_inline ? FTL_LOG_COMP_INLINE : 0) |
			 (ftl->par.fast_cksum ? FTL_LOG_FAST_CKSUM : 0);

		ftl_hdr_init(ftl, l->buf, FTL_MAGIC_LOG, l->seq, l->prev_ppa,
			     w1, l->next_blk);
		if (ftl->par.fast_cksum) {
			u32 comp_end = 0;

			if (l->comp_inline && l->ninline) {
				u32 tbl_off = FTL_HDR_SIZE + l->nent * FTL_LOG_ENT_SIZE;
				u32 j;

				comp_end = tbl_off + l->ninline * 4;
				for (j = 0; j < l->ninline; j++) {
					u32 off = get_unaligned_le16(l->buf + tbl_off + j * 4);
					u16 raw_clen = get_unaligned_le16(l->buf + tbl_off + j * 4 + 2);
					u32 end = off + ftl_unpack_clen(raw_clen, g->sec_size);

					if (end > comp_end)
						comp_end = end;
				}
			}
			ftl_log_seal_fast(ftl, l->buf, l->nent, l->ninline,
					  l->comp_inline, comp_end);
			ftl->stats.fast_cksum_pages++;
		} else {
			ftl_hdr_seal(ftl, l->buf);
		}
	}
	ret = ftl_nand_prog(ftl, page, l->buf);
	if (ret < 0) {
		/*
		 * The chain is broken at this page. Everything in it is still in
		 * memdelta, so a commit makes it durable without the log and moves
		 * the tail past the damage.
		 */
		ftl->stats.prog_fail++;
		ftl->bi[l->cur_blk].flags |= FTL_BF_RETIRE;
		l->next_page = g->ppb;
		l->need_commit = true;
		/* inline data in it: still staged, the commit writes it out */
		return ftl_commit(ftl);
	}
	ftl->stats.prog_log++;
	if (l->ninline) {
		ftl->stats.log_inline++;
		ftl->stats.inline_secs += l->ninline;
		if (l->comp_inline)
			ftl->stats.comp_inline_pages++;
	}
	l->prev_ppa = ftl_page_ppa(ftl, page);
	l->seq++;
	l->next_page++;
	l->nent = 0;
	l->ninline = 0;
	l->comp_inline = false;
	memset(l->buf, 0, g->page_size);
	return 0;
}

/*
 * Before a batch is programmed whose @n sectors get mapped one after the other:
 * write the pending log page now if it might fill up on the way. When a log page
 * fails, a commit takes its place, and in the middle of the mapping that would
 * program the user stream's batch a second time (still staged, next_page not
 * moved on) or let GC map its old copy over a newer one the commit has written.
 * A batch always fits into an empty log page.
 */
int ftl_log_make_room(struct ftl *ftl, u32 n)
{
	if (ftl->log.nent + n + 1 <= ftl->log.max_ent)	/* + FTL_D_CKPT_REF */
		return 0;
	return ftl_log_sync(ftl);
}

/*
 * The page the next ftl_log_sync() programs, moving to the next log block
 * first if this one is full: inline data needs its ppa before the entries
 * pointing at it are appended. -ENOSPC: the log needs a commit first.
 */
int ftl_log_reserve_page(struct ftl *ftl, u32 *page)
{
	struct ftl_log *l = &ftl->log;
	int ret;

	if (ftl->ro)
		return -EROFS;
	if (l->cur_blk == FTL_BLK_NONE || l->next_page >= ftl->geo.ppb) {
		ret = log_switch(ftl);
		if (ret == -ENOSPC)
			return ret;
		if (ret) {
			ftl_set_ro(ftl, ret, "log block allocation");
			return ret;
		}
	}
	*page = ftl_blk_page(ftl, l->cur_blk, l->next_page);
	return 0;
}

int ftl_log_append(struct ftl *ftl, u8 type, u32 lba, u32 ppa, u64 epoch)
{
	struct ftl_log *l = &ftl->log;
	u8 *p;
	int ret;

	if (l->nent >= l->max_ent) {
		ret = ftl_log_sync(ftl);
		if (ret)
			return ret;
	}
	/* the first page after a commit names the superblock it follows */
	if (l->need_ckpt_ref && !l->nent) {
		p = l->buf + FTL_HDR_SIZE;
		put_unaligned_le32((u32)ftl->sb_seq, p);
		put_unaligned_le32(ftl->sb_ppa, p + 4);
		put_unaligned_le64(((u64)FTL_D_CKPT_REF << 56) |
				   (ftl->committed_epoch & FTL_EPOCH_MASK), p + 8);
		l->nent = 1;
		l->need_ckpt_ref = false;
	}
	p = l->buf + FTL_HDR_SIZE + l->nent * FTL_LOG_ENT_SIZE;
	put_unaligned_le32(lba, p);
	put_unaligned_le32(ppa, p + 4);
	put_unaligned_le64(((u64)type << 56) | (epoch & FTL_EPOCH_MASK), p + 8);
	l->nent++;
	return 0;
}

int ftl_log_append_ext(struct ftl *ftl, u8 type, u32 lba, u32 ppa, u32 len,
		       u64 epoch)
{
	struct ftl_log *l = &ftl->log;
	u8 *p;
	int ret;

	if (!len || len > FTL_EXT_LEN_MASK)
		return -EINVAL;
	if (l->nent >= l->max_ent) {
		ret = ftl_log_sync(ftl);
		if (ret)
			return ret;
	}
	if (l->need_ckpt_ref && !l->nent) {
		p = l->buf + FTL_HDR_SIZE;
		put_unaligned_le32((u32)ftl->sb_seq, p);
		put_unaligned_le32(ftl->sb_ppa, p + 4);
		put_unaligned_le64(((u64)FTL_D_CKPT_REF << 56) |
				   (ftl->committed_epoch & FTL_EPOCH_MASK), p + 8);
		l->nent = 1;
		l->need_ckpt_ref = false;
	}
	p = l->buf + FTL_HDR_SIZE + l->nent * FTL_LOG_ENT_SIZE;
	put_unaligned_le32(lba, p);
	put_unaligned_le32(ppa, p + 4);
	put_unaligned_le64(((u64)type << 56) |
			   ((u64)(len & FTL_EXT_LEN_MASK) << FTL_EXT_LEN_SHIFT) |
			   (epoch & FTL_EXT_EPOCH_MASK), p + 8);
	l->nent++;
	ftl->stats.ext_log_ents++;
	ftl->stats.ext_log_secs += len;
	return 0;
}

/* Where the next log page will go: the durable tail recorded by a commit. */
u32 ftl_log_tail_ppa(const struct ftl *ftl)
{
	const struct ftl_log *l = &ftl->log;

	if (l->cur_blk != FTL_BLK_NONE && l->next_page < ftl->geo.ppb)
		return ftl_page_ppa(ftl, ftl_blk_page(ftl, l->cur_blk, l->next_page));
	return ftl_page_ppa(ftl, ftl_blk_page(ftl, l->next_blk, 0));
}

/*
 * Start a brand-new log (format, and after every mount: never append behind
 * a possibly torn page).
 */
int ftl_log_open_fresh(struct ftl *ftl)
{
	struct ftl_log *l = &ftl->log;
	int ret;

	l->nent = 0;
	memset(l->buf, 0, ftl->geo.page_size);
	ret = ftl_blk_alloc(ftl, FTL_BS_LOG, FTL_BK_NONE, true, &l->cur_blk);
	if (ret)
		return ret;
	log_list_add(l, l->cur_blk);
	l->next_page = 0;
	if (ftl->par.dualbus)
		return ftl_blk_alloc_bus(ftl, FTL_BS_LOG, FTL_BK_NONE, true,
					 (int)((l->cur_blk & 1U) ^ 1U),
					 &l->next_blk);
	return ftl_blk_alloc(ftl, FTL_BS_LOG, FTL_BK_NONE, true, &l->next_blk);
}

/* After a superblock is durable: every log block before the tail is free. */
void ftl_log_after_commit(struct ftl *ftl)
{
	struct ftl_log *l = &ftl->log;
	bool tail_in_cur = l->cur_blk != FTL_BLK_NONE &&
			   l->next_page < ftl->geo.ppb;
	u32 i, keep = 0;

	for (i = 0; i < l->nblocks; i++) {
		if (tail_in_cur && l->blocks[i] == l->cur_blk)
			continue;
		ftl_blk_release(ftl, l->blocks[i]);
	}
	if (tail_in_cur)
		l->blocks[keep++] = l->cur_blk;
	else
		l->cur_blk = FTL_BLK_NONE;
	l->nblocks = keep;
	l->need_commit = false;
}

/* ---- replay ----------------------------------------------------------------- */

static bool replay_ppa_ok(struct ftl *ftl, u32 ppa)
{
	u32 blk;

	if (ppa == FTL_PPA_NONE)
		return false;
	blk = ftl_ppa_blk(ftl, ppa);
	if (blk >= ftl->geo.nblocks)
		return false;
	if (ftl_ppa_page(ftl, ppa) % ftl->geo.ppb == ftl->geo.ppb - 1)
		return false;	/* last page of a data block = summary */
	return ftl->bi[blk].state != FTL_BS_ANCHOR &&
	       ftl->bi[blk].state != FTL_BS_BAD;
}

/*
 * Replay the delta log from the committed tail into memdelta. Stops at the
 * first page that is unreadable, fails its CRC, or breaks the seq/prev chain
 * (a torn tail or a stale page from an earlier life of the block). Entries
 * with epoch <= committed_epoch are already in the tree and are skipped.
 * Log blocks seen are marked FTL_BS_LOG so nothing allocates them before the
 * recovery commit has made them obsolete.
 *
 * The EC table only has the erases up to the last commit. The log shows the
 * later ones: every log block past the committed tail and its pre-allocated
 * successor was allocated (so erased) since, and so was every data block a
 * replayed PUT lands on page 0 of, once per run of such PUTs (one page's
 * slots are logged back to back; another life of the block has other entries
 * in between).
 */
static void replay_log_blk(struct ftl *ftl, u32 blk, u32 tail0, u32 next0)
{
	struct ftl_log *l = &ftl->log;
	u32 i;

	for (i = 0; i < l->nblocks; i++)
		if (l->blocks[i] == blk)
			return;
	ftl_blk_set_state(ftl, blk, FTL_BS_LOG);
	log_list_add(l, blk);
	if (blk != tail0 && blk != next0)
		ftl->bi[blk].ec++;
}

static bool replay_comp_inline_ok(const struct ftl *ftl, const u8 *p,
				  u32 nent, u32 k)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 tbl_off = FTL_HDR_SIZE + nent * FTL_LOG_ENT_SIZE;
	u32 pay_start, i;

	if (!k || k > FTL_COMP_MAX_SLOTS)
		return false;
	if (tbl_off + k * 4 > g->page_size)
		return false;
	pay_start = tbl_off + k * 4;
	for (i = 0; i < k; i++) {
		u32 off = get_unaligned_le16(p + tbl_off + i * 4);
		u16 raw_clen = get_unaligned_le16(p + tbl_off + i * 4 + 2);
		u32 clen;

		if (!ftl_codec_entry_ok(raw_clen, g->sec_size, &clen, NULL) ||
		    off < pay_start || off + clen > g->page_size)
			return false;
	}
	return true;
}

static int replay_apply_one_put(struct ftl *ftl, u32 lba, u32 ppa, u32 this_pg,
				bool comp_inline, u32 k, u32 *page0_blk)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 last0 = *page0_blk;

	*page0_blk = FTL_BLK_NONE;
	if (lba >= ftl->user_sectors)
		return -EUCLEAN;
	if (ftl_ppa_page(ftl, ppa) == this_pg) {
		if (comp_inline) {
			if (!ftl_ppa_is_comp(ppa) || ftl_ppa_slot(ftl, ppa) >= k)
				return -EUCLEAN;
		} else {
			if (ftl_ppa_is_comp(ppa) ||
			    ftl_ppa_slot(ftl, ppa) < g->spp - k)
				return -EUCLEAN;
		}
	} else if (!replay_ppa_ok(ftl, ppa)) {
		return -EUCLEAN;
	} else if (ftl_ppa_page(ftl, ppa) % g->ppb == 0) {
		*page0_blk = ftl_ppa_blk(ftl, ppa);
		if (*page0_blk != last0)
			ftl->bi[*page0_blk].ec++;
	}
	return ftl_map_update(ftl, lba, ppa, FTL_D_PUT, false);
}

int ftl_log_replay(struct ftl *ftl, u32 tail_ppa, u64 tail_seq, u32 tail_prev,
		   u32 next_blk)
{
	const struct ftl_geo *g = &ftl->geo;
	struct ftl_log *l = &ftl->log;
	u32 page = ftl_ppa_page(ftl, tail_ppa);
	u32 blk = page / g->ppb, pg = page % g->ppb;
	u32 tail0 = blk, next0 = next_blk, page0_blk = FTL_BLK_NONE;
	u64 seq = tail_seq;
	u32 prev = tail_prev;
	u32 i, n, k, this_pg, pages = 0;
	u32 rcache_blk = FTL_BLK_NONE, rcache_pg0 = 0, rcache_cnt = 0;
	int ret;

	l->nblocks = 0;
	if (blk < g->nblocks)
		replay_log_blk(ftl, blk, tail0, next0);
	if (next_blk < g->nblocks)
		replay_log_blk(ftl, next_blk, tail0, next0);

	while (blk < g->nblocks) {
		const u8 *p;
		u32 w1;
		bool comp_inline;

		if (ftl->rbuf && ftl->rbuf_pages >= 2 && ftl->ops->read_pages) {
			if (rcache_blk != blk || pg < rcache_pg0 ||
			    pg >= rcache_pg0 + rcache_cnt) {
				u32 want = min_t(u32, ftl->rbuf_pages, g->ppb - pg);

				if (want >= 2 &&
				    ftl_nand_read_pages(ftl, ftl_blk_page(ftl, blk, pg),
							want, ftl->rbuf) >= 0) {
					rcache_blk = blk;
					rcache_pg0 = pg;
					rcache_cnt = want;
				} else {
					rcache_blk = FTL_BLK_NONE;
					rcache_cnt = 0;
				}
			}
			if (rcache_blk == blk && pg >= rcache_pg0 &&
			    pg < rcache_pg0 + rcache_cnt) {
				p = ftl->rbuf + (size_t)(pg - rcache_pg0) * g->page_size;
			} else {
				ret = ftl_nand_read(ftl, ftl_blk_page(ftl, blk, pg), 0,
						    ftl->pg_b, g->page_size);
				if (ret < 0)
					break;
				p = ftl->pg_b;
			}
		} else {
			ret = ftl_nand_read(ftl, ftl_blk_page(ftl, blk, pg), 0,
					    ftl->pg_b, g->page_size);
			if (ret < 0)
				break;
			p = ftl->pg_b;
		}

		if (!ftl_log_check(ftl, p))
			break;
		if (get_unaligned_le64(p + FTL_H_SEQ) != seq ||
		    get_unaligned_le32(p + FTL_H_W0) != prev)
			break;
		w1 = get_unaligned_le32(p + FTL_H_W1);
		comp_inline = (w1 & FTL_LOG_COMP_INLINE) != 0;
		k = (w1 >> FTL_LOG_INLINE_SHIFT) & FTL_LOG_NINLINE_MASK;
		n = w1 & FTL_LOG_NENT_MASK;
		if (n > l->max_ent)
			break;
		if (comp_inline) {
			if (!replay_comp_inline_ok(ftl, p, n, k))
				break;
		} else {
			if (k >= g->spp ||
			    FTL_HDR_SIZE + n * FTL_LOG_ENT_SIZE >
			    (g->spp - k) * g->sec_size)
				break;
		}
		this_pg = ftl_blk_page(ftl, blk, pg);
		replay_log_blk(ftl, blk, tail0, next0);
		next_blk = get_unaligned_le32(p + FTL_H_W2);
		if (next_blk < g->nblocks && ftl->bi[next_blk].state != FTL_BS_ANCHOR)
			replay_log_blk(ftl, next_blk, tail0, next0);

		for (i = 0; i < n; i++) {
			const u8 *e = p + FTL_HDR_SIZE + i * FTL_LOG_ENT_SIZE;
			u32 lba = get_unaligned_le32(e);
			u32 ppa = get_unaligned_le32(e + 4);
			u64 te = get_unaligned_le64(e + 8);
			u8 type = te >> 56;
			u64 epoch;
			u32 len, j;

			if (type == FTL_D_CKPT_REF) {
				page0_blk = FTL_BLK_NONE;
				/* must follow the superblock we loaded */
				if (lba != (u32)ftl->sb_seq)
					goto end;
				continue;
			}
			if (type == FTL_D_PUT_EXT || type == FTL_D_TRIM_EXT) {
				len = (u32)((te >> FTL_EXT_LEN_SHIFT) & FTL_EXT_LEN_MASK);
				epoch = te & FTL_EXT_EPOCH_MASK;
			} else {
				len = 1;
				epoch = te & FTL_EPOCH_MASK;
			}
			if (epoch > ftl->epoch)
				ftl->epoch = epoch;
			if (epoch <= ftl->committed_epoch) {
				page0_blk = FTL_BLK_NONE;
				continue;
			}
			switch (type) {
			case FTL_D_PUT:
				ret = replay_apply_one_put(ftl, lba, ppa, this_pg,
							   comp_inline, k, &page0_blk);
				if (ret == -ENOSPC) {
					pr_err("replay needs more than memdelta_max=%u entries\n",
					       ftl->md.max);
					return ret;
				}
				if (ret)
					goto corrupt;
				ftl->stats.replayed++;
				break;
			case FTL_D_PUT_EXT:
				if (!len || lba >= ftl->user_sectors ||
				    len > ftl->user_sectors - lba)
					goto corrupt;
				for (j = 0; j < len; j++) {
					ret = replay_apply_one_put(ftl, lba + j, ppa + j,
								   this_pg, comp_inline,
								   k, &page0_blk);
					if (ret == -ENOSPC) {
						pr_err("replay needs more than memdelta_max=%u entries\n",
						       ftl->md.max);
						return ret;
					}
					if (ret)
						goto corrupt;
					ftl->stats.replayed++;
				}
				break;
			case FTL_D_TRIM:
			case FTL_D_TRIM_EXT:
				page0_blk = FTL_BLK_NONE;
				if (!len || lba >= ftl->user_sectors ||
				    len > ftl->user_sectors - lba)
					goto corrupt;
				for (j = 0; j < len; j++) {
					ret = ftl_map_update(ftl, lba + j, FTL_PPA_NONE,
							     FTL_D_TRIM, false);
					if (ret == -ENOSPC) {
						pr_err("replay needs more than memdelta_max=%u entries\n",
						       ftl->md.max);
						return ret;
					}
					if (ret)
						return ret;
					ftl->stats.replayed++;
				}
				break;
			case FTL_D_BARRIER:
				page0_blk = FTL_BLK_NONE;
				ftl->stats.log_barriers++;
				break;
			default:
				goto corrupt;
			}
		}
		prev = ftl_page_ppa(ftl, ftl_blk_page(ftl, blk, pg));
		seq++;
		pages++;
		if (++pg == g->ppb) {
			blk = next_blk;
			pg = 0;
		}
	}
end:
	l->seq = seq;
	l->prev_ppa = prev;
	pr_info("replayed %u log pages, %llu entries, epoch %llu\n", pages,
		(unsigned long long)ftl->stats.replayed,
		(unsigned long long)ftl->epoch);
	return 0;

corrupt:
	/*
	 * A CRC-valid page with an impossible entry is not a torn write: refuse
	 * to guess rather than replay half of it.
	 */
	pr_err("corrupt delta log entry in block %u page %u\n", blk, pg);
	return -EUCLEAN;
}
