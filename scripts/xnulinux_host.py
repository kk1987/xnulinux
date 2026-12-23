# SPDX-License-Identifier: GPL-2.0-only
"""What the host-side A/B, image and export tools share: /etc/xnulinux.conf, the guest over SSH, the IPSW cache served
to the guest over NFS, and the slot trust caches.

Keys these tools read from /etc/xnulinux.conf (xnulinux-boot.sh ignores them):
  GUEST_SSH    ssh destination of the running macOS guest, e.g. root@192.168.77.2 (required by the tools that stage
               into the guest: xnulinux-upgrade, xnulinux-mkimage)
  IPSW_CACHE   where ipsw-tool.py keeps each build's components, one directory per build (default
               /var/cache/xnulinux/ipsw)
  BUILD_IMAGE  Docker image that has the XNU build environment of vm-xnu-build.sh and blacktop's `ipsw`; unset: both
               run on this host
  BUILD_HOME   the directory mounted as that image's home (its ~/w/dvm tree); required with BUILD_IMAGE
"""

from __future__ import annotations

import contextlib
import json
import os
import shlex
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CONF = Path("/etc/xnulinux.conf")
LOCAL_CDHASHES = Path("/etc/xnulinux/local-cdhashes.txt")
FIRMWARE = Path("/lib/firmware")
HOST_IP = "192.168.77.1"  # xnu0, scripts/vm-net-up.sh


def refuse_root() -> None:
    """The tools run as the user xnulinux.service runs as (User= of its unit, scripts/install-service.sh), who owns the
    install and its slots.conf (xnulinux-boot.sh writes it at a failed trial boot) and whose ssh key the guest takes.
    Those that write /lib/firmware or control the service use sudo for that."""
    if os.geteuid() == 0:
        sys.exit(f"{Path(sys.argv[0]).name}: run as the user xnulinux.service runs as, not as root")


def conf(*keys: str) -> dict[str, str]:
    """The values of keys after sourcing /etc/xnulinux.conf the way xnulinux-boot.sh does (empty when unset)."""
    if not CONF.is_file():
        return {k: "" for k in keys}
    script = '. "$1" >/dev/null; shift; for k; do printf "%s\\0" "${!k-}"; done'
    out = subprocess.run(["bash", "-c", script, "conf", str(CONF), *keys], check=True, capture_output=True).stdout
    return dict(zip(keys, out.decode().split("\0")))


def guest_ssh() -> str:
    g = conf("GUEST_SSH")["GUEST_SSH"]
    if not g:
        sys.exit(f"{Path(sys.argv[0]).name}: set GUEST_SSH (the guest's ssh destination, e.g. root@192.168.77.2) in {CONF} "
                 "or pass --guest")
    return g


def ipsw_cache() -> Path:
    return Path(conf("IPSW_CACHE")["IPSW_CACHE"] or "/var/cache/xnulinux/ipsw")


def ssh(guest: str, remote_cmd: str, *, check: bool = True, capture: bool = False,
        timeout: float | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", guest, remote_cmd],
                          check=check, capture_output=capture, text=capture, timeout=timeout)


def scp(src: Path, guest: str, dst: str) -> None:
    subprocess.run(["scp", "-q", "-o", "BatchMode=yes", str(src), f"{guest}:{dst}"], check=True)


def wait_ssh(guest: str, timeout_s: int = 240) -> bool:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            if ssh(guest, "true", check=False, capture=True, timeout=15).returncode == 0:
                return True
        except subprocess.TimeoutExpired:
            pass
        time.sleep(3)
    return False


def restart_service(guest: str) -> None:
    """Restart xnulinux.service and wait for the guest's sshd."""
    subprocess.run(["sudo", "systemctl", "reset-failed", "xnulinux.service"], check=True)
    subprocess.run(["sudo", "systemctl", "restart", "xnulinux.service"], check=True)
    time.sleep(10)
    if not wait_ssh(guest):
        sys.exit(f"{Path(sys.argv[0]).name}: no ssh to {guest} 4 minutes after restarting xnulinux.service "
                 "(journalctl -u xnulinux)")


@contextlib.contextmanager
def nfs_export(directory: Path, guest: str, guest_mnt: str, port: int):
    """Serve directory read-only to the guest with a private xnu-nfsd on port and mount it there at guest_mnt.

    The IPSW's disk images reach the guest without a copy into its disk. xnu-nfsd is the repository's user-space NFSv3
    server (tools/hosted/xnu-nfsd, built and installed into PATH as its README says)."""
    nfsd = shutil.which("xnu-nfsd")
    if not nfsd:
        sys.exit(f"{Path(sys.argv[0]).name}: xnu-nfsd is not in PATH (build it from tools/hosted/xnu-nfsd: README.md)")
    tmp = Path(tempfile.mkdtemp(prefix="xnu-nfs-"))
    (tmp / "exports").write_text(f"ipsw {directory.resolve()}\n")
    proc = subprocess.Popen([nfsd, "-listen", f"{HOST_IP}:{port}", "-exports", str(tmp / "exports"),
                             "-handles", str(tmp / "handles")], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    try:
        wait_listening(proc, port)
        q = shlex.quote(guest_mnt)
        ssh(guest, f"mkdir -p {q} && mount_nfs -o nolocks,port={port},mountport={port},vers=3,tcp,rdonly "
                   f"{HOST_IP}:/ipsw {q}")
        try:
            yield
        finally:
            ssh(guest, f"umount {q} && rmdir {q}")
    finally:
        proc.terminate()
        proc.wait(timeout=10)
        shutil.rmtree(tmp)


def wait_listening(proc: subprocess.Popen, port: int, timeout_s: float = 10) -> None:
    """Wait until the xnu-nfsd just started accepts connections on port; fail when it exits first."""
    deadline = time.monotonic() + timeout_s
    while proc.poll() is None:
        try:
            socket.create_connection((HOST_IP, port), timeout=1).close()
            return
        except OSError:
            if time.monotonic() > deadline:
                raise RuntimeError(f"xnu-nfsd does not accept connections on {HOST_IP}:{port} after {timeout_s:.0f} s")
            time.sleep(0.1)
    raise RuntimeError(f"xnu-nfsd on port {port} exited: {proc.stderr.read().decode(errors='replace')}")


def local_cdhashes() -> list[str]:
    """The cdhashes of /etc/xnulinux/local-cdhashes.txt: our own platform binaries (tools/hosted/xnu-apfs and the
    like) that every slot's static trust cache carries, one per line, # comments."""
    if not LOCAL_CDHASHES.is_file():
        return []
    return [h for h in (line.split("#", 1)[0].strip() for line in LOCAL_CDHASHES.read_text().splitlines()) if h]


def install_trustcache(cache_dir: Path, dst: Path) -> None:
    """A slot's trust cache: the build's own (ipsw-tool.py's trustcache-apple.bin) plus local_cdhashes(), written to dst
    as the caller."""
    apple = cache_dir / "trustcache-apple.bin"
    if not apple.is_file():
        sys.exit(f"{Path(sys.argv[0]).name}: {apple} is missing (scripts/ipsw-tool.py fetch)")
    subprocess.run([sys.executable, str(REPO_ROOT / "scripts/add-trustcache.py"), str(apple), str(dst),
                    *local_cdhashes()], check=True)


def ipsw_components(cache_dir: Path) -> dict[str, str]:
    """The decrypted disk images ipsw-tool.py fetch left in cache_dir, by role."""
    names = {"os": "os_root.dmg", "cryptex_os": "cryptex_os.dmg", "cryptex_app": "cryptex_app.dmg"}
    missing = [n for n in names.values() if not (cache_dir / n).is_file()]
    if missing:
        sys.exit(f"{Path(sys.argv[0]).name}: {cache_dir} lacks {', '.join(missing)} (scripts/ipsw-tool.py fetch)")
    return names


def fetch_ipsw(version: str) -> tuple[dict, Path]:
    """The manifest of macOS `version` (a version, a build or `latest`) and its cache directory, fetched if needed.
    A build whose components are in the cache needs no network."""
    cached = ipsw_cache() / version / "manifest.json"
    if cached.is_file():
        meta = json.loads(cached.read_text())
        ipsw_components(cached.parent)
        return meta, cached.parent
    tool = [sys.executable, str(REPO_ROOT / "scripts/ipsw-tool.py")]
    meta = json.loads(subprocess.run([*tool, "info", "--version", version], check=True, capture_output=True,
                                     text=True).stdout)
    cache_dir = ipsw_cache() / meta["build"]
    subprocess.run([*tool, "fetch", "--version", meta["build"], "--out", str(cache_dir)], check=True)
    return meta, cache_dir


def build_slot(cache_dir: Path, out_dir: Path, amfi_platform: int) -> None:
    """kc.bin and kernel.macho of a slot for the kernelcache in cache_dir (scripts/build-slot.sh)."""
    subprocess.run(["bash", str(REPO_ROOT / "scripts/build-slot.sh"), "--kc", str(cache_dir / "kernelcache.bin"),
                    "--out", str(out_dir), "--amfi-platform", str(amfi_platform)], check=True)


def kernel_uuid(collection: Path) -> str:
    """The LC_UUID of com.apple.kernel in a kernel collection: what kern.uuid says when it runs. The collection's own
    LC_UUID is another one."""
    with collection.open("rb") as f:
        def commands(offset: int):
            f.seek(offset)
            header = f.read(32)
            if len(header) != 32 or header[:4] != b"\xcf\xfa\xed\xfe":
                raise ValueError(f"{collection}: no Mach-O at {offset:#x}")
            count, size = struct.unpack_from("<2I", header, 16)
            data, at = f.read(size), 0
            for _ in range(count):
                cmd, length = struct.unpack_from("<2I", data, at)
                yield cmd, data[at:at + length]
                at += length

        for cmd, entry in commands(0):
            if cmd != 0x80000035:  # LC_FILESET_ENTRY: address, file offset, offset of the name in the command
                continue
            fileoff, name = struct.unpack_from("<QI", entry, 16)
            if entry[name:].split(b"\0")[0] != b"com.apple.kernel":
                continue
            for inner, body in commands(fileoff):
                if inner == 0x1B:  # LC_UUID
                    return str(uuid.UUID(bytes=body[8:24])).upper()
    raise ValueError(f"{collection}: no com.apple.kernel with an LC_UUID")


def kernel_mismatch(collection: Path, guest: str) -> str:
    """Why the running guest's kernel is not the one of `collection`; empty when it is."""
    try:
        want = kernel_uuid(collection)
    except (OSError, ValueError, struct.error) as e:
        return f"cannot read the slot's kernel: {e}"
    r = ssh(guest, "sysctl -n kern.uuid", check=False, capture=True)
    if r.returncode != 0:
        return f"cannot ask {guest} for its kernel: {r.stderr.strip()}"
    running = r.stdout.strip().upper()
    return "" if running == want else f"the guest runs kernel {running or '(none)'}, the slot's is {want}"


def disk_in_use(img: Path) -> bool:
    """Whether the running guest has img open as its system disk or its second disk."""
    if subprocess.run(["systemctl", "is-active", "--quiet", "xnulinux.service"]).returncode != 0:
        return False
    for name in ("disk", "disk2"):
        p = Path("/sys/module/xnu/parameters") / name
        if p.is_file() and Path(p.read_text().strip()).resolve() == img.resolve():
            return True
    return False


def parse_kv(path: Path) -> dict[str, str]:
    """KEY=VALUE lines (mac.conf, slots.conf)."""
    out: dict[str, str] = {}
    for line in path.read_text().splitlines():
        s = line.strip()
        if s and not s.startswith("#") and "=" in s:
            k, v = s.split("=", 1)
            out[k.strip()] = v.strip().strip('"').strip("'")
    return out
