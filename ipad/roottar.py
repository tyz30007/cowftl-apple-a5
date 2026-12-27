#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
roottar.py - the iPad's root as a tar on the PC: compared with the iPad, and made into two new ones (ipad/move-root.sh).

  roottar.py check TAR.zst LIST HASHES [ABSENT]
      Is this tar what the iPad has?  LIST and HASHES are what "cowftl-move list DIR" and "hash DIR" print there.  Every
      entry's type, mode, owner, time, size, link target, hard links, and the hash of every file.  ABSENT: a file of the tar
      that must not be on the iPad yet.
  roottar.py member TAR.zst NAME NEWNAME > one.tar
      That file alone, under another name.
  roottar.py changed TAR.zst HASHES
      Which files are others by now, new, or gone?  Not a test: a running system writes some.
  roottar.py times TAR.zst > script
      Shell commands that put the times of directories and links right: BusyBox tar can't.  To be run in the root.
  roottar.py make main|spare OLD.tar.zst BROWSER.tar.zst NEW.tar.zst name=file...
      The new root: the old one with
        - the browser's files where they were mounted: home-browser -> home/browser, p105-prefetch -> var/lib/p105-prefetch;
        - no old kernel sets (boot/*, root/boot-*): each of them splits the flash the old way, and UBI would erase cowftl's
          part if one was started.  They stay in the backup and in stage4/realslim-*;
        - the files named: PATH[:MODE]=FILE, e.g. usr/local/sbin/other-root:755=ipad/other-root;
        - spare only: the mark etc/cascadia/spare-root, and a sign in the bar, so that nobody takes it for the main one;
        - omarchy-about shows how full the root on cowftl is.
"""
import copy
import hashlib
import io
import os
import subprocess
import sys
import tarfile
import time

TYPES = {"regular file": "f", "regular empty file": "f", "directory": "d", "symbolic link": "l",
         "character special file": "c", "character device": "c", "block special file": "b", "block device": "b",
         "fifo": "p", "socket": "s"}
TAR_TYPES = {tarfile.REGTYPE: "f", tarfile.AREGTYPE: "f", tarfile.DIRTYPE: "d", tarfile.SYMTYPE: "l",
             tarfile.CHRTYPE: "c", tarfile.BLKTYPE: "b", tarfile.FIFOTYPE: "p"}


def die(msg):
    raise SystemExit(f"roottar: {msg}")


class Reader:
    """a .tar.zst as a stream of members"""

    def __init__(self, path):
        self.path = path
        self.zst = subprocess.Popen(["zstd", "-dcq", path], stdout=subprocess.PIPE)
        self.tar = tarfile.open(fileobj=self.zst.stdout, mode="r|")

    def __iter__(self):
        return iter(self.tar)

    def close(self):
        assert self.zst.stdout
        while self.zst.stdout.read(1 << 20):
            pass
        if self.zst.wait():
            die(f"{self.path} is damaged")


def norm(name):
    return os.path.normpath(name)


def parse_list(path):
    """cowftl-move list: TYPE|MODE|UID|GID|SIZE|LINKS|MTIME|INODE|NAME|NAME-OR-'NAME' -> 'TARGET'"""
    out = {}
    for line in open(path, encoding="utf-8", errors="surrogateescape"):
        line = line.rstrip("\n")
        if not line:
            continue
        typ, mode, uid, gid, size, links, mtime, ino, rest = line.split("|", 8)
        t = TYPES[typ]
        target = None
        at = rest.find("|")
        while at >= 0:      # a name may hold a | itself
            name, again = rest[:at], rest[at + 1:]
            if t == "l":
                if again.startswith(f"'{name}' -> '") and again.endswith("'"):
                    target = again[len(name) + 7:-1]
                    break
            elif again == name:
                break
            at = rest.find("|", at + 1)
        else:
            die(f"not a line of the list: {line!r}")
        out[norm(name)] = dict(type=t, mode=int(mode, 8), uid=int(uid), gid=int(gid), size=int(size), links=int(links),
                               mtime=int(mtime), ino=int(ino), target=target)
    return out


def parse_hashes(path):
    out = {}
    for line in open(path, encoding="utf-8", errors="surrogateescape"):
        h, name = line.rstrip("\n").split("  ", 1)
        out[norm(name)] = h
    return out


def check(tar, list_, hashes, absent=None):
    there, hashed = parse_list(list_), parse_hashes(hashes)
    absent_seen = False
    errs, seen, links = [], set(), {}
    r = Reader(tar)
    for m in r:
        name = norm(m.name)
        if name in seen:
            errs.append(f"{name}: twice in the tar")
        seen.add(name)
        e = there.get(name)
        if name == absent:
            absent_seen = True
            if e:
                errs.append(f"{name}: is on the iPad already")
            continue
        if e is None:
            errs.append(f"{name}: not on the iPad")
            continue
        if m.islnk():
            links.setdefault(norm(m.linkname), {norm(m.linkname)}).add(name)
            typ = "f"
        else:
            typ = TAR_TYPES.get(m.type, "?")
        want = (typ, m.mode & 0o7777, m.uid, m.gid, int(m.mtime))
        got = (e["type"], e["mode"], e["uid"], e["gid"], e["mtime"])
        if name == ".":     # tar and mount come and go there
            want, got = want[:4], got[:4]
        if want != got:
            errs.append(f"{name}: tar {want}, iPad {got}")
        if typ == "l" and m.linkname != e["target"]:
            errs.append(f"{name}: points to {m.linkname!r} in the tar, to {e['target']!r} on the iPad")
        if m.isreg():
            h, f = hashlib.sha256(), r.tar.extractfile(m)
            assert f
            while chunk := f.read(1 << 20):
                h.update(chunk)
            if m.size != e["size"] or h.hexdigest() != hashed.get(name):
                errs.append(f"{name}: other content")
    r.close()
    errs += [f"{n}: on the iPad, not in the tar" for n in sorted(set(there) - seen) if n != "lost+found"]
    groups = {}
    for n, e in there.items():
        if e["type"] == "f" and e["links"] > 1:
            groups.setdefault(e["ino"], set()).add(n)
    if {frozenset(g) for g in groups.values()} != {frozenset(g) for g in links.values()}:
        errs.append(f"hard links: {len(links)} groups in the tar, {len(groups)} on the iPad")
    for e in errs[:30]:
        print("DIFFERENT", e)
    if not seen or not hashed:
        errs.append("nothing to compare")
    if absent and not absent_seen:
        errs.append(f"{absent}: not in the tar")
    print(f"{len(seen)} entries, {len(hashed)} files hashed, {len(links)} hard links: " +
          ("IDENTICAL" if not errs else f"{len(errs)} DIFFERENCES"))
    return 1 if errs else 0


def member(tar, name, new):
    r = Reader(tar)
    found = False
    out = tarfile.open(fileobj=sys.stdout.buffer, mode="w|", format=tarfile.GNU_FORMAT)
    for m in r:
        if norm(m.name) == name and m.isreg():
            f = r.tar.extractfile(m)
            m = copy.copy(m)
            m.name = "./" + new
            out.addfile(m, f)
            found = True
    r.close()
    out.close()
    return 0 if found else die(f"no {name} in {tar}")


def changed(tar, hashes):
    now, was = parse_hashes(hashes), {}
    r = Reader(tar)
    for m in r:
        if m.isreg():
            f = r.tar.extractfile(m)
            assert f
            was[norm(m.name)] = hashlib.file_digest(f, "sha256").hexdigest()
        elif m.islnk():
            was[norm(m.name)] = was[norm(m.linkname)]
    r.close()
    for what, names in (("changed", [n for n in was if n in now and was[n] != now[n]]), ("gone", set(was) - set(now)),
                        ("new", set(now) - set(was))):
        for n in sorted(names):
            print(f"{what:8}{n}")
    print(f"{sum(now.get(n) == h for n, h in was.items())} of {len(was)} files as they were written")
    return 0


def times(tar):
    q = lambda s: "'" + s.replace("'", "'\\''") + "'"
    r = Reader(tar)
    late = []
    for m in r:
        if m.isdir() or m.issym():
            late.append((norm(m.name), int(m.mtime)))
    r.close()
    for name, t in sorted(late, reverse=True):      # a directory after what is in it
        print(f"touch -c -h -d @{t} {q('./' + name)}")
    print(f"echo 'times: {len(late)}'")
    return 0


# ---- the new roots

BROWSER = {"home-browser": "home/browser", "p105-prefetch": "var/lib/p105-prefetch"}

ABOUT = ('ftl="inactive"\nif grep -q " /mnt/cowftl " /proc/mounts 2>/dev/null; then\n',
         'ftl="inactive"\n'
         'if [ "$(awk \'$2 == "/" { d = $1 } END { print d }\' /proc/mounts)" = /dev/cowftl0 ]; then\n'
         '    ftl="$(df -h / | awk \'NR==2 {printf "%s / %s (%s)", $3, $2, $5}\')"\n'
         'elif grep -q " /mnt/cowftl " /proc/mounts 2>/dev/null; then\n')
BAR = ('"modules-left": [', '"modules-left": ["custom/spare", ')
BAR_MODULE = ('    "custom/omarchy": {\n',
              '    "custom/spare": {\n'
              '        "format": "SPARE",\n'
              '        "tooltip": false,\n'
              '        "on-click": "foot -T \'Spare system\' -W 58x22 sh -c \'other-root; read -r _\'"\n'
              '    },\n'
              '    "custom/omarchy": {\n')
STYLE = ("\n/* the spare root says so (ipad/roottar.py) */\n"
         "#custom-spare { background: #c0392b; color: #ffffff; font-weight: bold; padding: 0 10px; }\n")
MARK = ("The spare root: UBIFS. The main one is on cowftl. `other-root` says which one runs and why, and gets at the other one.\n"
        "cowftl-boot and other-root look for this file: don't delete it.\n")


def sub(path, text, *pairs):
    for a, b in pairs:
        if text.count(a) != 1:
            die(f"{path} isn't what this script knows: {a!r} is in it {text.count(a)} times")
        text = text.replace(a, b)
    return text


def edits(kind):
    e = {"usr/local/bin/omarchy-about": lambda p, t: sub(p, t, ABOUT)}
    if kind == "spare":
        e["etc/xdg/waybar-cascadia/config.jsonc"] = lambda p, t: sub(p, t, BAR, BAR_MODULE)
        e["etc/xdg/waybar-cascadia/style.css"] = lambda p, t: t + STYLE
    return e


def make(kind, old, browser, new, named):
    now = int(time.time())
    files = {}
    for spec in named:
        dst, src = spec.split("=", 1)
        dst, _, mode = dst.partition(":")
        files[norm(dst)] = (int(mode or "644", 8), open(src, "rb").read())
    if kind == "spare":
        files["etc/cascadia/spare-root"] = (0o644, MARK.encode())
    todo = edits(kind)
    if os.environ.get("ROOTTAR_PLAIN"):     # tests with a root that has no desktop
        todo = {}
    names, dropped = set(), set()

    zst = subprocess.Popen(["zstd", "-3", "-T0", "-q", "-f", "-o", new], stdin=subprocess.PIPE)
    out = tarfile.open(fileobj=zst.stdin, mode="w|", format=tarfile.GNU_FORMAT)

    def gone(name):
        return (name.startswith("boot/") or name.startswith("root/boot-") or name in files or
                any(name == d or name.startswith(d + "/") for d in BROWSER.values()))

    r = Reader(old)
    for m in r:
        name = norm(m.name)
        if gone(name):
            dropped.add(name)
            continue
        if m.islnk() and norm(m.linkname) in dropped:
            die(f"{name} is a hard link to {m.linkname}, which is left out")
        names.add(name)
        if name in todo:
            if not m.isreg():
                die(f"{name} isn't a file")
            text = todo.pop(name)(name, r.tar.extractfile(m).read().decode()).encode()
            m = copy.copy(m)
            m.size, m.mtime = len(text), now
            out.addfile(m, io.BytesIO(text))
        else:
            out.addfile(m, r.tar.extractfile(m) if m.isreg() else None)
    r.close()
    if todo:
        die(f"not in the old root: {', '.join(todo)}")

    r = Reader(browser)
    n = 0
    for m in r:
        name = norm(m.name)
        top, _, rest = name.partition("/")
        if name == "." or top == "lost+found":
            continue
        if top not in BROWSER or m.islnk():
            die(f"the browser's volume holds something this script doesn't know: {name}")
        m = copy.copy(m)
        m.name = "./" + norm(f"{BROWSER[top]}/{rest}")
        if os.path.dirname(norm(m.name)) not in names:
            die(f"{m.name}: no directory for it in the old root")
        names.add(norm(m.name))
        n += m.isreg()
        out.addfile(m, r.tar.extractfile(m) if m.isreg() else None)
    r.close()

    for name, (mode, data) in sorted(files.items()):
        if os.path.dirname(name) not in names:
            die(f"{name}: no directory for it in the old root")
        m = tarfile.TarInfo("./" + name)
        m.mode, m.size, m.mtime = mode, len(data), now
        names.add(name)
        out.addfile(m, io.BytesIO(data))
    out.close()
    assert zst.stdin
    zst.stdin.close()
    if zst.wait():
        die(f"{new} can't be written")
    kernels = sorted({d.split("/")[0] if d.startswith("boot/") else "/".join(d.split("/")[:2]) for d in dropped
                      if d.startswith(("boot/", "root/boot-"))})
    print(f"{kind}: {len(names)} entries, {n} files of the browser, {len(files)} new or replaced; "
          f"left out: {', '.join(kernels) or 'nothing'}")
    return 0


def main():
    a = sys.argv[1:]
    if len(a) in (4, 5) and a[0] == "check":
        return check(*a[1:])
    if len(a) == 4 and a[0] == "member":
        return member(*a[1:])
    if len(a) == 3 and a[0] == "changed":
        return changed(*a[1:])
    if len(a) == 2 and a[0] == "times":
        return times(a[1])
    if len(a) >= 5 and a[0] == "make" and a[1] in ("main", "spare"):
        return make(a[1], a[2], a[3], a[4], a[5:])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
