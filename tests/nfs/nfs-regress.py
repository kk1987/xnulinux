#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Regression tests for the NFS client of the hosted macOS, with the patches in kexts/free/nfs. See README.md.

    nfs-regress.py [--guest root@192.168.77.2] [--seconds 15] [--list] [CASE...]

Runs on the host against this host's kernel NFS server, on two mounts of a directory of its own: one straight to the
server, one through a proxy in this program that can answer a READ with NFS4ERR_BAD_STATEID or drop a connection. Each
mount is a client of its own to the server, so mounts that are in use are left alone. Exit status 1: a case failed.
"""
import argparse
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent.parent / "scripts"))
import xnulinux_host  # noqa: E402

SERVER = xnulinux_host.HOST_IP
PORT = 12050
GUEST_BIN, GUEST_PY = "/var/tmp/nfs-regress-guest", "/var/tmp/nfs-regress-guest.py"
MOUNTS = {"direct": "/private/var/nfs-regress-direct", "proxied": "/private/var/nfs-regress-proxied"}
READ, SETCLIENTID, PUTFH, BAD_STATEID = 25, 35, 22, 10025
RECOVERY = re.compile(r"nfs recovery started")
# what the client logs when it lost count of a file's opens, or gave up on state. Not nfs_vnop_inactive's "file still
# open", which can also mean that another process opened the file again meanwhile. A node that is reclaimed can't be in
# use though. That happens late, for most only in the unmount, so main looks for LEAKED once everything is unmounted.
BROKEN = re.compile(r"underrun|unexpected count|zero stateid|state lost|recovery failed|can't reopen")
LEAKED = re.compile(r"nfs_vnop_reclaim: (?:file still open|still open|non-zero access|lock).*?\[name ([^,]+)")


class Hung(Exception):
    pass


def pad(n):
    return n + 3 & ~3


class Proxy:
    """An NFSv4.0 TCP proxy to this host's server. bad_reads: how many READs are still to fail (the server does them and
    keeps its state); drop_setclientid: how many connections are still to be cut when the client introduces itself."""

    def __init__(self):
        self.bad_reads = self.drop_setclientid = self.injected = self.dropped = 0
        self.lock = threading.Lock()
        self.listener = socket.socket()
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind((SERVER, PORT))
        self.listener.listen()
        threading.Thread(target=self.accept, daemon=True).start()

    def take(self, what):
        with self.lock:
            if getattr(self, what) <= 0:
                return False
            setattr(self, what, getattr(self, what) - 1)
            return True

    def accept(self):
        while True:
            client = self.listener.accept()[0]
            server = socket.create_connection(("127.0.0.1", 2049))
            for s in (client, server):
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            reads = set()
            for args in ((client, server, self.call, reads), (server, client, self.reply, reads)):
                threading.Thread(target=self.pump, args=args, daemon=True).start()

    @staticmethod
    def record(f):
        out = b""
        while True:
            head = f.read(4)
            if len(head) < 4:
                raise EOFError
            n = struct.unpack(">I", head)[0]
            body = f.read(n & 0x7FFFFFFF)
            if len(body) < n & 0x7FFFFFFF:
                raise EOFError
            out += body
            if n >> 31:
                return out

    def pump(self, src, dst, edit, reads):
        try:
            with src.makefile("rb") as f:
                while True:
                    r = edit(self.record(f), reads)
                    dst.sendall(struct.pack(">I", len(r) | 1 << 31) + r)
        except (EOFError, OSError):
            pass
        for s in (src, dst):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def call(self, r, reads):
        """xid, call, rpc version, program, version, procedure, credential, verifier; then tag, minor version, ops."""
        def u32(o):
            return struct.unpack_from(">I", r, o)[0]
        if u32(20) != 1:
            return r
        o = 24
        for _ in range(2):
            o += 8 + pad(u32(o + 4))
        o += 4 + pad(u32(o)) + 8
        if u32(o) == SETCLIENTID and self.take("drop_setclientid"):
            self.dropped += 1
            raise EOFError
        if u32(o) == PUTFH:
            o += 8 + pad(u32(o + 4))
            if u32(o) == READ and u32(o + 4 + 16 + 8):  # not the empty READ that asks whether a state ID is known
                reads.add(r[:4])
        return r

    def reply(self, r, reads):
        if r[:4] not in reads:
            return r
        reads.discard(r[:4])
        o = 20 + pad(struct.unpack_from(">I", r, 16)[0]) + 4
        status, tag = struct.unpack_from(">II", r, o)
        if status or not self.take("bad_reads"):
            return r
        self.injected += 1
        return (r[:o] + struct.pack(">I", BAD_STATEID) + r[o + 4:o + 8 + pad(tag)] +
                struct.pack(">IIIII", 2, PUTFH, 0, READ, BAD_STATEID))


class Bench:
    def __init__(self, args):
        self.guest, self.seconds, self.top = args.guest, args.seconds, Path(args.dir)
        self.proxy = None
        self.boot = None
        self.logged = None
        self.mounted = []

    def ssh(self, command, timeout=40, check=True):
        try:
            r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", self.guest, "cd /; " + command],
                               stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            raise Hung(f"no answer in {timeout} s: {command[:80]}") from None
        if check and r.returncode:
            raise RuntimeError(f"{command[:80]}: {(r.stdout + r.stderr).strip()}")
        return r

    def export(self, on=True):
        for client in (self.guest.split("@")[-1], "127.0.0.1"):
            target = f"{client}:{self.top}"
            options = f"rw,insecure,sync,no_subtree_check,all_squash,anonuid={os.getuid()},anongid={os.getgid()}"
            subprocess.run(["sudo", "exportfs", *(["-o", options, target] if on else ["-u", target])], check=on,
                           capture_output=not on)

    def mount(self, which):
        port = f",port={PORT}" if which == "proxied" else ""
        r = self.ssh(f"mkdir -p {MOUNTS[which]}; mount_nfs -o vers=4,tcp,soft,intr,nobrowse{port} {SERVER}:{self.top} "
                     f"{MOUNTS[which]}", check=False)
        if r.returncode == 0:
            self.mounted.append(which)
        return r

    def boot_time(self):
        return self.ssh("sysctl -n kern.boottime").stdout.split("}")[0]

    def up(self):
        self.boot = self.boot_time()
        shutil.rmtree(self.top, ignore_errors=True)
        self.top.mkdir(parents=True)
        self.export()
        self.proxy = Proxy()
        for name, to in (("guest.c", GUEST_BIN + ".c"), ("guest.py", GUEST_PY)):
            subprocess.run(["scp", "-q", "-o", "BatchMode=yes", HERE / name, f"{self.guest}:{to}"], check=True)
        self.ssh(f"cc -O1 -o {GUEST_BIN} {GUEST_BIN}.c")
        for which in MOUNTS:
            r = self.mount(which)
            if r.returncode:
                raise RuntimeError(f"mount {which}: {r.stderr.strip()}")

    def down(self):
        """Forced where a process hangs in the mount. Leaves what it can't undo, and says so."""
        for which in self.mounted:
            try:
                self.ssh(f"m={MOUNTS[which]}; if mount | grep -q \" on $m \"; then umount $m || umount -f $m; fi; "
                         "[ ! -d $m ] || rmdir $m", timeout=30)
            except (Hung, RuntimeError) as e:
                print(f"could not unmount {MOUNTS[which]}, restart the guest: {e}")
        try:
            self.ssh(f"rm -f {GUEST_BIN} {GUEST_BIN}.c {GUEST_PY}")
        except (Hung, RuntimeError) as e:
            print(e)
        # In this order. exportfs -u revokes the state of clients that still have some, which closes the files of their
        # locks but keeps the locks. If a file is deleted then, and the client is gone, the server looks at the freed
        # inode when the lease is over, and takes this host down (nfs4_lockowner_has_blockers, seen with Linux 7.3).
        if not self.expire():
            print(f"the server still knows a client of these tests: {self.top} and its export are left alone")
            return
        self.export(False)
        shutil.rmtree(self.top, ignore_errors=True)

    def stacks(self, file):
        """The kernel stacks of everything in the guest, for a look at who waits for whom."""
        out = GUEST_BIN + ".stacks"
        try:
            r = self.ssh(f"spindump -notarget 1 100 -o {out} >/dev/null 2>&1; cat {out}; rm {out}", timeout=60)
            file.write_text(r.stdout)
            print(f"       kernel stacks: {file}")
        except (Hung, RuntimeError) as e:
            print(f"       no kernel stacks: {e}")

    @staticmethod
    def expire(which=None):
        """Have the server forget the tests' clients. False if one is still there after 10 seconds."""
        script = """for i in $(seq 50); do left=
            for c in /proc/fs/nfsd/clients/*; do if grep -qE "$1" $c/info 2>/dev/null; then
                left=1; [ $i -gt 1 ] || echo expire > $c/ctl; echo $c; fi; done
            [ "$left" ] || exit 0; sleep 0.2; done; exit 1"""
        names = "|".join(os.path.basename(m) for w, m in MOUNTS.items() if which in (None, w))
        r = subprocess.run(["sudo", "sh", "-c", script, "sh", names], capture_output=True, text=True)
        return r.stdout if which else r.returncode == 0

    def new(self, case):
        d = self.top / case
        d.mkdir()
        return d

    def big(self, d):
        (d / "big0").write_bytes(os.urandom(64 * 65536))

    def files(self, d, prefix, n, size):
        for i in range(n):
            (d / f"{prefix}{i}").write_bytes(os.urandom(size))

    def start(self, work, d, procs, files=1, which="direct", start=0.0, seconds=None):
        """Run a load of guest.c; returns a function that waits for it and gives what went wrong."""
        seconds = seconds or self.seconds
        command = f"{GUEST_BIN} {work} {MOUNTS[which]}/{d.name} {procs} {seconds} {files} {start or time.time() + 1}"
        log = f"{GUEST_BIN}.{work}"  # not a pipe: a process that hangs would keep it open, and ssh waiting
        out = []

        def run():
            try:
                r = self.ssh(f"{command} >{log} 2>&1; s=$?; cat {log}; rm {log}; exit $s", timeout=seconds + 45, check=False)
                lines = [x for x in r.stdout.splitlines() if not x.startswith("loops ")]
                loops = sum(int(x.split()[1]) for x in r.stdout.splitlines() if x.startswith("loops "))
                if "HUNG" in r.stdout:
                    out.append(Hung(f"{work}: {lines[-1]}"))
                elif r.returncode or not loops:
                    out.append(f"{work}: exit status {r.returncode}, {loops} loops: " + "; ".join(lines[:4]))
            except Hung as e:
                out.append(e)

        t = threading.Thread(target=run)
        t.start()

        def wait():
            t.join()
            for x in out:
                if isinstance(x, Hung):
                    raise x
            return out
        return wait

    def storm(self, seconds):
        """Have a READ fail every half second, so that the client recovers its state again and again."""
        def run():
            end = time.time() + seconds
            while time.time() < end:
                self.proxy.bad_reads = 1
                time.sleep(0.5)
            self.proxy.bad_reads = 0
        threading.Thread(target=run, daemon=True).start()

    def rewrite(self, paths, seconds):
        """Write to files here, one after the other, so that the server recalls the guest's delegations."""
        def run():
            end = time.time() + seconds
            while time.time() < end:
                for p in paths():
                    try:
                        f = os.open(p, os.O_RDWR)
                        os.pwrite(f, os.pread(f, 1, 0), 0)
                        os.close(f)
                    except OSError:
                        pass
                    if time.time() > end:
                        break
                time.sleep(0.005)
        threading.Thread(target=run, daemon=True).start()

    def scripted(self, work, d, breakage):
        """guest.py on the proxied mount, with breakage() when it is ready."""
        p = subprocess.Popen(["ssh", "-o", "BatchMode=yes", self.guest,
                              f"cd /; python3 -u {GUEST_PY} {work} {MOUNTS['proxied']}/{d.name} 2>&1"],
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        timer = threading.Timer(45, p.kill)
        timer.start()
        lines = []
        for line in p.stdout:
            if line.strip() == "ready":
                breakage()
                p.stdin.write("\n")
                p.stdin.flush()
            else:
                lines.append(line.strip())
        p.wait()
        if not timer.is_alive():
            raise Hung(f"{work}: no answer in 45 s")
        timer.cancel()
        return lines if p.returncode else []

    def left_open(self):
        """The files that the server still has open for the guest, though nothing there uses them any more. Files that
        are deleted don't count: the server refuses the CLOSE of a file that is gone."""
        script = 'for c in /proc/fs/nfsd/clients/*; do if grep -qE "$1" $c/info; then cat $c/states; fi; done'
        for _ in range(10):
            r = subprocess.run(["sudo", "sh", "-c", script, "sh", "|".join(map(os.path.basename, MOUNTS.values()))],
                               capture_output=True, text=True, check=True, errors="replace")
            here = {p.lstat().st_ino: p.name for p in self.top.rglob("*")}
            inodes = re.findall(r'type: open,.*superblock: "[0-9a-f]+:[0-9a-f]+:(\d+)"', r.stdout)
            left = sorted(here[int(i)] for i in inodes if int(i) in here)
            if not left:
                return []
            time.sleep(0.5)
        return [f"still open on the server: {len(left)} files, {' '.join(left[:6])}"]

    def mark_log(self):
        time.sleep(0.3)
        self.logged = time.time()

    def log(self, since=None):
        """The guest kernel's NFS messages since mark_log; it prints them to this host's kernel log."""
        time.sleep(1)
        since = since or self.logged
        r = subprocess.run(["sudo", "journalctl", "-k", "--no-pager", "-o", "cat", "--since", f"@{since:.3f}"],
                           capture_output=True, text=True, check=True)
        return [x for x in r.stdout.splitlines() if "nfs" in x and "mapping err" not in x]


def log_problems(lines, recovery_ok=False, lost_ok=False):
    bad = [x for x in lines if BROKEN.search(x) and not lost_ok or RECOVERY.search(x) and not recovery_ok]
    if not bad:
        return []
    kinds = {}
    for x in bad:
        m = BROKEN.search(x) or RECOVERY.search(x)
        kinds[m[0]] = kinds.get(m[0], 0) + 1
    return ["kernel log: " + ", ".join(f"{k} ({n})" for k, n in kinds.items())]


def connect(b):
    """a mount goes on when its first connections are cut (a null call in the kernel before)"""
    b.ssh(f"umount {MOUNTS['proxied']}")
    b.mounted.remove("proxied")
    b.proxy.drop_setclientid, before = 1, b.proxy.dropped
    b.mount("proxied")
    b.proxy.drop_setclientid = 0
    problems = [] if b.proxy.dropped > before else ["the proxy saw no SETCLIENTID"]
    if "proxied" not in b.mounted and b.mount("proxied").returncode:
        problems.append("can't mount any more")
    return problems


def keep(b):
    """one false BAD_STATEID loses no open file, no lock, and no file that can't be opened again"""
    d = b.new("keep")
    b.big(d)
    before = b.proxy.injected
    problems = b.scripted("keep", d, lambda: setattr(b.proxy, "bad_reads", 1))
    if b.proxy.injected == before:
        problems.append("the proxy saw no READ")
    return problems + log_problems(b.log(), recovery_ok=True)


def lost(b):
    """a file whose lock the server forgot can be opened again"""
    def expire():
        if not b.expire("proxied"):
            problems.append("the server has no client to expire")
    problems = []
    problems += b.scripted("lost", b.new("lost"), expire)
    return problems + log_problems(b.log(), recovery_ok=True, lost_ok=True)


def race(b):
    """a READ that loses to the return of its delegation doesn't recover the mount"""
    d, n = b.new("race"), 100 * b.seconds
    b.files(d, "f", n, 1 << 19)
    start = time.time() + 2
    wait = b.start("race", d, 12, n, start=start)
    for i in range(n):  # one write in the middle of each file's turn
        time.sleep(max(0, start + (i + 0.5) * b.seconds / n - time.time()))
        with open(d / f"f{i}", "r+b") as f:
            f.write(b"x")
    return wait() + log_problems(b.log())


def create(b):
    """processes that create the same files keep the count of the opens"""
    problems = []
    for work, procs, files in (("create", 8, 3), ("keep", 8, 3), ("readonly", 2, 1)):
        d = b.new("create-" + work)
        problems += b.start(work, d, procs, files, seconds=max(4, b.seconds // 3))() + b.left_open()
        shutil.rmtree(d)
        b.ssh(f"ls {MOUNTS['direct']} >/dev/null")
    return problems + log_problems(b.log())


def truncate(b):
    """files are cut while the mount recovers: no deadlock, and no wrong content"""
    d = b.new("truncate")
    b.big(d)
    waits = [b.start("poke", d, 1, which="proxied"), b.start("truncate", d, 8, 3, which="proxied")]
    before = b.proxy.injected
    b.storm(b.seconds)
    problems = sum((w() for w in waits), [])
    if b.proxy.injected - before < 3:
        problems.append("the proxy injected too few errors")
    return problems + log_problems(b.log(), recovery_ok=True)


def reuse(b):
    """a write buffer that goes to another file isn't cut to the size of the file that had it before"""
    d = b.new("reuse")
    b.files(d, "fill", 8, 1 << 22)  # the client takes buffers from other files only when it has more than 128
    b.ssh(f"cat {MOUNTS['direct']}/reuse/fill* >/dev/null")
    return b.start("reuse", d, 16)() + log_problems(b.log())


def recall(b):
    """the host moves files that the guest has just read, without waiting for the guest's five second timer"""
    d, to, n = b.new("recall"), b.new("recall-to"), 60
    slow, moved = [], 0
    watch = b.start("watch", d, 1, seconds=35)
    time.sleep(2)
    end = time.time() + 25
    while time.time() < end:
        b.files(d, f"r{moved}-", n, 100)
        b.ssh(f"for i in $(seq 0 {n - 1}); do cat {MOUNTS['direct']}/recall/r{moved}-$i; done >/dev/null")
        for i in range(n):
            t = time.time()
            os.rename(d / f"r{moved}-{i}", to / f"r{moved}-{i}")
            t = time.time() - t
            if t > 1:
                slow.append(t)
            if time.time() > end:
                break
        moved += n
    problems = watch()
    if slow:
        problems.append(f"{len(slow)} of about {moved} renames took {min(slow):.1f} to {max(slow):.1f} s")
    return problems + log_problems(b.log())


def storm(b):
    """delete open files, list, look up and map files that the host rewrites, all while the mount recovers"""
    d, silly = b.new("storm"), b.new("storm-silly")
    b.big(d)
    b.files(d, "m", 20, 1 << 18)
    waits = [b.start("poke", d, 1, which="proxied"), b.start("map", d, 8, 20, which="proxied"),
             b.start("silly", silly, 8, 20, which="proxied")]
    b.storm(b.seconds)
    b.rewrite(lambda: [d / f"m{i}" for i in range(20)], b.seconds)
    return sum((w() for w in waits), []) + log_problems(b.log(), recovery_ok=True)


def churn(b):
    """delete files whose delegations are being recalled"""
    d = b.new("churn")
    waits = [b.start("churn", d, 12, 50), b.start("silly", b.new("churn-silly"), 8, 20)]
    b.rewrite(lambda: list(d.iterdir()), b.seconds)
    return sum((w() for w in waits), []) + log_problems(b.log())


def modules(b):
    """parallel clangs share a module cache on the mount"""
    d = b.new("modules")
    for i in range(6):
        (d / f"m{i}.m").write_text("#import <Cocoa/Cocoa.h>\n#import <AVFoundation/AVFoundation.h>\n"
                                   f"int f{i}(void) {{ return {i}; }}\n")
    script = (f"cd {MOUNTS['direct']}/modules; end=$((SECONDS+{b.seconds})); sdk=$(xcrun --show-sdk-path); "
              "work() { n=0; while [ $SECONDS -lt $end ]; do n=$((n+1)); cc -isysroot $sdk -fmodules "
              "-fmodules-cache-path=$PWD/cache$((n/3)) -O$((n%2)) -c m$1.m -o o$1-$2.o || echo failed; done; }; "
              "for i in 0 1 2 3 4 5; do work $i a & work $i b & done; wait")
    r = b.ssh(f"bash -c '{script}' 2>&1", timeout=b.seconds + 60, check=False)
    return (["clang: " + "; ".join(r.stdout.splitlines()[:4])] if r.stdout.strip() else []) + log_problems(b.log())


# in this order: the cases that can only hang a mount or the guest without a fix come last
CASES = [keep, lost, race, create, reuse, recall, modules, churn, truncate, storm, connect]


def main():
    names = {c.__name__: c for c in CASES}
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("cases", nargs="*", metavar="CASE")
    p.add_argument("--guest", help="ssh destination of the guest's root (default: GUEST_SSH in /etc/xnulinux.conf)")
    p.add_argument("--dir", default="/var/tmp/nfs-regress", help="made, exported and removed (default: %(default)s)")
    p.add_argument("--seconds", type=int, default=15, help="how long a load runs (default: %(default)s)")
    p.add_argument("--stacks", type=Path, metavar="FILE", help="write the guest's kernel stacks there when a case hangs")
    p.add_argument("--clean", action="store_true", help="only take away what a run that was killed left behind")
    p.add_argument("--list", action="store_true", help="say what the cases check")
    args = p.parse_args()
    if args.list:
        for n, c in names.items():
            print(f"{n:10} {c.__doc__}")
        return 0
    unknown = [c for c in args.cases if c not in names]
    if unknown:
        p.error(f"no such case: {' '.join(unknown)}")
    xnulinux_host.refuse_root()
    args.guest = args.guest or xnulinux_host.guest_ssh()
    bench, failed, hung = Bench(args), [], False
    if args.clean:
        bench.mounted = list(MOUNTS)
        bench.down()
        return 0
    if Path(args.dir).exists():
        p.error(f"{args.dir} exists (--clean removes what a run that was killed left behind)")
    began = time.time()
    try:
        bench.up()
        for case in [names[c] for c in args.cases] or CASES:
            bench.mark_log()
            t = time.time()
            try:
                problems = case(bench)
                problems += bench.left_open()
            except Hung as e:
                problems, hung = [str(e)], True
            try:
                if bench.boot_time() != bench.boot:
                    problems, hung = problems + ["the guest restarted"], True
            except Hung:
                problems, hung = problems + ["the guest is gone"], True
            print(f"{'FAIL' if problems else 'ok':4} {case.__name__:10} {time.time() - t:4.0f} s", *problems, sep="\n       ",
                  flush=True)
            if problems:
                failed.append(case.__name__)
            if hung:
                if args.stacks:
                    bench.stacks(args.stacks)
                print("stopped: the mount hangs, so the other cases can't run")
                break
    finally:
        bench.down()
    leaked = sorted({m[1] for x in bench.log(began) if (m := LEAKED.search(x))})
    if leaked and not hung:
        print(f"FAIL the kernel still counted opens or locks of {len(leaked)} files when it let go of them:", *leaked[:8])
        failed.append("(after the unmount)")
    print(f"{len(failed)} failed: {' '.join(failed)}" if failed else "all passed")
    return bool(failed)


if __name__ == "__main__":
    sys.exit(main())
