# SPDX-License-Identifier: GPL-2.0-only
"""The scripted part of nfs-regress.py in macOS: guest.py keep|lost DIR. Prints what failed; says "ready" when the host
is to break something, and goes on at the next line of its standard input."""
import fcntl
import os
import sys
import time

work, where = sys.argv[1:]
failed = 0


def check(what, fn, must_fail=False):
    global failed
    try:
        fn()
    except OSError as e:
        if not must_fail:
            failed += 1
            print(f"{what}: {e.strerror}", flush=True)


def opened(name, flags, mode=0o644):
    f = os.open(f"{where}/{name}", flags | os.O_CREAT, mode)
    if name == "locked":
        fcntl.flock(f, fcntl.LOCK_EX)
    os.write(f, b"a")
    os.fsync(f)
    return f


def write(f):
    os.write(f, b"b")
    os.fsync(f)


def host():
    print("ready", flush=True)
    sys.stdin.readline()


def reopen():
    f = os.open(f"{where}/locked", os.O_RDWR)
    try:
        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        os.pwrite(f, b"zz", 0)
        os.fsync(f)
    finally:
        os.close(f)


files = {"locked": opened("locked", os.O_RDWR), "plain": opened("plain", os.O_RDWR)}
if work == "keep":  # the server still knows every file, so all of them stay usable
    files["readonly"] = opened("readonly", os.O_RDWR | os.O_EXCL, 0o444)
    files["writeonly"] = opened("writeonly", os.O_WRONLY)
    big = os.open(f"{where}/big0", os.O_RDWR)
    fcntl.fcntl(big, fcntl.F_NOCACHE, 1)
    host()
    check("the read that gets the error", lambda: os.pread(big, 1 << 20, 0))
    time.sleep(3)
    for n, f in files.items():
        check(f"write to {n}", lambda: write(f))
    check("unlock", lambda: fcntl.flock(files["locked"], fcntl.LOCK_UN))
    for n, f in files.items():
        check(f"close {n}", lambda: os.close(f))
else:  # the server forgot the client: the locked file is lost, but a new open of it has to work
    host()
    for i in range(3):
        check("write to plain", lambda: write(files["plain"]))
        check("write to locked", lambda: write(files["locked"]), must_fail=True)
        time.sleep(1)
    check("close plain", lambda: os.close(files["plain"]))
    check("close locked", lambda: os.close(files["locked"]), must_fail=True)
check("open, lock and write locked again", reopen)
sys.exit(failed != 0)
