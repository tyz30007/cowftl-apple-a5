#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""cut_drive.py DIR [ROUNDS] - real power cuts on the iPad, the PC's side (`ipad-cuts.py` is the other).  DIR keeps the record.

A round: the iPad writes, you cut the power (hold Power + Home), boot it and put it back on the cable.  This notices by itself,
dumps the raw flash, checks that everything synced is still there, and starts the next round.  The iPad's screen says what to do.
The first thing that is wrong ends it, with the volume left as it is.  `touch DIR/stop` ends it after a clean detach.

Before: /etc/cascadia/cowftl.off on the iPad (nothing may attach the volume before this does), cowftl detached.
After: delete .cut-test on the volume and cowftl.off, run cowftl-boot, start p105-keys again (it is frozen during a round).
Files in DIR: round-N.log (what the iPad said, on disk before any deletion is answered), verify-N.log, model-N.json (what must be
there after round N), raw-after-cut-N.img, others.json (files that are not the test's), ledger.txt.  A round's number is never
used again.  Started again, it goes on: a round without its verify is verified first.
MODULE=cowftl.ko: test this module instead of the one that is installed.  If nobody cuts for IDLE seconds (900) it stops:
writing wears the flash.
VM=1: the same rounds in tests/vm-cuts.sh, where the simulated flash loses its power after a random number of operations."""
import hashlib, json, os, random, re, subprocess, sys, time

HERE, DIR = os.path.dirname(os.path.abspath(__file__)), os.path.abspath(sys.argv[1])
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 1000
VM, SEED, FILL = bool(os.environ.get('VM')), int(os.environ.get('SEED', '1')), os.environ.get('FILL', '85')
SSH = ['ssh', '-i', os.path.expanduser('~/.ssh/cascadia'), '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5',
       '-o', 'ServerAliveInterval=2', '-o', 'ServerAliveCountMax=3', os.environ.get('IPAD', 'root@10.55.0.2')]
SIM, W = '/sys/module/cowftl_simmtd/parameters/', '/tmp/cut'
MODULE = os.environ.get('MODULE')
CUTS = (f'KO={W}/cowftl.ko ' if MODULE else '') + 'python3 ' + W + '/ipad-cuts.py '
IDLE = int(os.environ.get('IDLE', '900'))
rng = random.Random(SEED)


def note(text):
    line = time.strftime('%H:%M:%S ') + text
    print(line, flush=True)
    with open(DIR + '/ledger.txt', 'a') as f:
        f.write(line + '\n')
        f.flush()
        os.fsync(f.fileno())


def tell(title, text, screen=None):
    if VM:
        return
    subprocess.run(['notify-send', '-a', 'Power cuts', '-u', 'critical', title, text], capture_output=True)
    on(CUTS + 'screen "' + (screen or f'{title}|{text}') + '"')


def argv(cmd):
    return ['sh', '-c', cmd] if VM else SSH + [cmd]


def on(cmd, **kw):
    return subprocess.run(argv(cmd), capture_output=True, text=True, **kw)


def path(kind, n, ext='log'):
    return f'{DIR}/{kind}-{n}.{ext}'


class Model:
    """What must be there: name -> [compressible, versions of its sectors]."""
    def __init__(self, files):
        self.files, self.synced, self.gone = files, 0, 0

    def apply(self, line):
        w = line.split()
        if not w:
            return
        if w[0] == 'N' and len(w) == 5:
            self.files[w[1]] = [int(w[2]), [int(w[4])] * int(w[3])]
            self.synced += 1
        elif w[0] == 'W' and len(w) == 5:
            at, n, v = (int(x) for x in w[2:])
            self.files[w[1]][1][at:at + n] = [v] * n
            self.synced += 1
        elif w[0] == 'D' and len(w) == 2:
            self.files.pop(w[1], None)
            self.gone += 1
        elif w[0] == 'NEWER' and len(w) == 4:
            self.files[w[1]][1][int(w[2])] = int(w[3])


def boot():
    """This boot's id, or None if the iPad does not answer."""
    r = on('cat /proc/sys/kernel/random/boot_id')
    return r.stdout.strip() if not r.returncode and r.stdout.strip() else None


def save(name, text):
    with open(name + '.new', 'w') as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    os.rename(name + '.new', name)


def push(model):
    r = on(f'mkdir -p {W} && cat > {W}/ipad-cuts.py', input=open(HERE + '/ipad-cuts.py').read())
    r2 = on(f'cat > {W}/model.json', input=json.dumps(model.files))
    if r.returncode or r2.returncode:
        raise SystemExit('cannot copy to the iPad: ' + r.stderr + r2.stderr)
    if MODULE:      # /tmp is empty again after every cut
        ko = open(MODULE, 'rb').read()
        r = subprocess.run(argv(f'cat > {W}/cowftl.ko; sha256sum {W}/cowftl.ko'), input=ko, capture_output=True)
        if r.stdout[:64].decode() != hashlib.sha256(ko).hexdigest():
            raise SystemExit(f'{MODULE} did not arrive on the iPad')


def detach():
    """The writer may need a moment to notice that it is alone."""
    for _ in range(20):
        if 'DETACHED' in on(CUTS + 'detach').stdout:
            return
        time.sleep(3)
    raise SystemExit('the volume cannot be detached')


def opts(n):    # every third round without discard: then what ext4 has deleted stays live in the FTL, and GC has more to copy
    return 'noatime' if n % 3 == 0 else 'noatime,discard'


def attach_and_verify(n, model):
    """Attach the volume and compare everything.  Returns what is wrong, and the log."""
    push(model)
    log = on(CUTS + 'attach ' + opts(n + 1)).stdout
    if '\nATTACHED\n' in log:
        log += on(CUTS + f'verify {SEED} {W}/model.json').stdout
    others = dict(reversed(l.split(' ', 2)[1:]) for l in log.splitlines() if l.startswith('FILE '))
    if not os.path.exists(DIR + '/others.json'):
        save(DIR + '/others.json', json.dumps(others, indent=1))
    want = json.load(open(DIR + '/others.json'))
    wrong = [l for l in log.splitlines() if l.startswith(('BAD', 'ERR'))]
    for what, pat in (('the attach', r'^ATTACH '), ('the tree', r'^CHECK tree ok \(0\).*counts ok \(0\)'), ('e2fsck', '^FSCK 0 '),
                      ('the comparison', '^VERIFIED .* 0 wrong')):
        if not re.search(pat, log, re.M):
            wrong.append(f'{what} failed')
    wrong += [f'{f}: changed or gone' for f in want if others.get(f) != want[f]]
    wrong += [l for l in log.splitlines() if re.search(r'KMSG .*(cowftl: .*(fail|corrupt|read-only)|EXT4-fs.*error|BUG:|Oops)', l)]
    return wrong, log


def power_cycle():      # VM only
    on(f'umount -l {W}/mnt; for i in 1 2 3 4 5 6 7 8; do rmmod cowftl && break; sleep .5; done; echo 1 > {SIM}power_on')


def judge(n, model, how):
    """Compare, and keep the result; a round that is looked at a second time gets another name for that."""
    name, again = n, 1
    while os.path.exists(path('verify', name)):
        name, again = f'{n}-again{again}', again + 1
    wrong, log = attach_and_verify(n, model)
    if wrong:
        log += ''.join(f'WRONG {x}\n' for x in wrong)
    else:
        for l in log.splitlines():
            model.apply(l)
        save(path('model', n, 'json'), json.dumps(model.files))
        log += 'PASS\n'
    save(path('verify', name), log)
    g = lambda pat: (re.search(pat, log, re.M) or [0, '?'])[1]
    note(f'{"FAIL" if wrong else "PASS"} round {n} ({how}): {model.synced} syncs recorded, {model.gone} files deleted; attached in '
         f'{g(r"^ATTACH (.*) s")} s, {g(r"replayed ([0-9]+)")} replayed; {g(r"^VERIFIED (.*)")}')
    for x in wrong[:12]:
        note('  ' + x)
    return not wrong


def run_round(n, model):
    """Write until the power goes.  True: it did.  None: nobody cut it."""
    out = open(path('round', n), 'x')
    me, cut_at, told, stopped, idle, last = boot(), None, 0, False, False, ''
    note(f'START round {n}, {opts(n)}')
    p = subprocess.Popen(argv(CUTS + f'write {SEED} {W}/model.json {n} {FILL}'), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, bufsize=1)
    for line in p.stdout:
        out.write(line)
        model.apply(line)
        try:
            if line.startswith('ACKREQ'):
                out.flush()
                os.fsync(out.fileno())
                p.stdin.write('ACK ' + line.split()[1] + '\n')
            elif line.startswith('H '):
                last = line.strip()
                full = int(re.search(r'free=(\d+)', line)[1]) <= 10
                if full and VM and cut_at is None:
                    cut_at = int(10 * 1000 ** rng.random())
                    open(SIM + 'cut_after', 'w').write(str(cut_at))
                if full and not told:
                    told = time.time()
                    tell(f'Round {n}: cut the power now', 'or in a minute or two, any time is fine',
                         f'ROUND {n}|Writing.||Cut the power any time|now: hold Power + Home|until this goes black.||'
                         'Then Pico, boot, and back|on the PC cable.')
                idle = idle or bool(told) and not VM and time.time() - told > IDLE
                if (idle or os.path.exists(DIR + '/stop')) and not stopped:
                    stopped = True
                    p.stdin.write('STOP\n')
            p.stdin.flush()
        except BrokenPipeError:
            pass
    p.wait()
    out.flush()
    os.fsync(out.fileno())
    out.close()
    note(f'      round {n}: the writer has gone (rc {p.returncode}); last sign: {last}')
    if VM:
        if 'dead=1' in open(SIM + 'cut_after').read():
            power_cycle()
            return True
        return False
    while True:
        b = boot()
        if b:
            return b != me or (None if idle else False)
        time.sleep(3)


def dump(n):
    mtd = on('sed -n "s/^\\(mtd[0-9]*\\):.*\\"apple-nand-raw\\"$/\\1/p" /proc/mtd').stdout.strip()
    f = path('raw-after-cut', n, 'img')
    with open(f, 'wb') as o:
        subprocess.run(argv(f'dd if=/dev/{mtd} bs=2M 2>/dev/null'), stdout=o, stderr=subprocess.DEVNULL)
    if os.path.getsize(f) != 128 << 21:
        raise SystemExit(f'{f}: {os.path.getsize(f)} bytes: the dump is not complete.  Nothing has been attached; start again')


def main():
    os.makedirs(DIR, exist_ok=True)
    if MODULE:
        note(f'module {hashlib.sha256(open(MODULE, "rb").read()).hexdigest()[:16]} from {MODULE}')
    done = sorted(int(m[1]) for m in (re.fullmatch(r'round-(\d+)\.log', f) for f in os.listdir(DIR)) if m)
    n, cuts = done[-1] if done else 0, 0
    model = Model({})
    if n and not os.path.exists(path('verify', n)):     # this was interrupted: the round's cut has not been looked at
        if os.path.exists(path('model', n - 1, 'json')):
            model = Model(json.load(open(path('model', n - 1, 'json'))))
        for line in open(path('round', n)):
            model.apply(line)
        note(f'round {n} has no verify: doing that first')
        while not boot():
            time.sleep(3)
        if not VM:
            dump(n)
        if not judge(n, model, 'taken up again'):
            return 1
    elif n:
        if not open(path('verify', n)).read().endswith('PASS\n'):
            raise SystemExit(f'round {n} did not pass: look at that first')
        model = Model(json.load(open(path('model', n, 'json'))))
        push(model)
        detach()
        if not judge(n, model, 'nothing written since'):
            return 1
    else:
        if not judge(0, model, 'before the first round'):
            return 1
    while n < ROUNDS:
        n += 1
        model = Model(model.files)
        push(model)
        cut = run_round(n, model)
        if cut:
            cuts += 1
            if not VM:
                tell(f'Round {n}: checking', 'leave it on the cable', f'ROUND {n}|Checking what is there|after the cut.||'
                     'Leave it on the cable.')
                dump(n)
        else:
            detach()
        if not judge(n, model, 'cut' if cut else 'no cut'):
            tell(f'Round {n}: something is wrong', 'please leave it as it is', f'ROUND {n}|Something is wrong.||'
                 'Please leave it as it is,|no more cuts.')
            return 1
        if cut is None:
            note(f'nobody has cut the power for {IDLE} s')
        if cut is None or os.path.exists(DIR + '/stop'):
            break
    detach()
    note(f'DONE: {cuts} cuts, all passed')
    tell('Power cuts: done', f'{cuts} cuts, all passed', f'DONE||{cuts} cuts, all passed.')
    return 0


sys.exit(main())
