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
used again.  Started again, it goes on: a round without its verify is verified first.  What the writer did after the last line of the
record, a few seconds of it if the PC has gone down too, and whether that is there: `cut_replay.py`.
MODULE=cowftl.ko: test this module instead of the one that is installed.  If nobody cuts for IDLE seconds (900) it stops:
writing wears the flash.
VM=1: the same rounds in tests/vm-cuts.sh, where the simulated flash loses its power after a random number of operations.

ROOT=/: the volume is the system the iPad runs from.  It can stay on the Pico's cable, this talks to it over Wi-Fi:
IPAD='root@ITS-WIFI-ADDRESS root@10.55.0.2', whichever answers.  Nothing is attached or detached, there is no dump, and what a start
does to the volume (replay, ext4's journal) is over before this gets to see it.  The first round fills the volume to FILL % and goes on
until every block of the flash has been written once, a quarter of an hour; from then on garbage is collected all the while.  Every
check reads what the last round wrote, a tenth of the older files and a third of the system's; the last one (`cut_drive.py DIR end`)
everything, then the test's files are deleted.
OF=15: the text says "cut 3 of 15", and after 15 it ends.  What counts is the starts of the main system since the first check, by its
own counter (var/lib/p105-boots): a second cut while it starts, or in the middle of a check, is one more; a round nobody cut is none.
A check begins 27 s after the kernel, when boot-preload has written its list and its trace, if it had to.
HOOK=program: run after every check as `HOOK round DIR user@host`, e.g. to keep the start's log.  WARM=30: seconds of writing
before it says so.  After SLOW (600) seconds without a cut the iPad writes only a little each second, after IDLE (7200) it stops.
DRY=60: asks for no cut, but stops by itself after so many seconds of garbage collection: the first round is best done this way."""
import hashlib, json, os, random, re, socket, subprocess, sys, time, zlib
from concurrent.futures import ThreadPoolExecutor

HERE, DIR = os.path.dirname(os.path.abspath(__file__)), os.path.abspath(sys.argv[1])
END = len(sys.argv) > 2 and sys.argv[2] == 'end'
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 and not END else 1000
VM, SEED, FILL = bool(os.environ.get('VM')), int(os.environ.get('SEED', '1')), os.environ.get('FILL', '85')
ROOT, OF = os.environ.get('ROOT'), os.environ.get('OF')
SSH = ['ssh', '-i', os.path.expanduser('~/.ssh/cascadia'), '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5',
       '-o', 'ServerAliveInterval=2', '-o', 'ServerAliveCountMax=' + ('5' if ROOT else '3')]
KNOWN = os.path.expanduser('~/.local/state/ipad-transition/known_hosts')       # if there is none, ssh's own
if ROOT:        # its Wi-Fi address has no entry of its own among the known hosts
    SSH += ['-o', 'HostKeyAlias=10.55.0.2', '-o', 'StrictHostKeyChecking=yes'] + (['-o', 'UserKnownHostsFile=' + KNOWN] if os.path.exists(KNOWN) else [])
HOSTS = os.environ.get('IPAD', 'root@10.55.0.2').split()
SIM, W = '/sys/module/cowftl_simmtd/parameters/', '/tmp/cut'
MODULE = os.environ.get('MODULE')
CUTS = (f'KO={W}/cowftl.ko ' if MODULE else '') + (f'ROOT={ROOT} ' if ROOT else '') + 'python3 ' + W + '/ipad-cuts.py '
IDLE, WARM = int(os.environ.get('IDLE', '7200' if ROOT else '900')), int(os.environ.get('WARM', '0' if VM or not ROOT else '30'))
DRY, SLOW, OLD_PARTS, SYSTEM_PARTS = int(os.environ.get('DRY', '0')), int(os.environ.get('SLOW', '600')), 10, 3
# what a start, the clock and the logs change by themselves
LIVE = re.compile(r'etc/(p105-initramfs|resolv\.conf|cascadia/root\.tries)|root/\.ash_history|var/log/.*|'
                  r'var/lib/(p105-boots|p105-clock|p105-prefetch/.*|seedrng/.*|boot-preload/.*)')
rng, NOTE = random.Random(SEED), []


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
    r = subprocess.run(['notify-send', '-a', 'Power cuts', '-u', 'critical', '-p', *(['-r', NOTE[0]] if NOTE else []), title, text],
                       capture_output=True, text=True)
    if r.stdout.strip().isdigit():      # the next one takes this one's place
        NOTE[:] = [r.stdout.strip()]
    show(screen or f'{title}|{text}')


def show(text):
    """On the iPad's screen.  Its /tmp is empty after a start, this program's other half gone with it."""
    if on(CUTS + f'screen "{text}"').returncode and push_script():
        on(CUTS + f'screen "{text}"')


def argv(cmd):
    return ['sh', '-c', cmd] if VM else SSH + [HOSTS[0], cmd]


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
        elif w[0] == 'R' and len(w) == 3:
            self.files[w[1]][1] = [int(w[2])] * len(self.files[w[1]][1])
            self.synced += 1
        elif w[0] == 'D' and len(w) == 2:
            self.files.pop(w[1], None)
            self.gone += 1
        elif w[0] == 'NEWER' and len(w) == 4:
            self.files[w[1]][1][int(w[2])] = int(w[3])


def boot():
    """This boot's id, or None if the iPad does not answer."""
    if VM and ROOT:
        return open(W + '/vmboot').read().strip()
    for h in list(HOSTS):
        r = subprocess.run(SSH + [h, 'cat /proc/sys/kernel/random/boot_id'] if not VM else ['cat', '/proc/sys/kernel/random/boot_id'],
                           capture_output=True, text=True)
        if not r.returncode and r.stdout.strip():
            HOSTS.remove(h)
            HOSTS.insert(0, h)          # this one first from now on
            return r.stdout.strip()
    return None


def look_around():
    """The router may have given it another address: who else in its network has an ssh server?  The host key tells."""
    nets = {h.split('@')[1].rsplit('.', 1)[0] for h in HOSTS if '@192.168.' in h}

    def knock(a):
        try:
            socket.create_connection((a, 22), 1).close()
            return a
        except OSError:
            return None
    with ThreadPoolExecutor(64) as pool:
        for a in filter(None, pool.map(knock, [f'{n}.{i}' for n in nets for i in range(1, 255)])):
            if 'root@' + a not in HOSTS and not subprocess.run(SSH + ['root@' + a, 'true'], capture_output=True).returncode:
                note(f'      the iPad has another address now: {a}')
                HOSTS.insert(0, 'root@' + a)
                return


def back(before=None):
    """Wait until it answers and has finished its start.  In ROOT mode the main system has to run: the spare one can come up because
    the Pico took its backup path, then the buttons once more help, or because stage 1 refused the main one, and that is a finding."""
    t, looked = time.time(), time.time()
    while True:
        b = boot()
        if not b:
            if ROOT and not VM and time.time() - looked > 90:
                look_around()
                looked = time.time()
            time.sleep(2)
            continue
        if not ROOT or VM:
            return b
        r = on('awk \'$2 == "/" { r = $1 } END { print r }\' /proc/mounts; grep -c p105_loader /proc/cmdline; cat /dev/.p105-spare 2>/dev/null;'
               ' n=0; while { [ -e /etc/cascadia/root.tries ] || [ $(cut -d. -f1 /proc/uptime) -lt 27 ] || pidof boot-preload > /dev/null; } &&'
               ' [ $n -lt 90 ]; do sleep 1; n=$((n + 1)); done; echo settled').stdout.split('\n')
        if 'settled' not in r:
            continue                    # gone again already: a cut during its start
        if r[0] == '/dev/cowftl0':
            return b
        if b != before:
            before = b
            save(f'{DIR}/spare-{time.strftime("%H%M%S")}.txt', on('dmesg; cat /proc/cmdline; /usr/local/sbin/other-root').stdout)
            if r[1] == '0':
                note(f'FAIL stage 1 has refused the main system: {r[2]}')
                tell('Something is wrong', 'The spare system has come up.  Please leave it as it is.', 'The main system|did not start.||Please leave it as it is.')
                raise SystemExit(1)
            note('      the Pico took its backup path (it had not seen the start before): the spare system runs, once more the buttons')
            tell('The buttons once more', 'The Pico has started the spare system.', 'This is the spare system.||Please do the buttons|once more.')
        time.sleep(3)


def save(name, text):
    with open(name + '.new', 'w') as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    os.rename(name + '.new', name)


def push_script():
    return not on(f'mkdir -p {W} && cat > {W}/ipad-cuts.py', input=open(HERE + '/ipad-cuts.py').read()).returncode


def push(model):
    """False: the iPad is gone.  With a volume of its own that is an error, a system that is tested goes away all the time."""
    # a file that is all of one version, and nearly all are, in three numbers
    r2 = push_script() and on(f'cat > {W}/model.json', input=json.dumps({x: [m[0], m[1][0], len(m[1])] if len(set(m[1])) == 1 else m
                                                                         for x, m in model.files.items()}))
    if not r2 or r2.returncode:
        if ROOT:
            return False
        raise SystemExit('cannot copy to the iPad: ' + (r2.stderr if r2 else ''))
    if MODULE:      # /tmp is empty again after every cut
        ko = open(MODULE, 'rb').read()
        r = subprocess.run(argv(f'cat > {W}/cowftl.ko; sha256sum {W}/cowftl.ko'), input=ko, capture_output=True)
        if r.stdout[:64].decode() != hashlib.sha256(ko).hexdigest():
            raise SystemExit(f'{MODULE} did not arrive on the iPad')
    return True


def detach():
    """The writer may need a moment to notice that it is alone."""
    if ROOT:
        for _ in range(60):
            if not on("pgrep -f '[i]pad-cuts.py write'").stdout:
                return
            time.sleep(1)
        raise SystemExit('the writer does not end')
    for _ in range(20):
        if 'DETACHED' in on(CUTS + 'detach').stdout:
            return
        time.sleep(3)
    raise SystemExit('the volume cannot be detached')


def opts(n):    # every third round without discard: then what ext4 has deleted stays live in the FTL, and GC has more to copy
    return 'noatime' if n % 3 == 0 else 'noatime,discard'


def look_and_verify(n, model, all_of_it=False, since=0):
    """ROOT: what attach_and_verify is for a volume that is not in use.  Returns what is wrong, and the log."""
    parts, old = (1, 1) if all_of_it else (SYSTEM_PARTS, OLD_PARTS)
    base = DIR + '/system.json'         # the system's files as they were before the first cut, all of them
    if not os.path.exists(base):
        parts = 1
    if not push(model):
        return ['the iPad was gone'], ''
    log = on(CUTS + f'look {n} {parts}').stdout
    if log.endswith('\nLOOKED\n'):
        log += on(CUTS + f'verify {SEED} {W}/model.json {(since or n) * 10000000} {n} {old}').stdout
        if all_of_it:
            log += on(CUTS + 'readall').stdout
    got = dict(reversed(l.split(' ', 2)[1:]) for l in log.splitlines() if l.startswith('FILE '))
    if not os.path.exists(base) and log.count('LOOKED'):
        save(base, json.dumps(got, indent=0))
    want = json.load(open(base)) if os.path.exists(base) else {}
    want = {f: h for f, h in want.items() if zlib.crc32(os.fsencode(f)) % parts == n % parts}
    log += f'SYSTEM {len(got)} files, {sum(got.get(f) == h for f, h in want.items())} of {len(want)} as they were\n'
    log += ''.join(f'NEW {f}\n' for f in sorted(got.keys() - want.keys()))
    log += ''.join(f'LIVE {f}\n' for f in want if got.get(f) != want[f] and LIVE.fullmatch(f))
    wrong = [l for l in log.splitlines() if l.startswith(('BAD', 'ERR', 'COMPLAINT'))]
    for what, pat in (('cowftl is not the root', r'^ROOT /dev/cowftl0 ext4 rw,'), ('the tree', r'^CHECK tree ok \(0\).*counts ok \(0\)'),
                      ('e2fsck', '^FSCK 0 '), ('ext4 has noted errors', '^EXT4 0$'), ('the start is not counted as good', '^PENDING 0$'),
                      ('the comparison', '^VERIFIED .* 0 wrong')) + ((('reading everything', '^READALL .* 0 reads failed'),) if all_of_it else ()):
        if not re.search(pat, log, re.M):
            wrong.append(f'{what}: failed')
    wrong += [f'{f}: changed or gone' for f in want if got.get(f) != want[f] and not LIVE.fullmatch(f)]
    return wrong, log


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
    on(f'umount -l {ROOT or W + "/mnt"}; for i in 1 2 3 4 5 6 7 8; do rmmod cowftl && break; sleep .5; done; echo 1 > {SIM}power_on')
    if ROOT:            # what stage 1 does
        mnt_opts = os.environ.get('MNT_OPTS', 'noatime,discard')
        r = on(f'dmesg >> {W}/dmesg-before; dmesg -C; insmod $KO mtd=apple-nand-raw $KOPTS && n=0 && while [ ! -b /dev/cowftl0 ] && [ $n -lt 100 ]; do sleep .1; n=$((n + 1)); done; '
               f'mount -o {mnt_opts} /dev/cowftl0 {ROOT} && echo $(($(cat {ROOT}/var/lib/p105-boots) + 1)) > {ROOT}/var/lib/p105-boots && '
               f'echo $(($(cat {W}/vmboot) + 1)) > {W}/vmboot')
        if r.returncode:
            note('FAIL the main system does not start: ' + r.stderr.strip())
            raise SystemExit(1)


UNCHANGED = 'nothing written since'


def judge(n, model, how, all_of_it=False):
    """Compare, and keep the result; a round that is looked at a second time gets another name for that."""
    name, again = n, 1
    while os.path.exists(path('verify', name)):
        name, again = f'{n}-again{again}', again + 1
    for _ in range(5):
        me = back()
        wrong, log = look_and_verify(n, model, all_of_it, n + 1 if how == UNCHANGED else 0) if ROOT else attach_and_verify(n, model)
        if not ROOT or VM or (re.search('^VERIFIED ', log, re.M) and boot() == me):
            break
        note('      the iPad was gone in the middle of the check: again, from the start')    # a cut then is as good as any other
    if wrong:
        log += ''.join(f'WRONG {x}\n' for x in wrong)
    else:
        for l in log.splitlines():
            model.apply(l)
        save(path('model', n, 'json'), json.dumps(model.files))
        log += 'PASS\n'
    save(path('verify', name), log)
    g = lambda pat: (re.search(pat, log, re.M) or [0, '?'])[1]
    if ROOT:
        starts, last = int(g(r'^STARTS (\d+)').replace('?', '0')), DIR + '/starts'
        more = starts - int(open(last).read() if os.path.exists(last) else starts)
        save(last, str(starts))
        note(f'{"FAIL" if wrong else "PASS"} round {n} ({how}): {model.synced} syncs recorded, {model.gone} files deleted; {more} starts since, try {g(r"^TRY (.*)")}, '
             f'{g(r"replayed ([0-9]+)")} replayed, root after {g(r"^KMSG .*?([0-9.]+)[]] EXT4-fs .cowftl0.: mounted")} s; '
             f'{g(r"^VERIFIED (.*)")}; {g(r"^SYSTEM (.*)")}; {g(r"^FSCK 0 .*?: (.*)")}')
    else:
        note(f'{"FAIL" if wrong else "PASS"} round {n} ({how}): {model.synced} syncs recorded, {model.gone} files deleted; attached in '
             f'{g(r"^ATTACH (.*) s")} s, {g(r"replayed ([0-9]+)")} replayed; {g(r"^VERIFIED (.*)")}')
    for x in wrong[:12]:
        note('  ' + x)
    if os.environ.get('HOOK') and not wrong:
        r = subprocess.run([os.environ['HOOK'], str(n), DIR, HOSTS[0]], capture_output=True, text=True)
        for l in (r.stdout + r.stderr).splitlines()[:6]:
            note('      hook: ' + l)
    return not wrong


def cuts_so_far():
    """The main system's starts since the first check, by its own counter."""
    first = re.search(r'^STARTS (\d+)', open(path('verify', 0)).read(), re.M) if os.path.exists(path('verify', 0)) else None
    return int(open(DIR + '/starts').read()) - int(first[1]) if first and os.path.exists(DIR + '/starts') else 0


def run_round(n, model):
    """Write until the power goes.  True: it did.  None: nobody cut it."""
    out = open(path('round', n), 'x')
    me, cut_at, full_at, told, stopped, slow, idle, last = back(), None, 0, 0, False, False, False, ''
    this = f'Cut {cuts_so_far() + 1}' + (f' of {OF}' if OF else '')
    note(f'START round {n}, {"in the running system: " + this.lower() if ROOT else opts(n)}')
    if ROOT and not VM:
        show('Preparing the power cuts.|Half an hour, perhaps.||Please leave it plugged in.' if DRY else f'{this.upper()}||Writing.  One moment...')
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
                v = dict(x.split('=') for x in line.split()[2:])
                full = int(v['free']) <= int(v['reserve']) + 4          # garbage has to be collected
                full_at = full_at or (time.time() if full else 0)
                if full and VM and cut_at is None and not DRY:
                    cut_at = int(10 * 1000 ** rng.random())
                    open(SIM + 'cut_after', 'w').write(str(cut_at))
                if DRY and full_at and time.time() - full_at > DRY and not stopped:
                    stopped = True
                    p.stdin.write('STOP\n')
                if full_at and not told and not DRY and time.time() - full_at >= WARM:
                    told = time.time()
                    if ROOT:
                        tell(f'{this}: now', 'Any time is fine: Power + Home until it is black, then Home alone for 10 s.',
                             f'{this.upper()}|Now, any time is fine:||Power + Home until it is black,|then Home alone for 10 s.||'
                             'If you like, the same again|while it starts: that counts too.')
                    else:
                        tell(f'Round {n}: cut the power now', 'or in a minute or two, any time is fine',
                             f'ROUND {n}|Writing.||Cut the power any time|now: hold Power + Home|until this goes black.||'
                             'Then Pico, boot, and back|on the PC cable.')
                if ROOT and full_at and not slow and time.time() - full_at > SLOW:
                    slow = True
                    note(f'      round {n}: nobody has cut the power for {SLOW} s, from now on it writes only a little')
                    p.stdin.write('SLOW\n')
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
    return back(me) != me or (None if idle else False)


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
        back()
        if not VM and not ROOT:
            dump(n)
        if not judge(n, model, 'taken up again', END):
            return 1
    elif n:
        last = sorted((os.path.getmtime(f'{DIR}/{f}'), f) for f in os.listdir(DIR) if re.fullmatch(rf'verify-{n}(-again\d+)?\.log', f))[-1][1]
        if not open(f'{DIR}/{last}').read().endswith('PASS\n'):
            raise SystemExit(f'round {n} did not pass: look at that first')
        model = Model(json.load(open(path('model', n, 'json'))))
        back()
        detach()
        if not judge(n, model, 'everything, at the end' if END else UNCHANGED, END):
            return 1
    elif not judge(0, model, 'before the first round'):
        return 1
    if END:
        note('      ' + on(CUTS + 'clean').stdout.strip())
        show('-')
        return 0
    while n < ROUNDS and not (OF and cuts_so_far() >= int(OF)):
        n += 1
        model = Model(model.files)
        while not push(model):
            back()
        cut = run_round(n, model)
        if cut:
            cuts += 1
            if ROOT:
                tell('The iPad is back', 'Checking what is there after the cut.  Nothing to do for two minutes.', 'Checking what is there|after the cut.||Nothing to do.')
            elif not VM:
                tell(f'Round {n}: checking', 'leave it on the cable', f'ROUND {n}|Checking what is there|after the cut.||'
                     'Leave it on the cable.')
                dump(n)
        else:
            detach()
        if not judge(n, model, 'cut' if cut else 'no cut'):
            tell('Something is wrong', 'please leave it as it is', f'ROUND {n}|Something is wrong.||'
                 'Please leave it as it is,|no more cuts.')
            return 1
        if cut is None:
            note(f'nobody has cut the power for {IDLE} s')
        if cut is None or os.path.exists(DIR + '/stop'):
            break
    detach()
    note(f'DONE: {cuts} rounds with a cut, all passed' + (f'; {cuts_so_far()} cuts since the first check' if ROOT else ''))
    if DRY:
        show('Ready for the power cuts.||What to do is in the chat.')
    elif ROOT:
        tell('Power cuts', f'{cuts_so_far()} cuts so far, all passed.  More in the chat.', f'{cuts_so_far()} cuts so far,|all passed.||More in the chat.')
    else:
        tell('Power cuts: done', f'{cuts} cuts, all passed', f'DONE||{cuts} cuts, all passed.')
    return 0


sys.exit(main())
