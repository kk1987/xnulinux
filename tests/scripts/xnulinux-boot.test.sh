#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# scripts/xnulinux-boot.sh (start, --wait, stop) and scripts/install-service.sh on a stand-in host. The scripts are the
# repository's, with one change made here: the system paths they name (/sys/module, /proc/irq, /run, /etc, /var/tmp,
# /var/log, /dev/dri, /dev/xnu-chan0, /sys/devices/system/cpu, /lib/modules) start under a temporary directory. sudo runs its command; make, insmod,
# rmmod, dmesg, journalctl, systemctl are stand-ins. The stand-in insmod of xnu.ko "runs" as the real one does (it
# returns when the run ends) and ends as its scenario says: by a halt, a panic, a stop, or by not loading at all. Its
# hosted system shuts down when the stop types a shutdown into its console, unless the scenario is "deaf" (nothing
# typed ends it) or "blocked" (an app holds up loginwindow's shutdown; shutdown -h ends it).
. "$(dirname "$0")/lib.sh"
[ "$(uname -s)" = Linux ] || { echo "skipped: xnulinux-boot.sh is for the Linux host (bash 4, GNU date, /proc)"; exit 0; }
! pgrep -f "insmod xnu-ko/xnu.ko" > /dev/null || { echo "skipped: a hosted system is being started on this machine"; exit 0; }
sandbox_repo
P=$T/repo; R=$T/root; export R
mkdir -p "$P/fki-ko" "$P/xnu-ko" "$P/gpu/xnu-drm"
echo 'echo "vm-net-up: stand-in"' > "$P/scripts/vm-net-up.sh"
for s in xnulinux-boot.sh install-service.sh; do	# the system paths, under $R
  sed -e "s|/sys/module|$R/sys/module|g" -e "s|/sys/devices/system/cpu|$R/sys/devices/system/cpu|g" -e "s|/proc/irq|$R/proc/irq|g" \
    -e "s|/proc/sys/vm|$R/proc/sys/vm|g" -e "s|/run/xnu-irq-affinity|$R/run/xnu-irq-affinity|g" -e "s|/etc/|$R/etc/|g" \
    -e "s|/var/tmp|$R/var/tmp|g" -e "s|/var/log/xnulinux|$R/var/log/xnulinux|g" -e "s|/dev/dri|$R/dev/dri|g" -e "s|/dev/xnu-chan0|$R/dev/xnu-chan0|g" -e "s|/lib/modules|$R/lib/modules|g" \
    "$REPO/scripts/$s" > "$P/scripts/$s"
done

stub sudo <<'EOF'
[ "${1:-}" != -k ] || { [ ! -e "$T/sudo-asks" ] || exit 1; shift; }	# -k: not on a password typed a moment ago
while [ $# -gt 0 ]; do case $1 in -n|-E) shift;; *=*) export "$1"; shift;; *) break;; esac; done
exec "$@"
EOF
stub make <<'EOF'
[ ! -e "$T/make-fails" ] || { echo "fki.c:1:1: error: the stand-in make was told to fail"; exit 2; }
for a in "$@"; do case $a in M=*) d=${a#M=}; n=$(basename "$d"); : > "$d/${n%-ko}.ko";; esac; done
EOF
stub modinfo <<'EOF'
case " $* " in *" vermagic "*)	# prebuilt: the modules in the tree were built for the running kernel
  [ ! -e "$T/prebuilt" ] || echo "$(uname -r) SMP preempt mod_unload aarch64"; exit 0;; esac
[ -e "$T/no-srcversion" ] && echo || echo SRC1	# a kernel without CONFIG_MODULE_SRCVERSION_ALL: an empty field
EOF
stub nproc <<'EOF'
echo 4
EOF
stub lscpu < /dev/null
stub dmidecode <<'EOF'
printf 'Memory Device\n\tSize: No Module Installed\n\tType: Unknown\n\tManufacturer: Not Specified\n'
printf 'Memory Device\n\tSize: 128 GB\n\tType: LPDDR5\n\tType Detail: Synchronous\n\tManufacturer: SK Hynix\n\tPart Number: To Be Filled by OEM\n'
EOF
stub findmnt <<'EOF'
[ -e "$T/no-device" ] || echo /dev/stand-in1	# no-device: the disk is on no block device (a tmpfs)
EOF
stub lsblk <<'EOF'
[ "${*: -1}" = /dev/stand-in1 ] || { echo "lsblk: ${*: -1}: not a block device" >&2; exit 32; }
[ -e "$T/rotates" ] && echo 1 || echo 0
EOF
stub sync < /dev/null
stub systemctl <<'EOF'	# xnudrmd's freezer, with what XNU's pause was at each change
Z=$R/sys/module/fki/parameters/pause
case "$*" in
"freeze xnudrmd") echo "freeze pause=$(cat "$Z")" >> "$T/freezer"; : > "$T/frozen";;
"thaw xnudrmd") echo "thaw pause=$(cat "$Z")" >> "$T/freezer"; rm -f "$T/frozen";;
"show -P FreezerState xnudrmd") [ -e "$T/frozen" ] && echo frozen || echo running;;
esac
EOF
stub tee <<'EOF'	# the kernel shows a bool parameter as Y or N
case ${*: -1} in
*/fki/parameters/pause) read -r v; [ "$v" = 1 ] && echo Y > "${*: -1}" || echo N > "${*: -1}";;
*) PATH=${PATH#*:} exec tee "$@";;
esac
EOF
stub systemd-run < /dev/null
stub sleep <<'EOF'
case $1 in 20) set -- 0.3;; 5) set -- 0.6;; 3|2|1) set -- 0.2;; esac	# the script's waits, shortened
PATH=${PATH#*:} exec sleep "$@"
EOF
stub timeout <<'EOF'
[ "$1" != 2 ] || set -- 0.5 "${@:2}"	# the stop's wait for the console, shortened
PATH=${PATH#*:} exec timeout "$@"
EOF
stub dmesg <<'EOF'
case ${1:-} in -n) echo "$2" > "$T/conlevel";; -C) : > "$T/ring";; *) cat "$T/ring";; esac
EOF
stub journalctl <<'EOF'
case " $* " in *" -k "*) cat "$T/klog";; esac
EOF
cat > "$T/bin/klog" <<'EOF'	# one kernel log record, as the ring buffer and journald show it
#!/bin/bash
t=$(awk '{printf "%12.6f", $1}' /proc/uptime)
echo "[$t] $*" >> "$T/ring"; echo "[$t] host kernel: $*" >> "$T/klog"
EOF
chmod +x "$T/bin/klog"; export T
stub rmmod <<'EOF'
case ${RMMOD:-} in
lost) rm -rf "$R/sys/module/$1"; echo "rmmod: ERROR: Module $1 is not currently loaded" >&2; exit 1;;	# another rmmod got there first
busy) echo "rmmod: ERROR: Module $1 is in use" >&2; exit 1;;
busy-until-signal) [ -e "$T/viewer-signalled" ] || { echo "rmmod: ERROR: Module $1 is in use" >&2; exit 1; };;	# a viewer holds fki's devices
esac
[ -d "$R/sys/module/$1" ] || { echo "rmmod: ERROR: Module $1 is not currently loaded" >&2; exit 1; }
rm -rf "$R/sys/module/$1"
EOF
real_pkill=$(command -v pkill)
stub pkill <<EOF	# a viewer's SIGUSR1 is noted, not sent; the test's own pkill -f of its stand-ins is the real one
case \$1 in -USR1) touch "\$T/viewer-signalled";; *) exec $real_pkill "\$@";; esac
EOF
stub fuser <<'EOF'
echo "fki's devices: held by a stand-in"
EOF
stub insmod <<'EOF'
case $1 in
*fki.ko)
  mkdir -p "$R/sys/module/fki/parameters"; echo N > "$R/sys/module/fki/parameters/pause"; echo SRC1 > "$R/sys/module/fki/srcversion"; : > "$R/sys/module/fki/parameters/cpu_list"
  for a in "$@"; do case $a in carve_base=*|carve_mb=*) echo "${a#*=}" > "$R/sys/module/fki/parameters/${a%%=*}";; esac; done
  exit 0;;
esac
read -r how after < "$T/scenario"
case $how in
noload) echo "insmod: ERROR: could not insert module $1: Unknown symbol in module" >&2; exit 1;;	# before the module's init
refused) klog "fki: xnu: FKI caps 0x000000000000000c"; klog "fki: xnu: cannot read the trust cache, err 0xfffffffffffffffe"
  echo "insmod: ERROR: could not insert module $1: Unknown symbol in module" >&2; exit 1;;	# xnu.ko's init returned -2
esac
mkdir -p "$R/sys/module/xnu/parameters"; echo 0 > "$R/sys/module/xnu/parameters/stop_run"
klog "fki: xnu: mode=3: the kernel collection"
klog "fki: xnu: contiguous DRAM at phys 0x0000000400000000"	# what the start waits for (without it, its whole 120 s)
klog "fki: darwin console: xnulinux# "
s=$SECONDS
while :; do
  if [ "$(cat "$R/sys/module/xnu/parameters/stop_run" 2>/dev/null)" = 1 ]; then klog "fki: xnu: run stopped by the host (stop_run)"; exit 0; fi
  # (a regular file only: a FIFO stands for a console that takes nothing, and grep on it would wait for a writer)
  if [ -f "$R/dev/xnu-chan0" ] && case $how in
      deaf) false;;
      blocked) grep -qx 'shutdown -h now || halt' "$R/dev/xnu-chan0";;
      *) grep -q 'event aevtshut.*|| shutdown -h now || halt$' "$R/dev/xnu-chan0";;
    esac; then
    klog "fki: xnu: the hosted system halted: run ended"; exit 0; fi	# the module stays loaded, as after any halt
  if [ -n "${after:-}" ] && [ $((SECONDS - s)) -ge "$after" ]; then
    case $how in
    halt) klog "fki: xnu: the hosted system halted: run ended";;
    panic) klog "fki: xnu: XNU panic:"; klog "fki: panic(cpu 0 caller 0xfffffe0000000000): stand-in";;
    longpanic) klog "fki: xnu: XNU panic:"	# and a long log after it
      seq 1 50000 | sed 's/^/[0.000000] host kernel: fki: xnu: monitor line /' >> "$T/klog";;
    esac
    exit 0	# the module stays loaded after a run that ended by itself
  fi
  sleep 0.1
done
EOF

host() {	# a host after its boot: fki.ko loaded by its unit (unless FKI=no), nothing running; $1: how xnu.ko's run will go
  pkill -f "$T/bin/insmod" 2>/dev/null; rm -rf "$R"
  mkdir -p "$R/sys/module" "$R/proc/irq/1" "$R/proc/irq/2" "$R/proc/sys/vm" "$R/run" "$R/etc/systemd/system" "$R/var/tmp" "$R/dev"
  for c in 0 1 2 3; do mkdir -p "$R/sys/devices/system/cpu/cpu$c/cpuidle/state1"; echo 0 > "$R/sys/devices/system/cpu/cpu$c/cpuidle/state1/disable"; done
  echo f > "$R/proc/irq/default_smp_affinity"; echo f > "$R/proc/irq/1/smp_affinity"; echo 3 > "$R/proc/irq/2/smp_affinity"
  printf 'ROOT_UUID=11111111-2222-3333-4444-555555555555\nBOOT_UUID=66666666-7777-8888-9999-000000000000\n' > "$R/var/tmp/mac.conf"
  mkdir -p "$R/lib/modules/$(uname -r)/build"; : > "$R/lib/modules/$(uname -r)/build/Module.symvers"	# no fki in vmlinux
  : > "$T/ring"; : > "$T/klog"; : > "$T/calls"; rm -f "$T/conlevel" "$T/no-srcversion" "$T/no-device" "$T/rotates" "$T/viewer-signalled" "$T/prebuilt"; echo "${1:-run}" > "$T/scenario"
  [ "${FKI:-}" = no ] || insmod fki-ko/fki.ko carve_base=0x200000000 carve_mb=8156
}
boot() { /bin/bash "$P/scripts/xnulinux-boot.sh" "$@" > "$T/out" 2>&1; }
is() { [ "$(cat "$1" 2>/dev/null)" = "$2" ]; }	# is FILE TEXT
log() { ls "$R"/var/log/xnulinux/run-*.log 2>/dev/null | head -1; }

# ---- a start, and a stop
host; boot; s=$?
check "a start names the hosted system's serial number after the disk's boot UUID: XN and ten hex digits" \
  called '^insmod xnu-ko/xnu.ko .* serial=XN278EC6A360( |$)'
check "... and its ECID: the twelve hex digits after them" called '^insmod xnu-ko/xnu.ko .* ecid=0x68C0901295E6( |$)'
check "... the memory's type and maker, each the first a memory device states" called '^insmod xnu-ko/xnu.ko .* dram_type="LPDDR5" dram_vendor="SK Hynix"'
check '... and a disk on a device that does not rotate as solid state' called '^insmod xnu-ko/xnu.ko .* disk_medium="Solid State"'
check 'a start returns 0 once the hosted system runs, and says where its console is' [ $s = 0 -a "$(grep -c '^booting: ' "$T/out")" = 1 ]
check '... the console level lets an alert (an XNU panic) through to the VM console: 2' is "$T/conlevel" 2
check "... Linux's device interrupts are off XNU's CPU (CPUS=1 of 4: mask e)" is "$R/proc/irq/default_smp_affinity" e
check "... XNU's CPU is out of the deep idle states, the others are not" [ "$(cat "$R"/sys/devices/system/cpu/cpu[01]/cpuidle/state1/disable | tr -d '\n')" = 10 ]
check '... and xnu.ko is given no console input file: its console reads channel 0' not called '^insmod xnu-ko/xnu.ko .*console_in='
boot stop; s=$?
check 'stop ends it: status 0, xnu.ko unloaded' [ $s = 0 -a ! -d "$R/sys/module/xnu" -a "$(grep -c '^hosted system stopped' "$T/out")" != 0 ]
check '... by a shutdown typed into the hosted console (channel 0), and nothing else' \
  [ "$(wc -l < "$R/dev/xnu-chan0")" = 1 ] && grep -q 'loginwindow.*aevtshut' "$R/dev/xnu-chan0"
check '... a line of ASCII only (the channel is not 8-bit clean)' not grep -qP '[^\x20-\x7e]' "$R/dev/xnu-chan0"
check '... which ended the run by itself: no stop_run' not grep -q 'run stopped by the host' "$T/klog"
check '... and gives the interrupts their CPUs back, each its own (f, f, 3)' \
  [ "$(cat "$R/proc/irq/default_smp_affinity" "$R/proc/irq/1/smp_affinity" "$R/proc/irq/2/smp_affinity" | tr '\n' ' ')" = "f f 3 " ]
check '... and the idle states' is "$R/sys/devices/system/cpu/cpu0/cpuidle/state1/disable" 0
check '... with nothing left in /run' [ ! -e "$R/run/xnu-irq-affinity" ]

# ---- IDLE_CMD: the host's own say in the idle states, after the start took XNU's CPUs out of them
host; I="$R/sys/devices/system/cpu/cpu0/cpuidle/state1/disable"
printf '#!/bin/sh\ncp "%s" "%s"; echo 0 > "%s"\n' "$I" "$T/idle-before" "$I" > "$T/idle-cmd"; chmod +x "$T/idle-cmd"
echo "IDLE_CMD=$T/idle-cmd" > "$R/etc/xnulinux.conf"; boot; s=$?
check 'IDLE_CMD runs after the start took the CPU out of the deep idle states, and what it sets stays' \
  eval '[ $s = 0 ] && is "$T/idle-before" 1 && is "$I" 0'
boot stop
host; echo 'IDLE_CMD=false' > "$R/etc/xnulinux.conf"; boot; s=$?
check '... one that fails is reported and does not stop the start' eval '[ $s = 0 ] && is "$I" 1 && grep -q "^IDLE_CMD (false) failed" "$T/out"'
boot stop

# ---- pause and resume
host; boot; I="$R/sys/devices/system/cpu/cpu0/cpuidle/state1/disable"; Z="$R/sys/module/fki/parameters/pause"
rm -f "$T/freezer" "$T/frozen"; boot pause; s=$?
check 'pause parks XNU, then freezes the GPU bridge, and gives the CPU its idle states back' \
  eval '[ $s = 0 ] && is "$Z" Y && is "$T/freezer" "freeze pause=Y" && is "$I" 0'
boot resume; s=$?
check 'resume thaws the GPU bridge before XNU runs again, and takes the idle states back' \
  eval '[ $s = 0 ] && is "$Z" N && [ "$(tail -1 "$T/freezer")" = "thaw pause=Y" ] && is "$I" 1'
boot pause; boot stop; s=$?
check 'a stop during a pause resumes first, then shuts down from inside' \
  eval '[ $s = 0 ] && [ ! -e "$T/frozen" ] && [ ! -d "$R/sys/module/xnu" ] && ! grep -q "run stopped by the host" "$T/klog"'
boot pause; s=$?
check 'pause with no hosted system running: refused' [ $s = 1 ]
boot pause now; s=$?
check 'pause is said alone: status 2' [ $s = 2 ]

# ---- a stop whose loginwindow shutdown an app holds up (STOP_WAIT s): shutdown -h
host blocked; boot
STOP_WAIT=1 boot stop; s=$?
check 'stop, loginwindow held up for STOP_WAIT: status 0, xnu.ko unloaded, and says so' \
  [ $s = 0 -a ! -d "$R/sys/module/xnu" -a "$(grep -c '^the hosted system did not shut down within 1 s: shutdown -h' "$T/out")" = 1 ]
check '... shutdown -h typed after the loginwindow line, and nothing more' \
  [ "$(sed -n 2p "$R/dev/xnu-chan0")" = 'shutdown -h now || halt' -a "$(wc -l < "$R/dev/xnu-chan0")" = 2 ]
check '... which ended the run: no stop_run' not grep -q 'run stopped by the host' "$T/klog"

# ---- a stop when nothing typed ends the run (STOP_WAIT, then STOP_FORCE_WAIT s): a sync, then stop_run
host deaf; boot
STOP_WAIT=1 STOP_FORCE_WAIT=1 boot stop; s=$?
check 'stop, no halt after either shutdown: status 0, xnu.ko unloaded, and says so' \
  [ $s = 0 -a ! -d "$R/sys/module/xnu" -a "$(grep -c '^the hosted system did not halt within 1 s more: stopping it' "$T/out")" = 1 ]
check '... after both shutdowns, a sync typed into the hosted console' [ "$(sed -n 3p "$R/dev/xnu-chan0")" = sync -a "$(wc -l < "$R/dev/xnu-chan0")" = 3 ]
check '... and the run ended by stop_run' grep -q 'run stopped by the host (stop_run)' "$T/klog"
host; boot
STOP_WAIT=0 boot stop; s=$?
check 'stop with STOP_WAIT=0: no shutdown, only the sync and stop_run' [ $s = 0 ] && is "$R/dev/xnu-chan0" sync

# ---- the disk's medium
host; touch "$T/rotates"; boot; boot stop
check 'a disk on a device that rotates: rotational' called '^insmod xnu-ko/xnu.ko .* disk_medium="Rotational"'
host; touch "$T/no-device"; boot; boot stop
check 'a disk on no block device: no medium' not called '^insmod xnu-ko/xnu.ko .*disk_medium='
host; touch "$T/no-device"; SERIAL=XN0000000001 ECID=0x1234 DISK_MEDIUM=Rotational boot; boot stop
check '... SERIAL, ECID and DISK_MEDIUM given: those' called '^insmod xnu-ko/xnu.ko .* serial=XN0000000001 ecid=0x1234 .*disk_medium="Rotational"'

# ---- a start whose xnu.ko does not load
host refused; boot; s=$?
check 'a start whose xnu.ko did not load fails' [ $s = 1 ]
check '... does not say "booting"' not grep -q '^booting' "$T/out"
check "... and says why in xnu.ko's own words, under insmod's" \
  [ "$(grep -A2 '^xnu.ko did not load: insmod: ERROR' "$T/out" | tail -1)" = "  fki: xnu: cannot read the trust cache, err 0xfffffffffffffffe" ]
host noload; boot; s=$?
check 'a start whose load Linux itself refused (nothing of xnu.ko in the kernel log): status 1, with insmod'"'"'s words' \
  [ $s = 1 -a "$(grep -c '^xnu.ko did not load: insmod: ERROR' "$T/out")" = 1 ]
check '... and the last thing it does is stop the GPU bridge (it did not end at the empty search of the kernel log)' \
  [ "$(tail -1 "$T/calls")" = "systemctl stop xnudrmd" ]
host noload; boot --wait; s=$?
check '--wait, the kernel having logged nothing of fki: status 3 and a message with the log' [ $s = 3 -a "$(grep -c "^the run ended: $R/var/log/xnulinux/run-" "$T/out")" != 0 ]
check '... and it says that xnu.ko did not load, as the plain start does, and not "booting"' \
  [ "$(grep -c '^xnu.ko did not load: insmod: ERROR' "$T/out")$(grep -c '^booting' "$T/out")" = 10 ]

# ---- --wait: how the run ended
host 'panic 1'; boot --wait; s=$?
check '--wait, an XNU panic: status 2, "panicked"' [ $s = 2 -a "$(grep -c '^the hosted system panicked: ' "$T/out")" != 0 ]
check "... the run's log is kept, with the panic" grep -q 'fki: xnu: XNU panic:' "$(log)"
check '... xnu.ko is unloaded and the interrupts are back (a run that ended by itself)' [ ! -d "$R/sys/module/xnu" -a "$(cat "$R/proc/irq/default_smp_affinity")" = f ]
host 'longpanic 1'; boot --wait; s=$?
check '--wait, an XNU panic with a long log after it: status 2, "panicked"' [ $s = 2 -a "$(grep -c '^the hosted system panicked: ' "$T/out")" != 0 ]
host 'halt 2'; /bin/bash "$P/scripts/xnulinux-boot.sh" --wait > "$T/out" 2>&1 & w=$!
wait_for 10 grep -q '^booting' "$T/out"
klog "fki: darwin console: # grep -c 'XNU panic' /var/log/notes"; klog "fki: darwin console: XNU panic: 3 lines"
wait $w; s=$?
check '--wait, a clean halt of a system whose console showed the words "XNU panic": status 0, "shut down"' \
  [ $s = 0 -a "$(grep -c '^the hosted system shut down: ' "$T/out")" != 0 ]

# ---- stop and the --wait process both unload xnu.ko (as under systemd: ExecStop, then SIGTERM to --wait)
host; boot
RMMOD=lost boot stop; s=$?
check "stop, xnu.ko unloaded by the other one between its test and its rmmod: not a failed stop" [ $s = 0 -a "$(grep -c '^hosted system stopped' "$T/out")" != 0 ]
host; boot
RMMOD=busy boot stop; s=$?
check "stop, xnu.ko really not unloading: status 1 with rmmod's message" [ $s = 1 -a "$(grep -c 'Module xnu is in use' "$T/out")" != 0 ]
host; /bin/bash "$P/scripts/xnulinux-boot.sh" --wait > "$T/out" 2>&1 & w=$!
wait_for 10 grep -q '^booting' "$T/out"
/bin/bash "$P/scripts/xnulinux-boot.sh" stop > "$T/out.stop" 2>&1; kill -TERM $w 2>/dev/null; wait $w; s=$?
check 'a stop of the service: --wait ends with status 0 and "shut down"' [ $s = 0 -a "$(grep -c '^the hosted system shut down: ' "$T/out")" != 0 ]

# ---- a stop when the hosted console takes no more input (its kernel hangs, the channel's ring full: a write waits for good)
host; boot
rm -f "$R/dev/xnu-chan0"; mkfifo "$R/dev/xnu-chan0"	# nobody reads it: a write to it waits, as one to the full channel does
within 20 boot stop; s=$?
check 'stop with a console that takes nothing: it does not wait for it, the run is stopped (status 0, xnu.ko unloaded)' \
  [ $s = 0 -a ! -d "$R/sys/module/xnu" -a "$(grep -c '^hosted system stopped' "$T/out")" != 0 ]
check '... says the shutdown was not typed' grep -qx 'no shutdown typed into the hosted console: not taken within 2 s' "$T/out"
check '... and types nothing more into a console that is gone' not grep -q '^no \(shutdown -h\|sync\) typed' "$T/out"
rm -f "$R/dev/xnu-chan0"

# ---- fki.ko not loaded at the start (its load at boot failed: after a kernel update it was the old kernel's)
FKI=no host; echo "ExecStart=/usr/sbin/insmod /opt/xnulinux/fki-ko/fki.ko carve_base=0x400000000 carve_mb=4060" > "$R/etc/systemd/system/xnulinux-fki.service"
boot; boot stop
check "fki.ko not loaded at the start: loaded with its boot unit's carve-out, not the default one" \
  called '^insmod fki-ko/fki.ko carve_base=0x400000000 carve_mb=4060'
FKI=no host; boot; boot stop
check '... and with the default one where there is no such unit (and the start goes on)' \
  [ "$(grep -c '^insmod fki-ko/fki.ko carve_base=0x200000000 carve_mb=8156' "$T/calls")$(grep -c '^insmod xnu-ko/xnu.ko ' "$T/calls")" = 11 ]

# ---- fki built into the host kernel: vmlinux exports fki_version in the kernel's Module.symvers
builtin() { printf '0x12345678\tfki_version\tvmlinux\tEXPORT_SYMBOL\t\n' > "$R/lib/modules/$(uname -r)/build/Module.symvers"; }
FKI=no host; builtin; mkdir -p "$R/sys/module/fki/parameters"; echo 0x200000000 > "$R/sys/module/fki/parameters/carve_base"
echo 8156 > "$R/sys/module/fki/parameters/carve_mb"; : > "$R/sys/module/fki/parameters/cpu_list"
boot; s=$?; boot stop
check 'fki built in, with parameters (a /sys/module entry): the start runs, with neither a build nor a load of fki.ko' \
  [ $s = 0 -a "$(grep -c 'fki-ko' "$T/calls")$(grep -c '^rmmod fki' "$T/calls")" = 00 ]
check '... and xnu.ko is built against the kernel alone and loaded' \
  [ "$(grep -c '^make .*M=.*/xnu-ko modules$' "$T/calls")$(grep -c '^insmod xnu-ko/xnu.ko ' "$T/calls")" = 11 ]
FKI=no host; builtin; boot; s=$?; boot stop
check 'fki built in, without parameters (no /sys/module entry): the same' \
  [ $s = 0 -a "$(grep -c 'fki-ko' "$T/calls")$(grep -c '^make .*M=.*/xnu-ko modules$' "$T/calls")$(grep -c '^insmod xnu-ko/xnu.ko ' "$T/calls")" = 011 ]

# ---- a loaded fki.ko of another build, held open by a viewer (xnu-sdl-viewer lets go of fki's devices on SIGUSR1)
host; echo SRC0 > "$R/sys/module/fki/srcversion"
RMMOD=busy-until-signal boot; s=$?; boot stop
check 'fki.ko of another build, busy until the viewer is signalled: reloaded, and the start goes on' \
  [ $s = 0 -a -e "$T/viewer-signalled" -a "$(grep -c '^insmod fki-ko/fki.ko' "$T/calls")$(grep -c '^insmod xnu-ko/xnu.ko ' "$T/calls")" = 21 ]
host; echo SRC0 > "$R/sys/module/fki/srcversion"
RMMOD=busy boot; s=$?
check '... busy for good: status 1, saying so and who holds it, and no xnu.ko' \
  [ $s = 1 -a "$(grep -c 'fki.ko is still in use' "$T/out")$(grep -c 'held by a stand-in' "$T/out")$(grep -c '^insmod xnu-ko/xnu.ko ' "$T/calls")" = 110 ]

# ---- no headers of the running kernel (no Module.symvers)
host; rm "$R/lib/modules/$(uname -r)/build/Module.symvers"; boot; s=$?
check 'no Module.symvers: the start fails before any build, saying which file' \
  [ $s != 0 -a "$(grep -c '^make ' "$T/calls")" = 0 -a "$(grep -c 'Module.symvers' "$T/out")" != 0 ]

host; rm "$R/lib/modules/$(uname -r)/build/Module.symvers"; : > "$T/prebuilt"; boot; s=$?; boot stop
check '... but with fki.ko and xnu.ko built earlier for the running kernel: the start reuses them, building nothing' \
  [ $s = 0 -a "$(grep -c '^make ' "$T/calls")$(grep -c '^insmod xnu-ko/xnu.ko ' "$T/calls")" = 01 ]

# ---- fki.ko not loaded, on a kernel without srcversions (both sides empty)
FKI=no host; : > "$T/no-srcversion"; boot; s=$?; boot stop
check 'fki.ko not loaded and no srcversion anywhere: it is loaded, once' [ $s = 0 -a "$(grep -c '^insmod fki-ko/fki.ko' "$T/calls")" = 1 ]

# ---- --disk, and the arguments of a start and of stop
loaded() { grep '^insmod xnu-ko/xnu.ko ' "$T/calls" | tail -1; }	# xnu.ko's parameters, as insmod was given them
has() { case " $(loaded) " in *" $1 "*) return 0;; esac; return 1; }
for bad in --disk '--disk ""'; do
  host; eval "boot $bad"; s=$?
  check "$bad with no path is refused before anything is built" [ $s = 2 -a "$(grep -c 'needs a path' "$T/out")" = 1 -a "$(grep -c '^make ' "$T/calls")" = 0 ]
done
host; /bin/bash "$P/scripts/xnulinux-boot.sh" --wait --disk /dev/mapper/xnusys > "$T/out" 2>&1 & w=$!
wait_for 10 grep -q '^booting' "$T/out"
/bin/bash "$P/scripts/xnulinux-boot.sh" stop > "$T/out.stop" 2>&1; kill -TERM $w 2>/dev/null; wait $w; s=$?
check '--wait before --disk: the run is on that disk, is waited for, and ends with status 0 at a stop' eval '[ $s = 0 ] && has disk=/dev/mapper/xnusys'
host; echo 'DISK=/from/the/conf' > "$R/etc/xnulinux.conf"; echo 'DISK=/from/mac.conf' >> "$R/var/tmp/mac.conf"
DISK=/from/the/environment boot --disk /dev/mapper/said; s=$?; boot stop
check "--disk is the disk, whatever /etc/xnulinux.conf, the disk's own configuration and the environment say" eval '[ $s = 0 ] && has disk=/dev/mapper/said'
host; echo 'DISK=/from/the/conf' > "$R/etc/xnulinux.conf"; boot; s=$?; boot stop
check '... and without it the configuration file still says' eval '[ $s = 0 ] && has disk=/from/the/conf'
host; (cd "$R/var/tmp" && /bin/bash "$P/scripts/xnulinux-boot.sh" --disk here.img > "$T/out" 2>&1); s=$?; boot stop
check "--disk with a relative path is the caller's file" eval '[ $s = 0 ] && has "disk=$R/var/tmp/here.img"'
host; boot --wiat; s=$?
check 'an argument it does not know is refused, not ignored' [ $s = 2 -a "$(grep -c 'unknown argument --wiat' "$T/out")" = 1 ]
host; boot
for more in extra --wait '--disk /dev/null'; do
  boot stop $more; s=$?
  check "stop with anything after it ($more) is refused, and the hosted system runs on" [ $s = 2 -a -d "$R/sys/module/xnu" -a "$(grep -c 'stop is said alone' "$T/out")" = 1 ]
done
for before in --wait '--disk /dev/null'; do
  boot $before stop; s=$?
  check "... as is stop after an option ($before)" [ $s = 2 -a -d "$R/sys/module/xnu" -a "$(grep -c 'stop is said alone' "$T/out")" = 1 ]
done
boot stop; s=$?
check '... and stop alone stops it' [ $s = 0 -a ! -d "$R/sys/module/xnu" ]
host; boot; s=$?; boot stop
check "a start has the input file, the framebuffer dump, and the disk's Preboot folder" eval \
  '[ $s = 0 ] && has "input_in=$R/var/tmp/xnu-input" && has "fb_dump=$R/var/tmp/xnu-fb.raw" && has preboot_uuid=66666666-7777-8888-9999-000000000000'

# ---- a second disk
host; boot --disk2 second.img; s=$?; boot stop
check '--disk2 is the second disk (disk2=), a relative path where the caller is' eval '[ $s = 0 ] && has "disk2=$PWD/second.img"'
host; echo 'DISK2=/from/the/conf.img' > "$R/etc/xnulinux.conf"; boot; s=$?; boot stop
check '... and DISK2 of the configuration file without it' eval '[ $s = 0 ] && has disk2=/from/the/conf.img'
host; boot; s=$?; boot stop
check '... and none without either' eval '[ $s = 0 ] && ! grep -q "^insmod xnu-ko/xnu.ko .*disk2=" "$T/calls"'

# ---- A/B slots (scripts/xnulinux-slot's slots.conf)
slots() {	# slots PENDING: a slots.conf whose B is armed for a trial boot when PENDING is B
  cat > "$R/etc/slots.conf" <<EOS
ACTIVE_SLOT=A
GOOD_SLOT=A
PENDING_SLOT=$1
TRIES_LEFT=${1:+2}
SLOT_A_VERSION=27.2
SLOT_A_BUILD=26B123
SLOT_A_IMAGE=xnu/slots/A/kc.bin
SLOT_A_TRUSTCACHE=xnu/slots/A/trustcache.bin
SLOT_A_SNAPSHOT=com.apple.os.update-xnulinux-A-26B123
SLOT_A_CRYPTEX_UUID=11111111-1111-1111-1111-111111111111
SLOT_B_VERSION=27.3
SLOT_B_BUILD=26C62
SLOT_B_IMAGE=xnu/slots/B/kc.bin
SLOT_B_TRUSTCACHE=xnu/slots/B/trustcache.bin
SLOT_B_SNAPSHOT=com.apple.os.update-xnulinux-B-26C62
SLOT_B_CRYPTEX_UUID=22222222-2222-2222-2222-222222222222
EOS
  echo "SLOTS_CONF=$R/etc/slots.conf" > "$R/etc/xnulinux.conf"
}
host; slots B; boot; s=$?; boot stop
check "a pending trial of slot B boots B's collection, trust cache, root snapshot and cryptex volume" eval \
  '[ $s = 0 ] && has image=xnu/slots/B/kc.bin && has trustcache=xnu/slots/B/trustcache.bin &&
   has root_snapshot=com.apple.os.update-xnulinux-B-26C62 && has cryptex_uuid=22222222-2222-2222-2222-222222222222'
host; slots ''; boot; s=$?; boot stop
check '... and without a trial, the active slot A' eval '[ $s = 0 ] && has image=xnu/slots/A/kc.bin && has root_snapshot=com.apple.os.update-xnulinux-A-26B123'
host 'panic 1'; slots B; boot --wait; s=$?
check '--wait, a panic of the trial slot: status 2, and the failed boot counted down in slots.conf' \
  [ $s = 2 -a "$(grep -c '^TRIES_LEFT=1$' "$R/etc/slots.conf")" = 1 ]
host; slots B; sed -i '/^SLOT_B_SNAPSHOT=/d' "$R/etc/slots.conf"; boot; s=$?
check 'a slot with no snapshot recorded is not booted: status 2, naming the key' \
  [ $s = 2 -a "$(grep -c 'has no SLOT_B_SNAPSHOT for slot B' "$T/out")$(grep -c '^insmod xnu-ko/xnu.ko ' "$T/calls")" = 10 ]
host; echo "SLOTS_CONF=$R/etc/none.conf" > "$R/etc/xnulinux.conf"; boot; s=$?
check 'a SLOTS_CONF that does not exist: status 2, saying so, and no boot' \
  [ $s = 2 -a "$(grep -c 'SLOTS_CONF .* does not exist' "$T/out")$(grep -c '^insmod xnu-ko/xnu.ko ' "$T/calls")" = 10 ]

# ---- GPU_CPUS (XNU takes CPU 0 here: CPUS is 1)
host; mkdir -p "$R/dev/dri"; : > "$R/dev/dri/renderD128"; echo GPU_CPUS=2-3 > "$R/etc/xnulinux.conf"; boot; s=$?; boot stop
check 'GPU_CPUS: xnudrmd starts on these CPUs' [ $s = 0 -a "$(grep -c '^systemd-run .*CPUAffinity=2-3 .*/xnudrmd$' "$T/calls")" = 1 ]
check "... with a directory for NVIDIA's shader cache" \
  [ "$(grep -c '^systemd-run .*CacheDirectory=xnudrmd .*__GL_SHADER_DISK_CACHE_PATH=/var/cache/xnudrmd .*/xnudrmd$' "$T/calls")" = 1 ]
for bad in 0,2 2-x; do
  host; echo "GPU_CPUS=$bad" > "$R/etc/xnulinux.conf"; boot; s=$?
  check "GPU_CPUS=$bad (one of XNU's CPUs, or no list): no boot, saying so" \
    [ $s = 1 -a "$(grep -c "GPU_CPUS=$bad is not a list" "$T/out")$(grep -c '^insmod xnu-ko/xnu.ko ' "$T/calls")" = 10 ]
done

# ---- the installer
host; : > "$T/sudo-asks"
/bin/bash "$P/scripts/install-service.sh" > "$T/out" 2>&1; s=$?
check "install-service.sh, a user whose sudo asks for a password: refused, with the rule to add" [ $s = 1 -a "$(grep -c 'NOPASSWD' "$T/out")" != 0 ]
check '... and no unit written' [ ! -e "$R/etc/systemd/system/xnulinux.service" ]
rm "$T/sudo-asks"; /bin/bash "$P/scripts/install-service.sh" > "$T/out" 2>&1; s=$?
check 'install-service.sh with sudo that does not ask: the unit is written' [ $s = 0 -a -s "$R/etc/systemd/system/xnulinux.service" ]
check "... and it wants fki's boot unit, it does not require it (a failed load there must not keep the service down)" \
  [ "$(grep -c '^Wants=.*xnulinux-fki.service' "$R/etc/systemd/system/xnulinux.service")$(grep -c '^Requires=' "$R/etc/systemd/system/xnulinux.service")" = 10 ]
pkill -f "$T/bin/insmod" 2>/dev/null
finish
