#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# In the VM: boot the hosted macOS. Builds fki.ko (unless the kernel has fki built in) and xnu.ko against the running
# kernel (stops on a compile error, never boots stale modules), brings up the hosted system's network (xnu0) and GPU bridge (xnudrmd, when there is a render node),
# and loads xnu.ko on the disk mk-macvm-disk.sh made. Returns once XNU is running; xnu.ko stays loaded until the hosted
# system halts or `xnulinux-boot.sh stop` ends it.
#
# Usage: xnulinux-boot.sh            boot it and return once XNU runs
#        xnulinux-boot.sh --wait     boot it and stay until the run ends (systemd: scripts/install-service.sh); the run's
#                                    kernel log goes to /var/log/xnulinux/, the exit status says how it ended
#        xnulinux-boot.sh stop       end it: a shutdown from inside, forced (shutdown -h) after STOP_WAIT s, cut after
#                                    STOP_FORCE_WAIT s more
#        xnulinux-boot.sh pause      park its CPUs until resume (or stop): it keeps its memory, uses no CPU, answers nothing
#        xnulinux-boot.sh resume     let it go on where it was
#   with a start: --disk PATH (the disk, over any DISK), --disk2 PATH (the second disk, over any DISK2); any other argument
#   is an error, and so is one beside stop, pause or resume
#
# Configuration: /etc/xnulinux.conf, then $MAC_CONF (/var/tmp/mac.conf, written by mk-macvm-disk.sh: ROOT_UUID, BOOT_UUID), then the
# environment:
#   DISK (/var/tmp/mac.img)  RAM_MB (7900)  BOOTARGS  INPUT_IN (/var/tmp/xnu-input)  STOP_WAIT (30)  STOP_FORCE_WAIT (15) (a stop's waits)
#   FB_DUMP (/var/tmp/xnu-fb.raw)  KEYSTORE (/var/tmp/xnu-keystore.bin)  TRUSTCACHE (xnu/trustcache-mac.bin; empty: none)
#   IMAGE (xnu/kc.bin: the kernel collection under /lib/firmware)  DISK2 (none: a second disk, xnu.ko disk2=)
#   SLOTS_CONF (none: the A/B slot file of scripts/xnulinux-slot, docs/ab-upgrade.md; its booted slot gives IMAGE, TRUSTCACHE,
#     ROOT_SNAPSHOT and CRYPTEX_UUID)  ROOT_SNAPSHOT (none: the APFS snapshot XNU roots from)  CRYPTEX_UUID (none: the APFS
#     volume mounted at /System/Volumes/Preboot/Cryptexes)
#   GPU (auto|off|remote, with GPU_REMOTE=host:port: gpu/xnu-m2v-remote)  CPUS (1: the hosted system's CPUs, 32 at most)  XNU_ARGS (more xnu.ko parameters)
#   GPU_CPUS (every CPU XNU does not take: Linux CPUs for xnudrmd and its render servers, as "18,19" or "18-19"; on a machine with
#     big and little cores, big ones XNU leaves free)
#   SERIAL  ECID  SOC_NAME  GPU_MODEL  DRAM_TYPE  DRAM_VENDOR  DISK_MEDIUM (System Information's and the device identifier's;
#     unset or empty: made from the disk's boot UUID (SERIAL, ECID) or taken from the host)
#   MLB  MODEL_NUMBER  REGION_INFO (the board serial, order number and region of / in the device tree; unset: none)
set -euo pipefail
WAIT=0; DISK_ARG=; DISK2_ARG=	# the options of a start, wherever they stand ("stop", "pause" and "resume" are said alone)
ARGS=("$@")
for ((i = 0; i < ${#ARGS[@]}; i++)); do
  case ${ARGS[i]} in
    --wait) WAIT=1;;
    --disk)
      [ $((i + 1)) -lt ${#ARGS[@]} ] && [ -n "${ARGS[i + 1]}" ] || { echo "xnulinux-boot.sh: --disk needs a path" >&2; exit 2; }
      DISK_ARG=${ARGS[i + 1]}; i=$((i + 1));;
    --disk2)
      [ $((i + 1)) -lt ${#ARGS[@]} ] && [ -n "${ARGS[i + 1]}" ] || { echo "xnulinux-boot.sh: --disk2 needs a path" >&2; exit 2; }
      DISK2_ARG=${ARGS[i + 1]}; i=$((i + 1));;
    stop|pause|resume) [ $i = 0 ] && [ ${#ARGS[@]} = 1 ] || { echo "xnulinux-boot.sh: ${ARGS[i]} is said alone" >&2; exit 2; };;
    *) echo "xnulinux-boot.sh: unknown argument ${ARGS[i]}" >&2; exit 2;;
  esac
done
# a relative --disk, --disk2, or MAC_CONF or DISK/DISK2 in the environment, is a file where the caller is (docs/free-kc.md:
# MAC_CONF=pd.conf DISK=pd.img)
for v in DISK_ARG DISK2_ARG MAC_CONF DISK DISK2; do [[ ${!v:-/} = /* ]] || printf -v "$v" %s "$PWD/${!v}"; done
cd "$(dirname "$0")/.."
[ ! -f /etc/xnulinux.conf ] || . /etc/xnulinux.conf
# write_each VALUE 'GLOB'...: VALUE into each file the GLOBs (quoted: expanded by root's sh, so sudo's log line names
# them, not the hundreds of files) match, all under one sudo (one per file put a few hundred sudo sessions, three
# journal lines each, in every start and stop); a file that refuses it (a managed IRQ) is skipped
write_each() {
  [ $# -gt 1 ] || return 0
  sudo sh -c 'v=$1; shift; for g; do for f in $g; do [ -e "$f" ] && { echo "$v" > "$f"; } 2>/dev/null; done; done; true' sh "$@"
}
irqs_back() {	# Linux's device interrupts back on the CPUs they had before the start took them off XNU's (/run: gone at a reboot, as they are)
  [ -s /run/xnu-irq-affinity ] || return 0
  sudo sh -c 'while read -r f v; do [ -n "$v" ] && [ -e "$f" ] && { echo "$v" > "$f"; } 2>/dev/null; done; true' < /run/xnu-irq-affinity
  sudo rm -f /run/xnu-irq-affinity
}
# The GPU bridge stopped, without waiting: its unit is ordered to stop after xnulinux.service, whose own stop this may be
drm_stop() { sudo systemctl stop --no-block xnudrmd 2>/dev/null || true; }
# XNU's CPUs stay out of Linux's deep idle states: a hosted CPU with nothing to run sleeps in Linux, and waking it from
# one (a thread made runnable on another CPU: every Mach message) took 0.6 ms on average on a DGX Spark, 10 us without.
idle_states_off() {
  XLIST=$(python3 -c "print(' '.join(str(c) for c in ([int(c) for c in '$(cat /sys/module/fki/parameters/cpu_list 2>/dev/null | tr -d '\n')'.split(',') if c][:${CPUS:-1}] or list(range(${CPUS:-1})))))")
  XIDLE=(); for c in $XLIST; do XIDLE+=("/sys/devices/system/cpu/cpu$c/cpuidle/state[1-9]*/disable"); done
  write_each 1 "${XIDLE[@]}"
  # IDLE_CMD (/etc/xnulinux.conf): a command run as root after that, which may let them back into some (the shallowest one
  # while a laptop is on battery, say). Whatever calls it later, at a power source change, is the host's to set up.
  if [ -n "${IDLE_CMD:-}" ]; then sudo $IDLE_CMD || echo "IDLE_CMD ($IDLE_CMD) failed: XNU's CPUs stay out of the deep idle states" >&2; fi
}
idle_states_on() { write_each 0 '/sys/devices/system/cpu/cpu*/cpuidle/state[1-9]*/disable'; }	# XNU's CPUs are Linux's again
# A pause (fki.ko's parameter): XNU's CPUs parked where they are, its memory kept, Linux running on. The GPU bridge is
# frozen meanwhile (its render servers' threads poll every 10 ms each, whether anything draws or not) and the CPUs may
# use every idle state. A resume takes the three back in the opposite order: XNU never runs without its GPU bridge.
PAUSE=/sys/module/fki/parameters/pause
paused() { [ "$(cat $PAUSE 2>/dev/null)" = Y ]; }
resume() {
  idle_states_off
  if [ "$(systemctl show -P FreezerState xnudrmd 2>/dev/null)" = frozen ]; then sudo systemctl thaw xnudrmd; fi
  echo 0 | sudo tee $PAUSE >/dev/null
}
case ${1:-} in
pause)
  [ -d /sys/module/xnu ] || { echo "no hosted system is running" >&2; exit 1; }
  if paused; then echo "hosted system paused already"; exit 0; fi
  echo 1 | sudo tee $PAUSE >/dev/null || { echo "the hosted system did not pause (journalctl -k)" >&2; exit 1; }
  if systemctl is-active -q xnudrmd; then sudo systemctl freeze xnudrmd || echo "xnudrmd did not freeze: its render servers go on polling" >&2; fi
  idle_states_on
  echo "hosted system paused"; exit;;
resume)
  [ -d /sys/module/xnu ] || { echo "no hosted system is running" >&2; exit 1; }
  if ! paused; then echo "hosted system not paused"; exit 0; fi
  resume; echo "hosted system resumed"; exit;;
esac
if [ "${1:-}" = stop ]; then	# end the running hosted system (shut down from inside, else its disk synced and stopped) and remove xnu.ko
  if [ ! -d /sys/module/xnu ]; then
    drm_stop
    irqs_back
    echo "no hosted system is running"; exit 0
  fi
  if paused; then resume; fi	# it takes the shutdown itself
  # typed into the hosted console (fki's channel 0, a root shell). A run that is over takes nothing (EPIPE), and one
  # whose console no longer reads (a hosted kernel that hangs) would keep the write waiting for good: 2 s, then the
  # console counts as gone and nothing more is typed (a ring with room takes a line at once)
  typed() {	# typed WHAT LINE
    local e rc=0; e=$(printf '%s\n' "$2" | sudo timeout 2 tee -a /dev/xnu-chan0 2>&1 >/dev/null) || rc=$?
    [ $rc != 0 ] || return 0
    [ $rc != 124 ] || e="not taken within 2 s"; echo "no $1 typed into the hosted console: ${e##*: }" >&2; return 1
  }
  running() { pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null; }
  ended_within() { local _; for _ in $(seq 1 $(($1 * 5))); do running || return 0; sleep 0.2; done; ! running; }	# SECONDS
  # Three steps, each only when the one before did not end the run, the worst case about 70 s (the unit's
  # TimeoutStopSec is 90):
  # 1. A shutdown as the Apple menu's, STOP_WAIT (30) s: loginwindow asks each app to quit (visible in the viewer),
  #    ends the session, and the run ends with "the hosted system halted". loginwindow's 'shut' Apple event ('rsdn'
  #    would show the shutdown dialog and its 60 s countdown), sent as the user logged in at the console. The console's
  #    channel is not 8-bit clean (UTF-8 broke the line's quoting), so the event's guillemets are printf escapes. No one
  #    logged in, or no loginwindow to take it: shutdown -h at once; PureDarwin's zsh has neither, so halt. An app can
  #    hold it up for good (a document to save, WeChat), which is what the next step is for.
  # 2. shutdown -h, STOP_FORCE_WAIT (15) s: launchd ends every process at once and unmounts the volumes cleanly.
  # 3. A sync, then stop_run, which abandons XNU where it is, as a power cut would. The first XNU CPU to make a host call
  #    sees it and kicks the others there (stop_park), about a second in all; 15 s at most, after which the stop fails and
  #    systemd's SIGTERM and SIGKILL of the loading insmod end the run the same way.
  # STOP_WAIT=0: step 3 only.
  SHUTDOWN_LINE=$(cat <<'EOF'
u=$(stat -f %u /dev/console 2>/dev/null); { [ "${u:-0}" != 0 ] && launchctl asuser "$u" sudo -u "#$u" osascript -e "$(printf 'tell application "loginwindow" to \302\253event aevtshut\302\273')"; } || shutdown -h now || halt
EOF
)
  STOP_WAIT=${STOP_WAIT:-30}; STOP_FORCE_WAIT=${STOP_FORCE_WAIT:-15}; console=1; ended=0
  if [ "$STOP_WAIT" -gt 0 ]; then
    if ! typed shutdown "$SHUTDOWN_LINE"; then console=0
    elif ended_within "$STOP_WAIT"; then ended=1
    else
      echo "the hosted system did not shut down within $STOP_WAIT s: shutdown -h" >&2
      if ! typed "shutdown -h" 'shutdown -h now || halt'; then console=0
      elif ended_within "$STOP_FORCE_WAIT"; then ended=1
      else echo "the hosted system did not halt within $STOP_FORCE_WAIT s more: stopping it" >&2
      fi
    fi
  fi
  if [ $ended = 0 ]; then
    if [ $console = 1 ] && typed sync sync; then sleep 3; fi
    echo 1 | sudo tee /sys/module/xnu/parameters/stop_run >/dev/null
    ended_within 15 || echo "the run did not end within 15 s of stop_run" >&2
  fi
  # (under systemd --wait's collect unloads it too, and may get there between this test and the rmmod: not a failed stop)
  if [ -d /sys/module/xnu ]; then e=$(sudo rmmod xnu 2>&1) || [ ! -d /sys/module/xnu ] || { echo "$e" >&2; exit 1; }; fi
  drm_stop
  idle_states_on
  irqs_back
  echo "hosted system stopped"
  exit
fi
MAC_CONF=${MAC_CONF:-/var/tmp/mac.conf}	# the disk's UUIDs: mk-macvm-disk.sh's, or mk-puredarwin-disk.sh's output
[ -f "$MAC_CONF" ] && . "$MAC_CONF"
# --disk is said for this start: it is the disk whatever a configuration file or the environment has for DISK
DISK=${DISK_ARG:-${DISK:-/var/tmp/mac.img}}; DISK2=${DISK2_ARG:-${DISK2:-}}; RAM_MB=${RAM_MB:-7900}; GPU=${GPU:-auto}; CPUS=${CPUS:-1}
INPUT_IN=${INPUT_IN:-/var/tmp/xnu-input}; FB_DUMP=${FB_DUMP:-/var/tmp/xnu-fb.raw}
KEYSTORE=${KEYSTORE:-/var/tmp/xnu-keystore.bin}; NVRAM=${NVRAM:-/var/tmp/xnu-nvram.bin}; TRUSTCACHE=${TRUSTCACHE-xnu/trustcache-mac.bin}; IMAGE=${IMAGE:-xnu/kc.bin}
BOOTARGS=${BOOTARGS:-amfi_get_out_of_my_way=1 lp-sip0=2050 bt-transport-override=10}
ROOT_SNAPSHOT=${ROOT_SNAPSHOT:-}
CRYPTEX_UUID=${CRYPTEX_UUID:-}
BOOT_SLOT=
# A/B slots: the slot to boot (a pending trial, else the active one) gives the collection, trust cache, root snapshot and
# cryptex volume. A --disk start is of another disk, whose slots this file does not describe
if [ -z "$DISK_ARG" ] && [ -n "${SLOTS_CONF:-}" ]; then
  [ -f "$SLOTS_CONF" ] || { echo "xnulinux-boot.sh: SLOTS_CONF $SLOTS_CONF does not exist" >&2; exit 2; }
  . "$SLOTS_CONF"
  BOOT_SLOT=${PENDING_SLOT:-${ACTIVE_SLOT:-}}
  case $BOOT_SLOT in
    A|B) ;;
    *) echo "xnulinux-boot.sh: no slot A or B to boot in $SLOTS_CONF (PENDING_SLOT, ACTIVE_SLOT: '$BOOT_SLOT')" >&2; exit 2;;
  esac
  for k in IMAGE TRUSTCACHE SNAPSHOT CRYPTEX_UUID; do
    v=SLOT_${BOOT_SLOT}_$k
    [ -n "${!v:-}" ] || { echo "xnulinux-boot.sh: $SLOTS_CONF has no $v for slot $BOOT_SLOT" >&2; exit 2; }
  done
  eval "IMAGE=\$SLOT_${BOOT_SLOT}_IMAGE TRUSTCACHE=\$SLOT_${BOOT_SLOT}_TRUSTCACHE"
  eval "ROOT_SNAPSHOT=\$SLOT_${BOOT_SLOT}_SNAPSHOT CRYPTEX_UUID=\$SLOT_${BOOT_SLOT}_CRYPTEX_UUID"
  eval "SLOT_VER=\${SLOT_${BOOT_SLOT}_VERSION:-?} SLOT_BUILD=\${SLOT_${BOOT_SLOT}_BUILD:-?}"
  echo "slot: booting $BOOT_SLOT (macOS $SLOT_VER $SLOT_BUILD, snapshot $ROOT_SNAPSHOT${PENDING_SLOT:+, trial: ${TRIES_LEFT:-0} tries left})"
fi
: "${ROOT_UUID:?no ROOT_UUID (/var/tmp/mac.conf from mk-macvm-disk.sh)}" "${BOOT_UUID:?no BOOT_UUID}"
[ -d /sys/module/xnu ] && { echo "xnu.ko is loaded: a hosted system is running (sudo rmmod xnu first)" >&2; exit 1; }

K=/lib/modules/$(uname -r)/build
build() {	# a module; on failure its compiler errors, modpost's, and what make said when it stopped (no kernel headers)
  local log; log=$(make -s -C "$K" M="$PWD/$1" ${2:-} modules 2>&1) ||
    { { echo "$log" | grep -iE "error|\*\*\*" || echo "$log" | tail -5; } | head -20 >&2; exit 1; }
}
# fki built into the host kernel: vmlinux exports its symbols (the kernel's Module.symvers says so whether or not the
# driver has parameters, the only case it has a /sys/module entry). There is then no fki.ko to build or load, and a
# built-in fki of another FKI version is refused by xnu.ko's version check instead of an insmod of fki.ko that collides
# with the kernel's symbols.
# Without the running kernel's build tree (its package replaced by an update before the reboot) the modules already in
# the tree are used when modinfo shows they were built for this kernel. fki may then also be the one running (built in,
# or loaded at boot), which is left as it is: FKI_BUILTIN skips the fki.ko load below.
KVER=$(uname -r)
if [ -f "$K/Module.symvers" ]; then
  FKI_BUILTIN=$(awk '$2 == "fki_version" && $3 == "vmlinux" { print 1; exit }' "$K/Module.symvers")
  if [ -n "$FKI_BUILTIN" ]; then
    build xnu-ko
  else
    build fki-ko
    build xnu-ko "KBUILD_EXTRA_SYMBOLS=$PWD/fki-ko/Module.symvers"
  fi
else
  # (a module never built is not there: no version, not an error)
  XNU_VER=$(modinfo -F vermagic xnu-ko/xnu.ko 2>/dev/null | awk '{print $1}' || true)
  FKI_VER=$(modinfo -F vermagic fki-ko/fki.ko 2>/dev/null | awk '{print $1}' || true)
  if [ "$XNU_VER" = "$KVER" ] && { [ "$FKI_VER" = "$KVER" ] || [ -d /sys/module/fki ]; }; then
    echo "xnulinux-boot.sh: no $K/Module.symvers (the kernel's headers); using the modules built earlier for $KVER" >&2
    if [ "$FKI_VER" = "$KVER" ]; then FKI_BUILTIN=; else FKI_BUILTIN=1; fi
  else
    echo "xnulinux-boot.sh: no $K/Module.symvers (the kernel's headers) to build fki.ko and xnu.ko, and none built for $KVER" >&2
    exit 1
  fi
fi
# XNU prints a lot (console lines, kprintf): to the ring buffer only (journalctl -k, scripts/vm-dmesg-shell.sh), not the
# VM console, where a CPU printing waits for the console with interrupts off. Level 2, not 1: the console takes what is
# below its level, and fki_log_alert's lines (an XNU panic, an XNU CPU gone silent) are KERN_ALERT (1)
sudo dmesg -n "${CONLEVEL:-2}"
# fki has the hosted kernel's DRAM from its load at boot (scripts/vm-install-fki-service.sh): load it when it is not
# loaded, reload it only when it changed, with the same carve-out
if [ -z "$FKI_BUILTIN" ]; then
  CARVE="carve_base=$(cat /sys/module/fki/parameters/carve_base 2>/dev/null || echo 0x200000000) carve_mb=$(cat /sys/module/fki/parameters/carve_mb 2>/dev/null || echo 8156)"
  # Not loaded at all: its load at boot failed (after a kernel update fki.ko was still the old kernel's, until the build
  # above). Then with what xnulinux-fki.service loads it with, which is where a host's own carve-out is written down.
  if [ ! -d /sys/module/fki ]; then
    # (no such unit on a host where fki.ko is loaded by hand: sed's failure must not end the script here, under set -e)
    UNIT_ARGS=$(sed -n 's|^ExecStart=.*/fki-ko/fki\.ko  *||p' /etc/systemd/system/xnulinux-fki.service 2>/dev/null | head -1 || true)
    [ -z "$UNIT_ARGS" ] || CARVE=$UNIT_ARGS
  fi
  # (an fki.ko from before cpu_list has none: set -e must not stop here)
  CPULIST=$(tr -d '\n' 2>/dev/null < /sys/module/fki/parameters/cpu_list || true); [ -z "$CPULIST" ] || CARVE="$CARVE cpu_list=$CPULIST"
  # When FKI_ARGS explicitly selects carve_mb= (e.g. carve_mb=0 for dynamic ZONE_MOVABLE DRAM), do not prepend defaults.
  case " ${FKI_ARGS:-} " in *" carve_mb="*) CARVE=;; esac
  # srcversion is empty on both sides on a kernel without CONFIG_MODULE_SRCVERSION_ALL: not loaded is its own test
  SRCVERSION=$(modinfo -F srcversion fki-ko/fki.ko)
  if [ ! -d /sys/module/fki ] || [ "$(cat /sys/module/fki/srcversion 2>/dev/null)" != "$SRCVERSION" ]; then
    # they hold fki's /dev/xnu-hostcall and /dev/xnu-chan3; xnu-videod, started along with xnulinux.service, comes back below
    sudo systemctl stop xnudrmd 2>/dev/null || true
    VIDEOD=$(systemctl show -p ActiveState --value xnu-videod 2>/dev/null || true)
    case $VIDEOD in active|activating) sudo systemctl stop xnu-videod;; esac
    if [ -d /sys/module/fki ] && ! sudo rmmod fki 2>/dev/null; then
      # Ask any open xnu-sdl-viewer to temporarily release /dev/xnu-fb and /dev/xnu-input while fki reloads
      pkill -USR1 -x xnu-sdl-viewer 2>/dev/null || true
      for _ in $(seq 1 15); do
        sudo rmmod fki 2>/dev/null && break
        sleep 0.2
      done
    fi
    if [ -d /sys/module/fki ]; then
      echo "xnulinux-boot.sh: fki.ko is still in use and cannot be reloaded:" >&2
      sudo fuser -v /dev/xnu-* 2>&1 >&2 || true
      exit 1
    fi
    sudo insmod fki-ko/fki.ko $CARVE ${FKI_ARGS:-}
    case $VIDEOD in active|activating) sudo systemctl start --no-block xnu-videod;; esac
  fi
fi
HAS_MOVABLE=$(awk '/zone[[:space:]]+Movable/{m=1} m && /^[[:space:]]*present/{print $2; exit}' /proc/zoneinfo 2>/dev/null || echo 0)
[ "$(cat /sys/module/fki/parameters/carve_mb 2>/dev/null)" != 0 ] || [ "${HAS_MOVABLE:-0}" -gt 0 ] ||
  echo "fki has no carve-out (scripts/vm-install-fki-service.sh): the allocation from CMA may fail" >&2
bash scripts/vm-net-up.sh

# the hosted system's files on the host: the input queue, the framebuffer xnu.ko writes, the keystore (its console's
# input is no file: what is written to /dev/xnu-chan0, fki's channel 0, while it runs)
: > "$INPUT_IN"; : > "$FB_DUMP"
[ -s "$KEYSTORE" ] || truncate -s 1M "$KEYSTORE"	# persist keystore across boots (create once if missing)
[ -s "$NVRAM" ] || truncate -s 64K "$NVRAM"		# persist CHRP NVRAM across boots (create once if missing)
# XNU's DRAM is one physically contiguous block (GBs, from CMA): free the page cache and compact first. Right after the VM
# boots the allocation can still fail with the area free (a page in the way not yet migratable): wait and try again,
# for up to three minutes.
# Linux's device interrupts off the CPUs XNU takes (0..CPUS-1): a CPU running XNU's kernel holds Linux's interrupts
# until it next calls the host, so a disk completion routed there waits that long, and with several XNU CPUs one waiting
# for another's I/O can wait for good (as a hypervisor keeps device interrupts off its vCPUs' cores).
NCPU=$(nproc --all)
HOSTCPUS=	# Linux's CPUs that XNU does not take
if [ "$NCPU" -gt "$CPUS" ]; then
  # XNU's CPUs: Linux CPUs 0..CPUS-1, or the first CPUS of fki's cpu_list
  XCPUS=$(tr -d '\n' 2>/dev/null < /sys/module/fki/parameters/cpu_list || true)
  MASK=$(python3 -c "
l = [int(c) for c in '$XCPUS'.split(',') if c][:$CPUS] or list(range($CPUS))
m = (1 << $NCPU) - 1
for c in l: m &= ~(1 << c)
h = format(m, 'x')	# Linux reads a CPU mask in comma-separated groups of 32 bits
print(','.join(reversed([h[max(i - 8, 0):i] for i in range(len(h), 0, -8)])))")
  # what they were, for the stop or the end of the run to give back (kept when a start finds it there: the values are the first start's)
  [ -s /run/xnu-irq-affinity ] || for f in /proc/irq/default_smp_affinity /proc/irq/*/smp_affinity; do echo "$f $(cat "$f" 2>/dev/null)"; done | sudo tee /run/xnu-irq-affinity >/dev/null
  echo "$MASK" | sudo tee /proc/irq/default_smp_affinity >/dev/null 2>&1 || true
  write_each "$MASK" '/proc/irq/*/smp_affinity'
  HOSTCPUS=$(python3 -c "print(','.join(str(c) for c in range($NCPU) if 0x${MASK//,/} >> c & 1))")
fi
# GPU_CPUS: only CPUs of HOSTCPUS, for the same reason
if [ -n "${GPU_CPUS:-}" ]; then
  python3 - "$GPU_CPUS" "$HOSTCPUS" <<'PY' || { echo "gpu: GPU_CPUS=$GPU_CPUS is not a list of CPUs that XNU leaves to Linux (${HOSTCPUS:-none})" >&2; exit 1; }
import sys
def cpus(s):
    r = set()
    for part in s.split(","):
        a, _, b = part.partition("-")
        r |= set(range(int(a), int(b or a) + 1))
    return r
try: ok = bool(cpus(sys.argv[1])) and cpus(sys.argv[1]) <= cpus(sys.argv[2])
except ValueError: ok = False
sys.exit(not ok)
PY
fi
GPU_CPUS=${GPU_CPUS:-$HOSTCPUS}
idle_states_off
# Start xnudrmd BEFORE insmod xnu.ko and wait until it has opened /dev/xnu-hostcall and is serving:
# fast-booting guests (e.g. 16K pages) can open XnuDrm within ~4-5 s of insmod; restarting xnudrmd after
# insmod kills live DRM/Venus clients out from under WindowServer. Never restart xnudrmd while XNU runs.
sudo systemctl stop xnudrmd 2>/dev/null || true
sudo systemctl reset-failed xnudrmd 2>/dev/null || true
# Before=xnulinux.service: units stop in the reverse of their start order, so at the host's shutdown the GPU bridge
# outlives the hosted system. Stopped first, WindowServer aborts on its dead GPU and the shutdown from inside never ends.
if [ "$GPU" = remote ]; then
  # The renderer is another machine's (gpu/xnu-m2v-remote: xm2v-server there). xm2v-relay takes xnudrmd's place on the
  # host-call device and carries the hosted system's Metal calls to it; the boot-arg tells the hosted system's
  # libxnu_m2v to send them. With no relay the system would have no Metal device at all: no boot without it.
  : "${GPU_REMOTE:?GPU=remote needs GPU_REMOTE=host:port (the machine that runs xm2v-server)}"
  bash gpu/xnu-m2v-remote/build.sh relay
  sudo systemd-run -q --unit xnudrmd --collect -p Before=xnulinux.service ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} "$PWD/gpu/xnu-m2v-remote/xm2v-relay" "${GPU_REMOTE%:*}" "${GPU_REMOTE##*:}"
  DRM_READY=0
  DRM_INV=$(systemctl show -p InvocationID --value xnudrmd 2>/dev/null || true)	# this start's lines, not an earlier one's
  for _ in $(seq 1 50); do
    if [ -n "$DRM_INV" ] && sudo journalctl _SYSTEMD_INVOCATION_ID="$DRM_INV" -q --no-pager 2>/dev/null | grep "xm2v-relay: serving" >/dev/null; then
      DRM_READY=1; break
    fi
    DRM_STATE=$(systemctl show -p ActiveState --value xnudrmd 2>/dev/null || true)
    [ "$DRM_STATE" = active ] || [ "$DRM_STATE" = activating ] || break
    sleep 0.1
  done
  [ "$DRM_READY" = 1 ] || { echo "gpu: xm2v-relay did not start (journalctl -u xnudrmd)" >&2; sudo systemctl stop xnudrmd 2>/dev/null || true; exit 1; }
  echo "gpu: the renderer is $GPU_REMOTE (xm2v-relay: journalctl -u xnudrmd)"
  BOOTARGS="$BOOTARGS xm2v-remote=1"
elif [ "$GPU" != off ] && [ -e /dev/dri/renderD128 ]; then
  make -s -C gpu/xnu-drm >/dev/null
  # off XNU's CPUs, the render server it starts too: a thread woken on a CPU that XNU holds runs when XNU next calls the host
  # NVIDIA's driver keeps compiled pipelines on disk only where it has a directory, by default under HOME, which a system
  # unit has not: without one, every process of the hosted system compiles its pipelines again (one of CoreAnimation's: 1.5 s)
  sudo systemd-run -q --unit xnudrmd --collect -p Before=xnulinux.service ${GPU_CPUS:+-p CPUAffinity="$GPU_CPUS"} \
    -p CacheDirectory=xnudrmd -p CacheDirectoryMode=0700 -p Environment=__GL_SHADER_DISK_CACHE_PATH=/var/cache/xnudrmd "$PWD/gpu/xnu-drm/xnudrmd"
  DRM_READY=0
  DRM_INV=$(systemctl show -p InvocationID --value xnudrmd 2>/dev/null || true)
  for _ in $(seq 1 100); do
    if [ -n "$DRM_INV" ] && sudo journalctl _SYSTEMD_INVOCATION_ID="$DRM_INV" -q --no-pager 2>/dev/null | grep "xnudrmd: serving" >/dev/null; then
      DRM_READY=1; break
    fi
    DRM_STATE=$(systemctl show -p ActiveState --value xnudrmd 2>/dev/null || true)
    [ "$DRM_STATE" = active ] || [ "$DRM_STATE" = activating ] || break
    sleep 0.1
  done
  if [ "$DRM_READY" = 1 ]; then
    echo "gpu: xnudrmd ready on /dev/dri/renderD128 (journalctl -u xnudrmd)"
    # GPU name for System Information (override: GPU_MODEL=)
    GPU_MODEL=${GPU_MODEL:-$(nvidia-smi --query-gpu=name --format=csv,noheader 2>/dev/null | head -1 || true)}
  else
    echo "gpu: xnudrmd did not become ready within 10 s (journalctl -u xnudrmd); continuing with GPU=off" >&2
    sudo systemctl stop xnudrmd 2>/dev/null || true
  fi
fi
# Chip name for System Information (override: SOC_NAME=)
XCPU0=$( (tr -d '\n' 2>/dev/null < /sys/module/fki/parameters/cpu_list || true) | cut -d, -f1); XCPU0=${XCPU0:-0}
SOC_NAME=${SOC_NAME:-$(lscpu -e=CPU,MODELNAME 2>/dev/null | awk -v c="$XCPU0" '$1 == c { $1 = ""; sub(/^ +/, ""); print }' || true)}
[ "$SOC_NAME" = - ] && SOC_NAME=	# lscpu's "-": the CPU has no model name (a guest)
# Serial number and ECID, from the disk's boot UUID: each disk is a machine of its own (its UDID and hardware UUID come
# from the ECID), the same at every start
ID=$(printf %s "$BOOT_UUID" | sha256sum | tr a-f A-F)
SERIAL=${SERIAL:-XN${ID:0:10}}; ECID=${ECID:-0x${ID:10:12}}
# Memory type and maker, from the firmware's memory devices
DMI=$(sudo dmidecode -t 17 2>/dev/null || true)
dmi() { awk -F': ' -v k="$1" '$1 ~ "^[ \t]*" k "$" && $2 !~ /^(Unknown|Other|Not Specified|Not Provided|To Be Filled.*)?$/ { print $2; exit }' <<< "$DMI"; }
DRAM_TYPE=${DRAM_TYPE:-$(dmi Type)}; DRAM_VENDOR=${DRAM_VENDOR:-$(dmi Manufacturer)}
# The disk's medium, from the block device under it
DISK_DEV=$DISK; [ -b "$DISK_DEV" ] || DISK_DEV=$(findmnt -no SOURCE -T "$DISK" 2>/dev/null || true)
case $(lsblk -dno ROTA "$DISK_DEV" 2>/dev/null | tr -d ' ' || true) in
  0) DISK_MEDIUM=${DISK_MEDIUM:-Solid State};;
  1) DISK_MEDIUM=${DISK_MEDIUM:-Rotational};;
esac
NAMES=("serial=$SERIAL" "ecid=$ECID")
[ -n "${MLB:-}" ] && NAMES+=("mlb=$MLB")
[ -n "${MODEL_NUMBER:-}" ] && NAMES+=("model_number=$MODEL_NUMBER")
[ -n "${REGION_INFO:-}" ] && NAMES+=("region_info=$REGION_INFO")
[ -n "${SOC_NAME:-}" ] && NAMES+=("soc_name=\"$SOC_NAME\"")
[ -n "${GPU_MODEL:-}" ] && NAMES+=("gpu_model=\"$GPU_MODEL\"")
[ -n "${DRAM_TYPE:-}" ] && NAMES+=("dram_type=\"$DRAM_TYPE\"")
[ -n "${DRAM_VENDOR:-}" ] && NAMES+=("dram_vendor=\"$DRAM_VENDOR\"")
[ -n "${DISK_MEDIUM:-}" ] && NAMES+=("disk_medium=\"$DISK_MEDIUM\"")
# mode=3: the kernel collection; the run lasts until the hosted system halts.
# insmod returns when the run ends: it runs detached, its output in /var/tmp/xnu-insmod.log.
START=$(date +%s)	# the run's log (--wait) starts here, so a failure while xnu.ko loads is in it
for try in 1 2 3 4 5 6 7 8 9; do
  if [ "$(cat /sys/module/fki/parameters/carve_mb 2>/dev/null || echo 0)" = 0 ]; then
    # With ZONE_MOVABLE (movablecore=), alloc_contig_range(GFP_HIGHUSER_MOVABLE) migrates/reclaims only the target
    # window on try 1 without flushing Linux's whole desktop cache; only flush caches on retries or legacy CMA.
    if [ "${HAS_MOVABLE:-0}" -eq 0 ] || [ "$try" -gt 1 ]; then
      sync; echo 3 | sudo tee /proc/sys/vm/drop_caches >/dev/null; echo 1 | sudo tee /proc/sys/vm/compact_memory >/dev/null
    fi
  fi
  sudo dmesg -C
  sudo setsid nohup insmod xnu-ko/xnu.ko mode=3 cpus="$CPUS" ram_mb="$RAM_MB" image="$IMAGE" \
    ${TRUSTCACHE:+trustcache="$TRUSTCACHE"} ${ROOT_SNAPSHOT:+root_snapshot="$ROOT_SNAPSHOT"} \
    ${CRYPTEX_UUID:+cryptex_uuid="$CRYPTEX_UUID"} \
    disk="$DISK" ${DISK2:+disk2="$DISK2"} root_uuid="$ROOT_UUID" boot_uuid="$BOOT_UUID" preboot_uuid="$BOOT_UUID" \
    input_in="$INPUT_IN" fb_dump="$FB_DUMP" keystore="$KEYSTORE" nvram="$NVRAM" bootargs="\"$BOOTARGS\"" "${NAMES[@]}" ${XNU_ARGS:-} \
    > /var/tmp/xnu-insmod.log 2>&1 < /dev/null &
  # Wait until xnu.ko has its DRAM or has given up, not a fixed time: migrating GBs out of ZONE_MOVABLE can take longer
  # than 5 s before alloc_contig_range fails (8.8 s seen with ~36 GB of page cache there), and a failure found after the
  # check below skips every retry. A carve-out error or an insmod that is gone ends the wait too; 120 s at most.
  for _ in $(seq 240); do
    sleep 0.5
    # (grep -c, not -q: under pipefail a dmesg cut off by an early -q fails with EPIPE ("dmesg: write error") once the
    # ring outgrows the pipe, and the wait went on for its whole 120 s with XNU long up)
    sudo dmesg | grep -acE "xnu: contiguous (DRAM at phys|allocation failed)|fki: carve-out .* (overlaps|is not all RAM)" >/dev/null && break
    pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null || break
  done
  if sudo dmesg | grep -aE "fki: carve-out .* (overlaps|is not all RAM)" >/dev/null; then	# a configuration error: no retry
    sudo dmesg | grep -aE "fki: carve-out .* (overlaps|is not all RAM)" >&2
    sudo systemctl stop xnudrmd 2>/dev/null || true
    exit 1
  fi
  sudo dmesg | grep -a "contiguous allocation failed" >/dev/null || break
  if [ $try = 9 ]; then
    echo "no contiguous memory for XNU (ZONE_MOVABLE present=${HAS_MOVABLE:-0} pages, CMA: $(grep CmaFree /proc/meminfo))" >&2
    sudo systemctl stop xnudrmd 2>/dev/null || true
    exit 1
  fi
  echo "no contiguous memory for XNU yet: trying again in 20 s"; sleep 20
done
# insmod gone and no xnu.ko: it did not load (no disk or collection, a parameter out of range)
if ! pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null && [ ! -d /sys/module/xnu ]; then
  # with what xnu.ko itself said last: insmod only has the error number's words, and for a file xnu.ko did not find (the
  # collection, the trust cache, the disk: -2) those are "Unknown symbol in module"
  echo "xnu.ko did not load: $(cat /var/tmp/xnu-insmod.log)" >&2
  # (xnu.ko said nothing when Linux itself refused the load, as for a parameter longer than it takes: grep's status
  # must not end the script here, before the GPU bridge is stopped)
  { sudo dmesg | grep -a "fki: xnu: " | tail -3 | sed 's/^\[[^]]*\] */  /' >&2; } || true
  if [ $WAIT = 0 ]; then
    sudo systemctl stop xnudrmd 2>/dev/null || true
    exit 1
  fi
  # --wait has said why as well, and goes on to keep the run's log and to end with 3, as for any run that ended
else
  echo "booting: console scripts/xnu-console.sh, screen tools/hosted/fb2png.py $FB_DUMP screen.png"
  [ $WAIT = 1 ] || exit 0
fi

# --wait: until the run ends (insmod returns), then keep its kernel log and say how it ended: 0 a halt (from inside, or
# a stop asked for), 2 an XNU panic, 4 a restart the hosted system asked for, 3 the run ended otherwise
collect() {	# the run's kernel log, kept; the status says how it ended
  local LOGDIR=/var/log/xnulinux LOG
  # insmod has returned but xnu.ko stays loaded after a run that ended by itself (a panic, a halt): unload it, or the
  # next start (systemd's restart after a panic) finds it and refuses
  # (a stop that was asked for unloads it as well: whichever of the two gets there second finds it gone)
  if [ -d /sys/module/xnu ]; then sudo rmmod xnu 2>/dev/null || [ ! -d /sys/module/xnu ] || echo "xnu.ko did not unload" >&2; fi
  drm_stop
  # XNU's CPUs are Linux's again, as after a stop: a run that ended by itself otherwise left them out of the deep idle states
  idle_states_on
  irqs_back
  sudo mkdir -p "$LOGDIR"
  LOG=$LOGDIR/run-$(date -d @"$START" +%Y%m%d-%H%M%S).log
  # (no line of fki's at all when xnu.ko did not load: set -e must not end the script here, before it says how the run ended)
  { cat /var/tmp/xnu-insmod.log; sudo journalctl -k -q -o short-monotonic --no-pager --since @"$START" | grep -a "fki:" || true; } |
    sudo tee "$LOG" >/dev/null
  ls -1t "$LOGDIR"/run-*.log | tail -n +21 | xargs -r sudo rm -f	# the last 20 runs
  # how it ended is in xnu.ko's own lines, not in what the hosted console printed (the log has those too: a console that
  # showed the words "XNU panic" turned a clean shutdown into a panic, and systemd started the system again)
  # (grep -c, not -q: under pipefail the first grep, cut off by an early -q, fails with SIGPIPE on a long log)
  said() { grep -av "fki: darwin console: " "$LOG" | grep -ac "$1" >/dev/null; }
  local rc
  if said "XNU panic"; then echo "the hosted system panicked: $LOG" >&2; rc=2
  # shut down from inside (shutdown -h, the Apple menu): a halt is a clean end; a restart ends with 4 for systemd to start it again
  # (checked before the stop: the other CPUs log "run stopped by the host" as they leave after it)
  elif said "xnu: the hosted system halted"; then echo "the hosted system shut down: $LOG"; rc=0
  elif said "xnu: the hosted system asked for a restart"; then echo "the hosted system restarts: $LOG"; rc=4
  elif [ "${1:-}" = stopped ] || said "run stopped by the host"; then echo "the hosted system stopped: $LOG"; rc=0
  else echo "the run ended: $LOG" >&2; rc=3
  fi
  # A/B slots: a panic or a failed start of a trial boot counts down its TRIES_LEFT (xnulinux-slot _boot-failed), and
  # at zero GOOD_SLOT is booted again (systemd's Restart=on-failure starts it)
  if [ "$rc" -eq 2 ] || [ "$rc" -eq 3 ]; then
    if [ -n "$BOOT_SLOT" ]; then
      # the run's own status stays the exit status; a slot file that cannot be updated says so
      scripts/xnulinux-slot --conf "$SLOTS_CONF" _boot-failed "$BOOT_SLOT" "$rc" ||
        echo "xnulinux-boot.sh: could not count the failed trial boot of slot $BOOT_SLOT in $SLOTS_CONF" >&2
    fi
  fi
  return "$rc"
}
# systemctl stop: ExecStop (xnulinux-boot.sh stop) ends the run, then systemd sends this script SIGTERM
trap 'while pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null; do sleep 1; done; collect stopped; exit $?' TERM
while pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null; do sleep 2 & wait $!; done
collect; exit $?
