/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cowftl: batched delta-logged copy-on-write B-tree FTL.
 *
 * Address units
 *   sector  FTL logical block, geo.sec_size bytes (4 KiB on the iPad).
 *   lba     logical sector number exported to the block layer.
 *   ppa     physical sector address: (page << sec_shift) | slot, where
 *           page = blk * ppb + page_in_blk and slot < spp (sectors per page).
 *           Metadata pages (node, log, EC, summary, superblock) use slot 0.
 *
 * Layers (top to bottom)
 *   ftl_io.c     sector read/write/trim/flush, write buffers (streams)
 *   ftl_delta.c  memdelta (bounded RAM delta table) + on-flash delta log
 *   ftl_btree.c  copy-on-write B-tree: lookup, batched sweep flush, walk
 *   ftl_meta.c   blocks, allocation, ping-pong superblock commit, mount,
 *                crash recovery, garbage collection
 *   ftl_nand_ops raw page layer (MTD in the kernel, ftl_sim.c in tests)
 *
 * On-flash structures are only accessed through get/put_unaligned_le*():
 * no struct is ever cast onto a flash or DMA buffer.
 *
 * Locking: one mutex (ftl->lock) serialises everything. All entry points in
 * this header except ftl_create()/ftl_destroy() expect it to be held; the
 * kernel glue takes it in workqueue context only, never in the submission
 * path or in atomic context.
 */
#ifndef FTL_CORE_H
#define FTL_CORE_H

#include "ftl_compat.h"

#define FTL_FORMAT_VERSION	6	/* 2: extent leaves (12-byte node entries);
				 * 3: log pages may carry inline data;
				 * 4: LZ4 sub-page packing, compressed inline
				 *    log flush, extent delta log entries;
				 * 5: SQLite-inspired WAL payload-only fast
				 *    checksum & delta-varint B-tree leaves;
				 * 6: DuckDB cascading codecs (CONST/ZTRIM/LZ4/
				 *    RAW in clen top 4 bits), 8-slot cdata cache,
				 *    zone maps, & dual-core morsel pipelining */
#define FTL_FORMAT_MIN		2	/* oldest version this build mounts */
#define FTL_PPA_NONE		0xffffffffU
#define FTL_PPA_COMP_BIT	0x80000000U	/* bit 31: LZ4-packed sub-page PPA */
#define FTL_COMP_SHIFT		4		/* up to 16 compressed slots/page */
#define FTL_COMP_MAX_SLOTS	(1U << FTL_COMP_SHIFT)
#define FTL_CDATA_HDR_SIZE	(FTL_HDR_SIZE + FTL_COMP_MAX_SLOTS * 4) /* 96 B */
/* DuckDB cascading codec tags packed into top 4 bits of le16 clen (0 = LZ4 v4/v5) */
#define FTL_CODEC_SHIFT		12
#define FTL_CLEN_MASK		0x0fffU
#define FTL_CODEC_LZ4		0U		/* standard LZ4 block (v4/v5 compat) */
#define FTL_CODEC_ZTRIM		1U		/* [le16 lead_zeros][raw middle] */
#define FTL_CODEC_CONST		2U		/* 1-byte constant fill (memset) */
#define FTL_CODEC_RAW		3U		/* uncompressed sector (clen=0 -> sec_size) */
#define FTL_CC_SLOTS		8		/* 8-page (128 KiB) Clock cdata cache */
#define FTL_VNODE_RESTART_STRIDE 16		/* keys per restart point in VNODE */
#define FTL_VNODE_MAX_KEYS	4096U		/* upper bound for delta-varint leaf */
#define FTL_L2P_MAX_SECTORS	2097152U	/* flat in-RAM L2P mirror cap (8 GiB, 8 MiB of RAM) */
#define FTL_BATCH_PAGES		8		/* max pages per multi-page read batch */
#define FTL_WRITE_BATCH_MAX	4		/* max pages per multi-page write batch */
#define FTL_COLD_STRIPE_PAGES	4		/* pages per bus stripe on dual-bus */
#define FTL_LBA_NONE		0xffffffffU
#define FTL_BLK_NONE		0xffffffffU
#define FTL_KEY_END		0x100000000ULL	/* exclusive end of key space */
#define FTL_MAX_TREE_DEPTH	6
#define FTL_MAX_SPP		16
#define FTL_ANCHOR_SCAN		8	/* anchors = first 2 good blocks of 0..7 */
#define FTL_MAX_EC_PAGES	32
#define FTL_MAX_LOG_BLOCKS	64
#define FTL_HDR_SIZE		32
#define FTL_LOG_ENT_SIZE	16
#define FTL_NODE_ENT_SIZE	12

/* ---- on-flash page header (32 bytes, little endian) ----------------------
 *  0 magic   4 crc32 (page with this field zeroed)   8 vol_id   12 w0
 * 16 seq (u64)   24 w1   28 w2
 */
#define FTL_MAGIC_SUPER		0x42534643U	/* "CFSB" */
#define FTL_MAGIC_LOG		0x474c4643U	/* "CFLG" */
#define FTL_MAGIC_NODE		0x444e4643U	/* "CFND" */
#define FTL_MAGIC_EC		0x43454643U	/* "CFEC" */
#define FTL_MAGIC_SUM		0x4d534643U	/* "CFSM" */
#define FTL_MAGIC_FREE		0x52464643U	/* "CFFR": page 0 of a free block */
#define FTL_MAGIC_CDATA		0x44434643U	/* "CFCD": LZ4-packed data page */
#define FTL_MAGIC_VNODE		0x4e564643U	/* "CFVN": delta-varint B-tree leaf */

/* An erase-count table entry with this bit set: the block is bad (kept here
 * because some MTD drivers forget markbad at the next attach). */
#define FTL_EC_BAD		0x80000000U
/* A block whose page 0 starts with this belongs to UBI: never format over it. */
#define FTL_UBI_EC_MAGIC	0x23494255U	/* "UBI#" */

enum {
	FTL_H_MAGIC = 0,
	FTL_H_CRC = 4,
	FTL_H_VOL = 8,
	FTL_H_W0 = 12,
	FTL_H_SEQ = 16,
	FTL_H_W1 = 24,
	FTL_H_W2 = 28,
};

/*
 * Per type:
 *  SUPER seq=sb_seq w0=format version; payload below
 *  LOG   seq=log_seq w0=prev_log_ppa w1=entry_count | ninline << 24
 *        w2=next_log_blk. v3: the last ninline sector slots of the page hold
 *        data a flush found staged in a partial user page (PUT entries of
 *        this page point at them); the entries end before the first of them.
 *  NODE  seq=sb_seq of the commit that wrote it, w0 = level | nkeys << 16;
 *        payload nkeys x (le32 key, le32 val, le32 len): leaves map the run
 *        [key, key + len) to [val, val + len) (len >= 1, one data block),
 *        internal entries have len 0
 *  EC    seq=sb_seq w0=first block w1=count; payload le32 erase counts
 *  SUM   seq=sb_seq at block open w0=blk w1=nslots w2=stream; payload le32 lba
 */
enum {
	FTL_SB_PAGE_SIZE = 32,
	FTL_SB_PPB = 36,
	FTL_SB_NBLOCKS = 40,
	FTL_SB_SEC_SIZE = 44,
	FTL_SB_USER_SECTORS = 48,
	FTL_SB_ROOT = 52,
	FTL_SB_DEPTH = 56,
	FTL_SB_NODE_CAP = 60,
	FTL_SB_COMMITTED = 64,		/* u64 committed_epoch */
	FTL_SB_LOG_TAIL = 72,
	FTL_SB_LOG_NEXT_BLK = 76,
	FTL_SB_LOG_TAIL_SEQ = 80,	/* u64 */
	FTL_SB_LOG_TAIL_PREV = 88,
	FTL_SB_ANCHOR0 = 92,
	FTL_SB_ANCHOR1 = 96,
	FTL_SB_NR_EC = 100,
	FTL_SB_EC_PPA = 104,		/* FTL_MAX_EC_PAGES x le32 */
	FTL_SB_END = FTL_SB_EC_PPA + 4 * FTL_MAX_EC_PAGES,
};

#define FTL_LOG_NENT_MASK	0x007fffffU
#define FTL_LOG_FAST_CKSUM	0x00800000U	/* w1 bit 23: WAL payload-only fast cksum */
#define FTL_LOG_INLINE_SHIFT	24
#define FTL_LOG_NINLINE_MASK	0x7fU
#define FTL_LOG_COMP_INLINE	0x80000000U	/* w1 bit 31: LZ4-packed inline tail */

/* Delta log entry: le32 lba, le32 ppa, le64 (type << 56 | epoch).
 * For EXT types (v4): bits 55..46 hold run len (1..1023), bits 45..0 hold epoch. */
enum ftl_dtype {
	FTL_D_PUT = 1,		/* lba -> ppa */
	FTL_D_TRIM = 2,		/* lba unmapped */
	FTL_D_BARRIER = 3,	/* REQ_PREFLUSH point */
	FTL_D_CKPT_REF = 4,	/* first entry after a commit: lba = sb_seq */
	FTL_D_TOUCH = 5,	/* RAM only: force a CoW rewrite of lba's path */
	FTL_D_PUT_EXT = 6,	/* v4: contiguous run [lba..lba+len) -> [ppa..ppa+len) */
	FTL_D_TRIM_EXT = 7,	/* v4: contiguous unmap [lba..lba+len) */
};
#define FTL_EPOCH_MASK		((1ULL << 56) - 1)
#define FTL_EXT_EPOCH_MASK	((1ULL << 46) - 1)
#define FTL_EXT_LEN_SHIFT	46
#define FTL_EXT_LEN_MASK	0x3ffU

/* ---- geometry and raw page layer ---------------------------------------- */
struct ftl_geo {
	u32 page_size;	/* NAND page (MTD writesize) */
	u32 ppb;	/* pages per eraseblock */
	u32 nblocks;	/* eraseblocks */
	u32 sec_size;	/* FTL sector */
	u32 spp;	/* sectors per page */
	u32 sec_shift;	/* log2(spp) */
};

/*
 * Raw page layer. Return 0 on success, >0 when the read succeeded but needed
 * ECC correction (scrub hint), <0 errno. Buffers are always ftl_dma_alloc()
 * buffers (checked before the call). Reads may cover a sub-range of a page.
 */
struct ftl_nand_ops {
	int (*read)(void *ctx, u32 page, u32 off, void *buf, u32 len);
	int (*prog)(void *ctx, u32 page, const void *buf);
	int (*erase)(void *ctx, u32 blk);
	int (*isbad)(void *ctx, u32 blk);
	int (*markbad)(void *ctx, u32 blk);
	/* Optional multi-page batch ops (hitting apple_mtd dual-bus CDMA / batch prog) */
	int (*read_pages)(void *ctx, u32 page, u32 npages, void *buf);
	int (*prog_pages)(void *ctx, u32 page, u32 npages, const void *buf);
	/* Optional scatter-gather dual-bus batch ops (pages may span opposite-bus blocks) */
	int (*read_pages_vec)(void *ctx, const u32 *pages, u32 npages, void *buf);
	int (*prog_pages_vec)(void *ctx, const u32 *pages, u32 npages, const void *buf);
};

#define COWFTL_HAS_INLINE_DEFER	1
#define COWFTL_HAS_READ_SECTORS	1
#define COWFTL_HAS_V4		1
#define COWFTL_HAS_V5		1
#define COWFTL_HAS_V6		1

struct ftl_params {
	u32 memdelta_max;	/* memdelta entries (0 = default) */
	u32 node_cap;		/* B-tree fan-out override for tests (0 = page) */
	u32 ncache;		/* node cache pages (0 = default) */
	u32 log_max_blocks;	/* commit when the log spans this many blocks */
	u32 op_percent;		/* over-provisioning on top of metadata reserve */
	u32 user_sectors;	/* exported size override for tests (0 = auto) */
	u32 wl_spread;		/* static wear levelling: move the coldest block
				 * once the erase-count spread exceeds this
				 * (0 = default) */
	u32 write_batch;	/* pages per user/cold write batch (0/1 = 1 page, up to 4) */
	bool no_inline;		/* flush: never put staged data in the log page */
	bool inline_defer;	/* flush: keep inline sectors log-resident until
				 * overwritten or commit-evacuated (no rewrite) */
	bool mark_free;		/* format: erase every free block and program a
				 * marker into its page 0, so no free block of
				 * the volume reads blank (see ftl_format) */
	bool no_l2p;		/* disable in-RAM flat L2P mirror */
	bool compress;		/* v4: adaptive sub-page LZ4 data packing */
	bool comp_inline;	/* v4: LZ4-compressed inline log flush */
	bool ext_log;		/* v4: extent-encoded delta log entries */
	bool hotcold;		/* 2-bit per-LBA heat map + hot/cold dual user streams */
	bool dualbus;		/* H2FMI dual-bus twin-block striping (blk & 1) */
	bool cbw_gc;		/* invalidation-age Cost-Benefit-Wear GC victim selector */
	bool zero_elide;	/* elide all-zero sector writes via trim */
	bool pre_erase;		/* background pre-erase pool for free blocks */
	bool fast_cksum;	/* v5: SQLite WAL payload-only fast checksum */
	bool varint_leaves;	/* v5: SQLite delta-varint B-tree leaves w/ restarts */
	bool inc_gc;		/* v5: SQLite incremental partial-block GC */
	bool cascade_codec;	/* v6: DuckDB cascading CONST/ZTRIM/LZ4/RAW codecs */
	bool cdata_cache;	/* v6: scan-resistant Clock page cache */
	u32 cdata_cache_pages;	/* page cache cap (0 = FTL_CC_SLOTS = 8) */
};

/* ---- RAM structures ------------------------------------------------------ */
/* Memgraph-style compact 12-byte delta record (down from 24 B -> -192 KiB RAM,
 * 2x more entries per 32-byte Cortex-A9 L1 cache line during sort/lookup). */
struct ftl_delta {
	u32 lba;
	u32 ppa;
	u8 type;	/* FTL_D_PUT, FTL_D_TRIM or FTL_D_TOUCH */
	u8 pad[3];
};

struct ftl_memdelta {
	struct ftl_delta *ent;	/* dense array */
	u32 *hash;		/* open addressing, value = index + 1, 0 = empty */
	u32 n, max, hmask, hshift;
};

struct ftl_log {
	u8 *buf;		/* pending log page (DMA buffer) */
	u32 nent, max_ent;
	u32 cur_blk;		/* block being appended */
	u32 next_page;		/* next page in cur_blk */
	u32 next_blk;		/* pre-allocated successor (named in headers) */
	u64 seq;		/* seq of the next page written */
	u32 prev_ppa;		/* last page written */
	u32 blocks[FTL_MAX_LOG_BLOCKS + 4];	/* blocks since the durable tail */
	u32 nblocks;
	bool need_commit;	/* a log page failed to program */
	bool need_ckpt_ref;	/* next page starts with a CKPT_REF entry */
	u32 ninline;		/* data sectors in the pending page's last slots */
	bool comp_inline;	/* pending inline payload is LZ4-packed */
};

struct ftl_wslot {
	u32 lba;
	u32 old_ppa;		/* GC stream: mapping that must still hold */
	bool logged;		/* user stream: durable as inline data of a log
				 * page (memdelta points there) */
};

enum {
	FTL_ST_USER = 0,
	FTL_ST_GC = 1,
	FTL_ST_WL = 2,
	FTL_ST_COLD = 3,	/* cold sequential stream (bus 0 when dualbus) */
	FTL_ST_COLD_B = 4,	/* cold twin stream (bus 1 when dualbus) */
	FTL_NR_STREAMS = 5,
};

enum { FTL_CST_USER = 0, FTL_CST_GC = 1, FTL_NR_CSTREAMS = 2 };

/* default erase-count spread before static wear levelling moves cold data */
#define FTL_WL_SPREAD_DEFAULT	64
/* the busy (non-idle) background worker checks the spread every this many erases */
#define FTL_WL_INTERVAL		16

struct ftl_stream {
	u32 blk;		/* open data block or FTL_BLK_NONE */
	u32 next_page;
	u8 *buf;		/* cap_pages * page_size DMA buffer */
	struct ftl_wslot slot[FTL_MAX_SPP * FTL_WRITE_BATCH_MAX];
	u32 nslots;
	u32 cap_pages;		/* 1..FTL_WRITE_BATCH_MAX */
	u32 min_lba, max_lba;	/* DuckDB zone map for O(1) staging miss */
	u32 *p2l;		/* (ppb - 1) * spp lbas of the open block */
};

/* One staged FTL_MAGIC_CDATA page inside a multi-page compressed stream */
struct ftl_cpage {
	u32 nslots;		/* sectors currently packed into this page */
	u32 data_off;		/* next payload byte offset in this page */
	u32 min_lba, max_lba;	/* per-page zone map for fast staging lookup */
	u32 lba[FTL_COMP_MAX_SLOTS];
	u32 old_ppa[FTL_COMP_MAX_SLOTS];
	u16 sl_off[FTL_COMP_MAX_SLOTS];
	u16 sl_len[FTL_COMP_MAX_SLOTS];	/* top 4 bits: codec tag; low 12 bits: byte len */
};

/* Compressed sub-page packing stream (FTL_MAGIC_CDATA, batched + twin-bus striped) */
struct ftl_cstream {
	u32 blk[2];		/* open compressed block(s) (bus 0 / bus 1) or FTL_BLK_NONE */
	u32 next_page[2];
	u8 *buf;		/* cap_pages * page_size DMA buffer */
	u32 cap_pages;		/* 1..FTL_WRITE_BATCH_MAX */
	u32 cur_pg;		/* active page index in pg[0..cap_pages-1] */
	u32 nslots;		/* total sectors staged across pg[0..cur_pg] */
	u32 min_lba, max_lba;	/* DuckDB zone map across all staged pages */
	u8 active_lanes;	/* 2 for twin-bus striped FTL_CST_USER, else 1 */
	u8 lane_toggle;		/* starting lane (0 or 1) for next batch */
	struct ftl_cpage pg[FTL_WRITE_BATCH_MAX];
	u32 *p2l[2];		/* (ppb - 1) * cmax_slots lbas per open lane */
};

enum ftl_bstate {
	FTL_BS_FREE = 0,
	FTL_BS_OPEN,
	FTL_BS_CLOSED,
	FTL_BS_LOG,
	FTL_BS_ANCHOR,
	FTL_BS_BAD,
	FTL_BS_ERASED,		/* RAM-only: pre-erased free block */
};

enum ftl_bkind { FTL_BK_NONE = 0, FTL_BK_DATA, FTL_BK_NODE, FTL_BK_CDATA };

#define FTL_BF_SCRUB	0x01	/* ECC-corrected read: relocate soon */
#define FTL_BF_RETIRE	0x02	/* program failed: relocate, then mark bad */
#define FTL_BF_NOGC	0x04	/* unreadable sectors: never pick as victim */

struct ftl_blkinfo {
	u32 ec;		/* erase count */
	u32 valid;	/* live sectors (data/cdata) or live pages (node) */
	u32 total_slots;/* total packed slots for FTL_BK_CDATA (0 = default) */
	u32 min_lba;	/* DuckDB per-block LBA zone map */
	u32 max_lba;
	u64 last_inval_epoch;	/* CBW GC: epoch of most recent invalidation */
	u8 state;
	u8 kind;
	u8 flags;
};

/* Scan-resistant Clock page cache (fixed + reclaimable dynamic slots) */
struct ftl_cc_ent {
	u32 page;
	u8 ref;		/* 0 = evictable, 1 = recent, 2 = pinned during gather */
	u8 dyn;		/* 1 = __get_free_pages reclaimable kernel slot */
	u8 *data;	/* one NAND page, or NULL when dynamic slot not allocated */
};

struct ftl_kv {
	u32 key;
	u32 val;
	u32 len;	/* leaves: run length (extent); internal nodes: 0 */
};

/*
 * Working-node capacities, in entries. A leaf merge can turn each delta into
 * up to two more extents (it splits a run in three), so the leaf level and
 * the merge buffer need twice the memdelta on top of two nodes' worth.
 */
static inline u32 ftl_wcap_leaf(u32 node_cap, u32 md_max)
{
	return 2 * node_cap + 2 * md_max + 8;
}

static inline u32 ftl_wcap_inner(u32 node_cap, u32 md_max)
{
	return 2 * node_cap + md_max + 8;
}

/* One level of the batched sweep: an opened node rewritten in RAM. */
struct ftl_ws {
	bool open;
	bool dirty;
	u64 low, high;		/* key range [low, high) */
	u32 n;
	struct ftl_kv *kv;	/* capacity ftl->wcap */
	u32 pfirst, pcount;	/* parent entries this node replaces */
	u32 src;		/* ppa it was loaded from, FTL_PPA_NONE if new */
};

#define FTL_IC_SLOTS		1024	/* cached live inline sectors */
#define FTL_IC_HSIZE		2048	/* power-of-2 open-addressing hash table */
#define FTL_IC_HMASK		(FTL_IC_HSIZE - 1)
#define FTL_IC_ARENA_SIZE	(256U * 1024U)	/* compact 256 KiB compressed inline arena */

struct ftl_ncache_ent {
	u32 ppa;
	u32 stamp;
	u8 *page;		/* DMA buffer: node pages are read into it */
};

struct ftl_stats {
	u64 user_reads, user_writes, user_trims, flushes;
	u64 prog_data, prog_gc, prog_node, prog_log, prog_super, prog_ec, prog_sum;
	u64 reads, erases, commits, gc_data_blocks, gc_node_blocks, gc_moved;
	u64 replayed, log_barriers, scrub_marks, prog_fail, erase_fail;
	u64 nc_hit, nc_miss, walk_p2l;
	u64 prog_mark, bad_kept;	/* free-block markers; bad blocks from the EC table */
	u64 bad_found;			/* found bad when they were to be used */
	u64 late_gc;			/* GC in the middle of a write: a commit took the blocks */
	u64 wl_moves;			/* blocks relocated by static wear levelling */
	u64 log_inline, inline_secs;	/* log pages with inline data, sectors in them */
	u64 evac_pages;			/* user pages a commit wrote to move inline data */
	/* v4 & perf stats */
	u64 batch_reads, batch_read_pgs;/* multi-page read batches and total pages */
	u64 batch_progs, batch_prog_pgs;/* multi-page program batches and total pages */
	u64 comp_pages, comp_secs;	/* LZ4-packed data pages and sectors */
	u64 comp_raw_bytes, comp_bytes;	/* raw vs compressed payload bytes */
	u64 comp_inline_pages;		/* log pages with LZ4-compressed inline tail */
	u64 ext_log_ents, ext_log_secs;	/* extent log entries & sectors collapsed */
	u64 zero_elided;		/* all-zero sector writes turned into trims */
	u64 cold_writes, hot_writes;	/* stream routing counts */
	u64 pre_erases;			/* background pre-erases performed */
	/* v5 SQLite-inspired stats */
	u64 vnode_pages;		/* delta-varint B-tree leaf pages written */
	u64 fast_cksum_pages;		/* log/cdata pages sealed with WAL fast cksum */
	u64 gc_steps;			/* incremental partial-block GC steps */
	u64 pre_evac_pages;		/* WAL2 cooperative pre-evacuated inline pages */
	/* v6 DuckDB + Memgraph stats */
	u64 codec_const, codec_ztrim, codec_lz4, codec_raw;
	u64 cc_hit, cc_miss;		/* 8-slot Clock compressed-page cache */
	u64 bio_coalesced;		/* queued read bios merged into one batch */
	u64 morsel_overlaps;		/* dual-core async decompress/compress overlaps */
	u64 ic_arena_saved;		/* bytes saved by compressed inline arena */
	u64 mvcc_fast_reads;		/* non-blocking MVCC RAM reads during commit/erase */
	/* reads collected from several requests */
	u64 gathers, gather_pgs;	/* batches and their flash pages */
	u64 gather_reqs, gather_secs;	/* requests and sectors in them */
	u64 gather_redo;		/* batches read again request by request */
};

/* Stateful incremental partial-block GC cursor (SQLite auto_vacuum=INCREMENTAL) */
struct ftl_gc_cursor {
	bool active;
	bool is_cdata;
	u32 victim;
	u32 next_pg;
	int sid;
};

struct ftl;

/* Direct bio zero-bounce read sink (eliminates dev->io_buf copy) */
struct ftl_read_sink {
	void *ctx;
	int (*copy_out)(void *ctx, const void *src, u32 bytes, bool zero);
	u8 *(*map_sec)(void *ctx);	/* returns aligned sector dst or NULL */
	void (*unmap_sec)(void *ctx);
	/* Optional dual-core async morsel pipeline hook (ftl_blk.c) */
	int (*pipe_cdata_batch)(void *ctx, struct ftl *ftl, u32 lba0, u32 count,
				const u32 *pg_vec, u32 npgs);
};

struct ftl {
	struct ftl_geo geo;
	const struct ftl_nand_ops *ops;
	void *ctx;
	struct ftl_params par;
	struct mutex lock;
	struct rw_semaphore mvcc_sem;	/* Memgraph MVCC non-blocking reader gate */
	bool mvcc_active;		/* true during immutable commit/pre-erase windows */

	bool mounted;
	bool replaying;		/* mount: counts are upper bounds until recount */
	bool ro;
	int ro_err;
	u32 vol_id;
	u32 user_sectors;

	/* tree */
	u32 root;
	u32 depth;		/* 0 = empty tree; leaves are level 0 */
	u32 node_cap;
	u64 epoch;		/* last epoch handed out */
	u64 committed_epoch;
	u64 commit_seq;		/* sb_seq of the commit in progress (node hdrs) */

	/* ping-pong superblock */
	u64 sb_seq;
	u32 sb_ppa;		/* newest durable superblock */
	u32 anchor[2];
	u32 sb_cur;		/* anchor index being appended */
	u32 sb_next_page;

	struct ftl_memdelta md;
	u32 md_hiwat;		/* commit when md.n reaches this */
	struct ftl_log log;
	struct ftl_stream st[FTL_NR_STREAMS];
	struct ftl_cstream cst[FTL_NR_CSTREAMS];
	u32 cmax_slots;		/* compressed slots/page (0 = compression off) */
	u32 nst_blk, nst_next_page;	/* node stream */

	struct ftl_blkinfo *bi;
	u32 nfree;
	u32 nerased;		/* subset of nfree in FTL_BS_ERASED */
	u32 reserve;		/* free blocks kept back for GC and commits */
	u32 wl_erases;		/* erases since the last wear-levelling check */
	u32 ec_ppa[FTL_MAX_EC_PAGES];
	u32 nr_ec_pages;

	/* in-RAM flat L2P mirror + FalkorDB L1 presence bitmap + 2-bit heat table */
	u32 *l2p;		/* user_sectors entries (FTL_PPA_NONE = unmapped) */
	u32 *l2p_bmap;		/* 1 bit/LBA presence bitmap (5.5 KiB fits in L1!) */
	u32 l2p_n;		/* allocated entries */
	u8 *heat;		/* 2 bits/LBA frequency-decayed heat table */
	u32 heat_writes;	/* writes since last decay shift */
	u8 cold_bus;		/* active twin-block bus (0 or 1) */
	u8 cold_stripe_pgs;	/* pages programmed on current cold stripe */
	struct ftl_gc_cursor gc_cur;	/* incremental GC cursor */

	/* FalkorDB GraphBLAS-style block-state & GC live-page frontier bitmasks */
	u32 blk_bmap_words;
	u32 *bmap_free;		/* 1 bit/block: FTL_BS_FREE */
	u32 *bmap_erased;	/* 1 bit/block: FTL_BS_ERASED */
	u32 *bmap_closed;	/* 1 bit/block: FTL_BS_CLOSED */
	u32 gc_pg_words;
	u32 *gc_live_pgs;	/* 1 bit/page frontier for active GC victim */
	bool (*should_yield)(void *ctx);	/* inter-stage bg yield gate */
	void *yield_ctx;

	/* sweep */
	struct ftl_ws ws[FTL_MAX_TREE_DEPTH + 1];
	struct ftl_kv *merge_kv;
	u32 wcap;		/* entries in ws[1..].kv */
	u32 wcap0;		/* entries in ws[0].kv and merge_kv */

	/* buffers (all DMA buffers) */
	u8 *pg_a;		/* node writes, superblock, EC, summaries */
	u8 *pg_b;		/* data reads, GC page reads, mount scans */
	u32 pg_b_page;		/* cached full data page in pg_b, or FTL_PPA_NONE */
#define FTL_EVAC_BATCH		4		/* dual-bus batched compressed evac pages */
	u8 *gc_pg;		/* GC source page: a commit nested in GC reuses pg_b */
	u8 *evac_cbuf;		/* FTL_EVAC_BATCH * page_size compressed WAL evac DMA buf */
	struct ftl_cpage evac_cp[FTL_EVAC_BATCH];
	u32 evac_cur_pg;
	u8 *rbuf;		/* multi-page batch read DMA buffer */
	u32 rbuf_pages;		/* capacity of rbuf in NAND pages */
	u8 *lz4_work;		/* FTL_LZ4_WORKMEM_SIZE scratch for LZ4 compress */
	u8 *comp_tmp;		/* 1 sector + overhead scratch for LZ4 compress */
	u8 *evac_comp_tmp;	/* separate scratch for commit evacuation (never aliases comp_tmp) */
	u8 *walk_pg[FTL_MAX_TREE_DEPTH];
	u32 *gc_p2l;		/* ppb * max(spp, cmax_slots) */

	struct ftl_ncache_ent *nc;
	u32 nc_n, nc_clock;

	/* Hash-indexed Clock page cache (fixed + shrinker-backed dynamic slots) */
	struct ftl_cc_ent *cc;
	u32 *cc_hash;		/* open addressing, value = slot + 1, 0 = empty */
	u32 cc_n, cc_fixed, cc_hmask, cc_hand, cc_used;
	unsigned long cc_grow_after;

	/* Memgraph compact compressed byte arena for live log-resident inline sectors */
	u32 *ic_ppa;		/* FTL_IC_SLOTS, FTL_PPA_NONE = empty */
	u32 *ic_off;		/* FTL_IC_SLOTS, byte offset into ic_data arena */
	u16 *ic_len;		/* FTL_IC_SLOTS, packed ftl_pack_clen(clen, codec) */
	u32 *ic_hash;		/* FTL_IC_HSIZE, value = slot + 1, 0 = empty */
	u16 *ic_free;		/* free slot stack */
	u32 ic_nfree;
	u32 ic_arena_pos;
	u32 ic_arena_size;
	u8 *ic_data;		/* compact compressed arena (FTL_IC_ARENA_SIZE) */

	struct ftl_stats stats;
};

/* ---- small helpers ------------------------------------------------------- */
static inline bool ftl_ppa_is_comp(u32 ppa)
{
	return ppa != FTL_PPA_NONE && (ppa & FTL_PPA_COMP_BIT) != 0;
}

static inline u32 ftl_ppa_page(const struct ftl *ftl, u32 ppa)
{
	if (ftl_ppa_is_comp(ppa))
		return (ppa & ~FTL_PPA_COMP_BIT) >> FTL_COMP_SHIFT;
	return ppa >> ftl->geo.sec_shift;
}

static inline u32 ftl_ppa_slot(const struct ftl *ftl, u32 ppa)
{
	if (ftl_ppa_is_comp(ppa))
		return ppa & (FTL_COMP_MAX_SLOTS - 1);
	return ppa & (ftl->geo.spp - 1);
}

static inline u32 ftl_ppa_blk(const struct ftl *ftl, u32 ppa)
{
	return ftl_ppa_page(ftl, ppa) / ftl->geo.ppb;
}

static inline u32 ftl_page_ppa(const struct ftl *ftl, u32 page)
{
	return page << ftl->geo.sec_shift;
}

static inline u32 ftl_comp_ppa(u32 page, u32 slot)
{
	return FTL_PPA_COMP_BIT | (page << FTL_COMP_SHIFT) | slot;
}

static inline u32 ftl_blk_page(const struct ftl *ftl, u32 blk, u32 pg)
{
	return blk * ftl->geo.ppb + pg;
}

static inline void ftl_blk_set_state(struct ftl *ftl, u32 blk, u8 st)
{
	u32 w = blk >> 5;
	u32 bit = 1U << (blk & 31U);

	ftl->bi[blk].state = st;
	if (!ftl->bmap_free)
		return;
	if (st == FTL_BS_FREE)
		ftl->bmap_free[w] |= bit;
	else
		ftl->bmap_free[w] &= ~bit;
	if (st == FTL_BS_ERASED)
		ftl->bmap_erased[w] |= bit;
	else
		ftl->bmap_erased[w] &= ~bit;
	if (st == FTL_BS_CLOSED)
		ftl->bmap_closed[w] |= bit;
	else
		ftl->bmap_closed[w] &= ~bit;
}

static inline void ftl_l2p_set(struct ftl *ftl, u32 lba, u32 ppa)
{
	if (!ftl->l2p || lba >= ftl->l2p_n)
		return;
	ftl->l2p[lba] = ppa;
	if (ftl->l2p_bmap) {
		if (ppa == FTL_PPA_NONE)
			ftl->l2p_bmap[lba >> 5] &= ~(1U << (lba & 31U));
		else
			ftl->l2p_bmap[lba >> 5] |= 1U << (lba & 31U);
	}
}

static inline u32 ftl_l2p_skip_unmapped(const struct ftl *ftl, u32 lba, u32 max_n)
{
	u32 end = min_t(u32, lba + max_n, ftl->l2p_n);
	u32 cur = lba;

	if (!ftl->l2p_bmap || cur >= end)
		return 0;
	if (cur & 31U) {
		u32 w = ftl->l2p_bmap[cur >> 5] >> (cur & 31U);
		u32 rem = min_t(u32, 32U - (cur & 31U), end - cur);

		if (w)
			return min_t(u32, (u32)__builtin_ctz(w), rem);
		cur += rem;
	}
	while (cur + 32U <= end && ftl->l2p_bmap[cur >> 5] == 0U)
		cur += 32U;
	if (cur < end) {
		u32 w = ftl->l2p_bmap[cur >> 5];
		u32 rem = end - cur;

		if (w)
			cur += min_t(u32, (u32)__builtin_ctz(w), rem);
		else
			cur += rem;
	}
	return cur - lba;
}

static inline u16 ftl_pack_clen(u32 clen, u8 codec)
{
	if (codec == FTL_CODEC_RAW)
		return (u16)((u32)FTL_CODEC_RAW << FTL_CODEC_SHIFT);
	return (u16)(((u32)codec << FTL_CODEC_SHIFT) | (clen & FTL_CLEN_MASK));
}

static inline u8 ftl_unpack_codec(u16 raw_clen)
{
	return (u8)(raw_clen >> FTL_CODEC_SHIFT);
}

static inline u32 ftl_unpack_clen(u16 raw_clen, u32 sec_size)
{
	u8 codec = ftl_unpack_codec(raw_clen);

	if (codec == FTL_CODEC_RAW)
		return sec_size;
	return raw_clen & FTL_CLEN_MASK;
}

static inline bool ftl_codec_entry_ok(u16 raw_clen, u32 sec_size, u32 *clen_out,
				      u8 *codec_out)
{
	u8 codec = ftl_unpack_codec(raw_clen);
	u32 clen;

	if (codec > FTL_CODEC_RAW)
		return false;
	if (codec == FTL_CODEC_RAW) {
		if ((raw_clen & FTL_CLEN_MASK) != 0)
			return false;
		clen = sec_size;
	} else {
		clen = raw_clen & FTL_CLEN_MASK;
		if (!clen || clen > sec_size)
			return false;
		if (codec == FTL_CODEC_CONST && clen != 1)
			return false;
		if (codec == FTL_CODEC_ZTRIM && clen < 3)
			return false;
	}
	if (clen_out)
		*clen_out = clen;
	if (codec_out)
		*codec_out = codec;
	return true;
}

/* header helpers (ftl_meta.c) */
void ftl_hdr_init(const struct ftl *ftl, u8 *pg, u32 magic, u64 seq,
		  u32 w0, u32 w1, u32 w2);
void ftl_hdr_seal(const struct ftl *ftl, u8 *pg);
bool ftl_hdr_check(const struct ftl *ftl, const u8 *pg, u32 magic);
void ftl_log_seal_fast(const struct ftl *ftl, u8 *pg, u32 nent, u32 k,
		       bool comp_inline, u32 comp_end);
bool ftl_log_check(const struct ftl *ftl, const u8 *pg);
void ftl_cdata_seal_fast(const struct ftl *ftl, u8 *pg, u32 data_off);
bool ftl_cdata_check(const struct ftl *ftl, const u8 *pg);

/* ---- raw page layer wrappers (ftl_meta.c) -------------------------------- */
int ftl_nand_read(struct ftl *ftl, u32 page, u32 off, void *buf, u32 len);
int ftl_nand_read_pages(struct ftl *ftl, u32 page, u32 npages, void *buf);
int ftl_nand_read_pages_vec(struct ftl *ftl, const u32 *pages, u32 npages, void *buf);
int ftl_nand_prog(struct ftl *ftl, u32 page, const void *buf);
int ftl_nand_prog_pages(struct ftl *ftl, u32 page, u32 npages, const void *buf);
int ftl_nand_prog_pages_vec(struct ftl *ftl, const u32 *pages, u32 npages, const void *buf);
int ftl_nand_erase(struct ftl *ftl, u32 blk);

/* ---- blocks (ftl_meta.c) ------------------------------------------------- */
int ftl_blk_alloc(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		  u32 *out);
int ftl_blk_alloc_bus(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		      int prefer_bus, u32 *out);
int ftl_blk_alloc_worn(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		       u32 *out);
void ftl_blk_release(struct ftl *ftl, u32 blk);
int ftl_pre_erase_one(struct ftl *ftl);
void ftl_valid_inc(struct ftl *ftl, u32 ppa);
void ftl_valid_dec(struct ftl *ftl, u32 ppa);
void ftl_set_ro(struct ftl *ftl, int err, const char *why);
int ftl_node_page_alloc(struct ftl *ftl, u32 *page);
int ftl_l2p_alloc(struct ftl *ftl, u32 sectors);

/* ---- memdelta + log (ftl_delta.c) ---------------------------------------- */
int ftl_md_init(struct ftl_memdelta *md, u32 max);
void ftl_md_free(struct ftl_memdelta *md);
void ftl_md_reset(struct ftl_memdelta *md);
struct ftl_delta *ftl_md_find(struct ftl_memdelta *md, u32 lba);
void ftl_md_sort(struct ftl_memdelta *md);
void ftl_md_sort_only(struct ftl_memdelta *md);
void ftl_md_rebuild_hash(struct ftl_memdelta *md);
int ftl_md_touch(struct ftl *ftl, u32 lba);
int ftl_map_lookup(struct ftl *ftl, u32 lba, u32 *ppa);
int ftl_map_update(struct ftl *ftl, u32 lba, u32 ppa, u8 type, bool log);
int ftl_map_update_known(struct ftl *ftl, u32 lba, u32 old, u32 ppa, u8 type,
			 bool log);
int ftl_map_update_nolog(struct ftl *ftl, u32 lba, u32 ppa);
int ftl_map_apply_ext(struct ftl *ftl, u32 lba, u32 ppa, u32 len, u8 type,
		      const u32 *olds);
int ftl_log_init(struct ftl *ftl);
void ftl_log_free(struct ftl *ftl);
int ftl_log_append(struct ftl *ftl, u8 type, u32 lba, u32 ppa, u64 epoch);
int ftl_log_append_ext(struct ftl *ftl, u8 type, u32 lba, u32 ppa, u32 len,
		       u64 epoch);
int ftl_log_sync(struct ftl *ftl);
int ftl_log_make_room(struct ftl *ftl, u32 n);
int ftl_log_reserve_page(struct ftl *ftl, u32 *page);
int ftl_log_open_fresh(struct ftl *ftl);
void ftl_log_after_commit(struct ftl *ftl);
u32 ftl_log_tail_ppa(const struct ftl *ftl);
int ftl_log_replay(struct ftl *ftl, u32 tail_ppa, u64 tail_seq, u32 tail_prev,
		   u32 next_blk);

/* ---- B-tree (ftl_btree.c) ------------------------------------------------ */
int ftl_btree_init(struct ftl *ftl);
void ftl_btree_free(struct ftl *ftl);
int ftl_btree_lookup(struct ftl *ftl, u32 lba, u32 *ppa);
int ftl_btree_lookup_extent(struct ftl *ftl, u32 lba, u32 *ppa, u32 *len,
			    u64 *next_key);
int ftl_btree_flush(struct ftl *ftl, const struct ftl_delta *d, u32 m, u64 seq);
typedef int (*ftl_walk_fn)(struct ftl *ftl, void *arg, u32 level, u32 node_ppa,
			   u32 key, u32 val);
int ftl_btree_walk(struct ftl *ftl, ftl_walk_fn fn, void *arg);
int ftl_btree_node_live(struct ftl *ftl, u32 ppa, u32 level, u32 key,
			bool *live);
void ftl_nc_invalidate_blk(struct ftl *ftl, u32 blk);
int ftl_btree_check(struct ftl *ftl, u32 *nr_keys);

/* ---- commit, mount, GC (ftl_meta.c) -------------------------------------- */
struct ftl *ftl_create(const struct ftl_geo *geo, const struct ftl_nand_ops *ops,
		       void *ctx, const struct ftl_params *par);
void ftl_destroy(struct ftl *ftl);
int ftl_format(struct ftl *ftl);
int ftl_mount(struct ftl *ftl);
int ftl_unmount(struct ftl *ftl);
int ftl_commit(struct ftl *ftl);
int ftl_gc_one(struct ftl *ftl);
int ftl_gc_step(struct ftl *ftl, u32 page_budget);
int ftl_gc_block(struct ftl *ftl, u32 victim);
int ftl_wear_level(struct ftl *ftl, u32 spread);
void ftl_wear_range(struct ftl *ftl, u32 *cold_blk, u32 *cold_ec, u32 *max_ec);
int ftl_ensure_free(struct ftl *ftl);
int ftl_geo_init(struct ftl_geo *geo, u32 page_size, u32 ppb, u32 nblocks,
		 u32 sec_size);
int ftl_check_counts(struct ftl *ftl);
int ftl_peek_sec_size(const struct ftl_nand_ops *ops, void *ctx, u32 page_size,
		      u32 ppb, u32 *sec_size);

/* ---- sector I/O (ftl_io.c) ----------------------------------------------- */
int ftl_read_sector(struct ftl *ftl, u32 lba, void *dst);
int ftl_read_sectors(struct ftl *ftl, u32 lba, u32 n, void *dst);
bool ftl_read_where(const struct ftl *ftl, u32 lba, u32 *ppa);
int ftl_read_decode(const struct ftl *ftl, u32 ppa, const u8 *pg, void *dst);
int ftl_read_sectors_sink(struct ftl *ftl, u32 lba, u32 n,
			  const struct ftl_read_sink *sink);
int ftl_read_mvcc_ram(const struct ftl *ftl, u32 lba, u32 n,
		      const struct ftl_read_sink *sink);
void ftl_mvcc_enter(struct ftl *ftl);
void ftl_mvcc_exit(struct ftl *ftl);
int ftl_write_sector(struct ftl *ftl, u32 lba, const void *src);
int ftl_write_sectors(struct ftl *ftl, u32 lba, u32 n, const void *src,
		      bool is_seq_cold, bool hint_hot);
int ftl_trim(struct ftl *ftl, u32 lba, u32 n);
int ftl_flush(struct ftl *ftl);
int ftl_maintain(struct ftl *ftl, bool idle);
int ftl_pre_evacuate_step(struct ftl *ftl, u32 max_pages);
int ftl_stream_program(struct ftl *ftl, int sid);
int ftl_stream_add(struct ftl *ftl, int sid, u32 lba, const void *src,
		   u32 old_ppa);
int ftl_cstream_program(struct ftl *ftl, int csid);
int ftl_cstream_add_raw(struct ftl *ftl, int csid, u32 lba, const u8 *cdata,
			u32 clen, u8 codec, u32 old_ppa);
int ftl_cdata_decode_slot(const struct ftl *ftl, const u8 *pg, u32 slot,
			  void *dst);
int ftl_log_decode_comp_inline(const struct ftl *ftl, const u8 *pg, u32 nent,
			       u32 k, u32 slot, void *dst);
bool ftl_stream_pending(const struct ftl *ftl);
bool ftl_need_commit(const struct ftl *ftl);
int ftl_evacuate_log_data(struct ftl *ftl);
void ftl_ic_invalidate(struct ftl *ftl, u32 ppa);
void ftl_ic_reset(struct ftl *ftl);
void ftl_cc_invalidate_page(struct ftl *ftl, u32 page);
void ftl_cc_invalidate_blk(struct ftl *ftl, u32 blk);
void ftl_cc_reset(struct ftl *ftl);
const u8 *ftl_cc_lookup_pin(struct ftl *ftl, u32 page, u32 *slot_out);
void ftl_cc_unpin(struct ftl *ftl, u32 slot);
void ftl_cc_insert(struct ftl *ftl, u32 page, const u8 *pg);
unsigned long ftl_cc_count_reclaimable(const struct ftl *ftl);
unsigned long ftl_cc_shrink(struct ftl *ftl, unsigned long nr_to_scan);
int ftl_encode_sector_cascade(u32 sec, bool cascade, const u8 *src, u8 *dst,
			      u32 dst_cap, void *lz4_work, u32 *out_len,
			      u8 *out_codec);
int ftl_decode_sector_codec(u32 sec, const u8 *src, u32 clen, u8 codec,
			    void *dst);
int ftl_write_precompressed(struct ftl *ftl, u32 lba, const u8 *raw,
			    const u8 *cdata, u32 clen, u8 codec,
			    bool is_seq_cold, bool hint_hot);

#endif /* FTL_CORE_H */
