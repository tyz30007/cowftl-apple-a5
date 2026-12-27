#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
ram-ssh.py SSH.tar - ssh into the iPad's RAM root, which has none, by way of its console on the USB cable.

The tar holds dropbear with its libraries and the loader.  It goes over the network (the iPad listens, the PC connects, so
no firewall on the PC is in the way); the console only types a few short commands.  Short, because the gadget's serial port
drops what is behind the 64th byte of a line.  The host key and the keys that may log in are in the RAM disk.
ACM=/dev/ttyACM0  IPAD=10.55.0.2  PORT=22
"""
import hashlib
import os
import re
import select
import socket
import sys
import termios
import time

DEV, IP, PORT = os.environ.get("ACM", "/dev/ttyACM0"), os.environ.get("IPAD", "10.55.0.2"), os.environ.get("PORT", "22")
PROMPT = rb"[#$] (\x1b\[6n)?$"


def open_tty():
    fd = os.open(DEV, os.O_RDWR | os.O_NOCTTY)
    a = termios.tcgetattr(fd)
    a[0] = a[1] = a[3] = 0      # raw: nothing translated, no echo
    a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    a[4] = a[5] = termios.B115200
    a[6][termios.VMIN] = a[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, a)
    return fd


def read(fd, secs, pattern):
    got, end = b"", time.time() + secs
    while time.time() < end:
        if select.select([fd], [], [], 0.2)[0]:
            more = os.read(fd, 65536)
            if not more:
                time.sleep(0.05)
            got += more
            if re.search(pattern, got):
                return got, True
    return got, False


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    data = open(sys.argv[1], "rb").read()
    fd = open_tty()
    for _ in range(30):         # getty waits for an Enter, and starts anew a second after the last session
        os.write(fd, b"\n")
        if read(fd, 1.2, PROMPT)[1]:
            break
    else:
        sys.exit("ram-ssh: no answer on the console")

    n = 0

    def run(cmd, secs=20):
        """the output and the exit status of a command"""
        nonlocal n
        n += 1
        line = f"{cmd};echo _\\Q{n}_$?_"      # the echoed line itself has a backslash there, so it doesn't match
        assert len(line) < 63, line
        os.write(fd, line.encode() + b"\n")
        got, ok = read(fd, secs, rb"_Q%d_[0-9]+_" % n)
        text = got.decode(errors="replace").replace("\r", "")
        if not ok:
            sys.exit(f"ram-ssh: no answer to {cmd!r}: {text[-300:]!r}")
        m = re.search(r"_Q%d_([0-9]+)_" % n, text)
        assert m
        return text[:m.start()], int(m.group(1))

    def must(cmd, secs=20):
        out, rc = run(cmd, secs)
        if rc:
            sys.exit(f"ram-ssh: {cmd!r} failed ({rc}): {out[-300:]}")
        return out

    run("stty -echo")
    must("cd /tmp && rm -rf ssh ssh.tar && mkdir ssh")
    os.write(fd, b"nc -l -p 5001 </dev/null >ssh.tar &\n")
    read(fd, 1, PROMPT)
    for _ in range(20):
        try:
            s = socket.create_connection((IP, 5001), timeout=5)
            break
        except OSError:
            time.sleep(0.5)
    else:
        sys.exit("ram-ssh: the iPad can't be reached over the network")
    s.sendall(data)
    s.shutdown(socket.SHUT_WR)
    s.settimeout(30)
    try:
        while s.recv(4096):
            pass
    except OSError:
        pass
    s.close()
    time.sleep(0.5)
    if hashlib.sha256(data).hexdigest() not in must("sha256sum ssh.tar"):
        sys.exit("ram-ssh: the tar arrived damaged")
    must("tar -xf ssh.tar -C ssh && cd ssh")
    must("L=$(echo lib/ld-*)")
    must("[ -e /$L ]||cp $L /$L")
    must("export LD_LIBRARY_PATH=/tmp/ssh/lib")
    must("K=/etc/dropbear/dropbear_ed25519_host_key")
    must("[ -s $K ]")
    must(f"./dropbear -s -E -p {PORT} -r $K 2>/tmp/ssh.log")
    time.sleep(1)
    out, rc = run("pidof dropbear")
    if rc:
        sys.exit(f"ram-ssh: dropbear doesn't run: {run('cat /tmp/ssh.log')[0]}")
    os.close(fd)
    print("ram-ssh: ssh runs in the RAM root")
    return 0


if __name__ == "__main__":
    sys.exit(main())
