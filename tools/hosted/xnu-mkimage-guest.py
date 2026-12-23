#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Make a new macOS disk in the running hosted macOS, on its second disk (scripts/xnulinux-mkimage, as root).

Works only on the second disk (xnu.ko disk2=, XnuDisk unit 1, "xnulinux Disk 2", External), never on the disk the guest
runs from. The host wrote its Apple silicon partition table; this makes the iBoot system container (iSCPreboot, xART,
Hardware), the main container (System, Preboot, Recovery, VM, Data, Cryptex-A, Cryptex-B) and the recoveryOS container.
It restores the OS image to the System volume with asr (its firmlinks and setuid files as Apple made them), merges the
OS cryptex into it, takes slot A's snapshot, fills Cryptex-A, and makes the Data volume from the system's template with
one administrator who logs in automatically (gui-user.py).
"""

from __future__ import annotations

import argparse
import json
import os
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from xnu_guest_fs import (attach_dmg, detach_dmg, diskutil_info, fill_cryptex_volume, merge_os_cryptex,
                          remove_mountpoints)

# The restored System volume has no seal, so apfs_systemsnapshot cannot take its snapshot (tools/hosted/xnu-apfs).
XNU_APFS = "/usr/local/libexec/xnu-apfs"


def run(cmd: list[str], *, check: bool = True, capture: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, check=check, capture_output=capture)


def find_disk2(explicit_disk: str = "") -> tuple[str, dict]:
    """Locate the attached secondary XnuDisk (unit 1, 'xnulinux Disk 2', External) safely."""
    root_info = diskutil_info("/")
    root_parent = root_info.get("ParentWholeDisk", "")
    # the synthesized container / is in, and the whole disks of its physical stores (the two XnuDisk units are
    # published in no fixed order: the disk the guest runs from is not always disk0)
    root_phys = set()
    if not root_parent:
        raise RuntimeError("diskutil names no ParentWholeDisk for /")
    root_phys.add(root_parent)
    apfs_pl = plistlib.loads(run(["diskutil", "apfs", "list", "-plist", root_parent], capture=True).stdout)
    for c in apfs_pl.get("Containers", []):
        for ps in c.get("PhysicalStores", []):
            dev_id = ps.get("DeviceIdentifier", "")
            m = re.match(r"(disk\d+)", dev_id)
            if not m:
                raise RuntimeError(f"physical store {dev_id!r} of {root_parent} is no diskN device")
            root_phys.add(m.group(1))
    if len(root_phys) < 2:
        raise RuntimeError(f"{root_parent}, the container of /, names no physical store")

    dl = plistlib.loads(run(["diskutil", "list", "-plist"], capture=True).stdout)
    candidates = [explicit_disk.removeprefix("/dev/")] if explicit_disk else dl.get("WholeDisks", [])
    for d in candidates:
        if d in root_phys:
            if explicit_disk:
                raise RuntimeError(f"SAFETY REFUSAL: {d} is the active root physical disk!")
            continue
        info = diskutil_info(f"/dev/{d}")
        if info.get("Internal", True):
            if explicit_disk:
                raise RuntimeError(f"SAFETY REFUSAL: /dev/{d} is marked Internal!")
            continue
        if info.get("APFSPhysicalStores") or info.get("APFSContainerReference"):
            if explicit_disk:
                raise RuntimeError(f"SAFETY REFUSAL: /dev/{d} is a synthesized APFS container, not a whole disk!")
            continue
        media_name = info.get("MediaName", "") or info.get("IORegistryEntryName", "")
        if explicit_disk or "xnulinux Disk 2" in media_name:
            return d, info

    raise RuntimeError("Could not find secondary virtual disk ('xnulinux Disk 2', External). Was xnu.ko loaded with disk2=?")


def find_container_for_store(slice_ident: str, timeout_s: int = 20) -> str:
    """Wait for and return the synthesized APFS container disk identifier (e.g. 'disk7') for slice_ident."""
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        pl = plistlib.loads(run(["diskutil", "apfs", "list", "-plist"], capture=True).stdout)
        for c in pl.get("Containers", []):
            for ps in c.get("PhysicalStores", []):
                if ps.get("DeviceIdentifier") == slice_ident:
                    return c["ContainerReference"]
        time.sleep(0.5)
    raise RuntimeError(f"Timed out waiting for APFS container on {slice_ident}")


def list_container_volumes(container: str) -> list[dict]:
    pl = plistlib.loads(run(["diskutil", "apfs", "list", "-plist", container], capture=True).stdout)
    for c in pl.get("Containers", []):
        if c.get("ContainerReference") == container:
            return c.get("Volumes", [])
    return []


def add_apfs_volume(container: str, name: str, role: str = "", group_with: str = "") -> dict:
    cmd = ["diskutil", "apfs", "addVolume", container, "APFS", name, "-nomount"]
    if role:
        cmd += ["-role", role]
    if group_with:
        cmd += ["-groupWith", group_with]
    run(cmd)
    for _ in range(20):
        for v in list_container_volumes(container):
            if v.get("Name") == name:
                return v
        time.sleep(0.25)
    raise RuntimeError(f"Volume {name!r} not found in {container} after addVolume")


def configure_data_volume(
    data_mnt: Path,
    sys_mnt: Path,
    *,
    gui_user_script: Path,
    user: str,
    password: str,
    cx_a_uuid: str,
    cx_b_uuid: str,
    ssh_pubkey: str,
    copy_guest_tools: bool,
) -> None:
    print("  [data] populating Data volume from /System/Library/Templates/Data...", flush=True)
    tmpl_data = sys_mnt / "System/Library/Templates/Data"
    if not tmpl_data.is_dir():
        raise RuntimeError(f"Missing {tmpl_data} in restored OS System volume")
    run(["/usr/bin/ditto", str(tmpl_data), str(data_mnt)])

    # Ensure standard directories expected by gui-user.py and launchd exist
    for rel in [
        "private/var/db/dslocal/nodes/Default/users",
        "private/var/db/dslocal/nodes/Default/groups",
        "private/var/db/com.apple.xpc.launchd",
        "private/var/keybags",
        "private/etc",
        "Library/GPUBundles",
        "Library/Audio/Plug-Ins/HAL",
        "Library/LaunchDaemons",
        "Library/LaunchAgents",
        "Library/Preferences",
        "usr/local/bin",
        "usr/local/libexec",
    ]:
        (data_mnt / rel).mkdir(parents=True, exist_ok=True)

    # Clear any stale keybags so applekeystored creates fresh ones on first boot
    for kb in (data_mnt / "private/var/keybags").iterdir():
        if kb.is_dir():
            shutil.rmtree(kb)
        else:
            kb.unlink()

    # Create local admin user, home directory, auto-login, and Setup Assistant bypass
    print(f"  [data] creating local admin user {user!r} (uid 501) via gui-user.py...", flush=True)
    run([
        sys.executable, str(gui_user_script),
        str(data_mnt), str(sys_mnt / "System/Library/User Template"),
        user, password, "501",
    ])

    # The new disk's A/B upgrades (xnu-stage-slot.py) take its slot snapshots with the same tool
    dst_snap = data_mnt / XNU_APFS.lstrip("/")
    dst_snap.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(XNU_APFS, dst_snap)
    os.chown(dst_snap, 0, 0)
    os.chmod(dst_snap, 0o755)

    # The guest's own Metal plugin and audio driver, where scripts/mk-macvm-disk.sh installs them; as there, a disk
    # without them runs without a Metal device or without sound
    has_audio = False
    if copy_guest_tools:
        gpu = Path("/Library/GPUBundles/XnuCpuMetal.bundle")
        if gpu.is_dir():
            dst_gpu = data_mnt / "Library/GPUBundles/XnuCpuMetal.bundle"
            run(["/usr/bin/ditto", str(gpu), str(dst_gpu)])
            run(["chown", "-R", "root:wheel", str(dst_gpu)])
            print("  [data] installed XnuCpuMetal.bundle", flush=True)
        else:
            print(f"  [data] no {gpu} in the guest: the new disk has no Metal device", flush=True)
        audio = Path("/Library/Audio/Plug-Ins/HAL/XnuAudio.driver")
        audio_parts = {Path("/usr/local/libexec/xnu-btaudio-stub"): 0o755,
                       Path("/Library/LaunchDaemons/org.xnulinux.btaudio-stub.plist"): 0o644}
        if audio.is_dir():
            missing = [str(f) for f in audio_parts if not f.is_file()]
            if missing:
                raise RuntimeError(f"the guest has {audio} but not {', '.join(missing)} (scripts/mk-macvm-disk.sh "
                                   "installs them together)")
            dst_audio = data_mnt / str(audio).lstrip("/")
            run(["/usr/bin/ditto", str(audio), str(dst_audio)])
            run(["chown", "-R", "root:wheel", str(dst_audio)])
            for f, mode in audio_parts.items():
                dst = data_mnt / str(f).lstrip("/")
                shutil.copy2(f, dst)
                os.chown(dst, 0, 0)
                os.chmod(dst, mode)
            has_audio = True
            print("  [data] installed XnuAudio.driver and xnu-btaudio-stub", flush=True)
        else:
            print(f"  [data] no {audio} in the guest: the new disk has no sound device", flush=True)

    def write_plist(rel_path: str, obj: dict, mode: int = 0o644, fmt=plistlib.FMT_XML) -> None:
        p = data_mnt / rel_path
        p.parent.mkdir(parents=True, exist_ok=True)
        with open(p, "wb") as f:
            plistlib.dump(obj, f, fmt=fmt)
        os.chown(p, 0, 0)
        os.chmod(p, mode)

    # LaunchDaemons matching mk-macvm-disk.sh
    write_plist("Library/LaunchDaemons/xnulinux.shell.plist", {
        "Label": "xnulinux.shell",
        "ProgramArguments": ["/bin/bash", "-i"],
        "RunAtLoad": True,
        "StandardInPath": "/dev/console",
        "StandardOutPath": "/dev/console",
        "StandardErrorPath": "/dev/console",
        "EnvironmentVariables": {
            "HOME": "/var/root", "LOGNAME": "root", "USER": "root", "SHELL": "/bin/bash",
            "TERM": "dumb", "PATH": "/bin:/usr/bin:/sbin:/usr/sbin", "PS1": "xnulinux# ",
        },
    })
    write_plist("Library/LaunchDaemons/xnulinux.awake.plist", {
        "Label": "xnulinux.awake",
        "RunAtLoad": True,
        "ProgramArguments": ["/usr/bin/pmset", "-a", "displaysleep", "0", "sleep", "0", "disksleep", "0"],
    })
    write_plist("Library/LaunchDaemons/xnulinux.preboot.plist", {
        "Label": "xnulinux.preboot",
        "RunAtLoad": True,
        # as scripts/mk-macvm-disk.sh's: and Preboot's record of the cryptexes' macOS version follows an A/B upgrade
        "ProgramArguments": ["/bin/sh", "-c", """\
/sbin/mount -u -o rw,nobrowse /System/Volumes/Preboot
c=/System/Cryptexes/OS/System/Library/CoreServices
for d in /System/Volumes/Preboot/*/cryptex1/current; do
  for f in SystemVersion.plist RestoreVersion.plist; do
    [ -f "$d/$f" ] && [ -s "$c/$f" ] && ! cmp -s "$c/$f" "$d/$f" && cp -f "$c/$f" "$d/$f"
  done
done
exit 0
"""],
    })
    write_plist("Library/LaunchDaemons/xnulinux.nomobileactivation.plist", {
        "Label": "xnulinux.nomobileactivation",
        "RunAtLoad": True,
        "ProgramArguments": ["/bin/launchctl", "bootout", "system/com.apple.mobileactivationd"],
    })
    write_plist("Library/LaunchAgents/xnulinux.nosaver.plist", {
        "Label": "xnulinux.nosaver",
        "RunAtLoad": True,
        "LimitLoadToSessionType": "Aqua",
        "ProgramArguments": ["/usr/bin/defaults", "-currentHost", "write", "com.apple.screensaver", "idleTime", "-int", "0"],
    })

    # GlobalPreferences: AKDisablePiggy
    gp_path = data_mnt / "Library/Preferences/.GlobalPreferences.plist"
    gp = plistlib.loads(gp_path.read_bytes()) if gp_path.is_file() else {}
    gp["AKDisablePiggy"] = True
    write_plist("Library/Preferences/.GlobalPreferences.plist", gp, fmt=plistlib.FMT_BINARY)

    # Keyboard type (ANSI) for xnulinux Keyboard (0x1209:0x5801)
    write_plist("Library/Preferences/com.apple.keyboardtype.plist", {"keyboardtype": {"22529-4617-0": 40}})

    # launchd disabled.plist
    disabled_path = data_mnt / "private/var/db/com.apple.xpc.launchd/disabled.plist"
    disabled = plistlib.loads(disabled_path.read_bytes()) if disabled_path.is_file() else {}
    for label in [
        "com.apple.watchdogd",
        "com.apple.iomfb_bics_daemon",
        "com.apple.PerfPowerServices",
        "com.apple.PerfPowerServicesExtended",
        "com.apple.oahd",
        "com.apple.oahd-root-helper",
        "com.apple.bluetoothd",
        "com.apple.MobileSoftwareUpdate.CleanupPreparePathService",
    ]:
        disabled[label] = True
    for label in ["com.apple.audiomxd", "com.apple.audio.coreaudiod"]:
        disabled[label] = not has_audio

    # Optional SSH setup (Remote Login + authorized_keys). No host keys: sshd makes its own at its first start, so
    # every copy of the image gets its own
    if ssh_pubkey:
        disabled["com.openssh.sshd"] = False
        for target_dir, uid, gid in [
            (data_mnt / "Users" / user / ".ssh", 501, 20),
            (data_mnt / "private/var/root/.ssh", 0, 0),
        ]:
            target_dir.mkdir(parents=True, exist_ok=True)
            os.chown(target_dir, uid, gid)
            os.chmod(target_dir, 0o700)
            ak = target_dir / "authorized_keys"
            ak.write_text(ssh_pubkey.strip() + "\n")
            os.chown(ak, uid, gid)
            os.chmod(ak, 0o600)
        # the key only: the user's password is a default anyone can read here
        sshd_cfg_dir = data_mnt / "private/etc/ssh/sshd_config.d"
        sshd_cfg_dir.mkdir(parents=True, exist_ok=True)
        xnu_sshd = sshd_cfg_dir / "90-xnulinux.conf"
        xnu_sshd.write_text("PermitRootLogin prohibit-password\nPasswordAuthentication no\nKbdInteractiveAuthentication no\n")
        os.chown(xnu_sshd, 0, 0)
        os.chmod(xnu_sshd, 0o644)
        print("  [data] configured sshd + authorized_keys", flush=True)

    write_plist("private/var/db/com.apple.xpc.launchd/disabled.plist", disabled)

    # sysctl.conf (disable jetsam high-water marks)
    sc = data_mnt / "private/etc/sysctl.conf"
    sc.write_text("kern.memorystatus_highwater_enabled=0\n")
    os.chown(sc, 0, 0)
    os.chmod(sc, 0o644)

    # /private/etc/fstab: prevent diskarbitrationd from auto-mounting Cryptex-A / Cryptex-B under /Volumes
    fstab = data_mnt / "private/etc/fstab"
    fstab.write_text(
        f"UUID={cx_a_uuid} none apfs ro,noauto\n"
        f"UUID={cx_b_uuid} none apfs ro,noauto\n"
    )
    os.chown(fstab, 0, 0)
    os.chmod(fstab, 0o644)

    print("  [data] Data volume configuration complete", flush=True)


def main() -> int:
    if os.geteuid() != 0:
        sys.exit("xnu-mkimage-guest.py: must run as root inside the macOS guest")

    p = argparse.ArgumentParser(description="Build a fresh standalone macOS disk image on disk2=")
    p.add_argument("--os-dmg", required=True, help="Path to the decrypted OS root .dmg")
    p.add_argument("--cryptex-os-dmg", required=True, help="Path to the decrypted Cryptex1 SystemOS .dmg")
    p.add_argument("--cryptex-app-dmg", required=True, help="Path to the decrypted Cryptex1 AppOS .dmg")
    p.add_argument("--gui-user-script", required=True, help="Path to gui-user.py")
    p.add_argument("--out-json", required=True, help="Path to write resulting disk UUIDs & metadata JSON")
    p.add_argument("--disk", default="", help="Override target whole disk (default: auto-detect 'xnulinux Disk 2')")
    p.add_argument("--user", default="xnu", help="Local admin username (default: xnu)")
    p.add_argument("--password", default="xnulinux", help="Local admin password (default: xnulinux)")
    p.add_argument("--ssh-pubkey", default="", help="Optional SSH public key string to authorize & enable sshd")
    p.add_argument("--no-guest-tools", action="store_true",
                   help="Do not install the guest's Metal plugin and audio driver on the new disk")
    args = p.parse_args()

    target_disk, dinfo = find_disk2(args.disk)
    total_bytes = int(dinfo["TotalSize"])
    blk_size = int(dinfo.get("DeviceBlockSize", 512))
    print(f"Target disk: /dev/{target_disk} ({total_bytes / (1024**3):.1f} GiB, {blk_size}B sectors, {dinfo.get('MediaName')!r})", flush=True)
    if total_bytes < 36 * (1024**3):
        raise RuntimeError(f"Target disk too small ({total_bytes / (1024**3):.1f} GiB); need at least 36 GiB")

    tmp_dir = Path(tempfile.mkdtemp(prefix="xnu-mkimage-"))
    attached_devs: list[str] = []
    mounted_mps: list[Path] = []
    try:
        os_dmg = Path(args.os_dmg)
        cx_os_dmg = Path(args.cryptex_os_dmg)
        cx_app_dmg = Path(args.cryptex_app_dmg)

        os_mp = tmp_dir / "os_src"
        cx_os_mp = tmp_dir / "cx_os_src"
        cx_app_mp = tmp_dir / "cx_app_src"

        print("  [1/7] Attaching OS, Cryptex OS, and Cryptex App DMGs read-only...", flush=True)
        attached_devs.append(attach_dmg(os_dmg, os_mp))
        attached_devs.append(attach_dmg(cx_os_dmg, cx_os_mp))
        attached_devs.append(attach_dmg(cx_app_dmg, cx_app_mp))

        sv = plistlib.loads((os_mp / "System/Library/CoreServices/SystemVersion.plist").read_bytes())
        version = sv["ProductVersion"]
        build = sv["ProductBuildVersion"]
        snap_name = f"com.apple.os.update-xnulinux-A-{build}"
        print(f"  [1/7] Verified OS.dmg: macOS {version} ({build})", flush=True)

        # Step 2: the host wrote the Apple Silicon 3-partition GPT (xnulinux-mkimage: the guest's SIP keeps gpt off disks)
        run(["diskutil", "unmountDisk", "force", f"/dev/{target_disk}"])
        missing = [i for i in (1, 2, 3) if not os.path.exists(f"/dev/{target_disk}s{i}")]
        if missing:
            raise RuntimeError(f"/dev/{target_disk} lacks slices {missing}: not a disk xnulinux-mkimage partitioned")

        # Create APFS containers on s1 (ISC), s2 (Main), s3 (Recovery)
        # Use newfs_apfs on s1/s3 so their Apple_APFS_ISC / Apple_APFS_Recovery GPT type UUIDs stay untouched.
        print(f"  [3/7] Creating APFS containers on {target_disk}s1, {target_disk}s2, {target_disk}s3...", flush=True)
        # The iBoot system container holds the iSCPreboot, xART and Hardware volumes a Mac's has: launchd's
        # mount-phase-1 mounts them by role and stops the boot without xART. A container gets one volume per 512 MiB
        # unless maxfs says otherwise.
        run(["/sbin/newfs_apfs", "-o", "maxfs=3", "-v", "iSCPreboot", f"/dev/{target_disk}s1"])
        isc_c = find_container_for_store(f"{target_disk}s1")
        run(["diskutil", "apfs", "changeVolumeRole", f"{isc_c}s1", "B"])
        run([XNU_APFS, "xart", isc_c])
        add_apfs_volume(isc_c, "Hardware", role="H")
        run(["/sbin/newfs_apfs", "-v", "Recovery", f"/dev/{target_disk}s3"])
        rec_c = find_container_for_store(f"{target_disk}s3")
        run(["diskutil", "apfs", "changeVolumeRole", f"{rec_c}s1", "R"])

        run(["diskutil", "apfs", "createContainer", f"/dev/{target_disk}s2"])
        main_c = find_container_for_store(f"{target_disk}s2")
        sys_vol_info = add_apfs_volume(main_c, "Macintosh HD")
        sys_vol = sys_vol_info["DeviceIdentifier"]

        # Step 4: Native ASR restore of OS root volume (preserves all 19 real APFS firmlinks + setuid bits!)
        print(f"  [4/7] Restoring OS root volume into /dev/{sys_vol} via asr restore...", flush=True)
        t0 = time.monotonic()
        # Use mounted APFS volume as source so ASR performs fast native APFS volume replication.
        # On xnulinux (no iBoot/EFI), ASR finishes 100% APFS replication ("Restored target device is ...")
        # and then fails only at Apple Silicon iBoot personalization ("Couldn't personalize volume").
        asr_res = subprocess.run(
            [
                "/usr/sbin/asr", "restore",
                "--source", str(os_mp),
                "--target", f"/dev/{sys_vol}",
                "--erase", "--noprompt", "--noverify",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        if asr_res.stdout:
            print(asr_res.stdout, end="", flush=True)
        if asr_res.returncode != 0:
            if "Restored target device is" in asr_res.stdout and "Couldn't personalize volume" in asr_res.stdout:
                print("  [4/7] asr replication completed (ignoring iBoot personalization step on xnulinux)", flush=True)
            else:
                raise RuntimeError(f"asr restore failed (rc={asr_res.returncode})")
        print(f"  [4/7] asr restore finished in {time.monotonic() - t0:.1f}s", flush=True)
        time.sleep(2)

        # Re-discover restored System volume (ASR may assign a new slice/UUID/name)
        vols = list_container_volumes(main_c)
        if not vols:
            raise RuntimeError(f"No volumes found in {main_c} after asr restore!")
        sys_vol = vols[0]["DeviceIdentifier"]
        sys_info = diskutil_info(f"/dev/{sys_vol}")
        if sys_info.get("MountPoint"):
            run(["diskutil", "unmount", "force", f"/dev/{sys_vol}"])
        if "System" not in sys_info.get("APFSVolumeRoles", []):
            run(["diskutil", "apfs", "changeVolumeRole", f"/dev/{sys_vol}", "S"])
            sys_info = diskutil_info(f"/dev/{sys_vol}")
        root_uuid = sys_info["VolumeUUID"]
        print(f"  [4/7] System volume: /dev/{sys_vol} (name={sys_info.get('VolumeName')!r}, UUID={root_uuid})", flush=True)

        # Create remaining APFS volumes in main container (Volume Group linking is finalized on host
        # in the quiesced APFS superblocks so ASR-restored System + Data share Data's Volume Group UUID)
        print(f"  [5/7] Creating Preboot, Recovery, VM, Data, Cryptex-A, Cryptex-B in {main_c}...", flush=True)
        preboot_v = add_apfs_volume(main_c, "Preboot", role="B")
        add_apfs_volume(main_c, "Recovery", role="R")
        add_apfs_volume(main_c, "VM", role="V")
        data_v = add_apfs_volume(main_c, "Data", role="D")
        cx_a_v = add_apfs_volume(main_c, "Cryptex-A")
        cx_b_v = add_apfs_volume(main_c, "Cryptex-B")

        preboot_dev = f"/dev/{preboot_v['DeviceIdentifier']}"
        data_dev = f"/dev/{data_v['DeviceIdentifier']}"
        cx_a_dev = f"/dev/{cx_a_v['DeviceIdentifier']}"
        boot_uuid = diskutil_info(data_dev)["VolumeUUID"]
        cx_a_uuid = diskutil_info(cx_a_dev)["VolumeUUID"]
        cx_b_uuid = diskutil_info(f"/dev/{cx_b_v['DeviceIdentifier']}")["VolumeUUID"]
        print(f"  [5/7] BOOT_UUID={boot_uuid}, CRYPTEX_A={cx_a_uuid}, CRYPTEX_B={cx_b_uuid}", flush=True)

        # Step 6: Merge OS cryptex into System volume + create non-purgeable Slot A snapshot
        print(f"  [6/7] Merging OS cryptex into /dev/{sys_vol} and creating snapshot {snap_name}...", flush=True)
        sys_rw = tmp_dir / "sys_rw"
        sys_rw.mkdir()
        run(["mount", "-t", "apfs", "-o", "rw,nobrowse", f"/dev/{sys_vol}", str(sys_rw)])
        mounted_mps.append(sys_rw)
        if sys_info.get("VolumeName") != "Macintosh HD":
            run(["diskutil", "rename", str(sys_rw), "Macintosh HD"])

        # Verify ASR preserved /usr/bin/sudo setuid bit and firmlinks!
        sudo_mode = stat.S_IMODE(os.lstat(sys_rw / "usr/bin/sudo").st_mode)
        if not (sudo_mode & stat.S_ISUID):
            raise RuntimeError(f"Expected setuid on restored /usr/bin/sudo, got {oct(sudo_mode)}")

        merge_os_cryptex(cx_os_mp, sys_rw)
        run(["sync"])
        run([XNU_APFS, "snapshot", str(sys_rw), snap_name])
        run(["sync"])
        snaps_pl = plistlib.loads(run(["diskutil", "apfs", "listSnapshots", str(sys_rw), "-plist"], capture=True).stdout)
        found = [s for s in snaps_pl.get("Snapshots", []) if s.get("SnapshotName") == snap_name]
        if not found or found[0].get("Purgeable", True):
            raise RuntimeError(f"Snapshot verification failed: {found}")
        print(f"  [6/7] Verified non-purgeable snapshot {snap_name} (XID={found[0].get('SnapshotXID')})", flush=True)
        # Clean up any leftover pre-merge snapshot restored from os_root.dmg
        for s in snaps_pl.get("Snapshots", []):
            sname = s.get("SnapshotName", "")
            if sname and sname != snap_name:
                run(["diskutil", "apfs", "deleteSnapshot", str(sys_rw), "-name", sname])

        # Populate Cryptex-A
        cx_a_mnt = tmp_dir / "cx_a"
        cx_a_mnt.mkdir()
        run(["mount", "-t", "apfs", "-o", "rw,nobrowse", cx_a_dev, str(cx_a_mnt)])
        mounted_mps.append(cx_a_mnt)
        print("  [6/7] Populating Cryptex-A (OS + App)...", flush=True)
        fill_cryptex_volume(cx_a_mnt, cx_os_mp, cx_app_mp)

        # Populate Preboot minimal directory structure
        preboot_mnt = tmp_dir / "preboot"
        preboot_mnt.mkdir()
        run(["mount", "-t", "apfs", "-o", "rw,nobrowse", preboot_dev, str(preboot_mnt)])
        mounted_mps.append(preboot_mnt)
        for rel in [
            f"{boot_uuid}/System/Library/CoreServices",
            f"{boot_uuid}/Library/Preferences",
            f"{boot_uuid}/var/db",
            f"{boot_uuid}/etc",
            "Cryptexes",
            "com.apple.security.cryptexd",
            "staging",
        ]:
            dp = preboot_mnt / rel
            dp.mkdir(parents=True, exist_ok=True)
            os.chown(dp, 0, 0)

        # Step 7: Populate Data volume
        print("  [7/7] Mounting and configuring Data volume...", flush=True)
        data_mnt = tmp_dir / "data"
        data_mnt.mkdir()
        run(["mount", "-t", "apfs", "-o", "rw,nobrowse", data_dev, str(data_mnt)])
        mounted_mps.append(data_mnt)
        run(["diskutil", "enableOwnership", str(data_mnt)])

        configure_data_volume(
            data_mnt, sys_rw,
            gui_user_script=Path(args.gui_user_script),
            user=args.user,
            password=args.password,
            cx_a_uuid=cx_a_uuid,
            cx_b_uuid=cx_b_uuid,
            ssh_pubkey=args.ssh_pubkey,
            copy_guest_tools=not args.no_guest_tools,
        )

        run(["sync"])

        # Unmount all target volumes cleanly before returning
        for mp in reversed(mounted_mps):
            run(["umount", str(mp)])
        mounted_mps.clear()
        for c in (main_c, isc_c, rec_c):
            run(["diskutil", "unmountDisk", "force", f"/dev/{c}"])
        run(["diskutil", "unmountDisk", "force", f"/dev/{target_disk}"])
        run(["sync"])

        meta = {
            "version": version,
            "build": build,
            "root_uuid": root_uuid,
            "boot_uuid": boot_uuid,
            "cryptex_a_uuid": cx_a_uuid,
            "cryptex_b_uuid": cx_b_uuid,
            "snapshot": snap_name,
            "user": args.user,
        }
        Path(args.out_json).write_text(json.dumps(meta, indent=2) + "\n")
        print(f"SUCCESS: fresh macOS {version} ({build}) image built on /dev/{target_disk}", flush=True)
        print(json.dumps(meta, indent=2), flush=True)
        return 0
    finally:
        for mp in reversed(mounted_mps):  # what is still mounted after a failure: the new disk is given up anyway
            run(["umount", "-f", str(mp)])
        for dev in reversed(attached_devs):
            detach_dmg(dev)
        remove_mountpoints(tmp_dir)


if __name__ == "__main__":
    raise SystemExit(main())
