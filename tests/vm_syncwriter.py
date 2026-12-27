#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""vm_syncwriter.py ROUNDS SEED FILL% LOGFAIL - for vm-syncwrites.sh: small synced writes straight to /dev/cowftl0, and power cuts.

Every 4 KiB sector says which sector and which version it is, in bytes that do not compress.  For each sector it knows the
version of the last fsync that succeeded and the versions written since.  A round is: write, read everything back; write until
the power goes; attach again; every sector must hold the synced version or a later one.  With LOGFAIL=1 every round begins with
single sectors that nobody syncs, until a log page is full of them, and that page does not program."""
import fcntl, hashlib, math, mmap, os, random, struct, subprocess, sys, time

S, DEV, SIM = 4096, '/dev/cowftl0', '/sys/module/cowftl_simmtd/parameters/'
rounds, seed, fill, logfail = (int(a) for a in sys.argv[1:5])
rng = random.Random(seed)
buf = mmap.mmap(-1, 256 * S)            # page-aligned, for O_DIRECT


def sector(lba, ver):
    if not ver:
        return bytes(S)
    h = struct.pack('<4sII', b'SYNC', lba, ver)
    return h + hashlib.shake_128(h).digest(S - len(h))


def sh(cmd):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True)


def load(opts=''):
    r = sh(f'insmod $COWFTL_SRC/cowftl.ko mtd=sim {opts} $KOPTS')
    for _ in range(100):
        if os.path.exists(DEV):
            return os.open(DEV, os.O_RDWR | os.O_DIRECT)
        time.sleep(.1)
    print('FAIL attach:', r.stderr.strip(), sh('dmesg | tail -5').stdout)
    sys.exit(1)


def unload(fd):
    os.close(fd)
    for _ in range(20):
        if not sh('rmmod cowftl').returncode:
            return
        time.sleep(.5)
    print('FAIL rmmod')
    sys.exit(1)


class Model:
    def __init__(self, n):
        self.n, self.next = n, 1
        self.stable = [0] * n
        self.pend = {}                  # sector -> versions since the last fsync

    def write(self, fd, lba, n):
        for i in range(n):
            buf[i * S:(i + 1) * S] = sector(lba + i, self.next)
            self.pend.setdefault(lba + i, []).append(self.next)     # it may land even if the write fails
            self.next += 1
        done = os.pwritev(fd, [memoryview(buf)[:n * S]], lba * S)
        assert done == n * S, done

    def discard(self, fd, lba, n):
        for i in range(lba, lba + n):
            self.pend.setdefault(i, []).append(0)
        fcntl.ioctl(fd, 0x1277, struct.pack('QQ', lba * S, n * S))  # BLKDISCARD

    def sync(self, fd):
        os.fsync(fd)
        for lba, v in self.pend.items():
            self.stable[lba] = v[-1]
        self.pend.clear()

    def check(self, fd, crashed):
        """Read everything; what is wrong, as text.  After a crash the model takes over what is there."""
        bad, again = [], set()
        for at in range(0, self.n, 256):
            n = min(256, self.n - at)
            try:
                os.preadv(fd, [memoryview(buf)[:n * S]], at * S)
            except OSError:             # find the sectors that cannot be read
                for i in range(n):
                    try:
                        os.preadv(fd, [memoryview(buf)[i * S:(i + 1) * S]], (at + i) * S)
                    except OSError as e:
                        bad.append(f'{at + i}: {e.strerror}')
                        again.add(at + i)
                        buf[i * S:(i + 1) * S] = sector(at + i, self.stable[at + i])
            for i in range(n):
                lba, got = at + i, buf[i * S:(i + 1) * S]
                p = self.pend.get(lba, [])
                ok = [self.stable[lba]] + p if crashed else [p[-1] if p else self.stable[lba]]
                ver = next((v for v in reversed(ok) if got == sector(lba, v)), None)
                if ver is None:
                    m, l2, v2 = struct.unpack('<4sII', got[:12])
                    is_ = 'zeroes' if not any(got) else f'sector {l2} version {v2}' if m == b'SYNC' else 'garbage'
                    bad.append(f'{lba}: {is_}, not version {ok[0]}{" (synced)" if not p else ""}')
                    again.add(lba)
                elif crashed:
                    self.stable[lba] = ver
                    self.pend.pop(lba, None)
        for lba in sorted(again):       # so that the next round counts only what it loses itself
            self.write(fd, lba, 1)
        if again:
            self.sync(fd)
        return bad


def traffic(m, fd, used, count, spread):
    """COUNT requests, or until one fails.  SPREAD: all over the space, so that GC has much to copy and commits fall due in
    there, with a sync now and then.  Otherwise nine of ten writes go to a tenth of the space, and most are synced."""
    hot, often = used // 10, .15 if spread else .7
    for _ in range(count):
        k = rng.random()
        if k < .02:
            n = rng.randint(1, 24)
            m.discard(fd, rng.randrange(used - n), n)
            continue
        # 5 .. 15 sectors: whole pages and a tail, which a flush writes in two parts
        n = rng.randint(5, 15) if k < (.3 if spread else .1) else rng.randint(1, 3)
        if spread or n > 3 or rng.random() < .1:
            m.write(fd, rng.randrange(used - n), n)
        else:
            m.write(fd, rng.randrange(hot - n), n)
        if rng.random() < often:
            m.sync(fd)


def fail_a_log_page(m, fd, used):
    m.write(fd, rng.randrange(used - 3), 3)     # live only in the log: the commit that replaces the page has to move them
    m.sync(fd)
    open(SIM + 'fail_log', 'w').write('900')
    for i in range(30000):
        m.write(fd, rng.randrange(used), 1)
        if i % 100 == 0 and open(SIM + 'fail_log').read().strip() == '0':
            return
        # GC writes the log out after every block it collects, so no page gets full while it runs all the time: let the idle
        # worker collect some blocks ahead, as it does while everything is read back
        if i % 3000 == 2999:
            time.sleep(3)
    print('FAIL no log page filled up')
    sys.exit(1)


def main():
    fd = load('format=sim')
    m = Model(os.lseek(fd, 0, os.SEEK_END) // S)
    used = m.n * fill // 100
    for at in range(0, used, 128):
        m.write(fd, at, min(128, used - at))
    m.sync(fd)
    failed = 0
    for r in range(1, rounds + 1):
        spread = r % 4 != 0
        try:
            if logfail:
                fail_a_log_page(m, fd, used)
            traffic(m, fd, used, 6000, spread)
        except OSError as e:
            print(f'FAIL round {r}: {e.strerror}, with the power still on')
            sys.exit(1)
        bad = m.check(fd, False)
        cut = int(200 * math.exp(rng.random() * math.log(100)))     # after 200 .. 20,000 programs and erases
        open(SIM + 'cut_after', 'w').write(str(cut))
        said = 'nothing'
        try:
            while True:
                traffic(m, fd, used, 1000, spread)
        except OSError as e:
            said = e.strerror
        unload(fd)
        open(SIM + 'power_on', 'w').write('1')
        fd = load()
        lost = m.check(fd, True)
        chk = open('/sys/kernel/debug/cowftl/check').read().strip().replace('\n', '; ')
        ok = not bad and not lost and 'tree ok' in chk and 'counts ok' in chk
        failed += not ok
        print(f'{"PASS" if ok else "FAIL"} round {r} (cut after {cut} ops, {m.next - 1} sectors written so far): '
              f'{len(bad)} wrong before the cut, {len(lost)} after it; {chk}', flush=True)
        for what, l in (('before the cut', bad), ('after it', lost)):
            for x in l[:4]:
                print(f'INFO   {what}: sector {x}')
        if failed >= 3:
            break
    unload(fd)
    sys.exit(1 if failed else 0)


main()
