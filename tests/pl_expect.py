#!/usr/bin/env python3
"""pl_expect.py LOG... > LIST: files that must survive, from the PC's records of the write rounds.

SYNCED lines add a file (sha, name); DELETING lines remove it for good (it may or may not exist after a cut).
Later rounds' records apply after earlier ones, in the order given."""
import sys

files = {}
gone = set()
for path in sys.argv[1:]:
    for line in open(path, errors="replace"):
        line = line.rstrip("\r\n")
        if line.startswith("SYNCED "):
            sha, name = line[7:].split("  ", 1)
            if name not in gone:
                files[name] = sha
        elif line.startswith("DELETING "):
            name = line[9:]
            gone.add(name)
            files.pop(name, None)
for name, sha in files.items():
    print(f"{sha}  {name}")
print(f"{len(files)} files must survive, {len(gone)} deleted or in doubt", file=sys.stderr)
