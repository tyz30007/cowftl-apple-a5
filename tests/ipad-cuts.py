#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""ipad-cuts.py - real power cuts, the iPad's side.  cut_drive.py on the PC copies this over and runs it:

  attach OPTS                    load cowftl (replay), e2fsck, mount with OPTS, hash the files that are not the test's
  verify SEED MODEL              is everything there that was synced?  MODEL comes from the PC's record
  write SEED MODEL ROUND FILL    write until the power goes, on a volume FILL percent full: files of 4 KiB to 1 MiB that come and
                                 go, so that GC has to copy, and at the same time small synced overwrites, as a database does
  detach
  screen TEXT                    TEXT on the iPad, with the software behind the buttons frozen: then black means the power is off;
                                 `screen -` takes it away again

ROOT=/ in the environment: the volume is the running system, mounted there.  Nothing is attached or detached then, and
  look K PARTS                   takes the place of attach: how did it start, does cowftl's check pass, does e2fsck (the root is
                                 frozen for it), what does the kernel log complain about, hashes of the system's files (one part
                                 of PARTS, by name)
  verify SEED MODEL SINCE K PARTS  reads the files from version SINCE on, and one part of the older ones

What `write` prints is the record, and it is on the PC before the next line is written:
  N name text sectors version    a new file; its contents and its name are synced
  W name at n version            sectors overwritten and synced
  R name version                 a whole file replaced, as programs save their settings: written beside it, synced, renamed over it
  D name                         will be deleted, but only after ACKREQ n has been answered with ACK n
  H uptime key=value ...         once a second, FTL counters
A sector may be newer than its record, if the power went before the line got out.  It must never be older.
On its input: ACK n; SLOW, from now on only a little every second (somebody is having a break); STOP."""
import concurrent.futures, fcntl, hashlib, itertools, json, mmap, os, queue, random, re, shutil, stat, struct, subprocess, sys, threading, time, zlib

S, W = 4096, '/tmp/cut'
ROOT = os.environ.get('ROOT')
MNT, DBG = ROOT or W + '/mnt', '/sys/kernel/debug/cowftl/'
TOP = os.path.join(MNT, 'root/.cut-test' if ROOT else '.cut-test')
KO = os.environ.get('KO', f'/lib/modules/{os.uname().release}/extra/cowftl.ko')
DBS = [str(i) for i in range(1, 9)]     # eight files of 2 MiB for the small overwrites; every other name is a version number,
WHOLE = [str(i) for i in range(9, 17)]  # but for these: eight files of 64 KiB that are only ever replaced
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


def look(k, parts):
    """The running system after a start.  Reads only, but for the moment it holds the root still."""
    read = lambda p: open(p).read().strip() if os.path.exists(p) else ''
    at = lambda p: os.path.join(MNT, p)
    root = [l.split() for l in open('/proc/mounts') if l.split()[1] == (ROOT.rstrip('/') or '/')][-1]
    kmsg = sh('dmesg').stdout.splitlines()
    tried = re.search(r'root is ext4 on cowftl0 \(try (\d+)\)', '\n'.join(kmsg))
    say(f'ROOT {root[0]} {root[2]} {root[3]}', f'KERNEL {os.uname().version}', f'SPARE {read("/dev/.p105-spare")}',
        f'LOADER {"p105_loader" in read("/proc/cmdline")}', f'STARTS {read(at("var/lib/p105-boots")) or 0}',
        f'TRY {tried[1] if tried else 0}', f'PENDING {read(at("etc/cascadia/root.tries")).count(chr(10)) + os.path.exists(at("etc/cascadia/root.tries"))}',
        f'EXT4 {read("/sys/fs/ext4/cowftl0/errors_count")}', f'UPTIME {read("/proc/uptime").split()[0]}',
        'FLASH ' + ' '.join(f'{x}={read("/sys/module/apple_ppn/parameters/" + x)}' for x in ('dma_fallbacks', 'dma_verify_unstable')))
    say(*('STATS ' + l.rstrip() for l in open(DBG + 'stats')))
    say('CHECK ' + open(DBG + 'check').read().strip().replace('\n', '; '))
    open('/proc/sys/vm/drop_caches', 'w').write('3')
    if not os.path.isdir(TOP):
        os.makedirs(TOP)
    todo, out, dev = queue.Queue(64), [], os.lstat(MNT).st_dev

    def hash_them():
        while (p := todo.get()) is not None:
            try:
                st = os.lstat(p)
                h = hashlib.md5(os.readlink(p).encode() if stat.S_ISLNK(st.st_mode) else b'')
                if stat.S_ISREG(st.st_mode):
                    with open(p, 'rb', buffering=0) as f:
                        while b := f.read(1 << 18):
                            h.update(b)
                out.append(f'FILE {h.hexdigest()},{st.st_mode:o},{st.st_uid},{st.st_gid} {os.path.relpath(p, MNT)}')
            except FileNotFoundError:
                pass            # it was there a moment ago: somebody's temporary file
            except OSError as e:
                out.append(f'BAD {p}: {e.strerror}')

    load = [threading.Thread(target=hash_them) for _ in range(3)]
    for t in load:
        t.start()
    for d, dirs, names in os.walk(MNT):
        dirs[:] = [x for x in dirs if os.path.join(d, x) != TOP and os.lstat(os.path.join(d, x)).st_dev == dev]
        for x in names:
            p = os.path.join(d, x)
            if zlib.crc32(os.fsencode(os.path.relpath(p, MNT))) % parts == k % parts:
                todo.put(p)
    for t in load:
        todo.put(None)
    for t in load:
        t.join()
    say(*out)
    fsck()
    say(*('KMSG ' + l for l in kmsg if re.search('cowftl|EXT4|mtd|ppn|P105 |BUG|WARN|Oops', l)))
    say(*('COMPLAINT ' + l for l in sh('dmesg').stdout.splitlines()
          if re.search('BUG:|WARNING:|Oops|blocked for more|I/O error', l)
          or re.search('cowftl|EXT4|ubi|UBIFS|apple-ppn|apple_mtd', l) and re.search('(?i)error|fail|warn|remount|corrupt|unable', l)
          and not l.endswith('corrupted PEBs: 0') and 'module verification failed' not in l))     # the last one: a PC's kernel
    say('LOOKED')


def fsck():
    """e2fsck wants a file system nobody writes to.  Freezing brings ext4's journal home and holds all writers for these seconds.
    e2fsck is one of them: when what it checks is mounted on "/", it creates a file there to see whether it can, with -n as well,
    and would wait for itself.  So it runs in a root of its own, in RAM (/dev/shm, because /tmp has no devices)."""
    freeze, thaw, cage = 0xC0045877, 0xC0045878, '/dev/shm/fsck'
    if not os.path.exists(cage):
        prog = shutil.which('e2fsck')
        for f in [prog] + re.findall(r'(/\S+)', sh(f'ldd {prog}').stdout):
            os.makedirs(cage + os.path.dirname(f), exist_ok=True)
            shutil.copy(f, cage + f)
        os.makedirs(cage + '/dev')
        os.mknod(cage + '/dev/cowftl0', stat.S_IFBLK | 0o600, os.stat('/dev/cowftl0').st_rdev)
    fd = os.open(MNT, os.O_RDONLY)
    guard = os.fork()
    if not guard:               # whatever becomes of this program, the system gets its root back
        os.setsid()
        time.sleep(60)
        fcntl.ioctl(fd, thaw, 0)
        os._exit(0)
    fcntl.ioctl(fd, freeze, 0)
    t = time.monotonic()
    try:
        r = sh(f'chroot {cage} {shutil.which("e2fsck")} -fn /dev/cowftl0')
    finally:
        t = time.monotonic() - t
        try:
            fcntl.ioctl(fd, thaw, 0)
        except OSError:
            say('ERR e2fsck took too long, the root had to be released before it was done')
        os.kill(guard, 9)
        os.waitpid(guard, 0)
        os.close(fd)
    say(f'FSCK {r.returncode} {(r.stdout.strip().splitlines() or [r.stderr.strip()])[-1]} (frozen for {t:.1f} s)')
    if r.returncode:
        say(*('FSCKOUT ' + l for l in (r.stdout + r.stderr).splitlines()[:20]))


def load_model(path):
    """name -> [compressible, versions of its sectors]; a file that is all of one version comes as [compressible, version, sectors]"""
    return {name: [m[0], [m[1]] * m[2]] if len(m) == 3 else m for name, m in json.load(open(path)).items()}


def verify(seed, model, since=0, k=0, parts=1):
    data, files, there = Data(seed), load_model(model), set(os.listdir(TOP))

    def compare(item):
        """-> what to say, sectors read, wrong, newer"""
        (name, (text, vers)), out, n, bad, newer = item, [], 0, 0, 0
        if name not in there:
            return [f'BAD {name}: the file is gone ({len(vers)} sectors)'], 0, len(vers), 0
        if name not in DBS + WHOLE and int(name) < since and zlib.crc32(name.encode()) % parts != k % parts:
            size = os.stat(f'{TOP}/{name}').st_size     # this one's contents another time
            return ([], 0, 0, 0) if size == len(vers) * S else ([f'BAD {name}: {size} bytes, not {len(vers) * S}'], 0, 1, 0)
        try:
            with open(f'{TOP}/{name}', 'rb') as f:
                got = f.read()
        except OSError as e:
            return [f'BAD {name}: {e.strerror}'], 0, len(vers), 0
        if len(got) != len(vers) * S:
            out.append(f'BAD {name}: {len(got)} bytes, not {len(vers) * S}')
            bad += 1
        seen = set()
        for i, ver in enumerate(vers):
            b, n = got[i * S:(i + 1) * S], n + 1
            if b == data.sector(int(name), i, ver, text):
                seen.add(ver)
                continue
            what = 'zeroes' if not any(b) else 'garbage'
            if b[:4] == b'CUT1' and len(b) == S:
                f2, i2, v2 = struct.unpack('<III', b[4:16])
                if (f2, i2) == (int(name), i) and v2 > ver and b == data.sector(f2, i, v2, text):
                    out.append(f'NEWER {name} {i} {v2}')
                    newer += 1
                    seen.add(v2)
                    continue
                what = f'file {f2} sector {i2} version {v2}'
            out.append(f'BAD {name} sector {i}: {what}, not version {ver} or later')
            bad += 1
        if name in WHOLE and len(seen) > 1:
            out.append(f'BAD {name}: half of one version, half of another ({sorted(seen)}), and it was only ever replaced whole')
            bad += 1
        return out, n, bad, newer

    n = bad = newer = 0
    with concurrent.futures.ThreadPoolExecutor(3 if ROOT else 1) as pool:
        for out, a, b, c in pool.map(compare, files.items()):
            say(*out)
            n, bad, newer = n + a, bad + b, newer + c
    extra = there - set(files)
    say(*(f'EXTRA {x}' for x in sorted(extra)))
    say(f'VERIFIED {len(files)} files, {n} sectors: {bad} wrong, {newer} newer than recorded, {len(extra)} files not in the record')


def counters():
    out = {}
    for line in open(DBG + 'stats'):
        w = line.replace(':', ' ').split()
        if w[0] == 'blocks':
            out['free'], out['reserve'] = w[2], w[4]
        elif w[0] == 'user':
            out['writes'], out['flushes'] = w[4], w[8]
        elif w[0] == 'erases':
            out.update(erases=w[1], commits=w[5], gc=w[8], moved=w[12])
    return out


def write(seed, model, rnd, fill):
    data, files, rng = Data(seed), load_model(model), random.Random(seed * 1000 + rnd)
    vers, asked, acks = itertools.count(rnd * 10000000 + 1), itertools.count(1), queue.Queue()
    stop, slow, fixed = threading.Event(), threading.Event(), set(DBS + WHOLE)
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
            elif line.startswith('SLOW'):
                slow.set()
            elif line.startswith('STOP'):
                break
        stop.set()

    def small():
        r = random.Random(rng.random())
        fds = {x: os.open(f'{TOP}/{x}', os.O_WRONLY) for x in DBS}
        while not stop.is_set():
            if slow.is_set():
                time.sleep(1)
            if r.random() < .1:
                name = r.choice(WHOLE)
                fd = os.open(f'{TOP}/{name}.new', os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
                v = put(fd, name, 0, len(files[name][1]), files[name][0])
                os.fsync(fd)
                os.close(fd)
                os.rename(f'{TOP}/{name}.new', f'{TOP}/{name}')
                os.fsync(top)
                say(f'R {name} {v}')
                continue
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

    def forget(r):
        """Some files go, but only once the PC has noted it.  False: it doesn't answer."""
        old = [x for x in files if x not in fixed]
        gone, n = r.sample(old, max(1, min(len(old) // 12, 60))), next(asked)
        say(*(f'D {x}' for x in gone), f'ACKREQ {n}')
        try:
            while acks.get(timeout=20) != str(n):
                pass
        except queue.Empty:
            say('NOACK: no more files this round')
            return False
        for x in gone:
            os.unlink(f'{TOP}/{x}')
            del files[x]
        os.fsync(top)
        return True

    def create(r, count, compressible, sync):
        new = []
        for _ in range(count):
            n, text, v = min(256, int(r.lognormvariate(3, 1.4)) + 1), int(r.random() < compressible), next(vers)
            fd = os.open(f'{TOP}/{v}', os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
            new.append((fd, str(v), text, n, put(fd, v, 0, n, text)))
        if sync:
            os.sync()           # all in one go; the fsyncs below then only have to say whether it went well
        for fd, *_ in new:
            os.fsync(fd)
            os.close(fd)
        os.fsync(top)
        for _, name, text, n, v in new:
            files[name] = [text, [v] * n]
        say(*(f'N {name} {text} {n} {v}' for _, name, text, n, v in new))

    def churn():
        r = random.Random(rng.random())
        while not stop.is_set():
            if slow.is_set():
                time.sleep(1)
            if used() <= fill:
                create(r, r.randint(1, 5), .3, False)
            elif not forget(r):
                return

    def age():
        """Until every block has been written once.  From then on room has to be made by collecting garbage: the state after long use."""
        r = random.Random(rng.random())
        while not stop.is_set():
            c = counters()
            if int(c['free']) <= int(c['reserve']) + 4:
                break
            if used() <= fill:
                create(r, 150, .1, True)
            elif not forget(r):
                return

    def guard(f):
        try:
            f()
        except OSError as e:
            say(f'ERR {f.__name__}: {e.strerror}')
            os._exit(1)

    for name in DBS + WHOLE:
        if name not in files:
            fd, text, n = os.open(f'{TOP}/{name}', os.O_WRONLY | os.O_CREAT, 0o644), int(name) % 2, 512 if name in DBS else 16
            v = put(fd, name, 0, n, text)
            os.fsync(fd)
            os.close(fd)
            os.fsync(top)
            files[name] = [text, [v] * n]
            say(f'N {name} {text} {n} {v}')
    say(f'READY round {rnd}, {used():.0f}% full')
    threading.Thread(target=listen, daemon=True).start()
    for phase in ((age,), (small, churn)) if ROOT else ((small, churn),):
        load = [threading.Thread(target=guard, args=(f,)) for f in phase]
        say('PHASE ' + ' '.join(f.__name__ for f in phase))
        for t in load:
            t.start()
        while any(t.is_alive() for t in load):
            say(f'H {open("/proc/uptime").read().split()[0]} full={used():.0f} ' + ' '.join(f'{k}={v}' for k, v in counters().items()))
            time.sleep(1)
    os.sync()
    say('END')


def screen(text):
    if os.environ.get('VM'):
        return
    if text == '-':                 # everything as it was
        sh('pkill -f "[c]at /tmp/cut/screen.txt"; kill -CONT $(pidof p105-keys)')
        return
    sh('/usr/bin/p105-standby wake; kill -STOP $(pidof p105-keys)')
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
    verify(int(a[0]), a[1], *(int(x) for x in a[2:]))
elif cmd == 'look':
    look(int(a[0]), int(a[1]))
elif cmd == 'readall':
    read_all('of the volume', 1 << 20)
elif cmd == 'clean':
    n = len(os.listdir(TOP)) if os.path.isdir(TOP) else 0
    shutil.rmtree(TOP, ignore_errors=True)
    os.sync()
    say(f'CLEAN {n} files deleted, {len(os.listdir(TOP)) if os.path.isdir(TOP) else 0} left')
elif cmd == 'write':
    write(int(a[0]), a[1], int(a[2]), int(a[3]))
elif cmd == 'screen':
    screen(a[0])
else:
    sys.exit(__doc__)
