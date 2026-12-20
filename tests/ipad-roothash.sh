#!/bin/sh
# Read-only: sha256 of every regular file on the iPad's root filesystem (UBIFS,
# -xdev keeps out /tmp, /proc, /sys, /dev, /run). Output on stdout, sorted by
# name; feed with: ssh ... 'sh -s' < roothash.sh > roothash-<tag>.txt
cd / || exit 1
find / -xdev -type f -print0 2>/dev/null | xargs -0 sha256sum 2>/dev/null | sort -k2
