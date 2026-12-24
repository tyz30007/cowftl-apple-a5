#!/usr/bin/env python3
"""vm_writer.py N DIR [MB] - for vm-writers.sh, until /tmp/run is gone; complaints go to /tmp/err, the count to /tmp/nN.
After MB written it only goes on reading."""
# writes files whose every 4 KiB says what it is, syncs, reads them back cold; says what is there instead when it is not that
import os, random, struct, sys, time
me, d = sys.argv[1:3]; left = int(sys.argv[3]) << 20 if len(sys.argv) > 3 else 1 << 62; have = {}; n = 0; err = open('/tmp/err', 'a', buffering=1); hist = {}
def block(f, gen, b): h = struct.pack('<4sIII', b'BLK!', f, gen, b); return h + random.Random(f'{f} {gen} {b}').randbytes(4096 - 16)
def cold(): open('/proc/sys/vm/drop_caches', 'w').write('1')
def what(got, f, gen, b):
    if got == bytes(len(got)): return 'zeros'
    m, f2, g2, b2 = struct.unpack('<4sIII', got[:16])
    if m == b'BLK!': return ('its own old data, %d before' % (gen - g2) if (f2, b2) == (f, b) else f'file {f2} generation {g2}, {b2 - b:+} blocks') + ('' if got == block(f2, g2, b2)[:len(got)] else ', torn')
    return 'garbage'
def check(p, f, gen, nb):
    bad = {}
    try: fd = os.open(p, os.O_RDONLY)
    except OSError as e: return {'open: ' + e.strerror: [0]}
    for b in range(nb):
        try: got = os.pread(fd, 4096, b * 4096)
        except OSError as e: bad.setdefault('read error: ' + e.strerror, []).append(b); continue
        if got != block(f, gen, b): bad.setdefault(what(got, f, gen, b) if len(got) == 4096 else 'short', []).append(b)
    os.close(fd); return bad
while os.path.exists('/tmp/run'):
    n += 1
    if left <= 0 and have:
        f, (gen, nb) = random.choice(list(have.items())); cold(); bad = check(f'{d}/w{me}.{f}', f, gen, nb)
        for k, v in bad.items(): print(f'writer {me}: {d}/w{me}.{f} {gen}, read later: {len(v)} of {nb} blocks from {v[0]}: {k}', file=err)
        continue
    f = n % 5; nb = random.randint(2, 330); p = f'{d}/w{me}.{f}'; how = ''
    try:
        fd = os.open(p, os.O_WRONLY | os.O_CREAT | os.O_TRUNC); data = b''.join(block(f, n, b) for b in range(nb)); at = 0
        while at < len(data): at += os.write(fd, data[at:at + 131072])
        os.fsync(fd); os.close(fd); left -= len(data); have[f] = (n, nb)
    except OSError as e: how = f' (write or fsync said: {e.strerror})'
    cold(); bad = check(p, f, n, nb)
    if bad:
        cold(); time.sleep(.2); again = check(p, f, n, nb)
        for k, v in bad.items(): print(f'writer {me}: {p} {n}: {len(v)} of {nb} blocks from {v[0]}: {k}{how}; read again: {"right" if not again else {k: len(v) for k, v in again.items()}}', file=err)
    if bad and os.path.exists('/tmp/debug'):
        import subprocess; print(subprocess.run(['filefrag', '-v', p], capture_output=True, text=True).stdout, file=err)
    elif not bad and how: print(f'writer {me}: {p} {n}: right all the same{how}', file=err)
    if random.random() < .3 and os.path.exists(p): os.unlink(p); have.pop(f, None)
print(n, file=open(f'/tmp/n{me}', 'w'))
