#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Stage a macOS build into the inactive A/B slot of the running hosted macOS (scripts/xnulinux-upgrade, as root).

The guest runs from its slot's root snapshot (/dev/diskNsMsK) and cryptex volume. This brings the live System volume
(/dev/diskNsM), mounted read-write beside it, to the OS image of the new build: an incremental sync that keeps the
firmlink directories and their inodes, compression, extended attributes, ACLs, BSD flags and hard links, so unchanged
files keep sharing their blocks with the running snapshot. It merges the OS cryptex's files into it (xnu_guest_fs),
takes the slot's snapshot com.apple.os.update-xnulinux-<SLOT>-<BUILD> (xnu-apfs), deletes the slot's previous snapshot
and fills the slot's cryptex volume (Cryptex-A or Cryptex-B) from the new build's cryptexes.

The booted snapshot, the running cryptex volume and the Data volume are not changed.
"""

from __future__ import annotations

import argparse
import os
import plistlib
import re
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from xnu_guest_fs import (COPYFILE_METADATA, COPYFILE_NOFOLLOW, attach_dmg, clear_flags, copy_entry, detach_dmg,
                          diskutil_info, fill_cryptex_volume, force_remove, merge_os_cryptex, remove_mountpoints)

# apfs_systemsnapshot works only on a sealed System volume (a disk installed on a Mac); xnulinux-mkimage disks have
# no seal (tools/hosted/xnu-apfs).
XNU_APFS = "/usr/local/libexec/xnu-apfs"
STRIP_FLAGS_MASK = 0x00080000 | 0x00020000 | 0x00040000  # SF_RESTRICTED | SF_IMMUTABLE | SF_APPEND

SKIP_ROOT_NAMES = {
    ".fseventsd",
    ".nofollow",
    ".resolve",
    ".vol",
    ".Spotlight-V100",
    ".TemporaryItems",
    ".DocumentRevisions-V100",
    ".Trashes",
}


def run(cmd: list[str], check: bool = True, capture: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, check=check, capture_output=capture, text=capture)


def live_system_device() -> str:
    """The System volume whose snapshot / is mounted from: /dev/disk3s1 for a root of /dev/disk3s1s1."""
    dev = diskutil_info("/").get("DeviceNode", "")
    m = re.fullmatch(r"(/dev/disk\d+s\d+)s\d+", dev)
    if not m:
        raise RuntimeError(f"/ is mounted from {dev or 'nothing diskutil names'}, not from a snapshot of the System "
                           "volume: the guest must run from a slot to stage the other one")
    return m.group(1)


def snapshot_names(volume: Path | str) -> list[str]:
    out = run(["diskutil", "apfs", "listSnapshots", str(volume), "-plist"], capture=True).stdout
    return [s.get("SnapshotName", "") for s in plistlib.loads(out.encode()).get("Snapshots", [])]


def read_firmlinks(root: Path) -> set[str]:
    fl_file = root / "usr/share/firmlinks"
    out: set[str] = set()
    if not fl_file.is_file():
        return out
    for raw in fl_file.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        src = line.split("\t", 1)[0].strip().lstrip("/")
        if src:
            out.add(src)
    return out


def same_file_metadata(s_st: os.stat_result, d_st: os.stat_result) -> bool:
    return (
        stat.S_IFMT(s_st.st_mode) == stat.S_IFMT(d_st.st_mode)
        and stat.S_IMODE(s_st.st_mode) == stat.S_IMODE(d_st.st_mode)
        and s_st.st_size == d_st.st_size
        and s_st.st_mtime_ns == d_st.st_mtime_ns
        and s_st.st_uid == d_st.st_uid
        and s_st.st_gid == d_st.st_gid
        and (getattr(s_st, "st_flags", 0) & ~STRIP_FLAGS_MASK) == (getattr(d_st, "st_flags", 0) & ~STRIP_FLAGS_MASK)
    )


def sync_os_tree(src_root: Path, dst_root: Path, firmlinks: set[str]) -> dict[str, int]:
    """Firmlink-safe incremental sync from mounted OS.dmg to live System volume."""
    ancestors: set[str] = set()
    for fl in firmlinks:
        parts = Path(fl).parts
        for i in range(1, len(parts)):
            ancestors.add(str(Path(*parts[:i])))

    stats = {"dirs": 0, "copied": 0, "skipped": 0, "hardlinked": 0, "symlinks": 0, "deleted": 0}
    hardlink_map: dict[tuple[int, int], str] = {}
    dir_meta_queue: list[tuple[str, str]] = []
    t0 = time.monotonic()

    def walk_sync(rel: str) -> None:
        src_dir = src_root / rel if rel else src_root
        dst_dir = dst_root / rel if rel else dst_root

        src_entries: dict[str, os.DirEntry] = {}
        for e in os.scandir(src_dir):
            if not rel and e.name in SKIP_ROOT_NAMES:
                continue
            src_entries[e.name] = e

        dst_entries: dict[str, os.DirEntry] = {}
        for e in os.scandir(dst_dir):
            if not rel and e.name in SKIP_ROOT_NAMES:
                continue
            dst_entries[e.name] = e

        # 1. Remove entries in dst that do not exist in src (never deleting firmlinks or their ancestors)
        for name, de in dst_entries.items():
            child_rel = f"{rel}/{name}" if rel else name
            if child_rel in firmlinks or child_rel in ancestors:
                continue
            if name not in src_entries:
                force_remove(de.path)
                stats["deleted"] += 1

        # 2. Sync entries from src -> dst
        for name, se in src_entries.items():
            child_rel = f"{rel}/{name}" if rel else name
            if child_rel in firmlinks:
                continue
            src_p = se.path
            dst_p = os.path.join(str(dst_dir), name)
            s_st = os.lstat(src_p)
            s_type = stat.S_IFMT(s_st.st_mode)
            d_st = os.lstat(dst_p) if name in dst_entries else None

            if s_type == stat.S_IFDIR:
                if d_st is not None and not stat.S_ISDIR(d_st.st_mode):
                    force_remove(dst_p)
                    d_st = None
                if d_st is None:
                    os.mkdir(dst_p, stat.S_IMODE(s_st.st_mode))
                else:
                    clear_flags(dst_p)
                stats["dirs"] += 1
                walk_sync(child_rel)
                dir_meta_queue.append((src_p, dst_p))
            elif s_type == stat.S_IFLNK:
                target = os.readlink(src_p)
                if d_st is not None and stat.S_ISLNK(d_st.st_mode):
                    if os.readlink(dst_p) == target and d_st.st_uid == s_st.st_uid and d_st.st_gid == s_st.st_gid:
                        stats["skipped"] += 1
                        continue
                if d_st is not None:
                    force_remove(dst_p)
                os.symlink(target, dst_p)
                os.lchown(dst_p, s_st.st_uid, s_st.st_gid)
                os.utime(dst_p, ns=(s_st.st_atime_ns, s_st.st_mtime_ns), follow_symlinks=False)
                stats["symlinks"] += 1
            elif s_type == stat.S_IFREG:
                if s_st.st_nlink > 1:
                    hkey = (s_st.st_dev, s_st.st_ino)
                    existing_dst = hardlink_map.get(hkey)
                    if existing_dst is not None:
                        if d_st is not None:
                            e_st = os.lstat(existing_dst)
                            if d_st.st_dev == e_st.st_dev and d_st.st_ino == e_st.st_ino:
                                stats["skipped"] += 1
                                continue
                            force_remove(dst_p)
                        os.link(existing_dst, dst_p)
                        stats["hardlinked"] += 1
                        continue
                    hardlink_map[hkey] = dst_p

                if d_st is not None and same_file_metadata(s_st, d_st):
                    stats["skipped"] += 1
                    continue
                if d_st is not None and stat.S_ISDIR(d_st.st_mode):
                    force_remove(dst_p)
                copy_entry(src_p, dst_p)
                stats["copied"] += 1
                # A chown after the mode clears setuid and setgid: sudo, login, ps and top then stop working for users
                if s_st.st_mode & (stat.S_ISUID | stat.S_ISGID):
                    got = stat.S_IMODE(os.lstat(dst_p).st_mode)
                    if got != stat.S_IMODE(s_st.st_mode):
                        raise RuntimeError(f"{dst_p}: mode {got:o} after the copy, OS.dmg has {stat.S_IMODE(s_st.st_mode):o}")
                if stats["copied"] % 5000 == 0:
                    elapsed = time.monotonic() - t0
                    print(
                        f"  [sync] {elapsed:5.1f}s: copied={stats['copied']} skipped={stats['skipped']} "
                        f"deleted={stats['deleted']} symlinks={stats['symlinks']}",
                        flush=True,
                    )
            else:
                # Special nodes (rare on System volume)
                if d_st is not None:
                    force_remove(dst_p)
                copy_entry(src_p, dst_p)
                stats["copied"] += 1

    walk_sync("")

    # Apply directory metadata bottom-up so mtimes and flags match OS.dmg
    for src_p, dst_p in dir_meta_queue:
        copy_entry(src_p, dst_p, COPYFILE_METADATA | COPYFILE_NOFOLLOW)

    elapsed = time.monotonic() - t0
    print(
        f"  [sync done in {elapsed:.1f}s] dirs={stats['dirs']} copied={stats['copied']} "
        f"skipped={stats['skipped']} hardlinked={stats['hardlinked']} symlinks={stats['symlinks']} "
        f"deleted={stats['deleted']}",
        flush=True,
    )
    return stats


def populate_cryptex_volume(cryptex_uuid: str, cx_os_root: Path, cx_app_root: Path, tmp_dir: Path) -> None:
    info = diskutil_info(cryptex_uuid)
    dev = info.get("DeviceNode", "")
    cur_mp = info.get("MountPoint", "")
    if not dev:
        raise RuntimeError(f"Cryptex volume UUID {cryptex_uuid} not found")
    if cur_mp == "/System/Volumes/Preboot/Cryptexes":
        raise RuntimeError(f"{dev} ({cryptex_uuid}) is the running slot's cryptex volume")
    if cur_mp:
        run(["diskutil", "unmount", dev])

    cx_dst = tmp_dir / "cryptex-dst"
    cx_dst.mkdir(parents=True, exist_ok=True)
    run(["mount", "-t", "apfs", "-o", "rw,nobrowse", dev, str(cx_dst)])
    try:
        for entry in os.scandir(cx_dst):  # the slot's previous build
            if entry.name not in SKIP_ROOT_NAMES:
                force_remove(entry.path)
        print(f"  [cryptex vol] copying the OS and App cryptexes -> {dev}...", flush=True)
        fill_cryptex_volume(cx_dst, cx_os_root, cx_app_root)
        run(["sync"])
    finally:
        run(["umount", str(cx_dst)])


def main() -> int:
    if os.geteuid() != 0:
        sys.exit("xnu-stage-slot.py: must run as root inside the macOS guest")

    p = argparse.ArgumentParser(description="Stage a macOS build into the inactive A/B slot of the running guest")
    p.add_argument("--slot", required=True, choices=["A", "B", "a", "b"])
    p.add_argument("--build", required=True, help="Target macOS build string (e.g. 26B131)")
    p.add_argument("--cryptex-uuid", required=True, help="Target slot Cryptex-<SLOT> APFS volume UUID")
    p.add_argument("--os-dmg", required=True, help="Path to the decrypted OS root .dmg")
    p.add_argument("--cryptex-os-dmg", required=True, help="Path to the decrypted Cryptex1 SystemOS .dmg")
    p.add_argument("--cryptex-app-dmg", required=True, help="Path to the decrypted Cryptex1 AppOS .dmg")
    p.add_argument("--booted-snapshot", required=True,
                   help="The snapshot the guest runs from (the booted slot's SNAPSHOT in slots.conf)")
    p.add_argument("--old-snapshot", default="", help="Previous snapshot of this inactive slot to delete after staging")
    args = p.parse_args()

    slot = args.slot.upper()
    snap_name = f"com.apple.os.update-xnulinux-{slot}-{args.build}"
    sys_dev = live_system_device()
    # diskutil lists a volume's snapshots only by a mount point; / is the booted snapshot of the System volume
    if args.booted_snapshot not in snapshot_names("/"):
        sys.exit(f"xnu-stage-slot.py: {sys_dev} has no snapshot {args.booted_snapshot} (the booted one)")
    if snap_name == args.booted_snapshot:
        sys.exit(f"xnu-stage-slot.py: {snap_name} is the snapshot the guest runs from")
    if args.old_snapshot == args.booted_snapshot:
        sys.exit(f"xnu-stage-slot.py: --old-snapshot {args.old_snapshot} is the snapshot the guest runs from")

    print(f"Staging Slot {slot} (build {args.build}, snapshot {snap_name}) on {sys_dev}, running from "
          f"{args.booted_snapshot}", flush=True)

    tmp_dir = Path(tempfile.mkdtemp(prefix=f"xnu-stage-{slot}-"))
    attached_devs: list[str] = []
    sysrw_mounted = False
    sysrw = tmp_dir / "sysrw"
    try:
        os_dmg = Path(args.os_dmg)
        cx_os_dmg = Path(args.cryptex_os_dmg)
        cx_app_dmg = Path(args.cryptex_app_dmg)

        os_mp = tmp_dir / "os_src"
        cx_os_mp = tmp_dir / "cx_os_src"
        cx_app_mp = tmp_dir / "cx_app_src"

        print("  [attach] attaching OS, Cryptex OS, and Cryptex App DMGs read-only...", flush=True)
        attached_devs.append(attach_dmg(os_dmg, os_mp))
        attached_devs.append(attach_dmg(cx_os_dmg, cx_os_mp))
        attached_devs.append(attach_dmg(cx_app_dmg, cx_app_mp))

        # Verify OS.dmg SystemVersion.plist matches --build
        sv_path = os_mp / "System/Library/CoreServices/SystemVersion.plist"
        sv = plistlib.loads(sv_path.read_bytes())
        dmg_ver = sv.get("ProductVersion", "")
        dmg_bld = sv.get("ProductBuildVersion", "")
        print(f"  [verify] OS.dmg is macOS {dmg_ver} ({dmg_bld})", flush=True)
        if dmg_bld != args.build:
            raise RuntimeError(f"OS.dmg build mismatch: expected {args.build}, got {dmg_bld}")

        # Wait briefly if guest just booted (<35s uptime) so one-time boot-time MobileSoftwareUpdate
        # probe finishes before we mount live disk3s1 (otherwise it may force-unmount our staging mount).
        bt_out = subprocess.check_output(["sysctl", "-n", "kern.boottime"], text=True)
        # "{ sec = 1797331200, usec = 0 } ..."
        sec_str = bt_out.split("sec =", 1)[1].split(",", 1)[0].strip()
        up_s = time.time() - int(sec_str)
        if 0 <= up_s < 35:
            wait_s = int(36 - up_s)
            print(f"  [wait] guest uptime is {up_s:.0f}s; waiting {wait_s}s for boot-time MSU probe to finish...", flush=True)
            time.sleep(wait_s)

        # Mount live System volume read-write (retry briefly if early-boot MobileSoftwareUpdate momentarily touches it)
        sysrw.mkdir(parents=True, exist_ok=True)
        for attempt in range(1, 11):
            mres = subprocess.run(["mount", "-t", "apfs", "-o", "rw,nobrowse", sys_dev, str(sysrw)], capture_output=True, text=True)
            if mres.returncode == 0:
                break
            if attempt == 10:
                raise RuntimeError(f"Failed to mount {sys_dev} at {sysrw}: {mres.stderr.strip()}")
            print(f"  [mount retry {attempt}/10] {sys_dev} busy ({mres.stderr.strip()}); waiting 3s...", flush=True)
            time.sleep(3)
        sysrw_mounted = True

        # Record firmlink inodes before sync
        fl_existing = read_firmlinks(sysrw)
        fl_new = read_firmlinks(os_mp)
        all_fl = fl_existing | fl_new
        fl_inodes: dict[str, int] = {}
        for fl in sorted(fl_existing):
            p_fl = sysrw / fl
            if p_fl.exists():
                fl_inodes[fl] = os.lstat(p_fl).st_ino
        added_fl = fl_new - fl_existing
        if added_fl:
            # a firmlink is made only when a volume is created (asr, the installer); a copy cannot set SF_FIRMLINK
            raise RuntimeError(f"macOS {args.build} has firmlinks the System volume lacks, which staging cannot make: "
                               f"{', '.join('/' + f for f in sorted(added_fl))} (make a new disk: xnulinux-mkimage)")
        print(f"  [firmlinks] protecting {len(fl_inodes)} existing firmlink inodes", flush=True)

        # Incremental sync OS.dmg -> live System volume
        sync_os_tree(os_mp, sysrw, all_fl)

        # Verify every protected firmlink kept its exact original inode
        for fl, orig_ino in fl_inodes.items():
            cur_ino = os.lstat(sysrw / fl).st_ino
            if cur_ino != orig_ino:
                raise RuntimeError(f"Firmlink inode changed for /{fl}: {orig_ino} -> {cur_ino}!")
        print(f"  [firmlinks] verified all {len(fl_inodes)} firmlink inodes intact", flush=True)

        merge_os_cryptex(cx_os_mp, sysrw)
        # loginwindow and the Dock link it at its install name, which only the merge provides (mk-macvm-disk.sh)
        lss = sysrw / "usr/lib/libLaunchServicesSupport.dylib"
        if not os.path.lexists(lss):
            raise RuntimeError(f"{lss} is missing after the OS cryptex merge: the slot would not reach the desktop")
        sv_after = plistlib.loads((sysrw / "System/Library/CoreServices/SystemVersion.plist").read_bytes())
        if sv_after.get("ProductBuildVersion") != args.build:
            raise RuntimeError(f"SystemVersion.plist mismatch after sync: {sv_after}")

        run(["sync"])

        # Disable MobileSoftwareUpdate.CleanupPreparePathService so macOS does not revert disk3s1
        # and delete the inactive A/B slot's com.apple.os.update-xnulinux-* snapshot on boot.
        run(["launchctl", "disable", "system/com.apple.MobileSoftwareUpdate.CleanupPreparePathService"])

        # If a stale snapshot with this exact name exists (e.g. retry), delete it first (while sysrw is mounted)
        snaps_pl = plistlib.loads(subprocess.run(["diskutil", "apfs", "listSnapshots", str(sysrw), "-plist"], check=True, capture_output=True).stdout)
        for s in snaps_pl.get("Snapshots", []):
            if s.get("SnapshotName") == snap_name:
                print(f"  [snapshot] removing previous {snap_name} before recreating...", flush=True)
                run(["diskutil", "apfs", "deleteSnapshot", str(sysrw), "-name", snap_name])

        # Create non-purgeable APFS snapshot
        print(f"  [snapshot] creating {snap_name} on {sysrw}...", flush=True)
        run([XNU_APFS, "snapshot", str(sysrw), snap_name])
        run(["sync"])

        # Verify snapshot exists and is Purgeable: No
        snaps_after = plistlib.loads(subprocess.run(["diskutil", "apfs", "listSnapshots", str(sysrw), "-plist"], check=True, capture_output=True).stdout)
        found = [s for s in snaps_after.get("Snapshots", []) if s.get("SnapshotName") == snap_name]
        if not found:
            raise RuntimeError(f"Snapshot {snap_name} not found after creation!")
        if found[0].get("Purgeable", True):
            raise RuntimeError(f"Snapshot {snap_name} unexpectedly marked Purgeable=True!")
        print(f"  [snapshot] verified {snap_name} (XID={found[0].get('SnapshotXID')}, Purgeable=No)", flush=True)

        # Reclaim old inactive slot's snapshot while sysrw is still mounted (diskutil requires a mount point)
        if args.old_snapshot and args.old_snapshot != snap_name:
            exists_old = any(s.get("SnapshotName") == args.old_snapshot for s in snaps_after.get("Snapshots", []))
            if exists_old:
                print(f"  [gc] deleting old inactive slot snapshot {args.old_snapshot}...", flush=True)
                run(["diskutil", "apfs", "deleteSnapshot", str(sysrw), "-name", args.old_snapshot])

        # Unmount live System volume
        run(["umount", str(sysrw)])
        sysrw_mounted = False

        # Populate dedicated Cryptex-<SLOT> volume
        populate_cryptex_volume(args.cryptex_uuid, cx_os_mp, cx_app_mp, tmp_dir)

        print(f"SUCCESS: Slot {slot} staged for macOS {dmg_ver} ({args.build}) -> {snap_name}", flush=True)
        return 0
    finally:
        if sysrw_mounted:
            run(["umount", str(sysrw)])
        for dev in reversed(attached_devs):
            detach_dmg(dev)
        remove_mountpoints(tmp_dir)


if __name__ == "__main__":
    raise SystemExit(main())
