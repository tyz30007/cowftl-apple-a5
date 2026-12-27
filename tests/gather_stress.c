/* SPDX-License-Identifier: GPL-2.0 */
/*
 * gather_stress.c - many threads read and write a block device at once, and every sector read is judged: for
 * tests/vm-gather.sh, and for guest-gather.sh, which has the iPad's NAND driver in it.
 *
 *   gather_stress run DEV SECTORS SECS READERS WRITERS SEED STATE     fill it, go on for SECS, write what every sector
 *                                                                     then holds to STATE
 *   gather_stress verify DEV STATE                                    read it all back, in order and in one thread
 *
 * A sector's content follows from its number and its version.  The rule: a read returns a version no older than the last
 * write that was complete when the read was sent, and no newer than the last one sent when the read came back.  Anything
 * else is wrong: stale data, another sector's data, half a sector, a buffer nobody filled.
 *
 * With the top bit of SEED set hardly anything compresses: then the flash is full enough for GC to have work.
 *
 * A read that fails with EIO is counted, not judged: guest-gather.sh makes the flash fail and says how many there may be.
 * Prints: reads, sectors read, writes, trims, reads that failed, sectors that were wrong.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#define SEC 4096u
#define CHUNK 32u		/* sectors one writer has to itself */
#define MOST 64u		/* sectors in one read: more than a request may have */

static const char *dev;
static uint32_t nsec;
static uint64_t seed;
/* A version is a count, times two, plus one if the sector reads as zeroes from then on. */
static _Atomic uint32_t *sent, *done;
static pthread_mutex_t *chunk;
static atomic_bool stop;
static atomic_ulong reads, sectors, writes, trims, failed, wrong;

static uint64_t rnd(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return *s >> 8;
}

/* What compresses well, a little, not at all: so all of the FTL's codecs have work. */
static void content(uint32_t lba, uint32_t ver, uint8_t *b)
{
	uint64_t s = (lba * 0x9e3779b97f4a7c15ull ^ ver * 0xc2b2ae3d27d4eb4full ^ seed) | 1;
	uint32_t i, n;

	if (!ver || ver & 1) {
		memset(b, 0, SEC);
		return;
	}
	rnd(&s);
	n = (uint32_t[]){ SEC, SEC, SEC, SEC, SEC / 2, SEC / 8, 24, 0 }[rnd(&s) % 8];
	if (seed >> 63 && rnd(&s) % 16)
		n = SEC;
	if (!n) {		/* one word all over */
		uint32_t w = rnd(&s) | 1;

		for (i = 0; i < SEC; i += 4)
			memcpy(b + i, &w, 4);
		return;
	}
	for (i = 0; i < n; i += 8) {
		uint64_t w = rnd(&s) | 1;

		memcpy(b + i, &w, 8);
	}
	memset(b + n, 0, SEC - n);
}

static bool is(uint32_t lba, uint32_t ver, const uint8_t *b)
{
	static _Thread_local uint8_t want[SEC];

	content(lba, ver, want);
	return !memcmp(want, b, SEC);
}

static void judge(uint32_t lba, uint32_t lo, uint32_t hi, const uint8_t *b)
{
	uint32_t v;

	if (is(lba, lo, b) || is(lba, hi, b))
		return;
	for (v = (lo & ~1u) + 2; v <= hi; v++)
		if (is(lba, v, b))
			return;
	if (atomic_fetch_add(&wrong, 1) < 12) {
		for (v = 0; v <= hi + 2 && !is(lba, v, b); v++)
			;
		fprintf(stderr, "sector %u: versions %u to %u are right, this is %s%u; starts %02x%02x%02x%02x\n", lba, lo, hi,
			v > hi + 2 ? "none up to " : "", v, b[0], b[1], b[2], b[3]);
	}
}

static void *reader(void *arg)
{
	uint64_t id = (uintptr_t)arg, s = (seed * 131 + id * 7919) | 1;
	int fd = open(dev, O_RDONLY | O_DIRECT);
	uint8_t *buf = aligned_alloc(4096, (MOST + 2) * SEC);
	uint32_t lo[MOST], i;

	if (fd < 0 || !buf) {
		perror(dev);
		exit(1);
	}
	if (id % 3 == 0)	/* the idle class: others' reads go first, but these must come back, too */
		syscall(SYS_ioprio_set, 1, 0, 3 << 13);
	while (!stop) {
		uint32_t n = 1 + rnd(&s) % (rnd(&s) % 5 ? 8 : MOST), lba = rnd(&s) % (rnd(&s) % 3 ? nsec / 16 : nsec);
		uint32_t off = rnd(&s) % 12 ? 0 : 512 * (rnd(&s) % 8), got = 0;
		struct iovec io[2] = { { buf + off, 0 }, { NULL, 0 } };
		ssize_t r;

		if (n > nsec - lba)
			n = nsec - lba;
		io[0].iov_len = n * SEC;
		if (n > 1 && !(rnd(&s) % 12)) {		/* in two pieces, neither made of whole sectors */
			io[0].iov_len = 512 * (1 + rnd(&s) % 15);
			io[1].iov_base = buf + off + io[0].iov_len;
			io[1].iov_len = n * SEC - io[0].iov_len;
		}
		for (i = 0; i < n; i++)
			lo[i] = atomic_load(&done[lba + i]);
		memset(buf, 0xa5, (n + 1) * SEC);
		r = preadv(fd, io, io[1].iov_len ? 2 : 1, (off_t)lba * SEC);
		if (r < 0) {
			if (errno == EINVAL && io[1].iov_len)
				continue;	/* older kernels (6.12) want whole sectors in every piece */
			if (errno != EIO) {
				perror("read");
				atomic_fetch_add(&wrong, 1);
			}
			atomic_fetch_add(&failed, 1);
			continue;
		}
		got = r / SEC;		/* less when a later part of it failed */
		if (got < n)
			atomic_fetch_add(&failed, 1);
		for (i = 0; i < got; i++)
			judge(lba + i, lo[i], atomic_load(&sent[lba + i]), buf + off + i * SEC);
		atomic_fetch_add(&reads, 1);
		atomic_fetch_add(&sectors, got);
	}
	close(fd);
	free(buf);
	return NULL;
}

static void *writer(void *arg)
{
	uint64_t id = (uintptr_t)arg, s = (seed * 733 + id * 104729) | 1;
	int fd = open(dev, O_RDWR | O_DIRECT), sfd = open(dev, O_RDWR | O_DIRECT | O_DSYNC);
	uint8_t *buf = aligned_alloc(4096, CHUNK * SEC);

	if (fd < 0 || sfd < 0 || !buf) {
		perror(dev);
		exit(1);
	}
	while (!stop) {
		uint32_t c = rnd(&s) % (rnd(&s) % 3 ? nsec / CHUNK / 16 : nsec / CHUNK), at = rnd(&s) % CHUNK;
		uint32_t n = 1 + rnd(&s) % (CHUNK - at), lba = c * CHUNK + at, i, v[CHUNK];
		bool trim = !(rnd(&s) % 8), sync = !(rnd(&s) % 10);
		ssize_t r;

		if (pthread_mutex_trylock(&chunk[c]))
			continue;
		for (i = 0; i < n; i++) {
			v[i] = (atomic_load(&sent[lba + i]) & ~1u) + 2 + trim;
			content(lba + i, v[i], buf + i * SEC);
			atomic_store(&sent[lba + i], v[i]);
		}
		if (trim) {
			uint64_t range[2] = { (uint64_t)lba * SEC, (uint64_t)n * SEC };

			r = ioctl(fd, BLKDISCARD, range) ? -1 : (ssize_t)(n * SEC);
		} else {
			r = pwrite(sync ? sfd : fd, buf, n * SEC, (off_t)lba * SEC);
		}
		if (r != (ssize_t)(n * SEC)) {
			perror(trim ? "trim" : "write");
			atomic_fetch_add(&wrong, 1);
			stop = true;
		}
		for (i = 0; i < n; i++)
			atomic_store(&done[lba + i], v[i]);
		pthread_mutex_unlock(&chunk[c]);
		atomic_fetch_add(trim ? &trims : &writes, 1);
		if (!(rnd(&s) % 40) && fdatasync(fd)) {
			perror("fdatasync");
			atomic_fetch_add(&wrong, 1);
		}
		if (!(rnd(&s) % 4))	/* let the reads alone now and then */
			usleep(rnd(&s) % 4000);
	}
	close(fd);
	close(sfd);
	free(buf);
	return NULL;
}

static int result(void)
{
	printf("reads %lu sectors %lu writes %lu trims %lu failed %lu wrong %lu\n", reads, sectors, writes, trims, failed, wrong);
	return wrong != 0;
}

int main(int c, char **v)
{
	uint32_t i, k, nr, nw;
	uint32_t *state;
	FILE *f;

	if (c == 9 && !strcmp(v[1], "run")) {
		pthread_t t[256];

		dev = v[2];
		nsec = strtoul(v[3], NULL, 0) / CHUNK * CHUNK;
		nr = atoi(v[5]);
		nw = atoi(v[6]);
		seed = strtoull(v[7], NULL, 0);
		if (nsec < 1024 || nr + nw > 256)
			return 2;
		sent = calloc(nsec, sizeof(*sent));
		done = calloc(nsec, sizeof(*done));
		chunk = calloc(nsec / CHUNK, sizeof(*chunk));
		state = calloc(nsec, sizeof(*state));
		for (i = 0; i < nsec / CHUNK; i++)
			pthread_mutex_init(&chunk[i], NULL);
		{
			int fd = open(dev, O_WRONLY | O_DIRECT);
			uint8_t *buf = aligned_alloc(4096, CHUNK * SEC);

			for (i = 0; i < nsec; i++) {
				content(i, sent[i] = done[i] = 2, buf + i % CHUNK * SEC);
				if (i % CHUNK == CHUNK - 1 &&
				    pwrite(fd, buf, CHUNK * SEC, (off_t)(i - CHUNK + 1) * SEC) != CHUNK * SEC) {
					perror("filling it");
					return 2;
				}
			}
			close(fd);
			free(buf);
		}
		for (i = 0; i < nr + nw; i++)
			if (pthread_create(&t[i], NULL, i < nr ? reader : writer, (void *)(uintptr_t)(i + 1)))
				return 2;
		for (i = atoi(v[4]); i && !stop; i--)
			sleep(1);
		stop = true;
		for (i = 0; i < nr + nw; i++)
			pthread_join(t[i], NULL);
		for (i = 0; i < nsec; i++)
			state[i] = done[i];
		f = fopen(v[8], "w");
		if (!f || fwrite(&seed, 8, 1, f) != 1 || fwrite(state, 4, nsec, f) != nsec || fclose(f)) {
			perror(v[8]);
			return 2;
		}
		return result();
	}
	if (c == 4 && !strcmp(v[1], "verify")) {
		uint8_t *buf = aligned_alloc(4096, CHUNK * SEC);
		int fd = open(v[2], O_RDONLY | O_DIRECT);
		off_t size;

		f = fopen(v[3], "r");
		if (fd < 0 || !f || fseeko(f, 0, SEEK_END) || (size = ftello(f)) < 8 || fseeko(f, 0, SEEK_SET)) {
			perror("verify");
			return 2;
		}
		nsec = (size - 8) / 4;
		state = calloc(nsec, 4);
		if (fread(&seed, 8, 1, f) != 1 || fread(state, 4, nsec, f) != nsec)
			return 2;
		for (i = 0; i < nsec; i += CHUNK) {
			if (pread(fd, buf, CHUNK * SEC, (off_t)i * SEC) != CHUNK * SEC) {
				perror("read");
				atomic_fetch_add(&failed, 1);
				atomic_fetch_add(&wrong, 1);
				continue;
			}
			for (k = 0; k < CHUNK; k++)
				judge(i + k, state[i + k], state[i + k], buf + k * SEC);
			atomic_fetch_add(&reads, 1);
			atomic_fetch_add(&sectors, CHUNK);
		}
		return result();
	}
	fprintf(stderr, "usage: gather_stress run DEV SECTORS SECS READERS WRITERS SEED STATE | verify DEV STATE\n");
	return 2;
}
