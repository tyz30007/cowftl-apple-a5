// SPDX-License-Identifier: GPL-2.0
/*
 * fsbench - file-system timings for the iPad: the UBIFS root against ext4 on
 * cowftl, the same operations on both. One "RESULT" line per run; times in ms.
 *
 *   fsbench seqwrite FILE MIB [SRC]   write MIB MiB in 128 KiB write()s, then fsync +
 *                                     close (timed together). Data: xorshift (does not
 *                                     compress) or the first MIB MiB of SRC, loaded
 *                                     into RAM before the clock starts. Prints its FNV hash.
 *   fsbench seqread FILE              read it in 128 KiB reads; MiB/s + FNV hash
 *   fsbench randread FILE N SEED      N 4 KiB pread()s at random 4 KiB-aligned offsets
 *                                     (POSIX_FADV_RANDOM): latency p50/p95/p99/max
 *   fsbench smallfiles DIR N SIZE     N new files: open, write SIZE, fsync, close
 *                                     (latency of each); then fsync DIR (in the total)
 *   fsbench appendsync FILE N SIZE    N appends of SIZE, fdatasync after each
 *   fsbench run NAME CMD              time `sh -c CMD`
 *   fsbench cold                      sync, drop the page cache and slab caches, and
 *                                     empty apple_mtd's page read caches (rcache slots
 *                                     to 0, one read on each MTD, slots back)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHUNK (128 * 1024)

static void die(const char *what)
{
	fprintf(stderr, "fsbench: %s: %s\n", what, strerror(errno));
	exit(1);
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static double ms(uint64_t ns) { return ns / 1e6; }

static uint64_t fnv(uint64_t h, const unsigned char *p, size_t n)
{
	while (n--) {
		h ^= *p++;
		h *= 0x100000001b3ull;
	}
	return h;
}
#define FNV0 0xcbf29ce484222325ull

static uint64_t xs_state;
static uint64_t xs(void)
{
	xs_state ^= xs_state << 13;
	xs_state ^= xs_state >> 7;
	xs_state ^= xs_state << 17;
	return xs_state;
}

static void fill_random(unsigned char *buf, size_t n, uint64_t seed)
{
	size_t i;

	xs_state = seed | 1;
	for (i = 0; i + 8 <= n; i += 8) {
		uint64_t v = xs();
		memcpy(buf + i, &v, 8);
	}
	for (; i < n; i++)
		buf[i] = (unsigned char)xs();
}

static void xwrite(int fd, const unsigned char *p, size_t n)
{
	while (n) {
		ssize_t w = write(fd, p, n);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			die("write");
		}
		p += w;
		n -= (size_t)w;
	}
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

/* latency summary: p50 p95 p99 max mean, in ms */
static void lat(const char *tag, uint64_t *v, size_t n)
{
	uint64_t sum = 0;
	size_t i;

	for (i = 0; i < n; i++)
		sum += v[i];
	qsort(v, n, sizeof(*v), cmp_u64);
	printf(" %s_p50=%.3f %s_p95=%.3f %s_p99=%.3f %s_max=%.3f %s_mean=%.3f", tag,
	       ms(v[n / 2]), tag, ms(v[(n * 95) / 100]), tag, ms(v[(n * 99) / 100]), tag,
	       ms(v[n - 1]), tag, ms(sum / n));
}

static int seqwrite(const char *file, long mib, const char *src)
{
	size_t n = (size_t)mib << 20;
	unsigned char *buf = malloc(n);
	uint64_t t0, t1;
	size_t off;
	int fd;

	if (!buf)
		die("malloc");
	if (src) {
		int s = open(src, O_RDONLY);
		size_t got = 0;

		if (s < 0)
			die(src);
		while (got < n) {
			ssize_t r = read(s, buf + got, n - got);

			if (r < 0)
				die("read src");
			if (r == 0)
				break;
			got += (size_t)r;
		}
		close(s);
		if (got < n) {
			fprintf(stderr, "fsbench: %s has only %zu bytes\n", src, got);
			return 1;
		}
	} else {
		fill_random(buf, n, 0x9e3779b97f4a7c15ull);
	}
	t0 = now_ns();
	fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0644);
	if (fd < 0)
		die(file);
	for (off = 0; off < n; off += CHUNK)
		xwrite(fd, buf + off, n - off < CHUNK ? n - off : CHUNK);
	if (fsync(fd))
		die("fsync");
	if (close(fd))
		die("close");
	t1 = now_ns();
	printf("RESULT test=seqwrite bytes=%zu ms=%.1f mibs=%.2f fnv=%016llx\n", n, ms(t1 - t0),
	       (double)n / (1 << 20) / ((t1 - t0) / 1e9), (unsigned long long)fnv(FNV0, buf, n));
	free(buf);
	return 0;
}

static int seqread(const char *file)
{
	static unsigned char buf[CHUNK];
	uint64_t h = FNV0, t0, t1;
	size_t total = 0;
	ssize_t r;
	int fd;

	t0 = now_ns();
	fd = open(file, O_RDONLY);
	if (fd < 0)
		die(file);
	while ((r = read(fd, buf, sizeof(buf))) > 0) {
		h = fnv(h, buf, (size_t)r);
		total += (size_t)r;
	}
	if (r < 0)
		die("read");
	close(fd);
	t1 = now_ns();
	printf("RESULT test=seqread bytes=%zu ms=%.1f mibs=%.2f fnv=%016llx\n", total, ms(t1 - t0),
	       (double)total / (1 << 20) / ((t1 - t0) / 1e9), (unsigned long long)h);
	return 0;
}

static int randread(const char *file, long n, long seed)
{
	uint64_t *v = calloc((size_t)n, sizeof(*v)), t0, t1;
	unsigned char buf[4096];
	struct stat st;
	long i, blocks;
	int fd;

	if (!v)
		die("calloc");
	fd = open(file, O_RDONLY);
	if (fd < 0 || fstat(fd, &st))
		die(file);
	posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
	blocks = st.st_size / 4096;
	xs_state = (uint64_t)seed * 0x9e3779b97f4a7c15ull | 1;
	t0 = now_ns();
	for (i = 0; i < n; i++) {
		off_t off = (off_t)(xs() % (uint64_t)blocks) * 4096;
		uint64_t a = now_ns();

		if (pread(fd, buf, sizeof(buf), off) != (ssize_t)sizeof(buf))
			die("pread");
		v[i] = now_ns() - a;
	}
	t1 = now_ns();
	close(fd);
	printf("RESULT test=randread n=%ld ms=%.1f iops=%.0f", n, ms(t1 - t0), n / ((t1 - t0) / 1e9));
	lat("lat", v, (size_t)n);
	printf("\n");
	free(v);
	return 0;
}

static int smallfiles(const char *dir, long n, long size)
{
	uint64_t *v = calloc((size_t)n, sizeof(*v)), t0, t1;
	unsigned char *buf = malloc((size_t)size);
	char path[4096];
	long i;
	int dfd;

	if (!v || !buf)
		die("alloc");
	fill_random(buf, (size_t)size, 42);
	dfd = open(dir, O_RDONLY | O_DIRECTORY);
	if (dfd < 0)
		die(dir);
	t0 = now_ns();
	for (i = 0; i < n; i++) {
		uint64_t a = now_ns();
		int fd;

		snprintf(path, sizeof(path), "%s/f%05ld", dir, i);
		fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
		if (fd < 0)
			die(path);
		buf[0] = (unsigned char)i;
		xwrite(fd, buf, (size_t)size);
		if (fsync(fd))
			die("fsync");
		if (close(fd))
			die("close");
		v[i] = now_ns() - a;
	}
	if (fsync(dfd))
		die("fsync dir");
	t1 = now_ns();
	close(dfd);
	printf("RESULT test=smallfiles n=%ld size=%ld ms=%.1f files_s=%.0f", n, size, ms(t1 - t0),
	       n / ((t1 - t0) / 1e9));
	lat("lat", v, (size_t)n);
	printf("\n");
	free(v);
	free(buf);
	return 0;
}

static int appendsync(const char *file, long n, long size)
{
	uint64_t *v = calloc((size_t)n, sizeof(*v)), t0, t1;
	unsigned char *buf = malloc((size_t)size);
	long i;
	int fd;

	if (!v || !buf)
		die("alloc");
	fill_random(buf, (size_t)size, 7);
	fd = open(file, O_CREAT | O_EXCL | O_WRONLY | O_APPEND, 0644);
	if (fd < 0)
		die(file);
	t0 = now_ns();
	for (i = 0; i < n; i++) {
		uint64_t a = now_ns();

		buf[0] = (unsigned char)i;
		xwrite(fd, buf, (size_t)size);
		if (fdatasync(fd))
			die("fdatasync");
		v[i] = now_ns() - a;
	}
	t1 = now_ns();
	close(fd);
	printf("RESULT test=appendsync n=%ld size=%ld ms=%.1f ops_s=%.0f", n, size, ms(t1 - t0),
	       n / ((t1 - t0) / 1e9));
	lat("lat", v, (size_t)n);
	printf("\n");
	free(v);
	free(buf);
	return 0;
}

static int run(const char *name, const char *cmd)
{
	uint64_t t0 = now_ns(), t1;
	int status;
	pid_t pid = fork();

	if (pid < 0)
		die("fork");
	if (pid == 0) {
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		die("waitpid");
	t1 = now_ns();
	printf("RESULT test=%s ms=%.1f rc=%d\n", name, ms(t1 - t0),
	       WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
	return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static int put(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	ssize_t w;

	if (fd < 0)
		return -1;
	w = write(fd, s, strlen(s));
	close(fd);
	return w == (ssize_t)strlen(s) ? 0 : -1;
}

static int cold(void)
{
	static const char slots[] = "/sys/module/apple_ftl/parameters/mtd_rcache_slots";
	static const char *mtds[] = { "/dev/mtd0", "/dev/mtd1" };
	char old[32] = "";
	unsigned char page[16384];
	ssize_t r;
	int fd, i;

	sync();
	if (put("/proc/sys/vm/drop_caches", "3"))
		die("drop_caches");
	fd = open(slots, O_RDONLY);
	if (fd < 0) {
		printf("RESULT test=cold rcache=absent\n");
		return 0;
	}
	r = read(fd, old, sizeof(old) - 1);
	close(fd);
	if (r <= 0)
		die("read rcache slots");
	old[r] = 0;
	if (put(slots, "0"))
		die("rcache slots 0");
	for (i = 0; i < 2; i++) {	/* a read with 0 slots empties that MTD's cache */
		fd = open(mtds[i], O_RDONLY);
		if (fd < 0 || pread(fd, page, sizeof(page), 0) != (ssize_t)sizeof(page))
			die(mtds[i]);
		close(fd);
	}
	if (put(slots, old))
		die("rcache slots restore");
	printf("RESULT test=cold rcache=flushed slots=%s", old);	/* old ends in \n */
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc >= 4 && !strcmp(argv[1], "seqwrite"))
		return seqwrite(argv[2], atol(argv[3]), argc > 4 ? argv[4] : NULL);
	if (argc == 3 && !strcmp(argv[1], "seqread"))
		return seqread(argv[2]);
	if (argc == 5 && !strcmp(argv[1], "randread"))
		return randread(argv[2], atol(argv[3]), atol(argv[4]));
	if (argc == 5 && !strcmp(argv[1], "smallfiles"))
		return smallfiles(argv[2], atol(argv[3]), atol(argv[4]));
	if (argc == 5 && !strcmp(argv[1], "appendsync"))
		return appendsync(argv[2], atol(argv[3]), atol(argv[4]));
	if (argc == 4 && !strcmp(argv[1], "run"))
		return run(argv[2], argv[3]);
	if (argc == 2 && !strcmp(argv[1], "cold"))
		return cold();
	fprintf(stderr, "usage: see the comment at the top of fsbench.c\n");
	return 2;
}
