#!/usr/bin/env python3
"""emu_push.py - copy a small file from the Mac into the emulator guest over the serial0 console socket.

The guest has no nc/base64/printf and its telnetd is not reachable, but ksh's builtin `print -n` with \\0ooo escapes
is binary-safe. The console line is limited (~250 chars, longer input is cut with BEL), so the file goes as many short
`print -n '...' >> FILE` lines; after every batch the script waits for an echo marker (flow control), and at the end
compares the size from `ls -l`.

    python3 emu_push.py LOCAL REMOTE [--sock /tmp/idrive6-serial0.sock]

Emulator only. Do not use the guest_shell MCP tool at the same time (same serial line).
"""
import argparse
import re
import socket
import sys
import time

LINE_MAX = 220          # whole command line, chars
BATCH = 4               # print lines per piece (the console drops input when flooded; pieces are size-checked)


def encode(chunk):
    out = []
    for b in chunk:
        if 0x20 <= b <= 0x7E and b not in (0x27, 0x5C):   # printable, not ' or backslash
            out.append(chr(b))
        else:
            out.append("\\0%03o" % b)
    return out


def lines_for(data, target):
    """yield (command line, payload bytes); target is a shell word like $P/0007"""
    prefix, suffix = "print -n '", "' >> %s" % target
    room = LINE_MAX - len(prefix) - len(suffix)
    cur, size = [], 0
    for piece in encode(data):
        if size + len(piece) > room:
            yield prefix + "".join(cur) + suffix, len(cur)
            cur, size = [], 0
        if not cur and piece == "-":    # a leading '-' would be taken by print as an option
            piece = "\\0055"
        cur.append(piece)
        size += len(piece)
    if cur:
        yield prefix + "".join(cur) + suffix, len(cur)


class Serial:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(path)
        self.s.settimeout(0.2)
        self.buf = ""

    def drain(self, t):
        end = time.time() + t
        while time.time() < end:
            try:
                d = self.s.recv(65536)
                if not d:
                    raise SystemExit("serial socket closed")
                self.buf += d.decode("latin-1")
            except socket.timeout:
                pass

    def wait(self, rx, timeout):
        r = re.compile(rx, re.M)
        end = time.time() + timeout
        while time.time() < end:
            m = r.search(self.buf.replace("\r", ""))
            if m:
                self.buf = ""
                return m
            self.drain(0.2)
        raise SystemExit("timeout waiting for %r; tail %r" % (rx, self.buf[-300:]))

    def send(self, line):
        self.s.sendall(line.encode("latin-1") + b"\r\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("local")
    ap.add_argument("remote")
    ap.add_argument("--sock", default="/tmp/idrive6-serial0.sock")
    a = ap.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9_./-]+", a.remote):
        raise SystemExit("remote path: letters, digits, _ . / - only")
    data = open(a.local, "rb").read()

    s = Serial(a.sock)
    for _ in range(3):                  # an aborted run can leave ksh inside an open quote ("> " prompt): close it
        s.buf = ""
        s.send("")
        s.drain(0.8)
        if not s.buf.rstrip(" ").endswith(">"):
            break
        s.send("'")
        s.drain(0.8)
    if "login:" in s.buf:
        s.send("root")
        s.drain(1.5)
    s.send("set +o emacs; set +o vi; set +o gmacs; stty -echo 2>/dev/null")
    s.drain(0.8)
    s.buf = ""
    tmp = a.remote + ".part"
    s.send("rm -rf %s; mkdir -p %s; echo M''K0" % (tmp, tmp))
    s.wait(r"^MK0$", 10)
    # one piece = BATCH lines in its own file; check its size, redo it if the console lost anything
    piece_bytes = BATCH * 40
    pieces = [data[i:i + piece_bytes] for i in range(0, len(data), piece_bytes)]
    t0, tag, retries = time.time(), 0, 0
    for k, chunk in enumerate(pieces):
        name = "%s/%05d" % (tmp, k)
        for attempt in range(6):
            tag += 1
            s.send(": > %s" % name)
            for ln, _ in lines_for(chunk, name):
                s.send(ln)
            s.send("ls -l %s; echo M''K%d" % (name, tag))
            m = s.wait(r"\s(\d+)\s+\w{3}\s+\d+\s+\S+\s+\S*%05d\s*\n(?:.*\n)*?MK%d$" % (k, tag), 20)
            if int(m.group(1)) == len(chunk):
                break
            retries += 1
        else:
            raise SystemExit("piece %d failed 6 times" % k)
        if k % 50 == 0 or k == len(pieces) - 1:
            sys.stdout.write("\r%d/%d pieces  %.0fs  retries %d" % (k + 1, len(pieces), time.time() - t0, retries))
            sys.stdout.flush()
    s.send("cat %s/* > %s && rm -rf %s; ls -l %s; echo M''KEND" % (tmp, a.remote, tmp, a.remote))
    m = s.wait(r"\s(\d+)\s+\w{3}\s+\d+\s+\S+\s+\S*%s\s*\n(?:.*\n)*?MKEND$" % re.escape(a.remote.split("/")[-1]), 30)
    size = int(m.group(1))
    print("\n%s -> %s: local %d bytes, guest %d bytes" % (a.local, a.remote, len(data), size))
    if size != len(data):
        raise SystemExit("SIZE MISMATCH")


if __name__ == "__main__":
    main()
