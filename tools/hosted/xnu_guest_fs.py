# SPDX-License-Identifier: GPL-2.0-only
"""What xnu-stage-slot.py and xnu-mkimage-guest.py share in the hosted macOS: copying files with all their metadata,
the IPSW's disk images, and the OS cryptex's files that go into the System volume and its own volume.

The host copies this file next to them (scripts/xnulinux-upgrade, scripts/xnulinux-mkimage)."""

from __future__ import annotations

import ctypes
import os
import plistlib
import stat
import subprocess
from pathlib import Path

COPYFILE_ACL = 1 << 0
COPYFILE_STAT = 1 << 1
COPYFILE_XATTR = 1 << 2
COPYFILE_DATA = 1 << 3
COPYFILE_METADATA = COPYFILE_ACL | COPYFILE_STAT | COPYFILE_XATTR
COPYFILE_ALL = COPYFILE_METADATA | COPYFILE_DATA
COPYFILE_NOFOLLOW = (1 << 18) | (1 << 19)  # COPYFILE_NOFOLLOW_SRC | COPYFILE_NOFOLLOW_DST
COPYFILE_UNLINK = 1 << 21
UF_IMMUTABLE = 0x00000002
UF_APPEND = 0x00000004
SF_IMMUTABLE = 0x00020000
SF_APPEND = 0x00040000
SF_RESTRICTED = 0x00080000
SF_FIRMLINK = 0x00800000
# flags a copy does not set: SIP's restricted flag and the firmlink flag are the kernel's to give, and an immutable or
# append-only file could not be replaced by the next staging
NOT_COPIED_FLAGS = SF_RESTRICTED | SF_FIRMLINK | SF_IMMUTABLE | SF_APPEND | UF_IMMUTABLE | UF_APPEND
XATTR_NOFOLLOW = 0x0001
EPERM = 1

libc = ctypes.CDLL("libSystem.B.dylib", use_errno=True)
libc.copyfile.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_uint32]
libc.copyfile.restype = ctypes.c_int
libc.lchflags.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
libc.lchflags.restype = ctypes.c_int
libc.listxattr.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_int]
libc.listxattr.restype = ctypes.c_ssize_t
libc.getxattr.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint32,
                          ctypes.c_int]
libc.getxattr.restype = ctypes.c_ssize_t
libc.setxattr.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint32,
                          ctypes.c_int]
libc.setxattr.restype = ctypes.c_int


def libc_error(what: str, path: str) -> OSError:
    err = ctypes.get_errno()
    return OSError(err, f"{what}: {os.strerror(err)}", path)


def set_flags(path: str, flags: int) -> None:
    if libc.lchflags(os.fsencode(path), flags) != 0:
        raise libc_error(f"lchflags {flags:#x}", path)


def clear_flags(path: str) -> None:
    """Take every BSD flag off path (when it exists), so that it can be replaced or removed."""
    try:
        st = os.lstat(path)
    except FileNotFoundError:
        return
    if st.st_flags:
        set_flags(path, 0)


def copy_xattrs(src: str, dst: str) -> None:
    """src's extended attributes onto dst, but SIP's com.apple.rootless, which only the kernel gives."""
    sb, db = os.fsencode(src), os.fsencode(dst)
    size = libc.listxattr(sb, None, 0, XATTR_NOFOLLOW)
    if size < 0:
        raise libc_error("listxattr", src)
    if size == 0:
        return
    names = ctypes.create_string_buffer(size)
    got = libc.listxattr(sb, names, size, XATTR_NOFOLLOW)
    if got < 0:
        raise libc_error("listxattr", src)
    for name in names.raw[:got].split(b"\0"):
        if not name or name == b"com.apple.rootless" or name.startswith(b"com.apple.rootless."):
            continue
        vsize = libc.getxattr(sb, name, None, 0, 0, XATTR_NOFOLLOW)
        if vsize < 0:
            raise libc_error(f"getxattr {name.decode(errors='replace')}", src)
        value = ctypes.create_string_buffer(max(vsize, 1))
        if vsize > 0 and libc.getxattr(sb, name, value, vsize, 0, XATTR_NOFOLLOW) < 0:
            raise libc_error(f"getxattr {name.decode(errors='replace')}", src)
        if libc.setxattr(db, name, value, vsize, 0, XATTR_NOFOLLOW) != 0:
            raise libc_error(f"setxattr {name.decode(errors='replace')}", dst)


def copy_metadata(src: str, dst: str, s_st: os.stat_result) -> None:
    os.lchown(dst, s_st.st_uid, s_st.st_gid)
    if not stat.S_ISLNK(s_st.st_mode):
        os.chmod(dst, stat.S_IMODE(s_st.st_mode))
        copy_xattrs(src, dst)
    flags = s_st.st_flags & ~NOT_COPIED_FLAGS
    if flags:
        set_flags(dst, flags)
    os.utime(dst, ns=(s_st.st_atime_ns, s_st.st_mtime_ns), follow_symlinks=False)


def copy_entry(src: str, dst: str, flags: int = COPYFILE_ALL | COPYFILE_NOFOLLOW | COPYFILE_UNLINK) -> None:
    """copyfile(3) src to dst with flags. copyfile fails with EPERM where it sets what only the kernel may (SIP's
    restricted flag, the com.apple.rootless attribute): the entry is then copied piece by piece without those.
    copyfile drops setuid and setgid when src is on a nosuid mount, and hdiutil mounts every image nosuid: the mode
    is set again here, or sudo, login, ps and top come out of the copy without them."""
    clear_flags(dst)
    if libc.copyfile(os.fsencode(src), os.fsencode(dst), None, flags) == 0:
        s_mode = os.lstat(src).st_mode
        if stat.S_ISREG(s_mode) and s_mode & (stat.S_ISUID | stat.S_ISGID) and flags & COPYFILE_STAT:
            os.chmod(dst, stat.S_IMODE(s_mode))
        return
    err = ctypes.get_errno()
    if err != EPERM:
        raise OSError(err, f"copyfile to {dst}: {os.strerror(err)}", src)
    s_st = os.lstat(src)
    if stat.S_ISDIR(s_st.st_mode):
        copy_metadata(src, dst, s_st)
        return
    if os.path.lexists(dst):
        clear_flags(dst)
        os.unlink(dst)
    if stat.S_ISLNK(s_st.st_mode):
        os.symlink(os.readlink(src), dst)
    elif libc.copyfile(os.fsencode(src), os.fsencode(dst), None, COPYFILE_DATA | COPYFILE_NOFOLLOW | COPYFILE_UNLINK):
        raise libc_error(f"copyfile (data) from {src}", dst)
    copy_metadata(src, dst, s_st)


def force_remove(path: str) -> None:
    clear_flags(path)
    if stat.S_ISDIR(os.lstat(path).st_mode):
        for entry in os.scandir(path):
            force_remove(entry.path)
        os.rmdir(path)
    else:
        os.unlink(path)


def diskutil_info(ident: str) -> dict:
    return plistlib.loads(subprocess.run(["diskutil", "info", "-plist", ident], check=True, capture_output=True).stdout)


def attach_dmg(dmg: Path, mountpoint: Path) -> str:
    """Attach dmg read-only at mountpoint; its whole disk, for detach_dmg."""
    mountpoint.mkdir(parents=True, exist_ok=True)
    out = subprocess.run(["hdiutil", "attach", "-readonly", "-nobrowse", "-noverify", "-noautoopen", "-plist",
                          "-mountpoint", str(mountpoint), str(dmg)], check=True, capture_output=True).stdout
    devs = [e["dev-entry"] for e in plistlib.loads(out).get("system-entities", []) if e.get("dev-entry")]
    if not devs:
        raise RuntimeError(f"hdiutil attach {dmg}: no device in its output")
    return min(devs, key=len)  # /dev/diskN, not one of its slices


def detach_dmg(dev: str) -> None:
    # a mount the system still has busy (Spotlight, a file being closed) holds off a plain detach
    if subprocess.run(["hdiutil", "detach", dev], capture_output=True).returncode != 0:
        subprocess.run(["hdiutil", "detach", "-force", dev], check=True)


def merge_os_cryptex(cx_os: Path, system: Path) -> int:
    """The OS cryptex's files in the System volume, the system's own kept (as scripts/mk-macvm-disk.sh merges them):
    dyld finds a library outside the shared cache at its install name, which is in the cryptex once macOS moved it
    there. usr/{lib,libexec,bin,sbin,share}, System/iOSSupport and System/Library but its dyld."""
    copied = 0

    def copy_noclobber(src: Path, dst: Path) -> None:
        nonlocal copied
        s_st = os.lstat(src)
        if os.path.lexists(dst):
            if stat.S_ISDIR(s_st.st_mode) and stat.S_ISDIR(os.lstat(dst).st_mode):
                for e in os.scandir(src):
                    copy_noclobber(Path(e.path), dst / e.name)
            return  # the system's own entry (e.g. a symlink into /System/Cryptexes/OS) stays
        if stat.S_ISDIR(s_st.st_mode):
            os.mkdir(dst)
            for e in os.scandir(src):
                copy_noclobber(Path(e.path), dst / e.name)
            copy_entry(str(src), str(dst), COPYFILE_METADATA | COPYFILE_NOFOLLOW)
        else:
            copy_entry(str(src), str(dst))
            copied += 1

    trees = ["usr/lib", "usr/libexec", "usr/bin", "usr/sbin", "usr/share", "System/iOSSupport"]
    trees += [f"System/Library/{e.name}" for e in os.scandir(cx_os / "System/Library") if e.name != "dyld"]
    for rel in trees:
        if os.path.lexists(cx_os / rel):
            (system / rel).parent.mkdir(parents=True, exist_ok=True)
            copy_noclobber(cx_os / rel, system / rel)
    print(f"  [cryptex merge] {copied} files of the OS cryptex merged into the System volume", flush=True)
    return copied


def fill_cryptex_volume(volume: Path, cx_os: Path, cx_app: Path) -> None:
    """A slot's cryptex volume (Cryptex-A, Cryptex-B; xnu-patches/0032) as Preboot/Cryptexes is on a Mac: the OS and App
    cryptexes' trees, and the directories cryptexd expects."""
    for d, mode in [("OS", 0o755), ("App", 0o755), ("ExclaveOS", 0o777), ("Incoming", 0o777), ("Incoming/OS", 0o777),
                    ("Incoming/App", 0o777), ("Rosetta", 0o777)]:
        p = volume / d
        p.mkdir(parents=True, exist_ok=True)
        os.chown(p, 0, 0)
        os.chmod(p, mode)
    subprocess.run(["/usr/bin/ditto", str(cx_os), str(volume / "OS")], check=True)
    subprocess.run(["/usr/bin/ditto", str(cx_app), str(volume / "App")], check=True)
    dsc = volume / "OS/System/Library/dyld/dyld_shared_cache_arm64e"
    if not dsc.is_file() or dsc.stat().st_size == 0:
        raise RuntimeError(f"{dsc} is missing or empty after the copy")


def remove_mountpoints(tmp: Path) -> None:
    """Remove a work directory of mount points, each unmounted: rmdir, never a recursive delete, which would go into a
    volume still mounted there."""
    for d in tmp.iterdir():
        d.rmdir()
    tmp.rmdir()
