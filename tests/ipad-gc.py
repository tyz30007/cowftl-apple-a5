#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""ipad-gc.py run DIR SEED MB MODEL      write MB megabytes into DIR on a mounted cowftl volume, so that GC has to copy; check it
ipad-gc.py verify DIR SEED MODEL      read the files of an earlier run again (after an attach, or from a dump in the VM)

Files of 4 KiB to 1 MiB are created until the volume is 9/10 full, then some are deleted for new ones.  In between: small synced
overwrites, as in a browser profile.  A tenth of the files compress.  GC starts at 10 free blocks and takes the emptiest first, so
whole generations of files must not die together: then it only erases.  Every 4 KiB sector says which file, which sector and which
version it is.  MODEL is what should be there, for verify.  MB counts what ext4 hands to cowftl, its metadata included.  Only DIR
is written; `run` leaves it in place.  Not while the browser runs: this fills its volume.  What GC copies in 150 MB is mostly what
was there before: read /dev/cowftl0 before the run and again once DIR is deleted, and give both to gc_diff.py."""
import bisect, json, os, random, struct, sys, time

S, STATS, CHECK = 4096, '/sys/kernel/debug/cowftl/stats', '/sys/kernel/debug/cowftl/check'
mode, top, seed = sys.argv[1], sys.argv[2], int(sys.argv[3])
rng = random.Random(seed)
RAW = rng.randbytes(1 << 20)
WORDS = [''.join(rng.choices('etaoinshrdlu', k=rng.randint(2, 9))).encode() for _ in range(300)]
TEXT = b' '.join(rng.choices(WORDS, k=200000))[:1 << 20]


def sector(f, i, ver, text):
    pool = TEXT if text else RAW
    at = (f * 7919 + i * 104729 + ver * 1299709) % (len(pool) - S)
    return struct.pack('<4sIII', b'GCT1', f, i, ver) + pool[at:at + S - 16]


def stats():
    """The counters that matter, from debugfs."""
    out = {}
    for line in open(STATS):
        w = line.replace(':', ' ').replace(',', ' ').split()
        if w[0] == 'blocks':
            out['free'] = int(w[2])
        elif w[0] == 'user':
            out['writes'] = int(w[4])
        elif w[0] == 'prog':
            out['prog'] = sum(int(x) for x in w[2::2][:7])
            out['progfail'] = int(w[w.index('fail') + 1])
        elif w[0] == 'erases':
            out.update(erases=int(w[1]), erasefail=int(w[3].strip('()')), commits=int(w[5]), gcdata=int(w[8]), gcnode=int(w[10]),
                       moved=int(w[12]))
        elif w[0] == 'replayed':
            out['scrub'] = int(w[w.index('scrub') + 1])
    return out


def check(files):
    """Read every file from the flash; what is wrong, as text."""
    os.sync()
    open('/proc/sys/vm/drop_caches', 'w').write('3')
    bad, n = [], 0
    there = sorted(os.listdir(top))
    if there != sorted(files):
        bad.append(f'files: {sorted(set(there) ^ set(files))[:6]} differ')
    for name, (text, vers) in files.items():
        try:
            data = open(f'{top}/{name}', 'rb').read()
        except OSError as e:
            bad.append(f'{name}: {e.strerror}')
            continue
        if len(data) != len(vers) * S:
            bad.append(f'{name}: {len(data)} bytes, not {len(vers) * S}')
        for i, ver in enumerate(vers):
            got, n = data[i * S:(i + 1) * S], n + 1
            if got == sector(int(name), i, ver, text):
                continue
            is_ = 'zeroes' if not any(got) else 'garbage'
            if got[:4] == b'GCT1':
                is_ = 'file %d sector %d version %d' % struct.unpack('<III', got[4:16])
            bad.append(f'{name} sector {i}: {is_}, not version {ver}')
    return bad, n


def report(what, bad, n):
    chk = open(CHECK).read().strip().replace('\n', '; ')
    ok = not bad and 'tree ok' in chk and 'counts ok' in chk
    print(f'{"PASS" if ok else "FAIL"} {what}: {n} sectors read back, {len(bad)} wrong; {chk}', flush=True)
    for x in bad[:8]:
        print(f'INFO   {x}', flush=True)
    return ok


def pct(l, p):
    return l[min(len(l) - 1, int(len(l) * p))] if l else 0


def run(mb, model):
    os.mkdir(top)
    v = os.statvfs(top)
    cap = v.f_bavail * v.f_frsize * 9 // 10
    files, live, ver, t0 = {}, 0, 0, time.time()
    s0 = s = stats()
    lat = {False: [], True: []}         # ms for one synced change: before GC had to start, and since
    gc, ok, marks, sync_at = False, True, [mb // 3, mb * 2 // 3, mb], s['writes']
    print(f'INFO start: {s0}', flush=True)
    while True:
        s = stats()
        done = (s['writes'] - s0['writes']) * S / 1e6
        gc = gc or s['free'] <= 10
        if done >= marks[0]:
            ok &= report(f'after {done:.0f} MB', *check(files))
            s = stats()
            print(f'INFO free {s["free"]}, {time.time() - t0:.0f} s, since the start: ' + ', '.join(
                f'{k} {s[k] - s0[k]}' for k in ('erases', 'commits', 'gcdata', 'gcnode', 'moved', 'prog', 'progfail',
                                                'erasefail', 'scrub')), flush=True)
            marks.pop(0)
            if not marks or not ok:
                break
        if s['writes'] - sync_at > 2048:        # nothing may die in the page cache
            os.sync()
            sync_at = s['writes']
        k = rng.random()
        if files and (k < .02 or live > cap):
            name = rng.choice(list(files))
            live -= len(files.pop(name)[1]) * S
            os.unlink(f'{top}/{name}')
            continue
        ver += 1
        small = files and k < .5
        if small:                               # new contents for 1 .. 4 sectors in the middle of a file
            name = rng.choice(list(files))
            text, vers = files[name]
            n = min(len(vers), rng.randint(1, 4))
            at, flags = rng.randrange(len(vers) - n + 1), os.O_WRONLY
        else:
            name, text, n, at, flags = str(ver), rng.random() < .1, min(256, int(rng.lognormvariate(3, 1.4)) + 1), 0, \
                os.O_WRONLY | os.O_CREAT | os.O_EXCL
            vers = [0] * n
            files[name] = (text, vers)
            live += n * S
        fd, t = os.open(f'{top}/{name}', flags, 0o644), time.time()
        data = b''.join(sector(int(name), i, ver, text) for i in range(at, at + n))
        assert os.pwrite(fd, data, at * S) == len(data)
        vers[at:at + n] = [ver] * n
        if rng.random() < (.8 if small else .04):       # ext4 commits its journal for a new file, not for the others
            t = time.time()
            (os.fdatasync if small else os.fsync)(fd)
            bisect.insort(lat[gc], (time.time() - t) * 1000)
        os.close(fd)
    json.dump(files, open(model, 'w'))
    for g, l in lat.items():
        print(f'INFO sync {"since GC started" if g else "before GC"}: {len(l)}, median {pct(l, .5):.1f} ms, '
              f'95% {pct(l, .95):.1f} ms, worst {pct(l, 1):.1f} ms')
    d = {k: s[k] - s0[k] for k in s}
    for what, good in (('GC has copied data', d['moved'] > 0), ('no program or erase failed', not d['progfail'] + d['erasefail'])):
        print(f'{"PASS" if good else "FAIL"} {what}')
        ok &= good
    print(f'INFO {len(files)} files, {live / 1e6:.0f} MB live', flush=True)
    return ok


if mode == 'run':
    good = run(int(sys.argv[4]), sys.argv[5])
else:
    good = report('verify', *check(json.load(open(sys.argv[4]))))
sys.exit(0 if good else 1)
