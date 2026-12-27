// SPDX-License-Identifier: GPL-2.0
/*
 * Copy-on-write B+tree of (lba -> ppa) extents, one NAND page per node.
 *
 * Node page: 32-byte header (w0 = level | nkeys << 16), then nkeys x
 * (le32 key, le32 val, le32 len). Leaves (level 0) hold extents: lbas
 * [key, key + len) map to data ppas [val, val + len), runs never overlap and
 * never leave one data block, and adjacent runs that continue each other are
 * always merged when a leaf is rewritten. Sequential data therefore costs one
 * entry per run instead of one per sector. Internal nodes map the lowest key
 * a child covers -> child node ppa (len 0). Child i of a node covers
 * [key[i], key[i+1]); child 0 covers from the node's own low bound.
 *
 * Nothing here recurses. Lookups walk down a loop, the mount/GC walk and the
 * checker use an explicit per-level stack, and the batched flush keeps one
 * working node per level in ftl->ws[] (a fixed path array of
 * FTL_MAX_TREE_DEPTH + 1 entries).
 *
 * Batched flush (ftl_btree_flush): memdelta entries arrive sorted by lba.
 * For each run of entries that falls into one leaf the leaf is loaded, the
 * run is merged into it in one linear pass, and the leaf stays open until an
 * entry falls outside its range. Closing a node writes it (copy on write) as
 * one or more evenly filled pieces and replaces its entry in the parent's
 * working copy with the new (key, ppa) pairs, so new PPAs propagate bottom up;
 * the root is written last and may split (tree grows) or collapse. An
 * underfull node absorbs its right sibling while it is still open, so merges
 * happen in the same sweep, in the flush worker, never in the I/O path.
 */
#include "ftl_core.h"

static inline u32 node_level(const u8 *pg)
{
	return get_unaligned_le32(pg + FTL_H_W0) & 0xff;
}

static inline u32 node_nkeys(const u8 *pg)
{
	return get_unaligned_le32(pg + FTL_H_W0) >> 16;
}

static inline u32 node_key(const u8 *pg, u32 i)
{
	return get_unaligned_le32(pg + FTL_HDR_SIZE + i * FTL_NODE_ENT_SIZE);
}

static inline u32 node_val(const u8 *pg, u32 i)
{
	return get_unaligned_le32(pg + FTL_HDR_SIZE + i * FTL_NODE_ENT_SIZE + 4);
}

static inline u32 node_len(const u8 *pg, u32 i)
{
	return get_unaligned_le32(pg + FTL_HDR_SIZE + i * FTL_NODE_ENT_SIZE + 8);
}

/* index of the entry covering key in an internal node: last key <= key, or 0 */
static u32 page_child_idx(const u8 *pg, u32 n, u32 key)
{
	u32 lo = 0, hi = n;

	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;

		if (node_key(pg, mid) <= key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo ? lo - 1 : 0;
}

static u32 kv_child_idx(const struct ftl_kv *kv, u32 n, u32 key)
{
	u32 lo = 0, hi = n;

	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;

		if (kv[mid].key <= key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo ? lo - 1 : 0;
}

/* ---- node cache ------------------------------------------------------------- */

void ftl_nc_invalidate_blk(struct ftl *ftl, u32 blk)
{
	u32 i;

	for (i = 0; i < ftl->nc_n; i++)
		if (ftl->nc[i].ppa != FTL_PPA_NONE &&
		    ftl_ppa_blk(ftl, ftl->nc[i].ppa) == blk)
			ftl->nc[i].ppa = FTL_PPA_NONE;
}

static inline bool node_is_vnode(const u8 *pg)
{
	return get_unaligned_le32(pg + FTL_H_MAGIC) == FTL_MAGIC_VNODE;
}

/* ---- SQLite-style delta-varint leaf codec (FTL_MAGIC_VNODE) -------------- */

static inline bool varint_put(u8 *dst, u32 *pos, u32 cap, u32 v)
{
	while (v >= 0x80U) {
		if (*pos >= cap)
			return false;
		dst[(*pos)++] = (u8)((v & 0x7fU) | 0x80U);
		v >>= 7;
	}
	if (*pos >= cap)
		return false;
	dst[(*pos)++] = (u8)v;
	return true;
}

static inline bool varint_get(const u8 *src, u32 *pos, u32 end, u32 *out)
{
	u32 v = 0, shift = 0;

	while (*pos < end && shift < 35) {
		u8 b = src[(*pos)++];

		v |= (u32)(b & 0x7fU) << shift;
		if (!(b & 0x80U)) {
			*out = v;
			return true;
		}
		shift += 7;
	}
	return false;
}

static inline u32 zigzag_enc(s32 x)
{
	return ((u32)x << 1) ^ (u32)(x >> 31);
}

static inline s32 zigzag_dec(u32 z)
{
	return (s32)((z >> 1) ^ -(s32)(z & 1U));
}

/*
 * Encode @n sorted leaf extents into a FTL_MAGIC_VNODE page with restart points
 * every FTL_VNODE_RESTART_STRIDE (16) keys. Returns true if it fits in page_size.
 */
static bool vnode_encode(const struct ftl *ftl, u8 *pg,
			 const struct ftl_kv *kv, u32 n)
{
	u32 page_size = ftl->geo.page_size;
	u32 nrestarts, pos, i;
	u32 prev_key = 0, prev_val = 0, prev_len = 0;

	if (!n || n > FTL_VNODE_MAX_KEYS)
		return false;
	nrestarts = DIV_ROUND_UP(n, FTL_VNODE_RESTART_STRIDE);
	pos = FTL_HDR_SIZE + nrestarts * 8;
	if (pos >= page_size)
		return false;
	memset(pg, 0, page_size);
	for (i = 0; i < n; i++) {
		if ((i & (FTL_VNODE_RESTART_STRIDE - 1)) == 0) {
			u32 r = i / FTL_VNODE_RESTART_STRIDE;

			if (pos + 8 > page_size)
				return false;
			put_unaligned_le32(kv[i].key, pg + FTL_HDR_SIZE + r * 8);
			put_unaligned_le16((u16)pos, pg + FTL_HDR_SIZE + r * 8 + 4);
			put_unaligned_le16(0, pg + FTL_HDR_SIZE + r * 8 + 6);
			put_unaligned_le32(kv[i].key, pg + pos);
			put_unaligned_le32(kv[i].val, pg + pos + 4);
			pos += 8;
			if (!varint_put(pg, &pos, page_size, kv[i].len - 1))
				return false;
		} else {
			u32 dkey = kv[i].key - (prev_key + prev_len);
			u32 cflip = (ftl_ppa_is_comp(kv[i].val) !=
				     ftl_ppa_is_comp(prev_val)) ? 1U : 0U;
			u32 ltag = ((kv[i].len - 1) << 1) | cflip;
			s32 dval = (s32)((kv[i].val & ~FTL_PPA_COMP_BIT) -
					 (prev_val & ~FTL_PPA_COMP_BIT));

			if (!varint_put(pg, &pos, page_size, dkey) ||
			    !varint_put(pg, &pos, page_size, ltag) ||
			    !varint_put(pg, &pos, page_size, zigzag_enc(dval)))
				return false;
		}
		prev_key = kv[i].key;
		prev_val = kv[i].val;
		prev_len = kv[i].len;
	}
	ftl_hdr_init(ftl, pg, FTL_MAGIC_VNODE, ftl->commit_seq,
		     0 | (n << 16), nrestarts | (pos << 16), 0);
	ftl_hdr_seal(ftl, pg);
	return true;
}

static bool vnode_decode_all(const struct ftl *ftl, const u8 *pg,
			     struct ftl_kv *out, u32 cap, u32 *out_n)
{
	u32 n = node_nkeys(pg);
	u32 w1 = get_unaligned_le32(pg + FTL_H_W1);
	u32 nrestarts = w1 & 0xffffU;
	u32 data_end = w1 >> 16;
	u32 pos = FTL_HDR_SIZE + nrestarts * 8;
	u32 i, prev_key = 0, prev_val = 0, prev_len = 0;

	if (!n || n > cap || n > FTL_VNODE_MAX_KEYS ||
	    nrestarts != DIV_ROUND_UP(n, FTL_VNODE_RESTART_STRIDE) ||
	    data_end > ftl->geo.page_size || pos > data_end)
		return false;
	for (i = 0; i < n; i++) {
		u32 k, v, len;

		if ((i & (FTL_VNODE_RESTART_STRIDE - 1)) == 0) {
			u32 len_m1;

			if (pos + 8 > data_end)
				return false;
			k = get_unaligned_le32(pg + pos);
			v = get_unaligned_le32(pg + pos + 4);
			pos += 8;
			if (!varint_get(pg, &pos, data_end, &len_m1))
				return false;
			len = len_m1 + 1;
		} else {
			u32 dkey, ltag, dz;
			u32 cbit;
			s32 dval;

			if (!varint_get(pg, &pos, data_end, &dkey) ||
			    !varint_get(pg, &pos, data_end, &ltag) ||
			    !varint_get(pg, &pos, data_end, &dz))
				return false;
			k = prev_key + prev_len + dkey;
			len = (ltag >> 1) + 1;
			cbit = (prev_val & FTL_PPA_COMP_BIT) ^
			       ((ltag & 1U) ? FTL_PPA_COMP_BIT : 0U);
			dval = zigzag_dec(dz);
			v = cbit | (((prev_val & ~FTL_PPA_COMP_BIT) + (u32)dval) &
				    ~FTL_PPA_COMP_BIT);
		}
		out[i].key = k;
		out[i].val = v;
		out[i].len = len;
		prev_key = k;
		prev_val = v;
		prev_len = len;
	}
	*out_n = n;
	return pos == data_end;
}

static int vnode_lookup_extent(const struct ftl *ftl, const u8 *pg, u32 lba,
			       u32 *ppa, u32 *out_len, u64 *next_key, u64 high)
{
	u32 n = node_nkeys(pg);
	u32 w1 = get_unaligned_le32(pg + FTL_H_W1);
	u32 nrestarts = w1 & 0xffffU;
	u32 data_end = w1 >> 16;
	u32 lo = 0, hi = nrestarts, r, pos, idx, end_idx;
	u32 prev_key = 0, prev_val = 0, prev_len = 0;

	if (!n || !nrestarts || data_end > ftl->geo.page_size)
		return -EUCLEAN;
	/* Binary search restart directory (<= 9 probes for 4096 keys) */
	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;
		u32 rk = get_unaligned_le32(pg + FTL_HDR_SIZE + mid * 8);

		if (rk <= lba)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (!lo) {
		if (next_key)
			*next_key = get_unaligned_le32(pg + FTL_HDR_SIZE);
		return 0;
	}
	r = lo - 1;
	pos = get_unaligned_le16(pg + FTL_HDR_SIZE + r * 8 + 4);
	idx = r * FTL_VNODE_RESTART_STRIDE;
	end_idx = min_t(u32, n, idx + FTL_VNODE_RESTART_STRIDE);
	if (pos < FTL_HDR_SIZE + nrestarts * 8 || pos >= data_end)
		return -EUCLEAN;

	for (; idx < end_idx; idx++) {
		u32 k, v, len;

		if ((idx & (FTL_VNODE_RESTART_STRIDE - 1)) == 0) {
			u32 len_m1;

			if (pos + 8 > data_end)
				return -EUCLEAN;
			k = get_unaligned_le32(pg + pos);
			v = get_unaligned_le32(pg + pos + 4);
			pos += 8;
			if (!varint_get(pg, &pos, data_end, &len_m1))
				return -EUCLEAN;
			len = len_m1 + 1;
		} else {
			u32 dkey, ltag, dz, cbit;
			s32 dval;

			if (!varint_get(pg, &pos, data_end, &dkey) ||
			    !varint_get(pg, &pos, data_end, &ltag) ||
			    !varint_get(pg, &pos, data_end, &dz))
				return -EUCLEAN;
			k = prev_key + prev_len + dkey;
			len = (ltag >> 1) + 1;
			cbit = (prev_val & FTL_PPA_COMP_BIT) ^
			       ((ltag & 1U) ? FTL_PPA_COMP_BIT : 0U);
			dval = zigzag_dec(dz);
			v = cbit | (((prev_val & ~FTL_PPA_COMP_BIT) + (u32)dval) &
				    ~FTL_PPA_COMP_BIT);
		}
		if (k > lba) {
			if (next_key)
				*next_key = k;
			return 0;
		}
		if (lba - k < len) {
			u32 off = lba - k;

			*ppa = v + off;
			if (out_len)
				*out_len = len - off;
			if (next_key)
				*next_key = lba;
			return 0;
		}
		prev_key = k;
		prev_val = v;
		prev_len = len;
	}
	if (next_key) {
		if (r + 1 < nrestarts)
			*next_key = get_unaligned_le32(pg + FTL_HDR_SIZE + (r + 1) * 8);
		else
			*next_key = high;
	}
	return 0;
}

static bool node_page_ok(const struct ftl *ftl, const u8 *pg)
{
	u32 magic = get_unaligned_le32(pg + FTL_H_MAGIC);

	if (magic == FTL_MAGIC_VNODE) {
		u32 n = node_nkeys(pg);

		return ftl_hdr_check(ftl, pg, FTL_MAGIC_VNODE) &&
		       node_level(pg) == 0 && n <= FTL_VNODE_MAX_KEYS;
	}
	return ftl_hdr_check(ftl, pg, FTL_MAGIC_NODE) &&
	       node_nkeys(pg) <= ftl->node_cap &&
	       node_level(pg) < FTL_MAX_TREE_DEPTH;
}

static struct ftl_ncache_ent *nc_victim(struct ftl *ftl)
{
	struct ftl_ncache_ent *v = &ftl->nc[0];
	u32 i;

	for (i = 0; i < ftl->nc_n; i++) {
		if (ftl->nc[i].ppa == FTL_PPA_NONE)
			return &ftl->nc[i];
		if (ftl->nc[i].stamp < v->stamp)
			v = &ftl->nc[i];
	}
	return v;
}

/*
 * Read node ppa through the cache. The returned page stays valid until the
 * next nc_get()/nc_put() call.
 */
static int nc_get(struct ftl *ftl, u32 ppa, const u8 **out)
{
	struct ftl_ncache_ent *v;
	u32 i;
	int ret;

	for (i = 0; i < ftl->nc_n; i++) {
		if (ftl->nc[i].ppa == ppa) {
			ftl->nc[i].stamp = ++ftl->nc_clock;
			ftl->stats.nc_hit++;
			*out = ftl->nc[i].page;
			return 0;
		}
	}
	ftl->stats.nc_miss++;
	v = nc_victim(ftl);
	v->ppa = FTL_PPA_NONE;
	ret = ftl_nand_read(ftl, ftl_ppa_page(ftl, ppa), 0, v->page,
			    ftl->geo.page_size);
	if (ret < 0)
		return ret;
	if (!node_page_ok(ftl, v->page)) {
		pr_err("bad B-tree node at ppa %#x\n", ppa);
		return -EUCLEAN;
	}
	v->ppa = ppa;
	v->stamp = ++ftl->nc_clock;
	*out = v->page;
	return 0;
}

static void nc_put(struct ftl *ftl, u32 ppa, const u8 *pg)
{
	struct ftl_ncache_ent *v = nc_victim(ftl);

	memcpy(v->page, pg, ftl->geo.page_size);
	v->ppa = ppa;
	v->stamp = ++ftl->nc_clock;
}

/* ---- lookup ----------------------------------------------------------------- */

int ftl_btree_lookup(struct ftl *ftl, u32 lba, u32 *ppa)
{
	u32 node = ftl->root;
	u32 l;
	int ret;

	*ppa = FTL_PPA_NONE;
	if (!ftl->depth)
		return 0;
	for (l = ftl->depth - 1; ; l--) {
		const u8 *pg;
		u32 n, lo, hi;

		ret = nc_get(ftl, node, &pg);
		if (ret)
			return ret;
		if (node_level(pg) != l)
			return -EUCLEAN;
		n = node_nkeys(pg);
		if (l > 0) {
			if (!n)
				return 0;
			node = node_val(pg, page_child_idx(pg, n, lba));
			continue;
		}
		if (node_is_vnode(pg))
			return vnode_lookup_extent(ftl, pg, lba, ppa, NULL, NULL,
						   FTL_KEY_END);
		/* the last run starting at or below lba, if it reaches lba */
		lo = 0;
		hi = n;
		while (lo < hi) {
			u32 mid = lo + (hi - lo) / 2;

			if (node_key(pg, mid) <= lba)
				lo = mid + 1;
			else
				hi = mid;
		}
		if (lo && lba - node_key(pg, lo - 1) < node_len(pg, lo - 1))
			*ppa = node_val(pg, lo - 1) + (lba - node_key(pg, lo - 1));
		return 0;
	}
}

/*
 * Extent-aware lookup: if @lba is mapped, sets *ppa and *len to the remaining
 * contiguous extent from @lba (inside one data block) and *next_key = lba.
 * If @lba is unmapped, sets *ppa = FTL_PPA_NONE, *len = 0, and *next_key to
 * the first LBA >= @lba that might be mapped (either the next run in this leaf
 * or the leaf's upper bound), allowing callers to skip entire unmapped ranges.
 */
int ftl_btree_lookup_extent(struct ftl *ftl, u32 lba, u32 *ppa, u32 *len,
			    u64 *next_key)
{
	u32 node = ftl->root;
	u64 high = FTL_KEY_END;
	u32 l;
	int ret;

	*ppa = FTL_PPA_NONE;
	*len = 0;
	if (next_key)
		*next_key = FTL_KEY_END;
	if (!ftl->depth)
		return 0;
	for (l = ftl->depth - 1; ; l--) {
		const u8 *pg;
		u32 n, lo, hi;

		ret = nc_get(ftl, node, &pg);
		if (ret)
			return ret;
		if (node_level(pg) != l)
			return -EUCLEAN;
		n = node_nkeys(pg);
		if (l > 0) {
			u32 idx;

			if (!n)
				return 0;
			idx = page_child_idx(pg, n, lba);
			if (idx + 1 < n)
				high = node_key(pg, idx + 1);
			node = node_val(pg, idx);
			continue;
		}
		if (node_is_vnode(pg))
			return vnode_lookup_extent(ftl, pg, lba, ppa, len,
						   next_key, high);
		lo = 0;
		hi = n;
		while (lo < hi) {
			u32 mid = lo + (hi - lo) / 2;

			if (node_key(pg, mid) <= lba)
				lo = mid + 1;
			else
				hi = mid;
		}
		if (lo) {
			u32 idx = lo - 1;
			u32 k = node_key(pg, idx), rlen = node_len(pg, idx);

			if (lba - k < rlen) {
				u32 off = lba - k;

				*ppa = node_val(pg, idx) + off;
				*len = rlen - off;
				if (next_key)
					*next_key = lba;
				return 0;
			}
		}
		if (next_key)
			*next_key = lo < n ? (u64)node_key(pg, lo) : high;
		return 0;
	}
}

/* ---- node writes ------------------------------------------------------------ */

static int node_write(struct ftl *ftl, u32 level, const struct ftl_kv *kv,
		      u32 n, u32 *out)
{
	u8 *pg = ftl->pg_a;
	u32 i, page;
	bool wrote_vnode = false;
	int ret, tries;

	if (!n)
		return -EINVAL;
	if (level == 0 && ftl->par.varint_leaves && vnode_encode(ftl, pg, kv, n)) {
		wrote_vnode = true;
	} else {
		if (WARN_ON(n > ftl->node_cap))
			return -EINVAL;
		memset(pg, 0, ftl->geo.page_size);
		ftl_hdr_init(ftl, pg, FTL_MAGIC_NODE, ftl->commit_seq,
			     level | (n << 16), 0, 0);
		for (i = 0; i < n; i++) {
			u8 *e = pg + FTL_HDR_SIZE + i * FTL_NODE_ENT_SIZE;

			put_unaligned_le32(kv[i].key, e);
			put_unaligned_le32(kv[i].val, e + 4);
			put_unaligned_le32(level ? 0 : kv[i].len, e + 8);
		}
		ftl_hdr_seal(ftl, pg);
	}
	for (tries = 0; tries < 4; tries++) {
		ret = ftl_node_page_alloc(ftl, &page);
		if (ret)
			return ret;
		ret = ftl_nand_prog(ftl, page, pg);
		if (ret >= 0) {
			*out = ftl_page_ppa(ftl, page);
			ftl_valid_inc(ftl, *out);
			ftl->stats.prog_node++;
			if (wrote_vnode)
				ftl->stats.vnode_pages++;
			nc_put(ftl, *out, pg);
			return 0;
		}
		/* retire the block; the next page comes from a fresh one */
		ftl->stats.prog_fail++;
		ftl->bi[ftl->nst_blk].flags |= FTL_BF_RETIRE;
		ftl->nst_next_page = ftl->geo.ppb;
	}
	return ret;
}

/* ---- batched sweep ---------------------------------------------------------- */

static u32 fill_target(const struct ftl *ftl)
{
	return max_t(u32, 1, ftl->node_cap * 3 / 4);
}

static bool vnode_fits_slice(const struct ftl *ftl, const struct ftl_kv *kv, u32 n)
{
	return vnode_encode(ftl, ftl->pg_a, kv, n);
}

static u32 nr_pieces_level(const struct ftl *ftl, u32 l, const struct ftl_kv *kv,
			   u32 n)
{
	u32 k, j;

	if (!n)
		return 0;
	if (l == 0 && ftl->par.varint_leaves) {
		if (n <= FTL_VNODE_MAX_KEYS && vnode_fits_slice(ftl, kv, n))
			return 1;
		/* Find smallest k such that every evenly split piece fits in VNODE/NODE */
		for (k = 2; k <= n; k++) {
			u32 base = n / k, rem = n % k, s = 0;
			bool ok = true;

			for (j = 0; j < k; j++) {
				u32 cnt = base + (j < rem);

				if (cnt > FTL_VNODE_MAX_KEYS ||
				    !vnode_fits_slice(ftl, kv + s, cnt)) {
					ok = false;
					break;
				}
				s += cnt;
			}
			if (ok)
				return k;
		}
	}
	if (n <= ftl->node_cap)
		return 1;
	return DIV_ROUND_UP(n, fill_target(ftl));
}

/* Write w's entries as k evenly filled nodes; out[j] = (first key, ppa). */
static int ws_emit(struct ftl *ftl, u32 l, struct ftl_ws *w, u32 k,
		   struct ftl_kv *out)
{
	u32 base = w->n / k, rem = w->n % k, s = 0, j;
	int ret;

	for (j = 0; j < k; j++) {
		u32 cnt = base + (j < rem);

		ret = node_write(ftl, l, w->kv + s, cnt, &out[j].val);
		if (ret)
			return ret;
		out[j].key = w->kv[s].key;
		out[j].len = 0;
		s += cnt;
	}
	return 0;
}

static int ws_load(struct ftl *ftl, u32 l, u32 ppa, u64 low, u64 high,
		   u32 pidx)
{
	struct ftl_ws *w = &ftl->ws[l];
	const u8 *pg;
	u32 i, n;
	int ret;

	ret = nc_get(ftl, ppa, &pg);
	if (ret)
		return ret;
	if (node_level(pg) != l)
		return -EUCLEAN;
	if (l == 0 && node_is_vnode(pg)) {
		if (!vnode_decode_all(ftl, pg, w->kv, ftl->wcap0, &n))
			return -EUCLEAN;
	} else {
		n = node_nkeys(pg);
		for (i = 0; i < n; i++) {
			w->kv[i].key = node_key(pg, i);
			w->kv[i].val = node_val(pg, i);
			w->kv[i].len = node_len(pg, i);
		}
	}
	w->n = n;
	w->open = true;
	w->dirty = false;
	w->low = low;
	w->high = high;
	w->pfirst = pidx;
	w->pcount = 1;
	w->src = ppa;
	return 0;
}

static void ws_new(struct ftl_ws *w, u64 low, u64 high, u32 pidx, u32 pcount)
{
	w->n = 0;
	w->open = true;
	w->dirty = false;
	w->low = low;
	w->high = high;
	w->pfirst = pidx;
	w->pcount = pcount;
	w->src = FTL_PPA_NONE;
}

static bool ext_can_join(const struct ftl *ftl, u32 prev_val, u32 prev_len,
			 u32 next_val)
{
	if ((u64)prev_val + prev_len != next_val)
		return false;
	if (ftl_ppa_is_comp(prev_val) != ftl_ppa_is_comp(next_val))
		return false;
	if (ftl_ppa_is_comp(prev_val))
		return ftl_ppa_page(ftl, prev_val) == ftl_ppa_page(ftl, next_val);
	return ftl_ppa_blk(ftl, prev_val) == ftl_ppa_blk(ftl, next_val);
}

/*
 * Append the run [key, key + len) -> [val, val + len) to a merge output,
 * extending the last run when this one continues it in the same data block
 * (or same compressed page for LZ4-packed sectors).
 */
static bool ext_emit(const struct ftl *ftl, struct ftl_kv *out, u32 *no,
		     u32 key, u32 val, u32 len)
{
	if (*no) {
		struct ftl_kv *t = &out[*no - 1];

		if ((u64)t->key + t->len == key &&
		    ext_can_join(ftl, t->val, t->len, val)) {
			t->len += len;
			return true;
		}
	}
	if (*no >= ftl->wcap0)
		return false;
	out[*no].key = key;
	out[*no].val = val;
	out[*no].len = len;
	(*no)++;
	return true;
}

/*
 * Merge one sorted run of point deltas into the open leaf's extents in a
 * single pass: a delta inside a run splits it (head, the delta, tail), and
 * every piece goes through ext_emit(), so runs that now continue each other
 * join up again.
 */
static int leaf_merge(struct ftl *ftl, struct ftl_ws *w,
		      const struct ftl_delta *d, u32 m)
{
	struct ftl_kv *a = w->kv, *out = ftl->merge_kv, cur = { 0, 0, 0 };
	u32 ia = 0, ib = 0, no = 0, n = w->n;
	bool dirty = false, have = false, ok = true;

	while (ok && (have || ia < n || ib < m)) {
		u64 dk = ib < m ? d[ib].lba : FTL_KEY_END;
		bool hit;

		if (!have && ia < n) {
			cur = a[ia++];
			have = true;
		}
		if (have && dk >= (u64)cur.key + cur.len) {
			ok = ext_emit(ftl, out, &no, cur.key, cur.val, cur.len);
			have = false;
			continue;
		}
		/* here ib < m: a delta before the end of cur, or no runs left */
		hit = have && dk >= cur.key;
		if (hit && dk > cur.key) {
			u32 head = (u32)dk - cur.key;

			ok = ext_emit(ftl, out, &no, cur.key, cur.val, head);
			cur.key += head;
			cur.val += head;
			cur.len -= head;
		}
		switch (d[ib].type) {
		case FTL_D_PUT:
			if (!hit || cur.val != d[ib].ppa)
				dirty = true;
			ok = ok && ext_emit(ftl, out, &no, d[ib].lba, d[ib].ppa, 1);
			break;
		case FTL_D_TRIM:
			if (hit)
				dirty = true;
			break;
		default:	/* FTL_D_TOUCH */
			dirty = true;
			if (hit)
				ok = ok && ext_emit(ftl, out, &no, cur.key, cur.val, 1);
			break;
		}
		if (hit) {
			cur.key++;
			cur.val++;
			if (!--cur.len)
				have = false;
		}
		ib++;
	}
	if (!ok)
		return -EOVERFLOW;
	ftl->merge_kv = w->kv;
	w->kv = out;
	w->n = no;
	w->dirty |= dirty;
	return 0;
}

/*
 * Close a non-root working node. If it is underfull and its right sibling
 * (same parent) fits, absorb the sibling instead and report *extended: the
 * node stays open over the larger range.
 */
static int ws_close(struct ftl *ftl, u32 l, bool *extended)
{
	struct ftl_ws *w = &ftl->ws[l], *p = &ftl->ws[l + 1];
	u32 sib_idx = w->pfirst + w->pcount;
	u32 k, span, newn, key0;
	int ret;

	*extended = false;
	/* only nodes that are rewritten anyway pull in a sibling */
	if (w->dirty && w->n > 0 && w->n < ftl->node_cap / 4 && sib_idx < p->n) {
		const u8 *pg;
		u32 sib = p->kv[sib_idx].val, sn, i;

		ret = nc_get(ftl, sib, &pg);
		if (ret)
			return ret;
		if (node_level(pg) != l)
			return -EUCLEAN;
		sn = node_nkeys(pg);
		if (w->n + sn <= (l == 0 && ftl->par.varint_leaves ?
				  FTL_VNODE_MAX_KEYS / 2 : fill_target(ftl))) {
			if (l == 0 && node_is_vnode(pg)) {
				u32 dn;

				if (!vnode_decode_all(ftl, pg, ftl->merge_kv,
						      ftl->wcap0, &dn))
					return -EUCLEAN;
				for (i = 0; i < dn; i++)
					ext_emit(ftl, w->kv, &w->n,
						 ftl->merge_kv[i].key,
						 ftl->merge_kv[i].val,
						 ftl->merge_kv[i].len);
			} else {
				for (i = 0; i < sn; i++) {
					if (l == 0) {
						/* the boundary runs may continue each other */
						ext_emit(ftl, w->kv, &w->n, node_key(pg, i),
							 node_val(pg, i), node_len(pg, i));
						continue;
					}
					w->kv[w->n].key = node_key(pg, i);
					w->kv[w->n].val = node_val(pg, i);
					w->kv[w->n].len = 0;
					w->n++;
				}
			}
			ftl_valid_dec(ftl, sib);	/* rewritten with w */
			w->pcount++;
			sib_idx++;
			w->high = sib_idx < p->n ? p->kv[sib_idx].key : p->high;
			w->dirty = true;
			*extended = true;
			return 0;
		}
	}

	w->open = false;
	if (!w->dirty)
		return 0;

	k = nr_pieces_level(ftl, l, w->kv, w->n);
	span = w->pcount;
	newn = p->n - span + k;
	if (newn > ftl->wcap)
		return -EOVERFLOW;
	key0 = span ? p->kv[w->pfirst].key : (u32)w->low;
	memmove(&p->kv[w->pfirst + k], &p->kv[w->pfirst + span],
		(p->n - w->pfirst - span) * sizeof(*p->kv));
	p->n = newn;
	p->dirty = true;
	if (k) {
		ret = ws_emit(ftl, l, w, k, &p->kv[w->pfirst]);
		if (ret)
			return ret;
		p->kv[w->pfirst].key = key0;
	} else if (w->pfirst == 0 && newn) {
		/* first child removed: its successor now covers from key0 */
		p->kv[0].key = key0;
	}
	if (w->src != FTL_PPA_NONE)
		ftl_valid_dec(ftl, w->src);
	return 0;
}

/* Close the root: write it, split it upwards, or collapse it. */
static int ws_close_root(struct ftl *ftl, u32 top)
{
	for (;;) {
		struct ftl_ws *w = &ftl->ws[top], *q;
		u32 k, ppa;
		int ret;

		w->open = false;
		if (!w->dirty)
			return 0;
		if (w->src != FTL_PPA_NONE) {
			ftl_valid_dec(ftl, w->src);
			w->src = FTL_PPA_NONE;
		}
		if (!w->n) {
			ftl->root = FTL_PPA_NONE;
			ftl->depth = 0;
			return 0;
		}
		if (top > 0 && w->n == 1) {
			ftl->root = w->kv[0].val;	/* drop one level */
			ftl->depth = top;
			return 0;
		}
		k = nr_pieces_level(ftl, top, w->kv, w->n);
		if (k == 1) {
			ret = node_write(ftl, top, w->kv, w->n, &ppa);
			if (ret)
				return ret;
			ftl->root = ppa;
			ftl->depth = top + 1;
			return 0;
		}
		if (top + 1 >= FTL_MAX_TREE_DEPTH)
			return -EOVERFLOW;
		q = &ftl->ws[top + 1];
		ws_new(q, 0, FTL_KEY_END, 0, 0);
		ret = ws_emit(ftl, top, w, k, q->kv);
		if (ret)
			return ret;
		q->kv[0].key = 0;
		q->n = k;
		q->dirty = true;
		top++;
	}
}

/*
 * Fold m sorted deltas (unique lbas) into the tree. seq stamps the new nodes.
 * On return ftl->root/depth describe the new tree; nothing is durable until
 * the caller writes the superblock.
 */
int ftl_btree_flush(struct ftl *ftl, const struct ftl_delta *d, u32 m, u64 seq)
{
	u32 top = ftl->depth ? ftl->depth - 1 : 0;
	u32 i = 0, l;
	bool ext;
	int ret;

	if (!m)
		return 0;
	ftl->commit_seq = seq;
	for (l = 0; l <= FTL_MAX_TREE_DEPTH; l++)
		ftl->ws[l].open = false;
	if (!ftl->depth) {
		ws_new(&ftl->ws[0], 0, FTL_KEY_END, 0, 0);
	} else {
		ret = ws_load(ftl, top, ftl->root, 0, FTL_KEY_END, 0);
		if (ret)
			return ret;
	}

	while (i < m) {
		u32 key = d[i].lba, j;

		/* close finished levels bottom-up until one covers key */
		l = 0;
		while (l < top) {
			struct ftl_ws *w = &ftl->ws[l];

			if (w->open && key >= w->low && key < w->high)
				break;
			if (w->open) {
				ret = ws_close(ftl, l, &ext);
				if (ret)
					return ret;
				if (ext)
					continue;	/* re-check the grown range */
			}
			l++;
		}
		/* descend to the leaf covering key */
		while (l > 0) {
			struct ftl_ws *p = &ftl->ws[l];

			if (!p->n) {
				/* every child was removed earlier in this sweep */
				ws_new(&ftl->ws[l - 1], p->low, p->high, 0, 0);
			} else {
				u32 idx = kv_child_idx(p->kv, p->n, key);
				u64 low = idx ? p->kv[idx].key : p->low;
				u64 high = idx + 1 < p->n ? p->kv[idx + 1].key : p->high;

				ret = ws_load(ftl, l - 1, p->kv[idx].val, low, high,
					      idx);
				if (ret)
					return ret;
			}
			l--;
		}
		for (j = i; j < m && d[j].lba < ftl->ws[0].high; j++)
			;
		ret = leaf_merge(ftl, &ftl->ws[0], d + i, j - i);
		if (ret)
			return ret;
		i = j;
	}

	for (l = 0; l < top; l++) {
		while (ftl->ws[l].open) {
			ret = ws_close(ftl, l, &ext);
			if (ret)
				return ret;
		}
	}
	return ws_close_root(ftl, top);
}

/* ---- walk (mount accounting, GC reverse map) -------------------------------- */

/*
 * Visit every node (fn(level, node_ppa, FTL_LBA_NONE, FTL_PPA_NONE)) and
 * every mapped sector (fn(0, node_ppa, lba, ppa), extents expanded) with an
 * explicit stack. When reading level-0 leaves under a level-1 parent, batch
 * uncached leaves through ftl_nand_read_pages_vec() so dual-bus NAND reads
 * run concurrently during mount and count checks.
 */
int ftl_btree_walk(struct ftl *ftl, ftl_walk_fn fn, void *arg)
{
	u32 node[FTL_MAX_TREE_DEPTH], idx[FTL_MAX_TREE_DEPTH];
	u32 b_start = 0, b_cnt = 0;
	u32 top, l, i;
	int ret;

	if (!ftl->depth)
		return 0;
	top = ftl->depth - 1;
	l = top;
	node[l] = ftl->root;
	goto load;

	for (;;) {
		if (l == 0) {
			const u8 *pg = ftl->walk_pg[0];

			if (node_is_vnode(pg)) {
				u32 dn;

				if (!vnode_decode_all(ftl, pg, ftl->merge_kv,
						      ftl->wcap0, &dn))
					return -EUCLEAN;
				for (i = 0; i < dn; i++) {
					u32 k = ftl->merge_kv[i].key;
					u32 v = ftl->merge_kv[i].val;
					u32 len = ftl->merge_kv[i].len, j;

					for (j = 0; j < len; j++) {
						ret = fn(ftl, arg, 0, node[0],
							 k + j, v + j);
						if (ret)
							return ret;
					}
				}
			} else {
				for (i = 0; i < node_nkeys(pg); i++) {
					u32 k = node_key(pg, i), v = node_val(pg, i);
					u32 len = node_len(pg, i), j;

					for (j = 0; j < len; j++) {
						ret = fn(ftl, arg, 0, node[0],
							 k + j, v + j);
						if (ret)
							return ret;
					}
				}
			}
			if (++l > top)
				return 0;
			continue;
		}
		if (idx[l] >= node_nkeys(ftl->walk_pg[l])) {
			if (l == 1)
				b_cnt = 0;
			if (++l > top)
				return 0;
			continue;
		}
		node[l - 1] = node_val(ftl->walk_pg[l], idx[l]++);
		l--;
load:
		if (l == 0 && top >= 1 && ftl->rbuf && ftl->rbuf_pages >= 2 &&
		    ftl->ops && ftl->ops->read_pages_vec) {
			u32 cur_idx = idx[1] - 1;
			const u8 *cpg = NULL;

			for (i = 0; i < ftl->nc_n; i++) {
				if (ftl->nc[i].ppa == node[0]) {
					ftl->nc[i].stamp = ++ftl->nc_clock;
					ftl->stats.nc_hit++;
					cpg = ftl->nc[i].page;
					break;
				}
			}
			if (cpg) {
				if (node_level(cpg) != 0) {
					pr_err("walk: bad node %#x at level 0\n", node[0]);
					return -EUCLEAN;
				}
				memcpy(ftl->walk_pg[0], cpg, ftl->geo.page_size);
			} else {
				if (!b_cnt || cur_idx < b_start ||
				    cur_idx >= b_start + b_cnt) {
					u32 pn = node_nkeys(ftl->walk_pg[1]);
					u32 want = min_t(u32, ftl->rbuf_pages, pn - cur_idx);
					u32 b_pgs[FTL_BATCH_PAGES];
					u32 k;

					b_cnt = 0;
					if (want > FTL_BATCH_PAGES)
						want = FTL_BATCH_PAGES;
					if (want >= 2) {
						for (k = 0; k < want; k++)
							b_pgs[k] = ftl_ppa_page(ftl,
								node_val(ftl->walk_pg[1], cur_idx + k));
						if (ftl_nand_read_pages_vec(ftl, b_pgs, want,
									    ftl->rbuf) >= 0) {
							b_start = cur_idx;
							b_cnt = want;
						}
					}
				}
				if (b_cnt && cur_idx >= b_start &&
				    cur_idx < b_start + b_cnt) {
					const u8 *bpg = ftl->rbuf +
						(size_t)(cur_idx - b_start) * ftl->geo.page_size;

					if (!node_page_ok(ftl, bpg) || node_level(bpg) != 0) {
						/* Fall back to single-page read on bad page */
						b_cnt = 0;
						ret = nc_get(ftl, node[0], &cpg);
						if (ret < 0)
							return ret;
						if (node_level(cpg) != 0) {
							pr_err("walk: bad node %#x at level 0\n", node[0]);
							return -EUCLEAN;
						}
						memcpy(ftl->walk_pg[0], cpg, ftl->geo.page_size);
					} else {
						ftl->stats.nc_miss++;
						memcpy(ftl->walk_pg[0], bpg, ftl->geo.page_size);
					}
				} else {
					ret = nc_get(ftl, node[0], &cpg);
					if (ret < 0)
						return ret;
					if (node_level(cpg) != 0) {
						pr_err("walk: bad node %#x at level 0\n", node[0]);
						return -EUCLEAN;
					}
					memcpy(ftl->walk_pg[0], cpg, ftl->geo.page_size);
				}
			}
		} else {
			const u8 *cpg;

			ret = nc_get(ftl, node[l], &cpg);
			if (ret < 0)
				return ret;
			if (node_level(cpg) != l) {
				pr_err("walk: bad node %#x at level %u\n", node[l], l);
				return -EUCLEAN;
			}
			memcpy(ftl->walk_pg[l], cpg, ftl->geo.page_size);
		}
		if (l == 1)
			b_cnt = 0;
		idx[l] = 0;
		ret = fn(ftl, arg, l, node[l], FTL_LBA_NONE, FTL_PPA_NONE);
		if (ret)
			return ret;
	}
}

/* Is node ppa (header level, first key) still reachable from the root? */
int ftl_btree_node_live(struct ftl *ftl, u32 ppa, u32 level, u32 key,
			bool *live)
{
	u32 node = ftl->root, l;
	int ret;

	*live = false;
	if (!ftl->depth || level >= ftl->depth)
		return 0;
	if (level == ftl->depth - 1) {
		*live = ftl->root == ppa;
		return 0;
	}
	for (l = ftl->depth - 1; l > level; l--) {
		const u8 *pg;
		u32 n;

		ret = nc_get(ftl, node, &pg);
		if (ret)
			return ret;
		if (node_level(pg) != l)
			return -EUCLEAN;
		n = node_nkeys(pg);
		if (!n)
			return 0;
		node = node_val(pg, page_child_idx(pg, n, key));
	}
	*live = node == ppa;
	return 0;
}

/* ---- invariant checker (tests, debugfs) ------------------------------------- */

/*
 * Full structural check: every node readable with a valid CRC and the
 * expected level, no empty nodes, keys strictly increasing and inside the
 * range the parent gives the node; leaf runs non-empty, not overlapping,
 * inside the node's range and inside the data pages of one data block,
 * adjacent runs that continue each other merged. *nr_keys counts mapped
 * sectors.
 */
int ftl_btree_check(struct ftl *ftl, u32 *nr_keys)
{
	u32 node[FTL_MAX_TREE_DEPTH], idx[FTL_MAX_TREE_DEPTH];
	u64 low[FTL_MAX_TREE_DEPTH], high[FTL_MAX_TREE_DEPTH];
	u32 top, l, i, n;
	const u8 *pg;
	int ret;

	*nr_keys = 0;
	if (!ftl->depth)
		return ftl->root == FTL_PPA_NONE ? 0 : -EUCLEAN;
	if (ftl->depth > FTL_MAX_TREE_DEPTH)
		return -EUCLEAN;
	top = ftl->depth - 1;
	l = top;
	node[l] = ftl->root;
	low[l] = 0;
	high[l] = FTL_KEY_END;
	goto load;

	for (;;) {
		if (l == 0 || idx[l] >= node_nkeys(ftl->walk_pg[l])) {
			if (++l > top)
				return 0;
			continue;
		}
		pg = ftl->walk_pg[l];
		n = node_nkeys(pg);
		i = idx[l]++;
		node[l - 1] = node_val(pg, i);
		low[l - 1] = i ? node_key(pg, i) : low[l];
		high[l - 1] = i + 1 < n ? node_key(pg, i + 1) : high[l];
		l--;
load:
		ret = ftl_nand_read(ftl, ftl_ppa_page(ftl, node[l]), 0,
				    ftl->walk_pg[l], ftl->geo.page_size);
		if (ret < 0)
			return ret;
		pg = ftl->walk_pg[l];
		if (!node_page_ok(ftl, pg) || node_level(pg) != l) {
			pr_err("check: bad node %#x level %u\n", node[l], l);
			return -EUCLEAN;
		}
		if (ftl->bi[ftl_ppa_blk(ftl, node[l])].kind != FTL_BK_NODE) {
			pr_err("check: node %#x not in a node block\n", node[l]);
			return -EUCLEAN;
		}
		n = node_nkeys(pg);
		if (!n) {
			pr_err("check: empty node %#x\n", node[l]);
			return -EUCLEAN;
		}
		if (l == 0 && node_is_vnode(pg)) {
			u32 dn;

			if (!vnode_decode_all(ftl, pg, ftl->merge_kv,
					      ftl->wcap0, &dn) || dn != n) {
				pr_err("check: corrupt vnode %#x\n", node[l]);
				return -EUCLEAN;
			}
		}
		for (i = 0; i < n; i++) {
			bool vn = (l == 0 && node_is_vnode(pg));
			u64 k = vn ? ftl->merge_kv[i].key : node_key(pg, i);
			u64 len = vn ? ftl->merge_kv[i].len : node_len(pg, i);
			u64 prev_end = i ? ((u64)(vn ? ftl->merge_kv[i - 1].key :
						       node_key(pg, i - 1)) +
					    (l ? 1 : (vn ? ftl->merge_kv[i - 1].len :
							   node_len(pg, i - 1)))) : 0;

			if (k < low[l] || k >= high[l] || (i && k < prev_end) ||
			    (l ? len != 0 : (!len || k + len > high[l]))) {
				pr_err("check: key %llu len %llu out of order/range in %#x\n",
				       (unsigned long long)k, (unsigned long long)len,
				       node[l]);
				return -EUCLEAN;
			}
			if (l == 0) {
				u32 v = vn ? ftl->merge_kv[i].val : node_val(pg, i);
				u32 vend = v + (u32)len - 1;
				u32 b = ftl_ppa_blk(ftl, v), j, over = 0;
				u8 want_kind = ftl_ppa_is_comp(v) ? FTL_BK_CDATA : FTL_BK_DATA;

				if (i && k == prev_end &&
				    ext_can_join(ftl,
						 vn ? ftl->merge_kv[i - 1].val :
						      node_val(pg, i - 1),
						 vn ? ftl->merge_kv[i - 1].len :
						      node_len(pg, i - 1), v)) {
					pr_err("check: unmerged runs at lba %llu in %#x\n",
					       (unsigned long long)k, node[l]);
					return -EUCLEAN;
				}
				/*
				 * A tree entry overridden by memdelta may point at a
				 * block GC has already emptied and released: the
				 * durable log supersedes it until the next commit.
				 * Only a run overridden in full can be such a run.
				 */
				for (j = 0; j < len; j++) {
					struct ftl_delta *e = ftl_md_find(&ftl->md, (u32)k + j);

					if (e && e->type != FTL_D_TOUCH)
						over++;
				}
				*nr_keys += len;
				if (over == len)
					continue;
				if (vend < v || b >= ftl->geo.nblocks ||
				    ftl_ppa_is_comp(v) != ftl_ppa_is_comp(vend) ||
				    (ftl_ppa_is_comp(v) ?
				     ftl_ppa_page(ftl, vend) != ftl_ppa_page(ftl, v) :
				     ftl_ppa_blk(ftl, vend) != b) ||
				    ftl_ppa_page(ftl, vend) % ftl->geo.ppb >= ftl->geo.ppb - 1 ||
				    ftl->bi[b].kind != want_kind) {
					pr_err("check: lba %llu+%llu -> bad ppa %#x (blk %u state %u kind %u valid %u)\n",
					       (unsigned long long)k, (unsigned long long)len,
					       v, b, b < ftl->geo.nblocks ? ftl->bi[b].state : 0,
					       b < ftl->geo.nblocks ? ftl->bi[b].kind : 0,
					       b < ftl->geo.nblocks ? ftl->bi[b].valid : 0);
					return -EUCLEAN;
				}
			}
		}
		idx[l] = 0;
	}
}

/* ---- setup ------------------------------------------------------------------ */

int ftl_btree_init(struct ftl *ftl)
{
	u32 i;

	ftl->wcap = ftl_wcap_inner(ftl->node_cap, ftl->md.max);
	ftl->wcap0 = ftl_wcap_leaf(ftl->geo.page_size >= 4096 ?
				   max(ftl->node_cap, FTL_VNODE_MAX_KEYS) :
				   ftl->node_cap, ftl->md.max);
	for (i = 0; i <= FTL_MAX_TREE_DEPTH; i++) {
		ftl->ws[i].kv = ftl_vzalloc(sizeof(struct ftl_kv) *
					    (i ? ftl->wcap : ftl->wcap0));
		if (!ftl->ws[i].kv)
			return -ENOMEM;
	}
	ftl->merge_kv = ftl_vzalloc(sizeof(struct ftl_kv) * ftl->wcap0);
	if (!ftl->merge_kv)
		return -ENOMEM;
	for (i = 0; i < FTL_MAX_TREE_DEPTH; i++) {
		ftl->walk_pg[i] = ftl_dma_alloc(ftl->geo.page_size);
		if (!ftl->walk_pg[i])
			return -ENOMEM;
	}
	ftl->nc = ftl_vzalloc(sizeof(*ftl->nc) * ftl->nc_n);
	if (!ftl->nc)
		return -ENOMEM;
	for (i = 0; i < ftl->nc_n; i++) {
		ftl->nc[i].ppa = FTL_PPA_NONE;
		ftl->nc[i].page = ftl_dma_alloc(ftl->geo.page_size);
		if (!ftl->nc[i].page)
			return -ENOMEM;
	}
	return 0;
}

void ftl_btree_free(struct ftl *ftl)
{
	u32 i;

	for (i = 0; i <= FTL_MAX_TREE_DEPTH; i++) {
		ftl_vfree(ftl->ws[i].kv);
		ftl->ws[i].kv = NULL;
	}
	ftl_vfree(ftl->merge_kv);
	ftl->merge_kv = NULL;
	for (i = 0; i < FTL_MAX_TREE_DEPTH; i++) {
		ftl_dma_free(ftl->walk_pg[i]);
		ftl->walk_pg[i] = NULL;
	}
	if (ftl->nc) {
		for (i = 0; i < ftl->nc_n; i++)
			ftl_dma_free(ftl->nc[i].page);
		ftl_vfree(ftl->nc);
		ftl->nc = NULL;
	}
}
