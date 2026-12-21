#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# On the macOS host: the hosted system's disk from a macOS VM disk installed by Apple's own installer, then sent to
# the xnupoc VM as /var/tmp/mac.img (xnu.ko disk=, kexts/XnuDisk; boot-arg rd=<its system volume>).
#
# `tart create xnumac --from-ipsw latest` installs macOS with Virtualization.framework, as Apple's own VMs are installed: the
# whole Apple Silicon layout (iBootSystemContainer with xART and Hardware, the main container with the System and Data
# volume group and Preboot with the cryptexes, the Recovery container). The sealed System volume stays as installed; what the
# hosted system needs is added to the Data volume only:
#  - the local user, automatic login, Setup Assistant done (tools/hosted/gui-user.py)
#  - the CPU Metal plugin in /Library/GPUBundles (the GPU line's dist/XnuCpuMetal.bundle), if it was built: without
#    it the hosted system has no Metal device at all (the bundle is the metal2vulkan/lavapipe CPU rendering path)
#  - the sound devices (tools/hosted/xnu-sound/dist, from its build-darwin.sh), if they were built: the hosted system's
#    speakers and microphone are the Linux host's (xnu-sound-sink, docs/sound.md); without them coreaudiod and audiomxd
#    stay disabled and there is no sound device at all
#  - a root shell on /dev/console (xnulinux.shell), the hosted system's console
#  - launchd's disabled list for daemons of hardware the hosted system has not (watchdog, audio, ...) and Rosetta's
# and the static trust cache of that macOS build, for xnu.ko trustcache=. Apple's files stay on this host and in the VM.
# SRC: the installed disk (default ~/.tart/vms/xnumac/disk.img: a VM of another NAME needs SRC=~/.tart/vms/NAME/disk.img).
# OUT_DIR=<dir>: the disk, its configuration and the trust cache (mac.img, mac.conf, trustcache.bin) are left in that
# new directory on this host, and nothing is sent to the VM (scripts/vm.sh is not called).
set -euo pipefail
cd "$(dirname "$0")/.."
V="bash scripts/vm.sh"
SRC=${SRC:-$HOME/.tart/vms/xnumac/disk.img}; W=${W:-$PWD/../macvm}; IMG=$W/mac.img
APPS_DIR=${APPS:-$W/../apps}
OUT_DIR=${OUT_DIR:-}
# "/" keeps its slash: stripped to nothing it would read as "no OUT_DIR" and the run would send to the VM instead of
# refusing an output directory that exists.
[ "$OUT_DIR" = / ] || OUT_DIR=${OUT_DIR%/}
STAGE_DIR=""
IMG_TMP=""
DEV=""
# The mount points this run has mounted and not unmounted yet, in the order it mounted them, each with what is mounted
# there: a volume of $DEV, or a disk image attached on it (a cryptex). They and $DEV are all that cleanup takes down:
# $W is a shared work directory, and a run that fails before its own attach must leave what another run has mounted
# there alone.
MOUNTED=()
mounted() { MOUNTED+=("volume $1"); }
attached() { MOUNTED+=("image $1"); }
unmounted() {
  local m keep=()
  for m in ${MOUNTED[@]+"${MOUNTED[@]}"}; do [ "${m#* }" = "$1" ] || keep+=("$m"); done
  MOUNTED=(${keep[@]+"${keep[@]}"})
}
# Validate inputs before any hdiutil call or file mutation so a bad invocation never removes an existing $W/mac.img.
if [ ! -f "$SRC" ] || [ ! -r "$SRC" ]; then echo "SRC=$SRC: not a readable file" >&2; exit 1; fi
# GPU is this host's own setting: an explicitly given path that does not hold a bundle is a mistake, not "build
# without one" (that is what leaving GPU unset is for).
if [ -n "${GPU-}" ] && [ ! -d "$GPU" ]; then echo "GPU=$GPU: no such bundle" >&2; exit 1; fi
if [ -n "${AUDIO-}" ] && [ ! -d "$AUDIO/XnuAudio.driver" ]; then echo "AUDIO=$AUDIO: no XnuAudio.driver in it" >&2; exit 1; fi
if [ -n "$OUT_DIR" ] && [ -e "$OUT_DIR" ]; then echo "OUT_DIR=$OUT_DIR: already exists" >&2; exit 1; fi
# Refuse to overwrite SRC with any artifact path in $W or $OUT_DIR.
python3 - "$SRC" \
  "$W/mac.img" "$W/mac.conf" "$W/trustcache.bin" \
  "${OUT_DIR:+$OUT_DIR/mac.img}" "${OUT_DIR:+$OUT_DIR/mac.conf}" "${OUT_DIR:+$OUT_DIR/trustcache.bin}" <<'PY'
import os, sys

src = sys.argv[1]
src_real = os.path.realpath(src)
for dst in sys.argv[2:]:
    if not dst:
        continue
    if os.path.realpath(dst) == src_real or (os.path.exists(dst) and os.path.samefile(src, dst)):
        sys.exit(f"refusing to overwrite SRC ({src}) with output path {dst}")
PY
GPU=${GPU:-$PWD/gpu/xnu-cpu-metal/dist/XnuCpuMetal.bundle}
AUDIO=${AUDIO:-$PWD/tools/hosted/xnu-sound/dist}
# bluetoothd: no Bluetooth controller; it fails to boot the chip and exits, and launchd starts it again every few seconds
# coreaudiod and audiomxd: no sound device without the audio parts (AUDIO); with them they run (WebKit's media playback
# needs audiomxd's routing even to play video), and xnu-btaudio-stub holds the Mach service of the disabled bluetoothd
# that coreaudiod's Bluetooth plug-in would otherwise retry in a loop
AUDIO_DAEMONS="com.apple.audiomxd com.apple.audio.coreaudiod"
ENABLE=""
if [ -d "$AUDIO/XnuAudio.driver" ]; then ENABLE=$AUDIO_DAEMONS; AUDIO_DAEMONS=""; fi
# PerfPowerServices runs since XnuSMC answers through AppleSMCClient (its sandbox refused XnuSMCClient, and its
# PLSMCMetricsAgent spun on the failed open); its Extended part stays off, untried
DISABLE="com.apple.watchdogd com.apple.iomfb_bics_daemon $AUDIO_DAEMONS
 com.apple.PerfPowerServicesExtended com.apple.oahd com.apple.oahd-root-helper com.apple.bluetoothd
 com.apple.MobileSoftwareUpdate.CleanupPreparePathService ${DISABLE:-}"
# Runs only when the run has failed (a run that succeeds takes the trap off first), so the exit status is not 0 already.
cleanup() {
  local i m held=0
  for ((i = ${#MOUNTED[@]} - 1; i >= 0; i--)); do	# last mounted first: the cryptex image is a file on Preboot
    m=${MOUNTED[i]#* }
    case ${MOUNTED[i]%% *} in
      # detached, not unmounted: an unmount leaves the image's device attached, and Preboot, which has its file, busy
      image) hdiutil detach "$m" -force >/dev/null 2>&1;;
      volume) diskutil unmount force "$m" >/dev/null 2>&1;;
    esac || { echo "cleanup: $m is still mounted" >&2; held=1; }
  done
  if [ -n "${DEV:-}" ]; then
    hdiutil detach "$DEV" -force >/dev/null 2>&1 || { echo "cleanup: $DEV is still attached" >&2; held=1; }
  fi
  if [ -n "${IMG_TMP:-}" ]; then
    rm -f "$IMG_TMP" || true
  fi
  if [ -n "${STAGE_DIR:-}" ]; then
    if [ $held = 0 ]; then
      rm -rf "$STAGE_DIR" || true
    else	# rm -rf would go into the volumes still mounted in it, and take the file of an image still attached
      echo "cleanup: $STAGE_DIR is kept: remove it once the above is released" >&2
    fi
  fi
}
trap cleanup EXIT
if [ -n "$OUT_DIR" ]; then
  mkdir -p "$(dirname "$OUT_DIR")"
  STAGE_DIR=$(mktemp -d "$(dirname "$OUT_DIR")/.mk-macvm-disk.XXXXXX")
  W="$STAGE_DIR"
  IMG="$W/mac.img"
fi
# Check currently attached images (capturing hdiutil info and python3 exit codes independently):
# refuse to run if SRC is attached, under this name or another of the same file (never force-detach the caller's input
# disk), and in non-staged mode detach only a previously attached copy of this exact $IMG path (without -force, so a
# busy image fails loudly).
info_plist=$(hdiutil info -plist)
DETACH_IMG=""
if [ -z "$STAGE_DIR" ]; then DETACH_IMG="$IMG"; fi
devs=$(printf '%s' "$info_plist" | python3 -c 'import plistlib, sys, os
src = sys.argv[1]
img_real = os.path.realpath(sys.argv[2]) if sys.argv[2] else None
for i in plistlib.loads(sys.stdin.buffer.read()).get("images", []):
    p = i.get("image-path", "")
    if not p:
        continue
    if os.path.exists(p) and os.path.samefile(p, src):
        sys.exit(f"SRC={src} is currently attached; detach it before running mk-macvm-disk.sh")
    if img_real is not None and os.path.realpath(p) == img_real:
        print(*[e["dev-entry"] for e in i.get("system-entities", []) if e.get("content-hint") == "GUID_partition_scheme"])' \
  "$SRC" "$DETACH_IMG")
for d in $devs; do
  hdiutil detach "$d" >/dev/null
done
mkdir -p "$W"
if [ -n "$STAGE_DIR" ]; then
  cp -c "$SRC" "$IMG"	# an APFS clone of the installed disk: the installed one stays pristine
else
  IMG_TMP="$IMG.tmp.$$"
  cp -c "$SRC" "$IMG_TMP"
  mv -f "$IMG_TMP" "$IMG"
  IMG_TMP=""
fi
DEV=$(hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount "$IMG" 2>/dev/null | awk '/GUID_partition_scheme/{print $1}')
sleep 3	# the containers' synthesized disks appear after the attach returns
vol() {	# the APFS volume named $1 in the main container of this image (the names the installer gives)
  for v in $(diskutil list | awk '/APFS Volume/ {print $NF}'); do
    diskutil info "$v" | grep -q "APFS Physical Store: *$(basename "$DEV")s2$" || continue
    diskutil info "$v" | grep -q "Volume Name: *$1$" && { echo "$v"; return; }
  done
}
DATA=$(vol Data); SYS=$(vol "Macintosh HD"); PRE=$(vol Preboot)
echo "image on $DEV: system $SYS, data $DATA, preboot $PRE"
mkdir -p "$W/data" "$W/sys" "$W/preboot"
diskutil mount -mountPoint "$W/data" "$DATA" >/dev/null; mounted "$W/data"; sudo -n diskutil enableOwnership "$W/data" >/dev/null
diskutil mount readOnly -mountPoint "$W/sys" "$SYS" >/dev/null; mounted "$W/sys"
diskutil mount -mountPoint "$W/preboot" "$PRE" >/dev/null; mounted "$W/preboot"; sudo -n diskutil enableOwnership "$W/preboot" >/dev/null
D=$W/data
# The system keybag the installer and the first boot made is sealed to the keys of the VM it ran in (Apple's virtual
# platform keystore, xART in that VM's auxiliary storage); the hosted keystore (kexts/XnuEAN) has its own, so
# applekeystored would wait on a bag it cannot open. Without one it makes a new bag on first boot, as after a restore.
echo "keybags: $(sudo -n ls "$D/private/var/keybags" 2>/dev/null | tr '\n' ' ')"
sudo -n rm -f "$D"/private/var/keybags/*
sudo -n python3 tools/hosted/gui-user.py "$D" "$W/sys/System/Library/User Template"
sudo -n mkdir -p "$D/Library/GPUBundles" "$D/Library/LaunchDaemons" "$D/private/var/db/com.apple.xpc.launchd"
# The disk is a clone of a configurable SRC, which may already carry a bundle: clear it either way, so the disk has
# exactly the bundle this run was told about.
sudo -n rm -rf "$D/Library/GPUBundles/XnuCpuMetal.bundle"
if [ -d "$GPU" ]; then
  sudo -n ditto "$GPU" "$D/Library/GPUBundles/XnuCpuMetal.bundle"
  sudo -n chown -R root:wheel "$D/Library/GPUBundles"
else
  echo "no GPU bundle at $GPU: the hosted system runs without a Metal device"
fi
# The audio device, cleared first for the same reason as the bundle
sudo -n rm -rf "$D/Library/Audio/Plug-Ins/HAL/XnuAudio.driver" "$D/Library/LaunchDaemons/org.xnulinux.btaudio-stub.plist" \
  "$D/usr/local/libexec/xnu-btaudio-stub"
if [ -d "$AUDIO/XnuAudio.driver" ]; then
  sudo -n mkdir -p "$D/Library/Audio/Plug-Ins/HAL" "$D/usr/local/libexec"
  sudo -n ditto "$AUDIO/XnuAudio.driver" "$D/Library/Audio/Plug-Ins/HAL/XnuAudio.driver"
  sudo -n install -m 755 "$AUDIO/xnu-btaudio-stub" "$D/usr/local/libexec/xnu-btaudio-stub"
  sudo -n install -m 644 "$AUDIO/org.xnulinux.btaudio-stub.plist" "$D/Library/LaunchDaemons/"
  sudo -n chown -R root:wheel "$D/Library/Audio/Plug-Ins/HAL/XnuAudio.driver" "$D/usr/local/libexec/xnu-btaudio-stub" \
    "$D/Library/LaunchDaemons/org.xnulinux.btaudio-stub.plist"
  echo "audio: XnuAudio.driver, xnu-btaudio-stub"
else
  echo "no audio parts in $AUDIO: the hosted system has no sound device"
fi
# Third-party applications for the hosted system (e.g. Google Chrome, fetched from its vendor on this host; never in the
# repo): every *.app in $APPS goes to /Applications on the Data volume.
for a in "$APPS_DIR"/*.app; do
  [ -d "$a" ] || continue
  sudo -n rm -rf "$D/Applications/$(basename "$a")"; sudo -n ditto "$a" "$D/Applications/$(basename "$a")"
  sudo -n chown -R root:admin "$D/Applications/$(basename "$a")"; echo "app: $(basename "$a")"
done
sudo -n D="$D" DISABLE="$DISABLE" ENABLE="$ENABLE" python3 - <<'PY'
import os, plistlib
D = os.environ["D"]
shell = {"Label": "xnulinux.shell", "ProgramArguments": ["/bin/bash", "-i"], "RunAtLoad": True,
         "StandardInPath": "/dev/console", "StandardOutPath": "/dev/console", "StandardErrorPath": "/dev/console",
         "EnvironmentVariables": {"HOME": "/var/root", "LOGNAME": "root", "USER": "root", "SHELL": "/bin/bash", "TERM": "dumb",
                                  "PATH": "/bin:/usr/bin:/sbin:/usr/sbin", "PS1": "xnulinux# "}}
p = D + "/Library/LaunchDaemons/xnulinux.shell.plist"
with open(p, "wb") as f:
    plistlib.dump(shell, f)
os.chown(p, 0, 0); os.chmod(p, 0o644)
# No display or system sleep: a hosted display has no one to wake it, and its sleep locks the screen after ten idle
# minutes (loginwindow's lock-screen request, reason 5), taking the session to the lock screen.
awake = {"Label": "xnulinux.awake", "RunAtLoad": True,
         "ProgramArguments": ["/usr/bin/pmset", "-a", "displaysleep", "0", "sleep", "0", "disksleep", "0"]}
p = D + "/Library/LaunchDaemons/xnulinux.awake.plist"
with open(p, "wb") as f:
    plistlib.dump(awake, f)
os.chown(p, 0, 0); os.chmod(p, 0o644)
# Preboot read-write, as apfs_boot_util mounts it on a Mac: the kernel mounts it before launchd (for the cryptexes'
# contents) and now upgrades the initial read-only APFS role mount to read-write in bsd_init. Keep this launchd job
# as a compatibility fallback for older kernels (where apfs_boot_util leaves a read-only Preboot alone and cryptexd
# aborts on a read-only volume).
# It also gives Preboot the running system's version: an A/B upgrade brings new cryptexes and leaves Preboot's record of
# them (cryptex1/current) at the old macOS, for which softwareupdated then finds a Background Security Improvement.
preboot = {"Label": "xnulinux.preboot", "RunAtLoad": True, "ProgramArguments": ["/bin/sh", "-c", """\
/sbin/mount -u -o rw,nobrowse /System/Volumes/Preboot
c=/System/Cryptexes/OS/System/Library/CoreServices
for d in /System/Volumes/Preboot/*/cryptex1/current; do
  for f in SystemVersion.plist RestoreVersion.plist; do
    [ -f "$d/$f" ] && [ -s "$c/$f" ] && ! cmp -s "$c/$f" "$d/$f" && cp -f "$c/$f" "$d/$f"
  done
done
exit 0
"""]}
p = D + "/Library/LaunchDaemons/xnulinux.preboot.plist"
with open(p, "wb") as f:
    plistlib.dump(preboot, f)
os.chown(p, 0, 0); os.chmod(p, 0o644)
# No mobileactivationd: the hosted kernel refuses to run it (posix_spawn: EPERM), and launchd keeps its job and tries
# again, so its Mach service stays there with nothing behind it. akd asks it for the device's identity before every
# Apple Account request and waits 60 s for an answer each time. Without the job the lookup fails at once and akd goes
# on with an Anisette identity instead. disabled.plist does not keep launchd from loading this job, so it is booted out.
nomact = {"Label": "xnulinux.nomobileactivation", "RunAtLoad": True,
          "ProgramArguments": ["/bin/launchctl", "bootout", "system/com.apple.mobileactivationd"]}
p = D + "/Library/LaunchDaemons/xnulinux.nomobileactivation.plist"
with open(p, "wb") as f:
    plistlib.dump(nomact, f)
os.chown(p, 0, 0); os.chmod(p, 0o644)
# The Apple Account's plain two-factor flow (AuthKit's AKDisablePiggy): its piggybacking one waits for a push from the
# trusted device that never reaches this system, and akd takes the code typed in only after that times out (600 s)
p = D + "/Library/Preferences/.GlobalPreferences.plist"
os.makedirs(os.path.dirname(p), exist_ok=True)
prefs = {}
if os.path.exists(p):
    with open(p, "rb") as f:
        prefs = plistlib.load(f)
prefs["AKDisablePiggy"] = True
with open(p, "wb") as f:
    plistlib.dump(prefs, f, fmt=plistlib.FMT_BINARY)
os.chown(p, 0, 0); os.chmod(p, 0o644)
# No screen saver either: after its idle time (no keyboard or pointer input: a hosted system with no one at it) it plays
# the aerial wallpaper's video, which without the GPU bridge decodes in software and takes both of a two-CPU system's
# CPUs, then locks the session. The setting is the user's, per host (ByHost, by IOPlatformUUID), so it is made at login.
nosaver = {"Label": "xnulinux.nosaver", "RunAtLoad": True, "LimitLoadToSessionType": "Aqua",
           "ProgramArguments": ["/usr/bin/defaults", "-currentHost", "write", "com.apple.screensaver", "idleTime", "-int", "0"]}
os.makedirs(D + "/Library/LaunchAgents", exist_ok=True)
p = D + "/Library/LaunchAgents/xnulinux.nosaver.plist"
with open(p, "wb") as f:
    plistlib.dump(nosaver, f)
os.chown(p, 0, 0); os.chmod(p, 0o644)
p = D + "/private/var/db/com.apple.xpc.launchd/disabled.plist"
if os.path.exists(p):
    with open(p, "rb") as f:
        disabled = plistlib.load(f)
else:
    disabled = {}
disabled.update({label: True for label in os.environ["DISABLE"].split()})
disabled.update({label: False for label in os.environ["ENABLE"].split()})	# a disk SRC may have had them disabled
with open(p, "wb") as f:
    plistlib.dump(disabled, f)
os.chown(p, 0, 0); os.chmod(p, 0o644)
# The hosted keyboard's type (ANSI), as Keyboard Setup Assistant records it for a keyboard it cannot identify by itself
# (xnulinux Keyboard, vendor 0x1209, product 0x5801: "<product>-<vendor>-0"); without it the assistant opens at each login.
p = D + "/Library/Preferences/com.apple.keyboardtype.plist"
os.makedirs(os.path.dirname(p), exist_ok=True)
with open(p, "wb") as f:
    plistlib.dump({"keyboardtype": {"22529-4617-0": 40}}, f)
os.chown(p, 0, 0); os.chmod(p, 0o644)
# No macOS updates by themselves: an update (a Security Response too, which Software Update offers like one) needs Apple's
# personalised boot, which this system cannot take; xnulinux-upgrade moves the disk to a new build instead. The update check
# stays on, and so do the data files (XProtect, fonts, ...), which install without a boot.
p = D + "/Library/Preferences/com.apple.SoftwareUpdate.plist"
os.makedirs(os.path.dirname(p), exist_ok=True)
su = {}
if os.path.exists(p):
    with open(p, "rb") as f:
        su = plistlib.load(f)
su.update({"AutomaticDownload": False, "AutomaticallyInstallMacOSUpdates": False,
           "CriticalUpdateInstall": False, "ConfigDataInstall": True})
with open(p, "wb") as f:
    plistlib.dump(su, f, fmt=plistlib.FMT_BINARY)
os.chown(p, 0, 0); os.chmod(p, 0o644)
# Per-process memory limits (jetsam high-water marks) off: the CPU Metal device does a GPU's work in the process that asks
# for it (WebKit's GPU process, WindowServer), over the limits set for a real GPU's clients. launchd applies sysctl.conf.
p = D + "/private/etc/sysctl.conf"
os.makedirs(os.path.dirname(p), exist_ok=True)
with open(p, "w") as f:
    f.write("kern.memorystatus_highwater_enabled=0\n")
os.chown(p, 0, 0); os.chmod(p, 0o644)
print("console shell job, no screen saver, no mobileactivationd, AKDisablePiggy, %d daemons disabled, keyboard type, "
      "sysctl.conf" % len(disabled))
PY
# The boot cryptexes' contents where dyld finds them without a graft: on a Mac, dyld in launchd grafts the OS and App
# cryptexes (Preboot/<group>/cryptex1/current/{os,app}.dmg) onto Preboot/Cryptexes/{OS,App} from the ignition blob
# AppleImage4 makes out of iBoot's boot object manifests; a hosted boot has neither, so the images' trees are copied in.
CX=$(ls -d "$W"/preboot/*/cryptex1/current | head -1)
for c in OS:os App:app; do
  mkdir -p "$W/cx"; hdiutil attach -readonly -nobrowse -mountpoint "$W/cx" "$CX/${c#*:}.dmg" >/dev/null; attached "$W/cx"
  sudo -n rm -rf "$W/preboot/Cryptexes/${c%%:*}"; sudo -n mkdir -p "$W/preboot/Cryptexes/${c%%:*}"
  sudo -n ditto "$W/cx" "$W/preboot/Cryptexes/${c%%:*}"
  hdiutil detach "$W/cx" >/dev/null; unmounted "$W/cx"
  echo "cryptex ${c%%:*}: $(sudo -n du -sh "$W/preboot/Cryptexes/${c%%:*}" | cut -f1)"
done
# ... and on the system volume too: dyld looks for a library outside the shared cache at its install name (e.g.
# /usr/lib/libLaunchServicesSupport.dylib, which loginwindow and the Dock link) and adds the OS cryptex's prefix only
# when the cryptex is grafted. The cryptex's files are merged into the system volume (nothing of the system's own is
# replaced), as the libraries sat before macOS moved them into the cryptex. This unseals the system volume; the hosted
# kernel mounts an unsealed root when SIP allows it (lp-sip0 0x800).
if [ "${MERGE_OS_CRYPTEX:-1}" = 1 ]; then
  diskutil unmount "$W/sys" >/dev/null; unmounted "$W/sys"
  mkdir -p "$W/sysrw" "$W/cx"
  if sudo -n mount -t apfs -o rw,nobrowse "/dev/$SYS" "$W/sysrw"; then
    mounted "$W/sysrw"
    hdiutil attach -readonly -nobrowse -mountpoint "$W/cx" "$CX/os.dmg" >/dev/null; attached "$W/cx"
    for d in usr/lib usr/libexec usr/bin usr/sbin usr/share System/iOSSupport; do
      [ -d "$W/cx/$d" ] && sudo -n mkdir -p "$W/sysrw/$d" && sudo -n cp -Rpn "$W/cx/$d/." "$W/sysrw/$d/" 2>/dev/null || true	# cp -n exits 1 when it skips files
    done
    for e in "$W"/cx/System/Library/*; do
      n=$(basename "$e"); [ "$n" = dyld ] && continue
      if [ -d "$e" ]; then
        sudo -n mkdir -p "$W/sysrw/System/Library/$n"; sudo -n cp -Rpn "$e/." "$W/sysrw/System/Library/$n/" 2>/dev/null || true
      else
        sudo -n cp -pn "$e" "$W/sysrw/System/Library/" 2>/dev/null || true
      fi
    done
    hdiutil detach "$W/cx" >/dev/null; unmounted "$W/cx"
    echo "OS cryptex merged into the system volume: $(ls "$W/sysrw/usr/lib/libLaunchServicesSupport.dylib" 2>&1)"
    sync; sudo -n umount "$W/sysrw"; unmounted "$W/sysrw"
  else
    echo "cannot mount the system volume read-write"
  fi
  diskutil mount readOnly -mountPoint "$W/sys" "$SYS" >/dev/null; mounted "$W/sys"
fi
sudo -n python3 scripts/extract-trustcache.py "$W/trustcache.bin" "$W/preboot"
# what the boot needs to know of this disk (scripts/xnulinux-boot.sh): the system volume's APFS UUID (/chosen
# root-matching) and its volume group's (boot-uuid; Preboot/<group> holds the boot files)
{ echo "ROOT_UUID=$(diskutil info "$SYS" | awk -F': *' '/Volume UUID/{print $2; exit}')"
  echo "BOOT_UUID=$(basename "$(dirname "$(dirname "$CX")")")"
  grep -h -A1 ProductVersion "$W/sys/System/Library/CoreServices/SystemVersion.plist" | tr -d '\t\n' | sed 's/.*<string>\(.*\)<\/string>.*/MACOS=\1\n/'
} > "$W/mac.conf"; cat "$W/mac.conf"
grep -h -A1 ProductVersion "$W/sys/System/Library/CoreServices/SystemVersion.plist" | tr -d '\t\n'; echo
diskutil unmount "$W/data" >/dev/null; unmounted "$W/data"
diskutil unmount "$W/sys" >/dev/null; unmounted "$W/sys"
diskutil unmount "$W/preboot" >/dev/null; unmounted "$W/preboot"
hdiutil detach "$DEV" >/dev/null
DEV=""
if [ -n "$OUT_DIR" ]; then
  for m in "$STAGE_DIR/cx" "$STAGE_DIR/sysrw" "$STAGE_DIR/data" "$STAGE_DIR/sys" "$STAGE_DIR/preboot"; do
    if [ -d "$m" ]; then rmdir "$m"; fi
  done
  for f in mac.img mac.conf trustcache.bin; do
    [ -s "$STAGE_DIR/$f" ] || { echo "missing or empty staged artifact: $STAGE_DIR/$f" >&2; exit 1; }
  done
  python3 -c 'import os, sys; os.rename(sys.argv[1], sys.argv[2])' "$STAGE_DIR" "$OUT_DIR"
  STAGE_DIR=""
  trap - EXIT
  echo "staged in $OUT_DIR"
  exit 0
fi
trap - EXIT
t0=$(date +%s)
$V "rm -f /var/tmp/apfs.img /var/tmp/apfs.cow"
tar -C "$W" -cSf - mac.img | $V "rm -f /var/tmp/mac.img; tar -C /var/tmp -xSf -; ls -ls /var/tmp/mac.img; df -h /var/tmp | tail -1"
$V -put "$W/mac.conf" /var/tmp/mac.conf
$V -put "$W/trustcache.bin" /var/tmp/trustcache-mac.bin; $V "sudo mv /var/tmp/trustcache-mac.bin /lib/firmware/xnu/trustcache-mac.bin; ls -la /lib/firmware/xnu/trustcache-mac.bin"
echo "sent in $(( $(date +%s) - t0 ))s"
