// SPDX-License-Identifier: GPL-2.0
/*
 * p105-oomguard - lightweight userspace OOM guard for 512 MiB P105AP iPad mini 1
 *
 * Watches /proc/meminfo with adaptive interval (2 s normal, 0.5 s under pressure).
 * When both MemAvailable < MIN_AVAIL_KIB (28 MiB) and SwapFree < MIN_SWAP_KIB (32 MiB),
 * selects the highest-scoring killable process (preferring WebKitWebProcess / badwolf /
 * supertux2 and strictly protecting labwc, waybar, dropbear, wvkbd, and system daemons),
 * sends SIGTERM (escalating to SIGKILL after 1 s if pressure persists), and logs to /dev/kmsg.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOCK_FILE      "/run/p105-oomguard.lock"
#define STATUS_FILE    "/run/p105-oomguard.status"
#define MIN_AVAIL_KIB  (28u * 1024u)
#define MIN_SWAP_KIB   (32u * 1024u)
#define WARN_AVAIL_KIB (80u * 1024u)

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) { (void)sig; g_stop = 1; }

struct mem_stats {
	uint32_t total_kib;
	uint32_t avail_kib;
	uint32_t swap_total_kib;
	uint32_t swap_free_kib;
};

static int read_meminfo(struct mem_stats *m)
{
	FILE *f = fopen("/proc/meminfo", "r");
	if (!f)
		return -1;
	memset(m, 0, sizeof(*m));
	char line[128];
	while (fgets(line, sizeof(line), f)) {
		unsigned int v = 0;
		if (sscanf(line, "MemTotal: %u kB", &v) == 1)
			m->total_kib = v;
		else if (sscanf(line, "MemAvailable: %u kB", &v) == 1)
			m->avail_kib = v;
		else if (sscanf(line, "SwapTotal: %u kB", &v) == 1)
			m->swap_total_kib = v;
		else if (sscanf(line, "SwapFree: %u kB", &v) == 1)
			m->swap_free_kib = v;
	}
	fclose(f);
	return 0;
}

static int is_protected_comm(const char *comm)
{
	static const char *const keep[] = {
		"init", "sh", "busybox", "labwc", "waybar", "dropbear",
		"dbus-daemon", "wvkbd-mobintl", "autorotate", "omarchy-osk-auto",
		"omarchy-taskmgr", "p105-prefetchd", "p105-oomguard",
		"p105-standby", "swaybg", "fbkeyboard", NULL
	};
	for (int i = 0; keep[i]; i++) {
		if (strcmp(comm, keep[i]) == 0)
			return 1;
	}
	return 0;
}

static int score_victim(const char *comm, uint32_t rss_kib, int oom_adj)
{
	if (is_protected_comm(comm))
		return -1;
	if (oom_adj <= -900)
		return -1;
	int score = (int)(rss_kib / 1024u) * 10 + (oom_adj / 10);
	if (strstr(comm, "WebKitWebProce") || strstr(comm, "WebKitNetwork"))
		score += 500;
	else if (strcmp(comm, "badwolf") == 0 || strcmp(comm, "supertux2") == 0)
		score += 250;
	return score;
}

static int read_proc_info(pid_t pid, char *comm, size_t comm_sz,
			  uint32_t *rss_kib, int *oom_adj)
{
	char path[64], buf[256];
	snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(comm, (int)comm_sz, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	size_t l = strlen(comm);
	while (l && (comm[l - 1] == '\n' || comm[l - 1] == '\r'))
		comm[--l] = 0;

	*rss_kib = 0;
	snprintf(path, sizeof(path), "/proc/%d/statm", (int)pid);
	f = fopen(path, "r");
	if (!f)
		return -1;
	unsigned long sz = 0, res = 0;
	if (fscanf(f, "%lu %lu", &sz, &res) == 2)
		*rss_kib = (uint32_t)(res * (unsigned long)(sysconf(_SC_PAGESIZE) / 1024));
	fclose(f);
	if (*rss_kib == 0) /* kernel thread */
		return -1;

	*oom_adj = 0;
	snprintf(path, sizeof(path), "/proc/%d/oom_score_adj", (int)pid);
	f = fopen(path, "r");
	if (f) {
		if (fgets(buf, sizeof(buf), f))
			*oom_adj = atoi(buf);
		fclose(f);
	}
	return 0;
}

static pid_t pick_victim(char *out_comm, size_t comm_sz, uint32_t *out_rss)
{
	DIR *d = opendir("/proc");
	if (!d)
		return -1;
	pid_t self = getpid();
	pid_t best_pid = -1;
	int best_score = -1;
	uint32_t best_rss = 0;
	char best_comm[64] = "";

	struct dirent *e;
	while ((e = readdir(d))) {
		if (!isdigit((unsigned char)e->d_name[0]))
			continue;
		pid_t pid = (pid_t)atoi(e->d_name);
		if (pid <= 1 || pid == self)
			continue;
		char comm[64];
		uint32_t rss = 0;
		int adj = 0;
		if (read_proc_info(pid, comm, sizeof(comm), &rss, &adj) != 0)
			continue;
		int sc = score_victim(comm, rss, adj);
		if (sc > best_score) {
			best_score = sc;
			best_pid = pid;
			best_rss = rss;
			snprintf(best_comm, sizeof(best_comm), "%s", comm);
		}
	}
	closedir(d);
	if (best_pid > 1) {
		snprintf(out_comm, comm_sz, "%s", best_comm);
		*out_rss = best_rss;
	}
	return best_pid;
}

static void write_str_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t n = write(fd, s, strlen(s));
		(void)n;
		close(fd);
	}
}

static void log_kmsg(const char *msg)
{
	write_str_file("/dev/kmsg", msg);
}

/*
 * Trigger zram0 zstd recompression of cold/huge lz4 pages.
 * Two-phase idle cycle: mark pages idle, then 60 s later recompress pages
 * that stayed untouched (plus huge pages immediately under memory warning).
 */
static void maybe_recompress_zram(const struct mem_stats *m, time_t now,
				  time_t *last_mark, time_t *last_recomp,
				  int *marked)
{
	uint32_t swap_used = (m->swap_total_kib > m->swap_free_kib) ?
			     (m->swap_total_kib - m->swap_free_kib) : 0;
	if (swap_used < 8u * 1024u)
		return;
	if (m->avail_kib < WARN_AVAIL_KIB && (now - *last_recomp) >= 30) {
		write_str_file("/sys/block/zram0/recompress", "type=huge\n");
		if (*marked && (now - *last_mark) >= 15) {
			write_str_file("/sys/block/zram0/recompress", "type=idle\n");
			*marked = 0;
		}
		*last_recomp = now;
		return;
	}
	if (!*marked && (now - *last_recomp) >= 60) {
		write_str_file("/sys/block/zram0/idle", "all\n");
		*last_mark = now;
		*marked = 1;
	} else if (*marked && (now - *last_mark) >= 60) {
		write_str_file("/sys/block/zram0/recompress", "type=idle\n");
		*last_recomp = now;
		*marked = 0;
	}
}

static void write_status(const struct mem_stats *m, uint32_t kills, const char *last)
{
	FILE *f = fopen(STATUS_FILE ".tmp", "w");
	if (!f)
		return;
	fprintf(f, "avail_mib=%u/%u swap_free_mib=%u/%u min_avail_mib=%u min_swap_mib=%u kills=%u last=%s\n",
		m->avail_kib / 1024u, m->total_kib / 1024u,
		m->swap_free_kib / 1024u, m->swap_total_kib / 1024u,
		MIN_AVAIL_KIB / 1024u, MIN_SWAP_KIB / 1024u,
		kills, last[0] ? last : "none");
	fclose(f);
	rename(STATUS_FILE ".tmp", STATUS_FILE);
}

static int run_selftest(void)
{
	if (score_victim("labwc", 80 * 1024, 0) >= 0) {
		fprintf(stderr, "FAIL: labwc must be protected\n");
		return 1;
	}
	if (score_victim("dropbear", 4 * 1024, 0) >= 0) {
		fprintf(stderr, "FAIL: dropbear must be protected\n");
		return 1;
	}
	int s_wk = score_victim("WebKitWebProce", 60 * 1024, 0);
	int s_ft = score_victim("foot", 70 * 1024, 0);
	if (s_wk <= s_ft) {
		fprintf(stderr, "FAIL: WebKitWebProcess (%d) should outrank foot (%d)\n", s_wk, s_ft);
		return 1;
	}
	printf("PASS p105-oomguard selftest (protections + WebKit preference %d > %d OK)\n", s_wk, s_ft);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
		return run_selftest();

	int lock_fd = open(LOCK_FILE, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
	if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
		close(lock_fd);
		return 0;
	}

	/* Protect ourselves from kernel OOM killer */
	write_str_file("/proc/self/oom_score_adj", "-900\n");
	setpriority(PRIO_PROCESS, 0, -5);
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);

	struct mem_stats m;
	uint32_t kills = 0;
	char last_killed[96] = "";
	int tick = 0;
	time_t last_mark = 0, last_recomp = 0;
	int zram_marked = 0;

	if (read_meminfo(&m) == 0)
		write_status(&m, kills, last_killed);

	while (!g_stop) {
		if (read_meminfo(&m) == 0) {
			int low_mem = m.avail_kib < MIN_AVAIL_KIB;
			int low_swap = (m.swap_total_kib == 0) || (m.swap_free_kib < MIN_SWAP_KIB);
			if (low_mem && low_swap) {
				char comm[64];
				uint32_t rss = 0;
				pid_t vp = pick_victim(comm, sizeof(comm), &rss);
				if (vp > 1) {
					char msg[192];
					snprintf(msg, sizeof(msg),
						 "p105-oomguard: SIGTERM pid=%d (%s, %u MiB) avail=%u MiB swap_free=%u MiB\n",
						 (int)vp, comm, rss / 1024u,
						 m.avail_kib / 1024u, m.swap_free_kib / 1024u);
					log_kmsg(msg);
					kill(vp, SIGTERM);
					usleep(1000000);
					if (kill(vp, 0) == 0 && read_meminfo(&m) == 0 &&
					    m.avail_kib < MIN_AVAIL_KIB) {
						kill(vp, SIGKILL);
					}
					kills++;
					snprintf(last_killed, sizeof(last_killed), "%s(%uMiB)",
						 comm, rss / 1024u);
					if (read_meminfo(&m) == 0)
						write_status(&m, kills, last_killed);
				}
			} else {
				maybe_recompress_zram(&m, time(NULL), &last_mark,
						      &last_recomp, &zram_marked);
				if ((tick++ % 30) == 0)
					write_status(&m, kills, last_killed);
			}
			usleep(m.avail_kib < WARN_AVAIL_KIB ? 500000u : 2000000u);
		} else {
			usleep(2000000u);
		}
	}

	if (lock_fd >= 0)
		close(lock_fd);
	return 0;
}
