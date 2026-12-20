#!/usr/bin/env python3
"""pl_drive.py LOG ssh ARGS...: run one power-loss write round and keep its record on the PC.

Every line from the iPad is appended to LOG and fsync'd BEFORE anything is answered. When the writer asks
"ACKREQ <n>" (it has just printed a DELETING batch), the ACK goes back only after that batch is on the PC's disk,
so a deletion can never happen without its record (round 2 lost ~13 s of stream to a stalled link).

A round's record must never be lost or overwritten, and a round must never start on a volume whose last cut
has not been verified (round 6 of 2026-12-15: a restart after an unregistered cut ran `rm -f round-6.log`,
erasing 600 acknowledged deletions, which then looked like a loss). So, before anything runs:
  - LOG must not exist (it is created exclusively);
  - pl-ledger.txt in LOG's directory must not already have a START line for this round (an append-only record
    of every round ever started, seeded from the round-*.log files present when it is first created);
  - if round-(N-1).log exists, verify-(N-1).log must be newer than it and show RMMOD_OK and bad=0.
PL_FORCE=1 skips the last check only (a human decision after a failed verify); nothing skips the first two:
pick a new round number instead."""
import os
import re
import subprocess
import sys
import time
from typing import NoReturn


def refuse(msg) -> NoReturn:
    print("REFUSED: " + msg, file=sys.stderr)
    sys.exit(2)


def main():
    if len(sys.argv) < 3:
        refuse("usage: pl_drive.py LOG ssh ARGS...")
    path = sys.argv[1]
    d = os.path.dirname(os.path.abspath(path))
    m = re.fullmatch(r"round-(\d+)\.log", os.path.basename(path))
    if not m:
        refuse("LOG must be named round-N.log: %s" % path)
    n = int(m.group(1))
    if os.path.exists(path):
        refuse("%s exists: a round's record is never reused; start a new round number" % path)

    ledger = os.path.join(d, "pl-ledger.txt")
    if not os.path.exists(ledger):
        seen = sorted(int(x.group(1)) for x in (re.fullmatch(r"round-(\d+)\.log", f) for f in os.listdir(d)) if x)
        with open(ledger, "x") as f:
            for r in seen:
                f.write("START %d seeded from round-%d.log\n" % (r, r))
            f.flush()
            os.fsync(f.fileno())
    with open(ledger) as f:
        if any(line.split()[:2] == ["START", str(n)] for line in f):
            refuse("round %d was already started (%s); its record may have been deleted: start a new round "
                   "number and find out what happened to round %d" % (n, ledger, n))

    prev, pver = os.path.join(d, "round-%d.log" % (n - 1)), os.path.join(d, "verify-%d.log" % (n - 1))
    if os.path.exists(prev) and os.environ.get("PL_FORCE") != "1":
        if not os.path.exists(pver) or os.path.getmtime(pver) <= os.path.getmtime(prev):
            refuse("round %d has no verify after it (%s): a cut must be verified before the next round "
                   "mounts the volume" % (n - 1, os.path.basename(pver)))
        v = open(pver, errors="replace").read()
        files = re.search(r"^FILES listed=\d+ ok=\d+ bad=(\d+)$", v, re.M)
        if "RMMOD_OK" not in v or not files or files.group(1) != "0":
            refuse("%s did not pass (needs RMMOD_OK and bad=0); PL_FORCE=1 to start anyway" % os.path.basename(pver))

    log = open(path, "x")
    with open(ledger, "a") as f:
        f.write("START %d %s %s\n" % (n, time.strftime("%Y-%m-%dT%H:%M:%S"), " ".join(sys.argv[2:])[-160:]))
        f.flush()
        os.fsync(f.fileno())
    p = subprocess.Popen(sys.argv[2:], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, bufsize=1)
    assert p.stdout is not None and p.stdin is not None
    acks = 0
    for line in p.stdout:
        log.write(line)
        log.flush()
        os.fsync(log.fileno())
        if line.startswith("ACKREQ "):
            try:
                p.stdin.write("ACK %s\n" % line.split()[1])
                p.stdin.flush()
                acks += 1
            except BrokenPipeError:
                break
    p.wait()
    with open(ledger, "a") as f:
        f.write("END %d %s rc=%d acks=%d\n" % (n, time.strftime("%Y-%m-%dT%H:%M:%S"), p.returncode, acks))
        f.flush()
        os.fsync(f.fileno())
    print("writer ended rc=%d, %d deletion batches acknowledged" % (p.returncode, acks))


if __name__ == "__main__":
    main()
