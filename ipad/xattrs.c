// SPDX-License-Identifier: GPL-2.0
/*
 * xattrs - the extended attributes of a whole tree, for a root that moves.
 * BusyBox tar doesn't carry them; file capabilities are kept in one.
 *
 *   xattrs list DIR          a line for each: NAME VALUE-IN-HEX PATH (below DIR)
 *   xattrs set DIR < LIST    puts them on
 *
 * Linked statically: it runs in a RAM disk (ipad/cowftl-move).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>

static size_t base;
static int count, bad;

static int show(const char *path, const struct stat *st, int type, struct FTW *f)
{
	static char names[65536];
	static unsigned char val[65536];
	ssize_t n = llistxattr(path, names, sizeof(names)), len, i;
	const char *a;

	(void)st; (void)type; (void)f;
	if (n < 0) {
		if (errno != ENOTSUP) {
			perror(path);
			bad++;
		}
		return 0;
	}
	for (a = names; a < names + n; a += strlen(a) + 1) {
		len = lgetxattr(path, a, val, sizeof(val));
		if (len < 0 || strchr(path, '\n')) {
			fprintf(stderr, "%s: %s: %s\n", path, a, len < 0 ? strerror(errno) : "a line break in the name");
			bad++;
			continue;
		}
		printf("%s ", a);
		for (i = 0; i < len; i++)
			printf("%02x", val[i]);
		printf("%s .%s\n", len ? "" : "-", path + base);
		count++;
	}
	return 0;
}

static int hex(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static int set(const char *dir)
{
	static char line[200000], path[8192];
	static unsigned char val[65536];
	char *v, *p;
	size_t n;

	while (fgets(line, sizeof(line), stdin)) {
		line[strcspn(line, "\n")] = 0;
		v = strchr(line, ' ');
		p = v ? strchr(v + 1, ' ') : NULL;
		if (!p || p[1] != '.' || p - v > 2 * (long)sizeof(val)) {
			fprintf(stderr, "not a line of mine: %.80s\n", line);
			return 1;
		}
		*v++ = 0;
		*p++ = 0;
		for (n = 0; v[0] != '-' && v[2 * n]; n++) {
			if (hex(v[2 * n]) < 0 || hex(v[2 * n + 1]) < 0) {
				fprintf(stderr, "%s: not hex\n", p);
				return 1;
			}
			val[n] = (unsigned char)(hex(v[2 * n]) << 4 | hex(v[2 * n + 1]));
		}
		snprintf(path, sizeof(path), "%s%s", dir, p + 1);
		if (lsetxattr(path, line, val, n, 0)) {
			fprintf(stderr, "%s: %s: %s\n", path, line, strerror(errno));
			bad++;
		} else {
			count++;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 3)
		goto usage;
	base = strlen(argv[2]);
	while (base > 1 && argv[2][base - 1] == '/')
		argv[2][--base] = 0;
	if (!strcmp(argv[1], "list")) {
		if (nftw(argv[2], show, 64, FTW_PHYS | FTW_MOUNT)) {
			perror(argv[2]);
			return 1;
		}
	} else if (!strcmp(argv[1], "set")) {
		if (set(argv[2]))
			return 1;
	} else {
		goto usage;
	}
	fprintf(stderr, "%d attributes, %d failed\n", count, bad);
	return bad != 0;
usage:
	fprintf(stderr, "xattrs list DIR | xattrs set DIR < LIST\n");
	return 2;
}
