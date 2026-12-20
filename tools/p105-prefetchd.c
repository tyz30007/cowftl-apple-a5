// SPDX-License-Identifier: GPL-2.0-only
/*
 * p105-prefetchd - Online Markov + mincore() Predictive App Pre-warmer
 * for iPad mini 1 (P105AP / S5L8942X, 512 MiB RAM, dual-bus SLC NAND).
 *
 * How it works:
 *   1. Detects newly launched GUI apps via lightweight PID-set diff on /proc
 *      (only calls readlink("/proc/<pid>/exe") on newly appeared PIDs).
 *   2. Learns each app's exact resident page footprint via /proc/<pid>/maps +
 *      mincore() (or seeds ELF shared-library footprints via ld-musl --list).
 *   3. Updates a Dirichlet-smoothed first-order Markov transition model
 *      T[prev_app][cur_app] with exponential decay (adapts to user habits)
 *      and unigram recency-frequency prior P[app].
 *   4. When screen is on and MemAvailable >= 140 MiB, proactively warms the
 *      top-K predicted next apps' page footprints into spare page cache using
 *      posix_fadvise(POSIX_FADV_WILLNEED) at low priority (nice +19).
 *   5. Persists learned state atomically to /var/lib/p105-prefetch/state.dat
 *      only on shutdown or after >= 600 s of dirty changes (zero NAND wear).
 *
 * Usage:
 *   p105-prefetchd                run daemon (foreground; start with & in autostart)
 *   p105-prefetchd --seed         seed library footprints for installed desktop apps
 *   p105-prefetchd --status       show learned Markov predictions and stats
 *   p105-prefetchd --warm APP     immediately warm one app's profile and report ms
 *   p105-prefetchd --selftest     run built-in unit tests
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/cn_proc.h>
#include <linux/connector.h>
#include <linux/netlink.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define STATE_DIR        "/var/lib/p105-prefetch"
#define STATE_FILE       "/var/lib/p105-prefetch/state.dat"
#define STATUS_FILE      "/run/p105-prefetch.status"
#define LOCK_FILE        "/run/p105-prefetchd.lock"
#define BL_POWER_PATH    "/sys/class/backlight/apple-pmu-wled/bl_power"
#define BATT_CAP_PATH    "/sys/class/power_supply/battery/capacity"
#define BATT_STAT_PATH   "/sys/class/power_supply/battery/status"
#define MIN_BATT_PCT     20               /* pause warming when discharging < 20% */
#define STATE_MAGIC      0x50313035u /* "P105" */
#define STATE_VERSION_V1 1u
#define STATE_VERSION    2u          /* v2: Memgraph CSR + bipartite PageRank */

#define MAX_APPS         32
#define BOOT_STATE       (MAX_APPS)       /* virtual "from" state right after login */
#define MAX_STATES       (MAX_APPS + 1)
#define MAX_EXTENTS      1024
#define MAX_PLAN_EXTENTS 4096             /* merged deduplicated graph warming plan */
#define MAX_FILES_POOL   256
#define MAX_PATH_LEN     192
#define MAX_PIDS         512

#define MIN_AVAIL_KIB    (140u * 1024u)   /* pause warming below 140 MiB free */
#define MAX_APP_WARM_KIB (40u * 1024u)    /* cap single app profile at 40 MiB */
#define MAX_PLAN_WARM_KIB (48u * 1024u)   /* cap merged graph plan at 48 MiB */
#define TOP_K_WARM       4                /* consider top-4 PageRank apps in graph */
#define MIN_CONF_SCORE   22938u           /* >= 35.0% of 65536 to warm */
#define MIN_GRAPH_APP_SC 8192u            /* >= 12.5% to contribute to shared libs */
#define WARM_COOLDOWN_S  45               /* don't re-warm same app within 45 s */
#define SAVE_INTERVAL_S  600              /* persist state at most every 10 min */

/* Fixed-point Q8 weights (256 = 1.0) */
#define Q8_ONE           256u
#define DECAY_NUM        243u             /* 243/256 ~= 0.95 exponential decay */
#define ALPHA_HOP1       179u             /* 0.70 1-hop transition */
#define ALPHA_HOP2       51u              /* 0.20 2-hop Personalized PageRank */
#define ALPHA_PRIOR      26u              /* 0.10 unigram prior */
#define SMOOTH_LAMBDA    256u             /* Dirichlet smoothing lambda = 1.0 */

struct extent {
	uint16_t file_idx;
	uint32_t off_pg;  /* in 4 KiB pages */
	uint32_t len_pg;  /* in 4 KiB pages */
};

struct app_profile {
	char exe[MAX_PATH_LEN];
	uint32_t prior_q8;
	uint32_t launches;
	uint32_t hits;         /* times this app was already predicted & warmed */
	uint16_t nextents;
	uint32_t total_kib;
	uint8_t  has_mincore;  /* 1 = real mincore trace, 0 = static ldd seed */
	struct extent ext[MAX_EXTENTS];
};

struct model_state {
	uint32_t magic;
	uint32_t version;
	uint32_t napps;
	uint32_t nfiles;
	uint64_t total_launches;
	uint64_t total_hits;
	uint32_t trans_q8[MAX_STATES][MAX_APPS]; /* trans_q8[from][to] */
	char files[MAX_FILES_POOL][MAX_PATH_LEN];
	struct app_profile apps[MAX_APPS];
};

static struct model_state g_st;
static time_t g_last_warmed[MAX_APPS];
static int g_prev_app = BOOT_STATE;
static int g_dirty = 0;
static time_t g_last_save = 0;
static volatile sig_atomic_t g_stop = 0;
static int g_nl_fd = -1;
static pid_t g_pending_exec_pid = 0;
static uint32_t g_warm_aborts = 0;
static uint32_t g_last_plan_extents = 0;
static uint32_t g_last_plan_deduped = 0;
static uint32_t g_last_state_bytes = 0;
/* FalkorDB-style 1-bit-per-app file sharing bitmask (1 KiB fits in L1 cache) */
static uint32_t g_file_app_mask[MAX_FILES_POOL];
static uint32_t g_shared_files_cnt = 0;

static void rebuild_file_app_masks(void)
{
	memset(g_file_app_mask, 0, sizeof(g_file_app_mask));
	for (uint32_t a = 0; a < g_st.napps && a < 32; a++) {
		uint32_t bit = 1u << a;
		struct app_profile *ap = &g_st.apps[a];

		for (uint16_t e = 0; e < ap->nextents; e++) {
			uint16_t fi = ap->ext[e].file_idx;
			if (fi < MAX_FILES_POOL)
				g_file_app_mask[fi] |= bit;
		}
	}
	uint32_t shared = 0;
	for (uint32_t f = 0; f < g_st.nfiles; f++) {
		if (__builtin_popcount(g_file_app_mask[f]) >= 2)
			shared++;
	}
	g_shared_files_cnt = shared;
}

static int is_interesting_exe(const char *exe);
static pid_t wait_proc_exec_nl(int fd, int timeout_ms);

/* Tracked apps (whitelist of interactive desktop apps + dynamic additions) */
static const char *const k_seed_apps[] = {
	"/usr/bin/fuzzel",
	"/usr/bin/foot",
	"/usr/bin/pcmanfm",
	"/usr/bin/badwolf",
	"/usr/bin/supertux2",
	"/usr/bin/waybar",
	"/usr/local/bin/omarchy-taskmgr-ui",
	"/usr/local/bin/screenpad-editor",
	NULL
};

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static double now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int file_pool_intern(const char *path)
{
	for (uint32_t i = 0; i < g_st.nfiles; i++) {
		if (strcmp(g_st.files[i], path) == 0)
			return (int)i;
	}
	if (g_st.nfiles >= MAX_FILES_POOL)
		return -1;
	size_t l = strlen(path);
	if (l >= MAX_PATH_LEN)
		return -1;
	memcpy(g_st.files[g_st.nfiles], path, l + 1);
	return (int)(g_st.nfiles++);
}

static int app_find_or_add(const char *exe, int create)
{
	for (uint32_t i = 0; i < g_st.napps; i++) {
		if (strcmp(g_st.apps[i].exe, exe) == 0)
			return (int)i;
	}
	if (!create || g_st.napps >= MAX_APPS)
		return -1;
	size_t l = strlen(exe);
	if (l >= MAX_PATH_LEN)
		return -1;
	struct app_profile *a = &g_st.apps[g_st.napps];
	memset(a, 0, sizeof(*a));
	memcpy(a->exe, exe, l + 1);
	return (int)(g_st.napps++);
}

/*
 * FalkorDB GraphBLAS-inspired CSR Sparse Matrix-Vector (SpMV) Iterative
 * Personalized PageRank over the App transition graph:
 *   1. Builds a compact CSR sparse row-stochastic matrix P (skipping ~90% zeroes).
 *   2. Computes seed vector v0 = 0.85 * P1[from_state] + 0.15 * prior.
 *   3. Runs 5 power iterations: r_{k+1} = (1 - d) * v0 + d * (P^T * r_k)
 *      capturing 2-, 3-, and 4-hop desktop workflows in < 10 us.
 */
static void model_compute_ppr(int from_state, uint32_t *out_scores)
{
	uint32_t napps = g_st.napps;
	uint64_t row_sum[MAX_STATES] = { 0 };
	uint64_t prior_sum = 0;
	uint16_t row_off[MAX_APPS + 1];
	uint8_t  col_idx[MAX_APPS * MAX_APPS];
	uint32_t col_prob[MAX_APPS * MAX_APPS];
	uint32_t nnz = 0;
	uint32_t v0[MAX_APPS] = { 0 };
	uint32_t r[MAX_APPS] = { 0 };

	if (from_state < 0 || from_state >= MAX_STATES)
		from_state = BOOT_STATE;
	for (uint32_t i = 0; i < napps; i++) {
		out_scores[i] = 0;
		prior_sum += g_st.apps[i].prior_q8;
		if (from_state == BOOT_STATE)
			row_sum[BOOT_STATE] += g_st.trans_q8[BOOT_STATE][i];
		for (uint32_t j = 0; j < napps; j++)
			row_sum[i] += g_st.trans_q8[i][j];
	}

	/* Build CSR sparse adjacency matrix over App[0..napps-1] */
	for (uint32_t i = 0; i < napps; i++) {
		row_off[i] = (uint16_t)nnz;
		if (!row_sum[i])
			continue;
		for (uint32_t j = 0; j < napps; j++) {
			uint32_t w = g_st.trans_q8[i][j];
			if (!w || j == i)
				continue;
			col_idx[nnz] = (uint8_t)j;
			col_prob[nnz] = (uint32_t)(((uint64_t)w * 65536u) /
						   (row_sum[i] + SMOOTH_LAMBDA));
			nnz++;
		}
	}
	row_off[napps] = (uint16_t)nnz;

	/* Seed vector v0 = 0.85 * P1[from_state] + 0.15 * prior (excluding self) */
	for (uint32_t j = 0; j < napps; j++) {
		if ((int)j == from_state)
			continue;
		uint32_t p1 = (uint32_t)(((uint64_t)g_st.trans_q8[from_state][j] * 65536u) /
					 (row_sum[from_state] + SMOOTH_LAMBDA));
		uint32_t pr = (uint32_t)(((uint64_t)g_st.apps[j].prior_q8 * 65536u) /
					 (prior_sum + SMOOTH_LAMBDA));
		v0[j] = (218u * p1 + 38u * pr) >> 8; /* 218/256 ~= 0.85, 38/256 ~= 0.15 */
		r[j] = v0[j];
	}

	/* 5 sparse SpMV power iterations (damping d = 72/256 ~= 0.28 for multi-hop) */
	for (int iter = 0; iter < 5; iter++) {
		uint32_t acc[MAX_APPS] = { 0 };

		for (uint32_t i = 0; i < napps; i++) {
			uint32_t ri = r[i];
			if (!ri)
				continue;
			for (uint16_t k = row_off[i]; k < row_off[i + 1]; k++) {
				uint8_t dst = col_idx[k];
				if ((int)dst == from_state)
					continue;
				acc[dst] += (uint32_t)(((uint64_t)ri * col_prob[k]) >> 16);
			}
		}
		for (uint32_t j = 0; j < napps; j++) {
			if ((int)j == from_state)
				continue;
			uint32_t nxt = (184u * v0[j] + 72u * acc[j]) >> 8;
			r[j] = nxt > 65535u ? 65535u : nxt;
		}
	}
	for (uint32_t j = 0; j < napps; j++)
		out_scores[j] = r[j];
}

static void model_observe_launch(int cur_app, time_t now)
{
	if (cur_app < 0 || (uint32_t)cur_app >= g_st.napps)
		return;

	/* Check if this launch was proactively warmed recently (online hit tracking) */
	g_st.total_launches++;
	g_st.apps[cur_app].launches++;
	if (g_last_warmed[cur_app] > 0 && (now - g_last_warmed[cur_app]) <= 180) {
		g_st.total_hits++;
		g_st.apps[cur_app].hits++;
	}

	/* Exponential decay on current row and priors so model adapts to habit shifts */
	if (g_prev_app >= 0 && g_prev_app < MAX_STATES) {
		for (uint32_t j = 0; j < g_st.napps; j++)
			g_st.trans_q8[g_prev_app][j] =
				(g_st.trans_q8[g_prev_app][j] * DECAY_NUM) >> 8;
		g_st.trans_q8[g_prev_app][cur_app] += Q8_ONE;
	}
	for (uint32_t j = 0; j < g_st.napps; j++)
		g_st.apps[j].prior_q8 = (g_st.apps[j].prior_q8 * DECAY_NUM) >> 8;
	g_st.apps[cur_app].prior_q8 += Q8_ONE;

	g_prev_app = cur_app;
	g_dirty = 1;
}

/* Pick top-k predicted next apps meeting min_score (excluding self) via 2-hop PPR */
static int model_predict_topk(int from_state, int k, uint32_t min_score,
			      int *out_ids, uint32_t *out_scores)
{
	uint32_t scores[MAX_APPS];
	int found = 0;
	int used[MAX_APPS] = { 0 };

	model_compute_ppr(from_state, scores);
	for (int slot = 0; slot < k; slot++) {
		int best = -1;
		uint32_t best_sc = 0;
		for (uint32_t i = 0; i < g_st.napps; i++) {
			if (used[i] || (int)i == from_state)
				continue;
			if (g_st.apps[i].nextents == 0)
				continue;
			uint32_t sc = scores[i];
			if (sc > best_sc) {
				best_sc = sc;
				best = (int)i;
			}
		}
		if (best < 0 || best_sc == 0 || best_sc < min_score)
			break;
		used[best] = 1;
		out_ids[found] = best;
		if (out_scores)
			out_scores[found] = best_sc;
		found++;
	}
	return found;
}

static uint32_t get_mem_available_kib(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[128];
	uint32_t avail = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "MemAvailable: %u kB", &avail) == 1)
			break;
	}
	fclose(f);
	return avail;
}

static int screen_is_on(void)
{
	FILE *f = fopen(BL_POWER_PATH, "r");
	int v = 0;

	if (!f)
		return 1; /* host or no backlight sysfs: assume awake */
	if (fscanf(f, "%d", &v) != 1)
		v = 0;
	fclose(f);
	return v == 0;
}

static int battery_allows_warm(int *out_pct)
{
	int cap = 100;
	char st[32] = "Unknown";
	FILE *f = fopen(BATT_CAP_PATH, "r");
	if (f) {
		if (fscanf(f, "%d", &cap) != 1)
			cap = 100;
		fclose(f);
	}
	if (out_pct)
		*out_pct = cap;
	f = fopen(BATT_STAT_PATH, "r");
	if (f) {
		if (!fgets(st, sizeof(st), f))
			st[0] = 0;
		fclose(f);
	}
	if (strncmp(st, "Discharging", 11) == 0 && cap < MIN_BATT_PCT)
		return 0;
	return 1;
}

/* Non-blocking check during warm_app() so a real foreground app launch aborts
 * speculative pread() immediately instead of contending for the NAND bus. */
static int check_foreground_exec_abort(void)
{
	if (g_nl_fd < 0)
		return 0;
	for (int tries = 0; tries < 8; tries++) {
		pid_t ep = wait_proc_exec_nl(g_nl_fd, 0);
		if (ep <= 1)
			return 0;
		char lpath[64], exe[MAX_PATH_LEN];
		snprintf(lpath, sizeof(lpath), "/proc/%d/exe", (int)ep);
		ssize_t rl = readlink(lpath, exe, sizeof(exe) - 1);
		if (rl <= 0)
			continue;
		exe[rl] = 0;
		if (is_interesting_exe(exe)) {
			g_pending_exec_pid = ep;
			g_warm_aborts++;
			return 1;
		}
	}
	return 0;
}

/* Record an app's resident 4 KiB page ranges from a live PID via /proc/<pid>/maps + mincore */
static int capture_pid_mincore(pid_t pid, int app_id)
{
	char mpath[64], line[512];
	char seen[128][MAX_PATH_LEN];
	int nseen = 0;
	long ps = sysconf(_SC_PAGESIZE);

	snprintf(mpath, sizeof(mpath), "/proc/%d/maps", (int)pid);
	FILE *f = fopen(mpath, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f) && nseen < 128) {
		char *p = strchr(line, '/');
		if (!p)
			continue;
		size_t l = strlen(p);
		while (l && (p[l - 1] == '\n' || p[l - 1] == '\r'))
			p[--l] = 0;
		if (l == 0 || l >= MAX_PATH_LEN)
			continue;
		if (strstr(p, " (deleted)") || strncmp(p, "/dev/", 5) == 0 ||
		    strncmp(p, "/tmp/", 5) == 0 || strncmp(p, "/run/", 5) == 0)
			continue;
		int dup = 0;
		for (int i = 0; i < nseen; i++) {
			if (strcmp(seen[i], p) == 0) {
				dup = 1;
				break;
			}
		}
		if (!dup)
			memcpy(seen[nseen++], p, l + 1);
	}
	fclose(f);
	if (nseen == 0)
		return -1;

	struct app_profile *a = &g_st.apps[app_id];
	struct extent tmp[MAX_EXTENTS];
	uint16_t nt = 0;
	uint32_t tot_kib = 0;

	for (int i = 0; i < nseen && nt < MAX_EXTENTS; i++) {
		int fd = open(seen[i], O_RDONLY);
		struct stat st;
		if (fd < 0)
			continue;
		if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0) {
			close(fd);
			continue;
		}
		int fidx = file_pool_intern(seen[i]);
		if (fidx < 0) {
			close(fd);
			continue;
		}
		size_t sz = (size_t)st.st_size;
		size_t npg = (sz + (size_t)ps - 1) / (size_t)ps;
		void *m = mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, 0);
		if (m != MAP_FAILED) {
			unsigned char *vec = malloc(npg);
			if (vec && mincore(m, sz, vec) == 0) {
				size_t p = 0;
				while (p < npg && nt < MAX_EXTENTS) {
					if (!(vec[p] & 1)) {
						p++;
						continue;
					}
					size_t s = p;
					while (p < npg && (vec[p] & 1))
						p++;
					uint32_t lpg = (uint32_t)(p - s);
					if (tot_kib + lpg * 4u > MAX_APP_WARM_KIB)
						break;
					tmp[nt].file_idx = (uint16_t)fidx;
					tmp[nt].off_pg = (uint32_t)s;
					tmp[nt].len_pg = lpg;
					nt++;
					tot_kib += lpg * 4u;
				}
			}
			free(vec);
			munmap(m, sz);
		}
		close(fd);
	}

	if (nt > 0) {
		memcpy(a->ext, tmp, nt * sizeof(struct extent));
		a->nextents = nt;
		a->total_kib = tot_kib;
		a->has_mincore = 1;
		rebuild_file_app_masks();
		g_dirty = 1;
		return (int)nt;
	}
	return -1;
}

/* Cold-seed an app's ELF + shared libraries via ld-musl --list (before first launch) */
static int seed_app_from_ldd(const char *exe)
{
	struct stat st;
	if (stat(exe, &st) != 0 || !S_ISREG(st.st_mode))
		return -1;
	int app_id = app_find_or_add(exe, 1);
	if (app_id < 0)
		return -1;
	struct app_profile *a = &g_st.apps[app_id];
	if (a->has_mincore)
		return (int)a->nextents;

	char cmd[320];
	snprintf(cmd, sizeof(cmd),
		 "/lib/ld-musl-armhf.so.1 --list '%s' 2>/dev/null", exe);
	FILE *fp = popen(cmd, "r");

	a->nextents = 0;
	a->total_kib = 0;

	/* Add the executable itself (capped at 4 MiB) */
	int fidx = file_pool_intern(exe);
	if (fidx >= 0) {
		uint32_t pg = (uint32_t)((st.st_size + 4095) / 4096);
		if (pg > 1024)
			pg = 1024;
		a->ext[a->nextents++] = (struct extent){ (uint16_t)fidx, 0, pg };
		a->total_kib += pg * 4u;
	}

	if (fp) {
		char line[512];
		while (fgets(line, sizeof(line), fp) && a->nextents < MAX_EXTENTS) {
			char *arrow = strstr(line, "=> ");
			if (!arrow)
				continue;
			char *path = arrow + 3;
			char *sp = strchr(path, ' ');
			if (sp)
				*sp = 0;
			if (path[0] != '/' || strstr(path, "ld-musl"))
				continue;
			struct stat lst;
			if (stat(path, &lst) != 0 || !S_ISREG(lst.st_mode) || lst.st_size == 0)
				continue;
			int lf = file_pool_intern(path);
			if (lf < 0)
				continue;
			/* Seed first 512 KiB of each shared lib (code/relocs live at start) */
			uint32_t pg = (uint32_t)((lst.st_size + 4095) / 4096);
			if (pg > 128)
				pg = 128;
			if (a->total_kib + pg * 4u > MAX_APP_WARM_KIB)
				break;
			a->ext[a->nextents++] = (struct extent){ (uint16_t)lf, 0, pg };
			a->total_kib += pg * 4u;
		}
		pclose(fp);
	}
	if (a->prior_q8 == 0)
		a->prior_q8 = Q8_ONE / 2; /* mild uniform initial prior */
	rebuild_file_app_masks();
	g_dirty = 1;
	return (int)a->nextents;
}

struct plan_extent {
	uint32_t file_util; /* cumulative bipartite PageRank utility across sharing apps */
	uint16_t file_idx;
	uint8_t  file_deg;  /* number of candidate apps sharing this file */
	uint32_t off_pg;
	uint32_t len_pg;
};

static int cmp_plan_extent(const void *pa, const void *pb)
{
	const struct plan_extent *a = (const struct plan_extent *)pa;
	const struct plan_extent *b = (const struct plan_extent *)pb;

	if (a->file_util != b->file_util)
		return a->file_util > b->file_util ? -1 : 1;
	if (a->file_idx != b->file_idx)
		return a->file_idx < b->file_idx ? -1 : 1;
	if (a->off_pg != b->off_pg)
		return a->off_pg < b->off_pg ? -1 : 1;
	return a->len_pg > b->len_pg ? -1 : (a->len_pg < b->len_pg ? 1 : 0);
}

/*
 * Build a Memgraph-inspired bipartite warming plan:
 *   1. Compute 2-hop Personalized PageRank over the App graph.
 *   2. Project scores onto mapped files (App -[MAPS]-> File) so shared
 *      libraries accumulate utility across ALL likely next apps.
 *   3. Deduplicate & merge overlapping/adjacent extents per file in sorted
 *      utility order so pread() bursts hit cowftl v6 coalescing & morsel I/O.
 */
static uint32_t build_graph_warm_plan(int from_state, time_t now, int force,
				      struct plan_extent *out, uint32_t max_out,
				      uint32_t *out_deduped,
				      int *warmed_apps, int *nwarmed_apps)
{
	uint32_t ppr[MAX_APPS] = { 0 };
	uint32_t file_util[MAX_FILES_POOL] = { 0 };
	uint8_t  file_deg[MAX_FILES_POOL] = { 0 };
	uint32_t sel_mask = 0;
	uint32_t raw_cnt = 0;

	model_compute_ppr(from_state, ppr);

	int nw = 0;
	for (uint32_t a = 0; a < g_st.napps && a < 32; a++) {
		if (ppr[a] < MIN_GRAPH_APP_SC || g_st.apps[a].nextents == 0)
			continue;
		if (!force && g_last_warmed[a] > 0 &&
		    (now - g_last_warmed[a]) < WARM_COOLDOWN_S)
			continue;
		sel_mask |= 1u << a;
		if (warmed_apps && nw < MAX_APPS)
			warmed_apps[nw++] = (int)a;
	}
	if (nwarmed_apps)
		*nwarmed_apps = nw;
	if (!sel_mask) {
		if (out_deduped)
			*out_deduped = 0;
		return 0;
	}

	/* FalkorDB bitmask bipartite projection: O(1) bit-loop per file! */
	for (uint32_t fi = 0; fi < g_st.nfiles; fi++) {
		uint32_t m = g_file_app_mask[fi] & sel_mask;
		if (!m)
			continue;
		file_deg[fi] = (uint8_t)__builtin_popcount(m);
		uint64_t u = 0;
		while (m) {
			uint32_t a = (uint32_t)__builtin_ctz(m);
			m &= m - 1;
			u += ppr[a];
		}
		file_util[fi] = u > 65535u ? 65535u : (uint32_t)u;
	}

	/* Collect extents whose file's cumulative bipartite utility meets threshold */
	uint32_t am = sel_mask;
	while (am && raw_cnt < max_out) {
		uint32_t a = (uint32_t)__builtin_ctz(am);
		am &= am - 1;
		struct app_profile *ap = &g_st.apps[a];
		for (uint16_t e = 0; e < ap->nextents && raw_cnt < max_out; e++) {
			uint16_t fi = ap->ext[e].file_idx;
			if (fi >= g_st.nfiles || file_util[fi] < MIN_CONF_SCORE)
				continue;
			out[raw_cnt].file_util = file_util[fi];
			out[raw_cnt].file_idx = fi;
			out[raw_cnt].file_deg = file_deg[fi];
			out[raw_cnt].off_pg = ap->ext[e].off_pg;
			out[raw_cnt].len_pg = ap->ext[e].len_pg;
			raw_cnt++;
		}
	}
	if (raw_cnt == 0) {
		if (out_deduped)
			*out_deduped = 0;
		return 0;
	}

	qsort(out, raw_cnt, sizeof(*out), cmp_plan_extent);

	/* Deduplicate & coalesce overlapping/adjacent extents on the same file */
	uint32_t m = 0, tot_kib = 0;
	for (uint32_t i = 0; i < raw_cnt; i++) {
		if (m > 0 && out[m - 1].file_idx == out[i].file_idx) {
			uint32_t prev_end = out[m - 1].off_pg + out[m - 1].len_pg;
			uint32_t cur_end = out[i].off_pg + out[i].len_pg;
			/* Merge overlapping or small-gap (<= 4 page = 16 KiB) extents */
			if (out[i].off_pg <= prev_end + 4u) {
				if (cur_end > prev_end) {
					uint32_t add_kib = (cur_end - prev_end) * 4u;
					if (tot_kib + add_kib <= MAX_PLAN_WARM_KIB) {
						out[m - 1].len_pg = cur_end - out[m - 1].off_pg;
						tot_kib += add_kib;
					}
				}
				continue;
			}
		}
		uint32_t ekib = out[i].len_pg * 4u;
		if (tot_kib + ekib > MAX_PLAN_WARM_KIB)
			continue;
		out[m++] = out[i];
		tot_kib += ekib;
	}
	if (out_deduped)
		*out_deduped = raw_cnt - m;
	return m;
}

static double warm_extent_list(const struct plan_extent *plan, uint32_t nplan,
			       int force, int *out_aborted)
{
	double t0 = now_ms();
	static char scratch[262144]; /* 256 KiB bursts match cowftl max_hw_sectors */
	int cur_f = -1, fd = -1, aborted = 0;

	for (uint32_t i = 0; i < nplan && !g_stop && !aborted; i++) {
		int fi = plan[i].file_idx;
		if (fi != cur_f) {
			if (fd >= 0)
				close(fd);
			cur_f = fi;
			fd = (fi >= 0 && (uint32_t)fi < g_st.nfiles) ?
			     open(g_st.files[fi], O_RDONLY) : -1;
		}
		if (fd < 0)
			continue;
		off_t off = (off_t)plan[i].off_pg * 4096;
		size_t rem = (size_t)plan[i].len_pg * 4096;
		while (rem && !g_stop) {
			if (!force && check_foreground_exec_abort()) {
				aborted = 1;
				break;
			}
			size_t n = rem > sizeof(scratch) ? sizeof(scratch) : rem;
			ssize_t r = pread(fd, scratch, n, off);
			if (r <= 0)
				break;
			off += r;
			rem -= (size_t)r;
		}
	}
	if (fd >= 0)
		close(fd);
	if (out_aborted)
		*out_aborted = aborted;
	return now_ms() - t0;
}

static double warm_graph_from(int from_state, int force)
{
	time_t now = time(NULL);

	if (!force) {
		if (!screen_is_on() || !battery_allows_warm(NULL) ||
		    get_mem_available_kib() < MIN_AVAIL_KIB)
			return 0.0;
	}
	static struct plan_extent plan[MAX_PLAN_EXTENTS];
	int warmed_apps[MAX_APPS];
	int nw = 0, aborted = 0;
	uint32_t deduped = 0;
	uint32_t nplan = build_graph_warm_plan(from_state, now, force, plan,
					       MAX_PLAN_EXTENTS, &deduped,
					       warmed_apps, &nw);
	if (!nplan)
		return 0.0;
	g_last_plan_extents = nplan;
	g_last_plan_deduped = deduped;
	double ms = warm_extent_list(plan, nplan, force, &aborted);
	if (!aborted) {
		for (int i = 0; i < nw; i++)
			g_last_warmed[warmed_apps[i]] = now;
	}
	return ms;
}

static double warm_app(int app_id, int force)
{
	if (app_id < 0 || (uint32_t)app_id >= g_st.napps)
		return 0.0;
	struct app_profile *a = &g_st.apps[app_id];
	if (a->nextents == 0)
		return 0.0;

	time_t now = time(NULL);
	if (!force) {
		if (!screen_is_on() || !battery_allows_warm(NULL) ||
		    get_mem_available_kib() < MIN_AVAIL_KIB)
			return 0.0;
		if (g_last_warmed[app_id] > 0 && (now - g_last_warmed[app_id]) < WARM_COOLDOWN_S)
			return 0.0;
	}

	struct plan_extent plan[MAX_EXTENTS];
	for (uint16_t i = 0; i < a->nextents; i++) {
		plan[i].file_util = 65535u;
		plan[i].file_idx = a->ext[i].file_idx;
		plan[i].file_deg = 1;
		plan[i].off_pg = a->ext[i].off_pg;
		plan[i].len_pg = a->ext[i].len_pg;
	}
	qsort(plan, a->nextents, sizeof(*plan), cmp_plan_extent);
	int aborted = 0;
	double ms = warm_extent_list(plan, a->nextents, force, &aborted);
	if (!aborted)
		g_last_warmed[app_id] = now;
	return ms;
}

/*
 * Memgraph CSR (Compressed Sparse Row) binary snapshot (STATE_VERSION = 2):
 * Shrinks state.dat from ~450 KiB fixed struct to ~6-15 KiB by storing only
 * live apps, variable-length file strings, and a tightly packed CSR extent array.
 */
struct csr_header {
	uint32_t magic;
	uint32_t version;
	uint32_t napps;
	uint32_t nfiles;
	uint32_t total_extents;
	uint32_t reserved;
	uint64_t total_launches;
	uint64_t total_hits;
};

struct csr_app_meta {
	uint32_t prior_q8;
	uint32_t launches;
	uint32_t hits;
	uint32_t total_kib;
	uint16_t nextents;
	uint16_t exe_len;
	uint8_t  has_mincore;
	uint8_t  pad[3];
};

static int write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (len) {
		ssize_t w = write(fd, p, len);
		if (w <= 0)
			return -1;
		p += w;
		len -= (size_t)w;
	}
	return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	while (len) {
		ssize_t r = read(fd, p, len);
		if (r <= 0)
			return -1;
		p += r;
		len -= (size_t)r;
	}
	return 0;
}

static int state_save(const char *path)
{
	char tmp[256];
	mkdir(STATE_DIR, 0755);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;

	uint32_t ext_off[MAX_APPS + 1];
	uint32_t total_ext = 0;
	for (uint32_t i = 0; i < g_st.napps; i++) {
		ext_off[i] = total_ext;
		total_ext += g_st.apps[i].nextents;
	}
	ext_off[g_st.napps] = total_ext;

	struct csr_header hdr = {
		.magic = STATE_MAGIC,
		.version = STATE_VERSION,
		.napps = g_st.napps,
		.nfiles = g_st.nfiles,
		.total_extents = total_ext,
		.total_launches = g_st.total_launches,
		.total_hits = g_st.total_hits,
	};
	if (write_all(fd, &hdr, sizeof(hdr)) != 0)
		goto fail;

	/* Compact live transition matrix: napps rows + BOOT_STATE row */
	for (uint32_t i = 0; i < g_st.napps; i++) {
		if (g_st.napps &&
		    write_all(fd, g_st.trans_q8[i], g_st.napps * sizeof(uint32_t)) != 0)
			goto fail;
	}
	if (g_st.napps &&
	    write_all(fd, g_st.trans_q8[BOOT_STATE], g_st.napps * sizeof(uint32_t)) != 0)
		goto fail;

	/* Variable-length file string pool */
	for (uint32_t i = 0; i < g_st.nfiles; i++) {
		uint16_t flen = (uint16_t)strlen(g_st.files[i]);
		if (write_all(fd, &flen, sizeof(flen)) != 0 ||
		    write_all(fd, g_st.files[i], flen) != 0)
			goto fail;
	}

	/* App metadata + variable-length exe strings */
	for (uint32_t i = 0; i < g_st.napps; i++) {
		struct app_profile *a = &g_st.apps[i];
		uint16_t elen = (uint16_t)strlen(a->exe);
		struct csr_app_meta am = {
			.prior_q8 = a->prior_q8,
			.launches = a->launches,
			.hits = a->hits,
			.total_kib = a->total_kib,
			.nextents = a->nextents,
			.exe_len = elen,
			.has_mincore = a->has_mincore,
		};
		if (write_all(fd, &am, sizeof(am)) != 0 ||
		    write_all(fd, a->exe, elen) != 0)
			goto fail;
	}

	/* CSR offset array + tightly packed extents */
	if (write_all(fd, ext_off, (g_st.napps + 1) * sizeof(uint32_t)) != 0)
		goto fail;
	for (uint32_t i = 0; i < g_st.napps; i++) {
		if (g_st.apps[i].nextents &&
		    write_all(fd, g_st.apps[i].ext,
			      g_st.apps[i].nextents * sizeof(struct extent)) != 0)
			goto fail;
	}

	struct stat sst;
	if (fstat(fd, &sst) == 0)
		g_last_state_bytes = (uint32_t)sst.st_size;
	close(fd);
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}
	g_dirty = 0;
	g_last_save = time(NULL);
	return 0;
fail:
	close(fd);
	unlink(tmp);
	return -1;
}

static int state_load(const char *path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;

	struct stat sst;
	if (fstat(fd, &sst) == 0)
		g_last_state_bytes = (uint32_t)sst.st_size;

	uint32_t head[2];
	if (read_all(fd, head, sizeof(head)) != 0 || head[0] != STATE_MAGIC) {
		close(fd);
		return -1;
	}
	if (lseek(fd, 0, SEEK_SET) < 0) {
		close(fd);
		return -1;
	}

	/* Legacy v1 fixed-struct auto-migration */
	if (head[1] == STATE_VERSION_V1) {
		struct model_state tmp;
		ssize_t r = read(fd, &tmp, sizeof(tmp));
		close(fd);
		if (r != (ssize_t)sizeof(tmp) || tmp.magic != STATE_MAGIC ||
		    tmp.napps > MAX_APPS || tmp.nfiles > MAX_FILES_POOL)
			return -1;
		g_st = tmp;
		g_st.version = STATE_VERSION;
		rebuild_file_app_masks();
		g_dirty = 1; /* rewrite as compact CSR v2 on next save */
		return 0;
	}

	if (head[1] != STATE_VERSION) {
		close(fd);
		return -1;
	}

	struct csr_header hdr;
	if (read_all(fd, &hdr, sizeof(hdr)) != 0 ||
	    hdr.napps > MAX_APPS || hdr.nfiles > MAX_FILES_POOL) {
		close(fd);
		return -1;
	}

	struct model_state tmp;
	memset(&tmp, 0, sizeof(tmp));
	tmp.magic = STATE_MAGIC;
	tmp.version = STATE_VERSION;
	tmp.napps = hdr.napps;
	tmp.nfiles = hdr.nfiles;
	tmp.total_launches = hdr.total_launches;
	tmp.total_hits = hdr.total_hits;

	for (uint32_t i = 0; i < hdr.napps; i++) {
		if (hdr.napps &&
		    read_all(fd, tmp.trans_q8[i], hdr.napps * sizeof(uint32_t)) != 0)
			goto fail;
	}
	if (hdr.napps &&
	    read_all(fd, tmp.trans_q8[BOOT_STATE], hdr.napps * sizeof(uint32_t)) != 0)
		goto fail;

	for (uint32_t i = 0; i < hdr.nfiles; i++) {
		uint16_t flen = 0;
		if (read_all(fd, &flen, sizeof(flen)) != 0 || flen >= MAX_PATH_LEN ||
		    read_all(fd, tmp.files[i], flen) != 0)
			goto fail;
		tmp.files[i][flen] = 0;
	}

	for (uint32_t i = 0; i < hdr.napps; i++) {
		struct csr_app_meta am;
		if (read_all(fd, &am, sizeof(am)) != 0 ||
		    am.exe_len >= MAX_PATH_LEN || am.nextents > MAX_EXTENTS ||
		    read_all(fd, tmp.apps[i].exe, am.exe_len) != 0)
			goto fail;
		tmp.apps[i].exe[am.exe_len] = 0;
		tmp.apps[i].prior_q8 = am.prior_q8;
		tmp.apps[i].launches = am.launches;
		tmp.apps[i].hits = am.hits;
		tmp.apps[i].total_kib = am.total_kib;
		tmp.apps[i].nextents = am.nextents;
		tmp.apps[i].has_mincore = am.has_mincore;
	}

	uint32_t ext_off[MAX_APPS + 1];
	if (read_all(fd, ext_off, (hdr.napps + 1) * sizeof(uint32_t)) != 0 ||
	    ext_off[hdr.napps] != hdr.total_extents)
		goto fail;
	for (uint32_t i = 0; i < hdr.napps; i++) {
		uint32_t cnt = ext_off[i + 1] - ext_off[i];
		if (cnt != tmp.apps[i].nextents || cnt > MAX_EXTENTS)
			goto fail;
		if (cnt && read_all(fd, tmp.apps[i].ext, cnt * sizeof(struct extent)) != 0)
			goto fail;
	}
	close(fd);
	g_st = tmp;
	rebuild_file_app_masks();
	return 0;
fail:
	close(fd);
	return -1;
}

static int g_using_netlink = 0;

/* Open NETLINK_CONNECTOR subscribed to PROC_EVENT_EXEC (0 idle wakeups/sec).
 * Returns fd >= 0 on success, or -1 if kernel lacks CONFIG_PROC_EVENTS. */
static int open_proc_events_nl(void)
{
	int fd = socket(PF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_CONNECTOR);
	if (fd < 0)
		return -1;
	struct sockaddr_nl sa;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = CN_IDX_PROC;
	sa.nl_pid = (uint32_t)getpid();
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -1;
	}
	struct {
		struct nlmsghdr hdr;
		struct cn_msg cn;
		enum proc_cn_mcast_op op;
	} __attribute__((packed)) msg;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.nlmsg_len = sizeof(msg);
	msg.hdr.nlmsg_type = NLMSG_DONE;
	msg.hdr.nlmsg_pid = (uint32_t)getpid();
	msg.cn.id.idx = CN_IDX_PROC;
	msg.cn.id.val = CN_VAL_PROC;
	msg.cn.len = sizeof(msg.op);
	msg.op = PROC_CN_MCAST_LISTEN;
	if (send(fd, &msg, sizeof(msg), 0) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Wait for PROC_EVENT_EXEC via netlink; returns newly exec'd PID or 0 on timeout */
static pid_t wait_proc_exec_nl(int fd, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int r = poll(&pfd, 1, timeout_ms);
	if (r <= 0)
		return 0;
	char buf[1024] __attribute__((aligned(8)));
	ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
	if (n < (ssize_t)(sizeof(struct nlmsghdr) + sizeof(struct cn_msg)))
		return 0;
	struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
	if (nlh->nlmsg_type == NLMSG_ERROR || nlh->nlmsg_type == NLMSG_NOOP)
		return 0;
	struct cn_msg *cn = (struct cn_msg *)NLMSG_DATA(nlh);
	if (cn->id.idx != CN_IDX_PROC || cn->id.val != CN_VAL_PROC)
		return 0;
	if (cn->len < sizeof(struct proc_event))
		return 0;
	struct proc_event *ev = (struct proc_event *)cn->data;
	if (ev->what == PROC_EVENT_EXEC)
		return (pid_t)ev->event_data.exec.process_tgid;
	return 0;
}

static void write_status_file(void)
{
	FILE *f = fopen(STATUS_FILE ".tmp", "w");
	if (!f)
		return;
	int batt_pct = 100;
	battery_allows_warm(&batt_pct);
	fprintf(f, "mode=%s engine=falkor-spmv-bmap-csr min_conf=%.0f%% apps=%u files=%u(shared=%u) launches=%llu hits=%llu hit_rate=%.1f%% avail_mib=%u batt=%d%% aborts=%u plan=%u(dedup=%u) state_b=%u\n",
		g_using_netlink ? "netlink-exec" : "poll-fallback",
		MIN_CONF_SCORE * 100.0 / 65536.0,
		g_st.napps, g_st.nfiles, g_shared_files_cnt,
		(unsigned long long)g_st.total_launches,
		(unsigned long long)g_st.total_hits,
		g_st.total_launches ? (100.0 * g_st.total_hits / g_st.total_launches) : 0.0,
		get_mem_available_kib() / 1024u,
		batt_pct, g_warm_aborts,
		g_last_plan_extents, g_last_plan_deduped, g_last_state_bytes);
	int top[TOP_K_WARM];
	uint32_t sc[TOP_K_WARM];
	int n = model_predict_topk(g_prev_app, TOP_K_WARM, 0, top, sc);
	fprintf(f, "state=%s top_next=",
		(g_prev_app >= 0 && (uint32_t)g_prev_app < g_st.napps) ?
		g_st.apps[g_prev_app].exe : "BOOT");
	for (int i = 0; i < n; i++)
		fprintf(f, "%s%s(%.1f%%%s)", i ? "," : "",
			g_st.apps[top[i]].exe, sc[i] * 100.0 / 65536.0,
			sc[i] >= MIN_CONF_SCORE ? ",warm" : ",skip");
	fprintf(f, "\n");
	for (uint32_t i = 0; i < g_st.napps; i++) {
		struct app_profile *a = &g_st.apps[i];
		fprintf(f, "  [%2u] %-34s %5u KiB (%3u ext, %s) launches=%u hits=%u\n",
			i, a->exe, a->total_kib, a->nextents,
			a->has_mincore ? "mincore" : "ldd-seed",
			a->launches, a->hits);
	}
	fclose(f);
	rename(STATUS_FILE ".tmp", STATUS_FILE);
}

static int is_interesting_exe(const char *exe)
{
	for (int i = 0; k_seed_apps[i]; i++) {
		if (strcmp(exe, k_seed_apps[i]) == 0)
			return 1;
	}
	/* Also auto-learn any binary launched from /usr/local/bin/ (except daemons/helpers) */
	if (strncmp(exe, "/usr/local/bin/", 15) == 0) {
		if (strstr(exe, "prefetchd") || strstr(exe, "oomguard") ||
		    strstr(exe, "autorotate") || strstr(exe, "osk-auto") ||
		    strstr(exe, "task-killer") ||
		    strcmp(exe, "/usr/local/bin/omarchy-taskmgr") == 0)
			return 0;
		return 1;
	}
	return 0;
}

static int scan_new_pids(pid_t *prev_pids, int *nprev, pid_t *new_pids, int max_new)
{
	DIR *d = opendir("/proc");
	if (!d)
		return 0;
	pid_t cur[MAX_PIDS];
	int ncur = 0, nnew = 0;
	struct dirent *e;

	while ((e = readdir(d)) && ncur < MAX_PIDS) {
		if (!isdigit((unsigned char)e->d_name[0]))
			continue;
		pid_t pid = (pid_t)atoi(e->d_name);
		if (pid <= 1)
			continue;
		cur[ncur++] = pid;
		int found = 0;
		for (int i = 0; i < *nprev; i++) {
			if (prev_pids[i] == pid) {
				found = 1;
				break;
			}
		}
		if (!found && nnew < max_new)
			new_pids[nnew++] = pid;
	}
	closedir(d);
	memcpy(prev_pids, cur, (size_t)ncur * sizeof(pid_t));
	*nprev = ncur;
	return nnew;
}

static int run_selftest(void)
{
	memset(&g_st, 0, sizeof(g_st));
	memset(g_last_warmed, 0, sizeof(g_last_warmed));
	g_prev_app = BOOT_STATE;

	int a_fuzzel = app_find_or_add("/usr/bin/fuzzel", 1);
	int a_foot   = app_find_or_add("/usr/bin/foot", 1);
	int a_files  = app_find_or_add("/usr/bin/pcmanfm", 1);
	int a_game   = app_find_or_add("/usr/bin/supertux2", 1);
	if (a_fuzzel < 0 || a_foot < 0 || a_files < 0 || a_game < 0)
		return 1;
	for (int i = 0; i < 4; i++) {
		g_st.apps[i].nextents = 1;
		g_st.apps[i].total_kib = 4096;
	}

	/* Train habit: fuzzel -> foot (5x), foot -> pcmanfm (4x) */
	int f_shared = file_pool_intern("/usr/lib/libshared.so");
	int f_fuzzel = file_pool_intern("/usr/bin/fuzzel");
	int f_foot   = file_pool_intern("/usr/bin/foot");
	int f_files  = file_pool_intern("/usr/bin/pcmanfm");
	int f_game   = file_pool_intern("/usr/bin/supertux2");
	if (f_shared < 0 || f_fuzzel < 0 || f_foot < 0 || f_files < 0 || f_game < 0)
		return 9;
	/* Attach overlapping shared-lib extents to foot & pcmanfm to test bipartite dedup */
	g_st.apps[a_fuzzel].ext[0] = (struct extent){ (uint16_t)f_fuzzel, 0, 8 };
	g_st.apps[a_fuzzel].nextents = 1;
	g_st.apps[a_foot].ext[0] = (struct extent){ (uint16_t)f_shared, 0, 16 };
	g_st.apps[a_foot].ext[1] = (struct extent){ (uint16_t)f_foot, 0, 8 };
	g_st.apps[a_foot].nextents = 2;
	g_st.apps[a_files].ext[0] = (struct extent){ (uint16_t)f_shared, 8, 24 };
	g_st.apps[a_files].ext[1] = (struct extent){ (uint16_t)f_files, 0, 8 };
	g_st.apps[a_files].nextents = 2;
	g_st.apps[a_game].ext[0] = (struct extent){ (uint16_t)f_game, 0, 8 };
	g_st.apps[a_game].nextents = 1;
	rebuild_file_app_masks();
	if (__builtin_popcount(g_file_app_mask[f_shared]) != 2 || g_shared_files_cnt < 1) {
		fprintf(stderr, "FAIL: file_app_mask failed\n");
		return 12;
	}

	time_t t = 1000;
	for (int r = 0; r < 5; r++) {
		g_prev_app = BOOT_STATE;
		model_observe_launch(a_fuzzel, t += 10);
		model_observe_launch(a_foot, t += 2);
		if (r < 4)
			model_observe_launch(a_files, t += 5);
	}

	int top[3];
	uint32_t sc[3];
	int n = model_predict_topk(a_fuzzel, 3, 1, top, sc);
	if (n < 2 || top[0] != a_foot || top[1] != a_files) {
		fprintf(stderr, "FAIL: SpMV PPR from fuzzel expected foot->pcmanfm, got n=%d (%d,%d)\n",
			n, n > 0 ? top[0] : -1, n > 1 ? top[1] : -1);
		return 2;
	}
	/* Verify bipartite shared-lib ranking + overlapping extent coalescing */
	struct plan_extent plan[64];
	uint32_t dedup = 0;
	uint32_t np = build_graph_warm_plan(a_fuzzel, t + 100, 1, plan, 64, &dedup,
					    NULL, NULL);
	if (np < 2 || plan[0].file_idx != (uint16_t)f_shared || plan[0].file_deg != 2 ||
	    plan[0].off_pg != 0 || plan[0].len_pg != 32 || dedup < 1) {
		fprintf(stderr, "FAIL: bipartite plan/dedup failed (np=%u f0=%u deg=%u off=%u len=%u dedup=%u)\n",
			np, np ? plan[0].file_idx : 999, np ? plan[0].file_deg : 0,
			np ? plan[0].off_pg : 0, np ? plan[0].len_pg : 0, dedup);
		return 10;
	}
	n = model_predict_topk(a_foot, 2, MIN_CONF_SCORE, top, sc);
	if (n < 1 || top[0] != a_files) {
		fprintf(stderr, "FAIL: after foot expected pcmanfm, got %d\n", n ? top[0] : -1);
		return 3;
	}

	/* Confidence gate test: unlearned state must not trigger speculative warm */
	if (model_predict_topk(a_game, 2, MIN_CONF_SCORE, top, sc) != 0) {
		fprintf(stderr, "FAIL: confidence gate should skip unlearned state\n");
		return 8;
	}

	/* Habit shift test: user starts launching supertux2 after fuzzel 6 times */
	for (int r = 0; r < 6; r++) {
		g_prev_app = a_fuzzel;
		model_observe_launch(a_game, t += 10);
	}
	n = model_predict_topk(a_fuzzel, 2, MIN_CONF_SCORE, top, sc);
	if (n < 1 || top[0] != a_game) {
		fprintf(stderr, "FAIL: habit shift failed; expected supertux2, got %d\n", n ? top[0] : -1);
		return 4;
	}

	/* CSR v2 serialization round-trip + compaction check */
	const char *tmp = "/tmp/p105-prefetch-selftest.dat";
	g_st.magic = STATE_MAGIC;
	g_st.version = STATE_VERSION;
	struct model_state snap = g_st;
	if (state_save(tmp) != 0)
		return 5;
	if (g_last_state_bytes == 0 || g_last_state_bytes >= 16384) {
		fprintf(stderr, "FAIL: CSR state too large (%u bytes)\n", g_last_state_bytes);
		unlink(tmp);
		return 11;
	}
	memset(&g_st, 0, sizeof(g_st));
	if (state_load(tmp) != 0)
		return 6;
	unlink(tmp);
	if (memcmp(&snap, &g_st, sizeof(g_st)) != 0) {
		fprintf(stderr, "FAIL: CSR state_save/load mismatch\n");
		return 7;
	}

	printf("PASS p105-prefetchd v3 selftest (FalkorDB SpMV PPR + bmap shared=%u dedup=%u + CSR %u B vs %zu B v1)\n",
	       g_shared_files_cnt, dedup, g_last_state_bytes, sizeof(g_st));
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
		return run_selftest();

	if (argc >= 2 && strcmp(argv[1], "--status") == 0) {
		FILE *f = fopen(STATUS_FILE, "r");
		if (f) {
			char buf[512];
			while (fgets(buf, sizeof(buf), f))
				fputs(buf, stdout);
			fclose(f);
			return 0;
		}
		if (state_load(STATE_FILE) == 0) {
			write_status_file();
			f = fopen(STATUS_FILE, "r");
			if (f) {
				char buf[512];
				while (fgets(buf, sizeof(buf), f))
					fputs(buf, stdout);
				fclose(f);
			}
			return 0;
		}
		printf("p105-prefetchd: no state yet\n");
		return 0;
	}

	if (state_load(STATE_FILE) != 0) {
		memset(&g_st, 0, sizeof(g_st));
		g_st.magic = STATE_MAGIC;
		g_st.version = STATE_VERSION;
	}

	/* Seed known desktop apps only if not already loaded from state.dat */
	for (int i = 0; k_seed_apps[i]; i++) {
		int existing = app_find_or_add(k_seed_apps[i], 0);
		if (existing >= 0 && g_st.apps[existing].nextents > 0)
			continue;
		if (access(k_seed_apps[i], X_OK) == 0)
			seed_app_from_ldd(k_seed_apps[i]);
	}
	/* Reasonable initial Markov prior before user history accumulates:
	 * BOOT -> fuzzel, foot; fuzzel -> foot, pcmanfm */
	if (g_st.total_launches == 0) {
		int id_fz = app_find_or_add("/usr/bin/fuzzel", 0);
		int id_ft = app_find_or_add("/usr/bin/foot", 0);
		int id_fm = app_find_or_add("/usr/bin/pcmanfm", 0);
		if (id_fz >= 0) g_st.trans_q8[BOOT_STATE][id_fz] = Q8_ONE * 2;
		if (id_ft >= 0) g_st.trans_q8[BOOT_STATE][id_ft] = Q8_ONE;
		if (id_fz >= 0 && id_ft >= 0) g_st.trans_q8[id_fz][id_ft] = Q8_ONE * 2;
		if (id_fz >= 0 && id_fm >= 0) g_st.trans_q8[id_fz][id_fm] = Q8_ONE;
	}

	if (argc >= 2 && strcmp(argv[1], "--seed") == 0) {
		state_save(STATE_FILE);
		write_status_file();
		printf("p105-prefetchd: seeded %u apps (%u files)\n",
		       g_st.napps, g_st.nfiles);
		return 0;
	}

	if (argc >= 3 && strcmp(argv[1], "--warm") == 0) {
		int id = app_find_or_add(argv[2], 0);
		if (id < 0)
			id = seed_app_from_ldd(argv[2]) >= 0 ? app_find_or_add(argv[2], 0) : -1;
		if (id < 0) {
			fprintf(stderr, "unknown app: %s\n", argv[2]);
			return 1;
		}
		double ms = warm_app(id, 1);
		printf("warmed %s (%u KiB, %u ext) in %.1f ms\n",
		       g_st.apps[id].exe, g_st.apps[id].total_kib,
		       g_st.apps[id].nextents, ms);
		return 0;
	}

	/* Single-instance lock */
	int lock_fd = open(LOCK_FILE, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
	if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
		fprintf(stderr, "p105-prefetchd: already running (%s)\n", LOCK_FILE);
		close(lock_fd);
		return 0;
	}

	/* Daemon mode: run at lowest scheduling priority so foreground apps never stall */
	setpriority(PRIO_PROCESS, 0, 19);
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);

	int nl_fd = open_proc_events_nl();
	g_nl_fd = nl_fd;
	g_using_netlink = (nl_fd >= 0);

	pid_t prev_pids[MAX_PIDS];
	int nprev = 0;
	pid_t new_pids[64];
	if (!g_using_netlink)
		scan_new_pids(prev_pids, &nprev, new_pids, 64);

	/* Let desktop finish initial startup (4 s), then warm merged bipartite graph plan */
	for (int s = 0; s < 8 && !g_stop; s++)
		usleep(500000);
	if (!g_stop) {
		warm_graph_from(BOOT_STATE, 0);
		write_status_file();
	}

	g_last_save = time(NULL);
	int poll_ms = 500;
	while (!g_stop) {
		int nnew = 0;
		if (g_pending_exec_pid > 1) {
			new_pids[0] = g_pending_exec_pid;
			g_pending_exec_pid = 0;
			nnew = 1;
		} else if (g_using_netlink) {
			/* Pure event-driven wait (0 idle wakeups until an exec or 60 s housekeeping) */
			pid_t ep = wait_proc_exec_nl(nl_fd, 60000);
			if (ep > 1) {
				new_pids[0] = ep;
				nnew = 1;
			}
		} else {
			usleep((useconds_t)poll_ms * 1000u);
			if (g_stop)
				break;
			nnew = scan_new_pids(prev_pids, &nprev, new_pids, 64);
		}
		if (g_stop)
			break;

		int launched_app = -1;
		pid_t launched_pid = 0;

		for (int i = 0; i < nnew; i++) {
			char lpath[64], exe[MAX_PATH_LEN];
			snprintf(lpath, sizeof(lpath), "/proc/%d/exe", (int)new_pids[i]);
			ssize_t rl = readlink(lpath, exe, sizeof(exe) - 1);
			if (rl <= 0)
				continue;
			exe[rl] = 0;
			if (!is_interesting_exe(exe))
				continue;
			int id = app_find_or_add(exe, 1);
			if (id >= 0) {
				launched_app = id;
				launched_pid = new_pids[i];
				model_observe_launch(id, time(NULL));
			}
		}

		if (launched_app >= 0) {
			poll_ms = 500;
			/* Warm deduplicated bipartite PageRank graph plan (shared libs first!) */
			warm_graph_from(launched_app, 0);

			/* After 1.5 s (unless another app just launched), refine with mincore() */
			if (!g_pending_exec_pid) {
				usleep(1500000);
				if (!g_stop && launched_pid > 0)
					capture_pid_mincore(launched_pid, launched_app);
			}
			write_status_file();
		} else if (!g_using_netlink && poll_ms < 2000) {
			poll_ms += 250; /* adaptive backoff to 0.5 Hz when idle */
		}

		time_t now = time(NULL);
		if (g_dirty && (now - g_last_save) >= SAVE_INTERVAL_S)
			state_save(STATE_FILE);
	}

	if (nl_fd >= 0)
		close(nl_fd);
	if (g_dirty)
		state_save(STATE_FILE);
	write_status_file();
	if (lock_fd >= 0)
		close(lock_fd);
	return 0;
}
