#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""cut_replay.py DIR ROUND... - what was the writer of `ipad-cuts.py` doing when the power went, and is everything there that the
PC has no record of?  For rounds with ROOT=/ (`cut_drive.py`'s DIR); SEED=65 as for the driver.

The record ends a little before the cut, and a lot before it when the PC goes down as well.  But the writer's random numbers are fixed
by seed and round, so what it did after the record can be computed: which sectors it overwrote, how many files it made.  Every recorded
line has to come out of that computation, or it is not believed.  Then verify-N.log says what was on the flash: NEWER = sectors, EXTRA =
files.  Each thread begins with the next thing only when the one before is synced, so all of them but the last have to be there.

A write takes one version number and a new file two (its name, its contents), so counting them shows what was begun and is not there.
That may be what the two threads had in hand when the power went, and no more.  What is in an EXTRA file is not looked at: verify only
lists its name.

BREAK=sector, old, file or record falsifies one line first: a synced sector is missing, holds an older version, a new file is missing, the
record names another sector.  Then it has to say FAIL (`----`: the round has no such line).  Only a file may be missing without that,
if it can have been one of the last group: the writer had those in hand."""
import json, os, random, sys

DIR, SEED = os.path.abspath(sys.argv[1]), int(os.environ.get('SEED', '65'))
DBS, WHOLE = [str(i) for i in range(1, 9)], [str(i) for i in range(9, 17)]


def seeded(x, bits=31):
    """random.Random(float) starts from the float's hash, and that is another one on the iPad, a 32-bit system, than on the PC."""
    n, d = x.as_integer_ratio()
    p = 2 ** bits - 1
    return random.Random(n * pow(d, -1, p) % p)


def overwrites(seed):
    """`small` in ipad-cuts.py: one operation after the other, each a list of (file, first sector, sectors)"""
    r = seeded(seed)
    while True:
        if r.random() < .1:
            yield 'R', [(r.choice(WHOLE), 0, 16)]
            continue
        name, ws = r.choice(DBS), []
        for _ in range(1 if r.random() < .7 else r.randint(2, 6)):
            n = r.randint(1, 3)
            ws.append((name, r.randrange(512 - n + 1), n))
        yield 'W', ws


def group(r):
    """`create` as `churn` calls it: the files of one group, as (sectors, compressible)"""
    return [(min(256, int(r.lognormvariate(3, 1.4)) + 1), int(r.random() < .3)) for _ in range(r.randint(1, 5))]


def same_overwrites(seed, said):
    """The generator, right behind the last recorded operation; None if the record has something else in it."""
    ops, i = overwrites(seed), 0
    while i < len(said):
        for name, at, n in next(ops)[1]:
            if i == len(said) or said[i][1] != name or said[i][0] == 'W' and (int(said[i][2]), int(said[i][3])) != (at, n):
                return None
            i += 1
    return ops


def same_files(seed, events, files):
    """The same for new files and deletions."""
    r, i, files = seeded(seed), 0, dict(files)
    while i < len(events):
        if events[i][0] == 'N':
            for n, text in group(r):
                if i == len(events) or events[i][0] != 'N' or (int(events[i][3]), int(events[i][2])) != (n, text):
                    return None
                files[events[i][1]] = None
                i += 1
        else:
            old = [x for x in files if x not in DBS + WHOLE]
            gone = r.sample(old, max(1, min(len(old) // 12, 60)))
            if [e[1] for e in events[i:i + len(gone)]] != gone:
                return None
            for x in gone:
                del files[x]
            i += len(gone)
    return r


def replay(k):
    log = [l.split() for l in open(f'{DIR}/round-{k}.log')]
    ver = [l.split() for l in open(f'{DIR}/verify-{k}.log') if l.startswith(('EXTRA ', 'NEWER '))]
    if what := os.environ.get('BREAK'):
        kind = {'sector': 'NEWER', 'old': 'NEWER', 'file': 'EXTRA', 'record': 'W'}[what]
        some = [w for w in (log if what == 'record' else ver) if w[:1] == [kind]]
        if not some:
            return None, f'nothing to falsify, it has no {kind} line'
        w = random.Random(k).choice(some)
        if what == 'old':
            w[3] = str(int(w[3]) - 150)
        elif what == 'record':
            w[2] = str((int(w[2]) + 1) % 500)
        else:
            ver.remove(w)
    extra = sorted(int(w[1]) for w in ver if w[0] == 'EXTRA' and w[1].isdigit())
    flash = {(w[1], int(w[2])): int(w[3]) for w in ver if w[0] == 'NEWER'}
    second = [i for i, w in enumerate(log) if w[:1] == ['PHASE']]
    if len(second) < 2:
        return None, 'no garbage collection yet when it ended'
    rng = random.Random(SEED * 1000 + k)
    seeds = [rng.random() for _ in range(3)]            # `age`, then the two threads, and either may have been the first
    said = [w for w in log if w and w[0] in ('W', 'R')]
    files = dict.fromkeys(json.load(open(f'{DIR}/model-{k - 1}.json')))
    for w in log[:second[1]]:
        if w[:1] == ['N']:
            files[w[1]] = None
        elif w[:1] == ['D']:
            del files[w[1]]
    events = [w for w in log[second[1]:] if w and w[0] in ('N', 'D')]
    for a, b in ((1, 2), (2, 1)):
        ops, r = same_overwrites(seeds[a], said), same_files(seeds[b], events, files)
        if ops and r:
            break
    else:
        return False, 'the record is not what the writer must have done: nothing can be said'

    # overwrites: which one is the last that has something on the flash?  Versions only rise, so a chance hit of a later one shows.
    after, high, last = [next(ops) for _ in range(5000)], 0, 0
    for i, (_, ws) in enumerate(after):
        vs = [flash[f, s] for f, at, n in ws for s in range(at, at + n) if (f, s) in flash]
        if vs and max(vs) > high:
            high, last = max(vs), i + 1
    writes = [w for _, ws in after[:last] for w in ws]
    newest = {(f, s): i for i, (f, at, n) in enumerate(writes) for s in range(at, at + n)}
    wrong, there, before, hidden = [], 0, 0, 0
    for i, (f, at, n) in enumerate(writes):
        vs = {flash.get((f, s)) for s in range(at, at + n) if newest[f, s] == i}
        if not vs:
            hidden += 1                                 # all of it has been overwritten again
        elif None in vs or len(vs) > 1 or min(vs) <= before:
            wrong.append(f'overwrite {i + 1} of {len(writes)} (file {f}, sectors {at} to {at + n - 1}) is not there: {vs}')
        else:
            there, before = there + 1, min(vs)
    if stray := [x for x in flash if x not in newest]:
        wrong.append(f'{len(stray)} newer sectors that nobody has written, the first is {stray[0]}')

    # new files: whole groups, perhaps a part of the last one
    left, size = len(extra), len(group(r))
    while left >= size:
        left, size = left - size, len(group(r))
    # version numbers
    noted = {int(w[-1]) for w in said} | {int(x) for w in log if w[:1] == ['N'] for x in (w[1], w[4])}
    top = max([*noted, *flash.values(), *(x + 1 for x in extra)])
    begun = top - k * 10000000 - len(noted) - len(writes) - 2 * len(extra)
    if not 0 <= begun <= 2 * (size - left) + 6:
        wrong.append(f'{begun} version numbers belong to nothing that is there; the group in hand had {size - left} files to come')
    text = (f'{len(said)} overwrites and {len(events)} new or deleted files recorded, all as computed; after the record {len(writes)} overwrites '
            f'({there} there, {hidden} overwritten again) and {len(extra)} files; in hand when it ended: {begun} version numbers of things not synced')
    return not wrong, '; '.join([text] + wrong[:5])


bad = 0
for k in map(int, sys.argv[2:]):
    ok, text = replay(k)
    bad += ok is False
    print(f'{"----" if ok is None else "PASS" if ok else "FAIL"} round {k}: {text}')
sys.exit(bool(bad))
