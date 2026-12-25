#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""gc_diff.py BEFORE AFTER - what changed on an ext4 volume while files were written and deleted again.  Needs e2fsprogs.

BEFORE and AFTER are images of /dev/cowftl0 (dd after a sync and drop_caches).  In between GC has moved sectors that nobody
wrote, and most of them can be anything without a file or e2fsck noticing: old journal blocks above all.  So every block has to be
the same, unless ext4 had a reason to write it: superblock, descriptors, bitmaps, the root directory, inodes that are free, free
blocks, and one stretch of the journal, which is a ring with the fast-commit area behind it."""
import re, struct, subprocess, sys

S = 4096
a, b = (open(f, 'rb').read() for f in sys.argv[1:3])


def tool(*cmd):
    return subprocess.run(cmd, capture_output=True, text=True, check=True).stdout


def ranges(text):
    out = set()
    for m in re.finditer(r'(\d+)(?:-(\d+))?', text):
        out.update(range(int(m[1]), int(m[2] or m[1]) + 1))
    return out


def layout(img):
    d = tool('dumpe2fs', img)
    size = int(re.search(r'Inode size:\s+(\d+)', d)[1])
    per = int(re.search(r'Inodes per group:\s+(\d+)', d)[1])
    free, freeino, tables, meta = set(), set(), [], set()
    for g, part in enumerate(re.split(r'\nGroup \d+: ', d)[1:]):
        for m in re.finditer(r'(?:superblock|Group descriptors|[Bb]lock bitmap|Inode bitmap) at ([\d-]+)', part):
            meta |= ranges(m[1])
        tables.append((int(re.search(r'Inode table at (\d+)', part)[1]), g * per + 1))
        free |= ranges(re.search(r'\n  Free blocks: ?(.*)', part)[1])
        freeino |= ranges(re.search(r'\n  Free inodes: ?(.*)', part)[1])
    blocks = {i: [int(x) for x in tool('debugfs', '-R', f'blocks <{i}>', img).split()] for i in (2, 8)}
    return size, per, free, freeino, tables, meta, blocks


size, per, free0, freeino0, tables, meta0, own0 = layout(sys.argv[1])
_, _, free1, freeino1, _, meta1, own1 = layout(sys.argv[2])
assert len(a) == len(b) and own0[8] == own1[8]
journal = {blk: i for i, blk in enumerate(own0[8])}
diff = [i for i in range(len(a) // S) if a[i * S:(i + 1) * S] != b[i * S:(i + 1) * S]]
wrong, ring, why = [], [], dict.fromkeys(('metadata', 'inodes', 'journal', 'free'), 0)
for blk in diff:
    table = next((t for t in tables if t[0] <= blk < t[0] + per * size // S), None)
    if blk in journal:
        ring.append(journal[blk])
        why['journal'] += 1
    elif blk in meta0 | meta1 or blk in own0[2] or blk in own1[2]:
        why['metadata'] += 1
    elif table:
        first = table[1] + (blk - table[0]) * (S // size)
        used = [first + k for k in range(S // size) if first + k != 2 and not {first + k} <= freeino0 & freeino1 and
                a[blk * S + k * size:blk * S + (k + 1) * size] != b[blk * S + k * size:blk * S + (k + 1) * size]]
        why['inodes'] += 1
        if used:
            wrong.append(f'block {blk}: inodes {used} are in use and changed')
    elif blk in free0 and blk in free1:
        why['free'] += 1
    else:
        wrong.append(f'block {blk}: in use, nobody wrote it, and it changed')
# the journal: its superblock says where the log starts, and how many blocks at the end are for fast commits.  What was written
# since is one stretch in each part, without a hole (a hole of 1 or 2 is a block that came out the same as before)
n, jsb = len(journal), a[own0[8][0] * S:][:S]
first, start, nfc = (struct.unpack('>I', jsb[at:at + 4])[0] for at in (0x14, 0x1c, 0x54))
end = n - nfc
for what, at in (('log', sorted((i - (start or first)) % (end - first) for i in ring if first <= i < end)),
                 ('fast commits', [i - end for i in ring if i >= end])):
    holes = [(x, y) for x, y in zip(at, at[1:]) if y - x > 3]
    if holes:
        wrong.append(f'journal, {what}: changed in {len(holes) + 1} places, not in one: holes at ' +
                     ', '.join(f'{x + 1}..{y - 1}' for x, y in holes[:6]))
kept = sum(1 for blk, i in journal.items() if blk not in diff and any(a[blk * S:(blk + 1) * S]))
print(f'INFO blocks changed: {len(diff)} ({", ".join(f"{v} {k}" for k, v in why.items())}); '
      f'{kept} of {n} journal blocks still hold what they held before')
for w in wrong[:10]:
    print('INFO   ' + w)
print(f'{"FAIL" if wrong else "PASS"} nothing else has changed')
sys.exit(1 if wrong else 0)
