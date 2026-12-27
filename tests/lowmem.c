// SPDX-License-Identifier: GPL-2.0
/*
 * lowmem - work for a root file system on a machine with too little memory (tests/ipad-lowmem.sh; in KVM guest-lowmem.sh).
 *
 *   lowmem hog MIB                        takes MIB away for good (mlock), says so, waits
 *   lowmem work DIR SECS ANON MAP STALL   for SECS seconds in DIR:
 *       3 writers   files written, synced, renamed; others read back past the cache and compared
 *       1 mapper    a file of MAP MiB, mapped and shared, pages dirtied at random: only the device can clean them
 *       1 eater     ANON MiB of its own, touched at random: goes to swap and comes back
 *       1 runner    starts programs from the same file system: their pages get thrown out and are read again
 *     A worker that doesn't get on for STALL seconds is reported (exit 3).  Everything read is compared (exit 1).
 *   lowmem verify DIR                     every file again, for after a remount
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WRITERS	3
#define FILES	24
#define PG	4096
#define MAXSIZE	(1 << 20)

enum { MAPPER = WRITERS, EATER, RUNNER, WORKERS };
static const char *const names[WORKERS] = { "writer0", "writer1", "writer2", "mapper", "eater", "runner" };

struct shared {
	volatile int stop;
	volatile unsigned long done[WORKERS], wrong, errors;
	volatile unsigned long synced;
} *sh;

static uint64_t rnd(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return *s = x;
}

/* half of a page can be compressed, half can't; every word depends on the tag */
static void fill(uint64_t *p, uint64_t tag)
{
	uint64_t s = tag * 0x9e3779b97f4a7c15ull | 1;
	int i;

	p[0] = tag;
	for (i = 1; i < PG / 8; i++)
		p[i] = i & 32 ? rnd(&s) : tag + (i >> 6);
}

static int same(const uint64_t *p, uint64_t tag)
{
	uint64_t want[PG / 8];

	fill(want, tag);
	return !memcmp(p, want, PG);
}

static void oops(const char *what, const char *name)
{
	fprintf(stderr, "ERROR %s: %s: %s\n", what, name, strerror(errno));
	__sync_fetch_and_add(&sh->errors, 1);
}

/* the first page's tag says how the rest has to look: writer, file, generation, number of pages */
static uint64_t tag_of(unsigned int w, unsigned int f, uint64_t gen, unsigned int pages)
{
	return gen << 24 | (uint64_t)pages << 12 | f << 4 | w;
}

static int check_file(const char *name, uint64_t want)
{
	static uint64_t buf[PG / 8];
	uint64_t tag = 0;
	unsigned int i, pages = 1;
	int fd = open(name, O_RDONLY), bad = 0;

	if (fd < 0) {
		oops("open", name);
		return -1;
	}
	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	for (i = 0; i < pages; i++) {
		if (read(fd, buf, PG) != PG) {
			oops("read", name);
			bad = -1;
			break;
		}
		if (!i) {
			tag = buf[0];
			pages = tag >> 12 & 4095;
		}
		if (!same(buf, tag + ((uint64_t)i << 44)) || (want && tag != want)) {
			fprintf(stderr, "WRONG %s page %u: %llx, not %llx\n", name, i, (unsigned long long)buf[0], (unsigned long long)(want ? want : tag));
			__sync_fetch_and_add(&sh->wrong, 1);
			bad = 1;
			break;
		}
	}
	close(fd);
	return bad;
}

static void writer(unsigned int w)
{
	static uint64_t buf[MAXSIZE / 8];
	uint64_t gen[FILES] = { 0 }, have[FILES] = { 0 }, s = time(NULL) * 7919 + w * 104729 + 1;
	char name[64], tmp[80];

	while (!sh->stop) {
		unsigned int f = rnd(&s) % FILES, pages = rnd(&s) % 4 ? 1 + rnd(&s) % 16 : 1 + rnd(&s) % (MAXSIZE / PG), i;
		uint64_t tag = tag_of(w, f, ++gen[f], pages);
		int fd;

		for (i = 0; i < pages; i++)
			fill(buf + i * (PG / 8), tag + ((uint64_t)i << 44));
		snprintf(name, sizeof(name), "w%u.%u", w, f);
		snprintf(tmp, sizeof(tmp), "%s.new", name);
		fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0 || write(fd, buf, pages * PG) != (ssize_t)(pages * PG)) {
			oops("write", tmp);
			if (fd >= 0)
				close(fd);
			continue;
		}
		if (rnd(&s) % 2) {
			if (fsync(fd))
				oops("fsync", tmp);
			__sync_fetch_and_add(&sh->synced, 1);
		}
		close(fd);
		if (rename(tmp, name)) {
			oops("rename", tmp);
			continue;
		}
		have[f] = tag;
		sh->done[w]++;
		f = rnd(&s) % FILES;
		if (have[f]) {
			snprintf(name, sizeof(name), "w%u.%u", w, f);
			check_file(name, have[f]);
			sh->done[w]++;
		}
	}
}

static void pages_at_random(int who, uint64_t *mem, uint32_t *gen, size_t n, int file)
{
	uint64_t s = time(NULL) * 31 + who;
	unsigned long ops = 0;

	while (!sh->stop) {
		size_t p = rnd(&s) % n;
		uint64_t *at = mem + p * (PG / 8);

		if (gen[p] && !same(at, (uint64_t)gen[p] << 32 | p)) {
			fprintf(stderr, "WRONG %s page %zu\n", names[who], p);
			__sync_fetch_and_add(&sh->wrong, 1);
		}
		gen[p]++;
		fill(at, (uint64_t)gen[p] << 32 | p);
		if (!(++ops % 16))
			sh->done[who]++;
		if (file && !(ops % 20000) && msync(mem, n * PG, MS_SYNC))
			oops("msync", "map");
	}
	if (file && msync(mem, n * PG, MS_SYNC))
		oops("msync", "map");
}

static void mapper(size_t mib)
{
	size_t n = mib * 256;
	uint32_t *gen = calloc(n, sizeof(*gen));
	int fd = open("map", O_RDWR | O_CREAT | O_TRUNC, 0644);
	uint64_t *mem;

	if (fd < 0 || !gen || posix_fallocate(fd, 0, n * PG)) {
		oops("create", "map");
		return;
	}
	mem = mmap(NULL, n * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED)
		oops("mmap", "map");
	else
		pages_at_random(MAPPER, mem, gen, n, 1);
}

static void eater(size_t mib)
{
	size_t n = mib * 256;
	uint32_t *gen = calloc(n, sizeof(*gen));
	uint64_t *mem = mmap(NULL, n * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (!gen || mem == MAP_FAILED)
		oops("mmap", "eater");
	else
		pages_at_random(EATER, mem, gen, n, 0);
}

static void runner(void)
{
	static const char *const cmd[] = { "ls -R /lib /usr/lib > /dev/null", "sha256sum /usr/sbin/dropbear /sbin/e2fsck > /dev/null",
					   "e2fsck -V > /dev/null 2>&1", "dropbear -V > /dev/null 2>&1", "ubiattach --version > /dev/null 2>&1" };
	unsigned int i = 0;

	while (!sh->stop) {
		pid_t p = fork();
		int st = 0;

		if (!p) {
			execl("/bin/sh", "sh", "-c", cmd[i % 5], (char *)NULL);
			_exit(127);
		}
		if (p > 0 && waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) != SIGKILL) {
			fprintf(stderr, "WRONG '%s' died of signal %d\n", cmd[i % 5], WTERMSIG(st));
			__sync_fetch_and_add(&sh->wrong, 1);
		} else if (WIFEXITED(st) && WEXITSTATUS(st) > 1) {
			fprintf(stderr, "ERROR '%s': exit %d\n", cmd[i % 5], WEXITSTATUS(st));
			__sync_fetch_and_add(&sh->errors, 1);
		}
		i++;
		sh->done[RUNNER]++;
	}
}

static void meminfo(void)
{
	static const char *const keys[] = { "MemFree:", "MemAvailable:", "Dirty:", "Writeback:", "SwapFree:" };
	char line[128];
	FILE *f = fopen("/proc/meminfo", "r");
	unsigned int i;

	while (f && fgets(line, sizeof(line), f))
		for (i = 0; i < sizeof(keys) / sizeof(*keys); i++)
			if (!strncmp(line, keys[i], strlen(keys[i])))
				printf(" %s%ldM", keys[i], atol(line + strlen(keys[i])) / 1024);
	if (f)
		fclose(f);
}

static pid_t begin(int who, size_t anon, size_t map)
{
	pid_t p = fork();

	if (p)
		return p;
	if (who == EATER) {		/* if the kernel has to kill one, then this one */
		int fd = open("/proc/self/oom_score_adj", O_WRONLY);

		if (fd >= 0 && write(fd, "1000", 4) != 4)
			perror("oom_score_adj");
		close(fd);
	}
	if (who < WRITERS)
		writer(who);
	else if (who == MAPPER)
		mapper(map);
	else if (who == EATER)
		eater(anon);
	else
		runner();
	_exit(0);
}

static int work(int secs, size_t anon, size_t map, int stall)
{
	unsigned long last[WORKERS] = { 0 };
	int idle[WORKERS] = { 0 }, killed = 0, stalled = 0, worst = 0, t, i, left = WORKERS;
	pid_t pid[WORKERS];

	for (i = 0; i < WORKERS; i++)
		pid[i] = begin(i, anon, map);
	for (t = 0; t < secs + stall && left; t++) {
		int st;
		pid_t p;

		sleep(1);
		if (t >= secs)
			sh->stop = 1;
		while ((p = waitpid(-1, &st, WNOHANG)) > 0)
			for (i = 0; i < WORKERS; i++)
				if (pid[i] == p) {
					pid[i] = 0;
					left--;
					if (WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL && !sh->stop) {
						killed++;
						pid[i] = begin(i, anon, map);	/* the OOM killer's */
						left++;
					} else if (!sh->stop || st) {
						fprintf(stderr, "ERROR %s ended early: %x\n", names[i], st);
						sh->errors++;
					}
				}
		for (i = 0; i < WORKERS; i++) {
			if (sh->done[i] != last[i] || !pid[i]) {
				last[i] = sh->done[i];
				idle[i] = 0;
			} else if (++idle[i] > worst) {
				worst = idle[i];
			}
			if (idle[i] == stall) {
				int fd = open("/proc/sysrq-trigger", O_WRONLY);

				printf("STALL %s: nothing for %d s\n", names[i], stall);
				if (fd >= 0 && write(fd, "w", 1) != 1)
					perror("sysrq");
				close(fd);
				stalled++;
			}
		}
		if (stalled > 2)
			break;
		if (!(t % 10)) {
			printf("%4d s:", t);
			for (i = 0; i < WORKERS; i++)
				printf(" %lu", sh->done[i]);
			meminfo();
			printf("\n");
			fflush(stdout);
		}
	}
	printf("work: %lu %lu %lu file operations (%lu synced), %lu + %lu x 16 pages, %lu programs; the longest wait of anybody %d s; %d killed for memory; %lu wrong, %lu errors%s\n",
	       sh->done[0], sh->done[1], sh->done[2], sh->synced, sh->done[MAPPER], sh->done[EATER], sh->done[RUNNER], worst, killed,
	       sh->wrong, sh->errors, left ? "; NOT ALL ENDED" : "");
	return stalled || left ? 3 : sh->wrong || sh->errors ? 1 : 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 3 && !strcmp(argv[1], "hog")) {
		size_t n = (size_t)atoi(argv[2]) << 20;
		char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (p == MAP_FAILED || mlock(p, n)) {
			perror("hog");
			return 1;
		}
		printf("hog has %s MiB\n", argv[2]);
		pause();
		return 0;
	}
	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED || argc < 3 || chdir(argv[2])) {
		fprintf(stderr, "lowmem hog MIB | work DIR SECS ANON-MIB MAP-MIB STALL | verify DIR\n");
		return 2;
	}
	if (argc == 7 && !strcmp(argv[1], "work")) {
		if (mlockall(MCL_CURRENT))
			perror("mlockall");
		return work(atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), atoi(argv[6]));
	}
	if (!strcmp(argv[1], "verify")) {
		char name[64];
		int w, f, n = 0, bad = 0;

		for (w = 0; w < WRITERS; w++)
			for (f = 0; f < FILES; f++) {
				snprintf(name, sizeof(name), "w%d.%d", w, f);
				if (access(name, F_OK))
					continue;
				n++;
				bad += check_file(name, 0) != 0;
			}
		printf("verify: %d files, %d bad\n", n, bad);
		return bad || !n;
	}
	return 2;
}
