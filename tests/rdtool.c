/* SPDX-License-Identifier: GPL-2.0 */
/*
 * rdtool.c - reads what a boot read, in the ways a boot could: for `ipad/cowftl-root compare` with RDTOOL=.
 *
 *   rdtool list ROOT LIST READERS AHEAD_KB   the recorded list of tools/boot-preload, below ROOT.  AHEAD_KB 0: as boot-preload
 *                                            does it today, every reader takes a file and sends its stretches to /dev/null.
 *                                            More: a reader has that much asked for (WILLNEED) before it waits for the first.
 *   rdtool faults ROOT TRACE                 PATH <tab> PAGE lines, touched through mmap one after the other: a program start
 *
 * Prints seconds, own CPU seconds, 4 KiB pages read and files missing.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PG 4096
#define RING 4096

struct piece {
	int fd;
	off_t at, end;
	bool last;		/* of this file: close it after */
};

static const char *root;
static char *next_l;
static int nul, readers;
static long ahead_pages;
static unsigned long total, missing;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static char *slurp(const char *p)
{
	int fd = open(p, O_RDONLY);
	struct stat st;
	char *s;

	if (fd < 0 || fstat(fd, &st) || !(s = malloc(st.st_size + 1)) || read(fd, s, st.st_size) != st.st_size) {
		perror(p);
		exit(1);
	}
	s[st.st_size] = 0;
	close(fd);
	return s;
}

static char *line(void)
{
	char *l;

	pthread_mutex_lock(&lock);
	l = next_l;
	if (!*l) {
		l = NULL;
	} else {
		next_l += strcspn(l, "\n");
		if (*next_l)
			*next_l++ = 0;
	}
	pthread_mutex_unlock(&lock);
	return l;
}

static void take(struct piece *p)	/* waits until it is there, as boot-preload does */
{
	off_t at = p->at;

	while (at < p->end) {
		ssize_t n = sendfile(nul, p->fd, &at, p->end - at);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
	}
	if (p->last)
		close(p->fd);
}

static void *reader(void *arg)
{
	struct piece *ring = arg ? NULL : calloc(RING, sizeof(*ring));
	unsigned int head = 0, tail = 0;
	unsigned long pages = 0, gone = 0;
	long inflight = 0;
	char path[1024], *l;

	if (!ring)
		ring = calloc(RING, sizeof(*ring));
	while ((l = line())) {
		char *sz = strchr(l, '\t'), *name = sz ? strchr(sz + 1, '\t') : NULL, *p = l, *e;
		struct piece *prev = NULL;
		struct stat st;
		int fd;

		if (!name)
			continue;
		*sz = 0;
		snprintf(path, sizeof(path), "%s%s", root, name + 1);
		fd = open(path, O_RDONLY | O_NOATIME | O_CLOEXEC);
		if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
			gone++;
			if (fd >= 0)
				close(fd);
			continue;
		}
		posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
		while (*p >= '0' && *p <= '9') {
			unsigned long a = strtoul(p, &e, 10), b = a;
			off_t at, end;
			struct piece q;

			if (*e == '-')
				b = strtoul(e + 1, &e, 10);
			p = *e == ' ' ? e + 1 : e;
			at = (off_t)a * PG;
			end = (off_t)(b + 1) * PG;
			if (end > st.st_size)
				end = st.st_size;
			if (at >= end)
				continue;
			pages += (end - at + PG - 1) / PG;
			q = (struct piece){ .fd = fd, .at = at, .end = end };
			if (!ahead_pages) {
				take(&q);
				continue;
			}
			/* a call asks for no more than the device's largest request: ask piece by piece */
			while (at < end) {
				off_t n = end - at < 32 * PG ? end - at : 32 * PG;

				while (inflight && (inflight + 32 > ahead_pages || head - tail >= RING - 1)) {
					struct piece *o = &ring[tail++ % RING];

					take(o);
					inflight -= (o->end - o->at + PG - 1) / PG;
				}
				posix_fadvise(fd, at, n, POSIX_FADV_WILLNEED);
				prev = &ring[head++ % RING];
				*prev = (struct piece){ .fd = fd, .at = at, .end = at + n };
				inflight += (n + PG - 1) / PG;
				at += n;
			}
		}
		if (prev && head != tail && ring[(head - 1) % RING].fd == fd)
			ring[(head - 1) % RING].last = true;
		else
			close(fd);
	}
	while (tail != head)
		take(&ring[tail++ % RING]);
	free(ring);
	pthread_mutex_lock(&lock);
	total += pages;
	missing += gone;
	pthread_mutex_unlock(&lock);
	return NULL;
}

static void faults(const char *trace)
{
	char *s = slurp(trace), *l, *last = NULL, path[1024];
	volatile char sink;
	size_t len = 0;
	char *m = NULL;

	for (l = strtok(s, "\n"); l; l = strtok(NULL, "\n")) {
		char *t = strchr(l, '\t');
		unsigned long pg;

		if (!t)
			continue;
		*t = 0;
		pg = strtoul(t + 1, NULL, 10);
		if (!last || strcmp(last, l)) {
			struct stat st;
			int fd;

			/* a program keeps its libraries mapped, so nothing is unmapped here */
			last = l;
			m = NULL;
			snprintf(path, sizeof(path), "%s%s", root, l);
			fd = open(path, O_RDONLY | O_NOATIME | O_CLOEXEC);
			if (fd < 0 || fstat(fd, &st)) {
				missing++;
				continue;
			}
			len = st.st_size;
			m = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
			close(fd);
			if (m == MAP_FAILED)
				m = NULL;
		}
		if (m && pg * PG < len) {
			sink = m[pg * PG];
			total++;
		}
	}
	(void)sink;
}

int main(int c, char **v)
{
	struct rusage u;
	double t;
	int i;

	nul = open("/dev/null", O_WRONLY);
	if (c == 6 && !strcmp(v[1], "list")) {
		pthread_t th[16];

		root = v[2];
		next_l = slurp(v[3]);
		next_l += strcspn(next_l, "\n") + 1;
		readers = atoi(v[4]);
		ahead_pages = atol(v[5]) * 1024 / PG;
		if (readers < 1 || readers > 16)
			return 2;
		if (ahead_pages)	/* the idle class: what others wait for goes first */
			syscall(SYS_ioprio_set, 1, 0, 3 << 13);
		t = now();
		for (i = 1; i < readers; i++)
			pthread_create(&th[i], NULL, reader, NULL);
		reader(NULL);
		for (i = 1; i < readers; i++)
			pthread_join(th[i], NULL);
	} else if (c == 4 && !strcmp(v[1], "faults")) {
		root = v[2];
		t = now();
		faults(v[3]);
	} else {
		fprintf(stderr, "usage: rdtool list ROOT LIST READERS AHEAD_KB | faults ROOT TRACE\n");
		return 2;
	}
	t = now() - t;
	getrusage(RUSAGE_SELF, &u);
	printf("%.3f %.3f %lu %lu\n", t, u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6, total, missing);
	return 0;
}
