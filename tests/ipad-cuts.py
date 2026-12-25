#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""ipad-cuts.py - real power cuts, the iPad's side.  cut_drive.py on the PC copies this over and runs it:

  attach OPTS                    load cowftl (replay), e2fsck, mount with OPTS, hash the files that are not the test's
  verify SEED MODEL              is everything there that was synced?  MODEL comes from the PC's record
  write SEED MODEL ROUND FILL    write until the power goes, on a volume FILL percent full: files of 4 KiB to 1 MiB that come and
                                 go, so that GC has to copy, and at the same time small synced overwrites, as a database does
  detach
  screen TEXT                    TEXT on the iPad, with the software behind the buttons frozen: then black means the power is off

What `write` prints is the record, and it is on the PC before the next line is written:
  N name text sectors version    a new file; its contents and its name are synced
  W name at n version            sectors overwritten and synced
  D name                         will be deleted, but only after ACKREQ n has been answered with ACK n
  H uptime key=value ...         once a second, FTL counters
A sector may be newer than its record, if the power went before the line got out.  It must never be older."""
import hashlib, itertools, json, mmap, os, queue, random, re, struct, subprocess, sys, threading, time

S, W = 4096, '/tmp/cut'
MNT, DBG = W + '/mnt', '/sys/kernel/debug/cowftl/'
TOP = MNT + '/.cut-test'
KO = os.environ.get('KO', f'/lib/modules/{os.uname().release}/extra/cowftl.ko')
DBS = [str(i) for i in range(1, 9)]     # eight files of 2 MiB for the small overwrites; every other name is a version number
lock = threading.Lock()


def say(*lines):
    with lock:
        sys.stdout.write(''.join(l + '\n' for l in lines))
        sys.stdout.flush()


def sh(cmd):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True)


def must(cmd):
    r = sh(cmd)
    if r.returncode:
        say(f'ERR {cmd}: {(r.stderr + r.stdout).strip()}')
        sys.exit(1)


class Data:
    """Every sector says which file, which sector and which version it is."""
    def __init__(self, seed):
        rng = random.Random(seed)
        self.raw = rng.randbytes(1 << 20)
        words = [''.join(rng.choices('etaoinshrdlu', k=rng.randint(2, 9))).encode() for _ in range(300)]
        self.text = b' '.join(rng.choices(words, k=200000))[:1 << 20]

    def sector(self, f, i, ver, text):
        pool = self.text if text else self.raw
        at = (f * 7919 + i * 104729 + ver * 1299709) % (len(pool) - S)
        return struct.pack('<4sIII', b'CUT1', f, i, ver) + pool[at:at + S - 16]


def read_all(when, size):
    """Every sector has to be readable, whether a file uses it or not.  Not through the page cache: it answers a failed readahead
    by reading one sector at a time, and nobody hears about the failure."""
    fd, bad = os.open('/dev/cowftl0', os.O_RDONLY | os.O_DIRECT), []
    end, buf = os.lseek(fd, 0, os.SEEK_END), memoryview(mmap.mmap(-1, size))
    for at in range(0, end, size):
        try:
            os.preadv(fd, [buf[:min(size, end - at)]], at)
        except OSError as e:
            bad.append(f'BAD read of {size >> 10} KiB at sector {at // S} of the volume: {e.strerror}')
    os.close(fd)
    say(f'READALL {when}: {end // S} sectors, {len(bad)} reads failed', *bad[:20])


def attach(opts):
    if '"apple-nand-raw"' not in open('/proc/mtd').read():
        say('ERR no apple-nand-raw')
        sys.exit(1)
    if re.search('^cowftl ', open('/proc/modules').read(), re.M):
        say('ERR cowftl is loaded already: something has attached the volume before this')
        sys.exit(1)
    before, t = len(sh('dmesg').stdout.splitlines()), time.monotonic()
    must(f'insmod {KO} mtd=apple-nand-raw {os.environ.get("KOPTS", "")}')
    while not os.path.exists('/dev/cowftl0'):
        time.sleep(.05)
    say(f'ATTACH {time.monotonic() - t:.2f} s', *('STATS ' + l.rstrip() for l in open(DBG + 'stats')))
    say('CHECK ' + open(DBG + 'check').read().strip().replace('\n', '; '))
    read_all('after the attach', 1 << 20)
    os.makedirs(MNT, exist_ok=True)
    must(f'mount -o {opts} /dev/cowftl0 {MNT}')         # ext4 replays its journal
    must(f'umount {MNT}')
    r = sh('e2fsck -fn /dev/cowftl0')
    say(f'FSCK {r.returncode} {(r.stdout.strip().splitlines() or [r.stderr.strip()])[-1]}')
    if r.returncode:
        say(*('FSCKOUT ' + l for l in r.stdout.splitlines()[:20]))
    read_all('after the journal', 1 << 17)
    must(f'mount -o {opts} /dev/cowftl0 {MNT}')
    os.makedirs(TOP, exist_ok=True)
    for d, dirs, names in os.walk(MNT):
        dirs[:] = [x for x in dirs if os.path.join(d, x) != TOP]
        for x in names:
            p = os.path.join(d, x)
            if os.path.isfile(p) and not os.path.islink(p):
                say(f'FILE {hashlib.sha256(open(p, "rb").read()).hexdigest()} {os.path.relpath(p, MNT)}')
    say(*('KMSG ' + l for l in sh('dmesg').stdout.splitlines()[before:] if re.search('cowftl|EXT4|mtd|ppn|BUG|WARN|Oops', l)))
    say('ATTACHED')


def detach():
    sh(f'umount {MNT}')
    must('! grep -q "^cowftl " /proc/modules || rmmod cowftl')
    say('DETACHED')


def verify(seed, model):
    data, files, there = Data(seed), json.load(open(model)), set(os.listdir(TOP))
    n = bad = newer = 0
    for name, (text, vers) in files.items():
        if name not in there:
            say(f'BAD {name}: the file is gone ({len(vers)} sectors)')
            bad += len(vers)
            continue
        got = open(f'{TOP}/{name}', 'rb').read()
        if len(got) != len(vers) * S:
            say(f'BAD {name}: {len(got)} bytes, not {len(vers) * S}')
            bad += 1
        for i, ver in enumerate(vers):
            b, n = got[i * S:(i + 1) * S], n + 1
            if b == data.sector(int(name), i, ver, text):
                continue
            what = 'zeroes' if not any(b) else 'garbage'
            if b[:4] == b'CUT1' and len(b) == S:
                f2, i2, v2 = struct.unpack('<III', b[4:16])
                if (f2, i2) == (int(name), i) and v2 > ver and b == data.sector(f2, i, v2, text):
                    say(f'NEWER {name} {i} {v2}')
                    newer += 1
                    continue
                what = f'file {f2} sector {i2} version {v2}'
            say(f'BAD {name} sector {i}: {what}, not version {ver} or later')
            bad += 1
    extra = there - set(files)
    say(*(f'EXTRA {x}' for x in sorted(extra)))
    say(f'VERIFIED {len(files)} files, {n} sectors: {bad} wrong, {newer} newer than recorded, {len(extra)} files not in the record')


def counters():
    out = {}
    for line in open(DBG + 'stats'):
        w = line.replace(':', ' ').split()
        if w[0] == 'blocks':
            out['free'] = w[2]
        elif w[0] == 'user':
            out['writes'], out['flushes'] = w[4], w[8]
        elif w[0] == 'erases':
            out.update(erases=w[1], commits=w[5], gc=w[8], moved=w[12])
    return ' '.join(f'{k}={v}' for k, v in out.items())


def write(seed, model, rnd, fill):
    data, files, rng = Data(seed), json.load(open(model)), random.Random(seed * 1000 + rnd)
    vers, acks, stop = itertools.count(rnd * 10000000 + 1), queue.Queue(), threading.Event()
    top = os.open(TOP, os.O_RDONLY)
    for x in set(os.listdir(TOP)) - set(files):         # not in the record, so nobody could say what should be in them
        os.unlink(f'{TOP}/{x}')
    os.fsync(top)

    def put(fd, name, at, n, text):
        v = next(vers)
        assert os.pwrite(fd, b''.join(data.sector(int(name), i, v, text) for i in range(at, at + n)), at * S) == n * S
        return v

    def listen():
        for line in sys.stdin:
            if line.startswith('ACK '):
                acks.put(line.split()[1])
            elif line.startswith('STOP'):
                break
        stop.set()

    def small():
        r = random.Random(rng.random())
        fds = {x: os.open(f'{TOP}/{x}', os.O_WRONLY) for x in DBS}
        while not stop.is_set():
            name, rec = r.choice(DBS), []
            text, have = files[name]
            for _ in range(1 if r.random() < .7 else r.randint(2, 6)):
                n = r.randint(1, 3)
                at = r.randrange(len(have) - n + 1)
                rec.append(f'W {name} {at} {n} {put(fds[name], name, at, n, text)}')
            os.fdatasync(fds[name])
            say(*rec)

    def used():
        v = os.statvfs(TOP)
        u = v.f_blocks - v.f_bfree
        return 100 * u / (u + v.f_bavail)

    def churn():
        r, asked = random.Random(rng.random()), 0
        while not stop.is_set():
            if used() > fill:
                old = [x for x in files if x not in DBS]
                gone = r.sample(old, max(1, len(old) // 12))
                asked += 1
                say(*(f'D {x}' for x in gone), f'ACKREQ {asked}')
                try:
                    while acks.get(timeout=20) != str(asked):
                        pass
                except queue.Empty:
                    say('NOACK: no more files this round')
                    return
                for x in gone:
                    os.unlink(f'{TOP}/{x}')
                    del files[x]
                os.fsync(top)
                continue
            new, fds = [], []
            for _ in range(r.randint(1, 5)):
                n, text, v = min(256, int(r.lognormvariate(3, 1.4)) + 1), int(r.random() < .3), next(vers)
                fds.append(os.open(f'{TOP}/{v}', os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644))
                new.append((str(v), text, n, put(fds[-1], v, 0, n, text)))
            for fd in fds:
                os.fsync(fd)
                os.close(fd)
            os.fsync(top)
            for name, text, n, v in new:
                files[name] = [text, [v] * n]
            say(*(f'N {name} {text} {n} {v}' for name, text, n, v in new))

    def guard(f):
        try:
            f()
        except OSError as e:
            say(f'ERR {f.__name__}: {e.strerror}')
            os._exit(1)

    for name in DBS:
        if name not in files:
            fd, text = os.open(f'{TOP}/{name}', os.O_WRONLY | os.O_CREAT, 0o644), int(name) % 2
            v = put(fd, name, 0, 512, text)
            os.fsync(fd)
            os.close(fd)
            os.fsync(top)
            files[name] = [text, [v] * 512]
            say(f'N {name} {text} 512 {v}')
    say(f'READY round {rnd}, {used():.0f}% full')
    threading.Thread(target=listen, daemon=True).start()
    load = [threading.Thread(target=guard, args=(f,)) for f in (small, churn)]
    for t in load:
        t.start()
    while any(t.is_alive() for t in load):
        say(f'H {open("/proc/uptime").read().split()[0]} full={used():.0f} {counters()}')
        time.sleep(1)
    os.sync()
    say('END')


def screen(text):
    if os.environ.get('VM'):
        return
    sh('p105-standby wake; kill -STOP $(pidof p105-keys)')
    open(W + '/screen.new', 'w').write('\n\n' + ''.join(f'  {l}\n' for l in text.split('|')))
    os.rename(W + '/screen.new', W + '/screen.txt')
    if sh('pgrep -f "[c]at /tmp/cut/screen.txt"').returncode:
        loop = r"printf '\033[?25l'; while :; do printf '\033[H\033[2J'; cat /tmp/cut/screen.txt; sleep 3; done"
        subprocess.Popen(['foot', '-F', '-o', 'pad=10x20', '-o', 'colors-dark.background=102a43', '-o', 'colors-dark.foreground=ffffff',
                          '-f', 'monospace:size=24', 'sh', '-c', loop], start_new_session=True, stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         env=dict(os.environ, XDG_RUNTIME_DIR='/tmp/xdg-0', WAYLAND_DISPLAY='wayland-0'))


cmd, a = sys.argv[1], sys.argv[2:]
os.makedirs(W, exist_ok=True)
if cmd == 'attach':
    attach(a[0])
elif cmd == 'detach':
    detach()
elif cmd == 'verify':
    verify(int(a[0]), a[1])
elif cmd == 'write':
    write(int(a[0]), a[1], int(a[2]), int(a[3]))
elif cmd == 'screen':
    screen(a[0])
else:
    sys.exit(__doc__)
