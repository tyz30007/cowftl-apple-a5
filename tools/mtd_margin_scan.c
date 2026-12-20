// SPDX-License-Identifier: GPL-2.0
/*
 * mtd_margin_scan.c - Read-only full-chip NAND timing margin scanner.
 * Reads page 0 and page 64 of every eraseblock across /dev/mtd0 and /dev/mtd1
 * (all 4,213 eraseblocks = 8,426 pages = 131.6 MiB) with O_RDONLY.
 * When paired with apple_ppn.dma_verify_every=1, every non-blank page read at
 * read_if_ctrl=0x20210 is bit-for-bit cross-checked by the kernel against PIO.
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <mtd/mtd-user.h>
#include <time.h>
#include <unistd.h>

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int scan_dev(const char *path, uint64_t *pages_ok, uint64_t *pages_ff,
		    uint64_t *pages_err, uint64_t *ebs_done)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		perror(path);
		return -1;
	}
	struct mtd_info_user info;
	if (ioctl(fd, MEMGETINFO, &info) != 0) {
		perror("MEMGETINFO");
		close(fd);
		return -1;
	}
	/* Read 64-bit size from /sys/class/mtd/mtdX/size because mtd_info_user.size is 32-bit! */
	const char *base = strrchr(path, '/');
	base = base ? base + 1 : path;
	char spath[128];
	snprintf(spath, sizeof(spath), "/sys/class/mtd/%s/size", base);
	uint64_t dev_size = info.size;
	FILE *sf = fopen(spath, "r");
	if (sf) {
		unsigned long long sz64 = 0;
		if (fscanf(sf, "%llu", &sz64) == 1 && sz64 > 0)
			dev_size = (uint64_t)sz64;
		fclose(sf);
	}

	uint32_t eb_size = info.erasesize;
	uint32_t pg_size = info.writesize;
	uint64_t nebs = dev_size / eb_size;
	uint8_t *buf = malloc(pg_size);
	if (!buf) {
		close(fd);
		return -1;
	}

	uint32_t offsets[2] = { 0, 64u * pg_size };
	uint64_t ok = 0, ff = 0, err = 0;
	for (uint64_t eb = 0; eb < nebs; eb++) {
		for (int k = 0; k < 2; k++) {
			off_t off = (off_t)(eb * eb_size + offsets[k]);
			ssize_t r = pread(fd, buf, pg_size, off);
			if (r != (ssize_t)pg_size) {
				err++;
				fprintf(stderr, "ERR %s eb=%llu pg=%u: r=%zd errno=%d\n",
					path, (unsigned long long)eb, offsets[k] / pg_size, r, errno);
				continue;
			}
			int all_ff = 1;
			for (uint32_t j = 0; j < pg_size; j += 8) {
				uint64_t v;
				memcpy(&v, buf + j, 8);
				if (v != ~0ULL) {
					all_ff = 0;
					break;
				}
			}
			if (all_ff)
				ff++;
			else
				ok++;
		}
	}
	free(buf);
	close(fd);
	printf("  %s: %llu EBs (%llu MiB), %llu data pages + %llu blank pages, %llu errs\n",
	       path, (unsigned long long)nebs,
	       (unsigned long long)(dev_size >> 20),
	       (unsigned long long)ok, (unsigned long long)ff,
	       (unsigned long long)err);
	*pages_ok += ok;
	*pages_ff += ff;
	*pages_err += err;
	*ebs_done += nebs;
	return err ? 1 : 0;
}

int main(void)
{
	uint64_t ok = 0, ff = 0, err = 0, ebs = 0;
	double t0 = now_s();
	int r0 = scan_dev("/dev/mtd0", &ok, &ff, &err, &ebs);
	int r1 = scan_dev("/dev/mtd1", &ok, &ff, &err, &ebs);
	double dt = now_s() - t0;
	printf("TOTAL: %llu EBs, %llu pages (%llu data + %llu blank), %llu errs in %.2f s\n",
	       (unsigned long long)ebs, (unsigned long long)(ok + ff),
	       (unsigned long long)ok, (unsigned long long)ff,
	       (unsigned long long)err, dt);
	return (r0 || r1 || err) ? 1 : 0;
}
