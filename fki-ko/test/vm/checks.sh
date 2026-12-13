#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The targeted checks of main.c (vmcheck.ko), affhammer.c and fbmap.c. Meant for the throw-away guest of run.sh (it
# loads and unloads fki.ko): root, fki.ko built in ../.., the kernel's headers, cc.
#   checks.sh [GROUP...]   migrate bind daif nested nested-hammer fbzap fbzap-foreign fbrace fbctl (default: all), fbzap-carve
# fbzap-carve backs the slots with a carve-out (ZONE_DEVICE pages: the VM_PFNMAP path) in the RAM above what a mem=
# boot left to Linux: only in a guest booted with mem= below its RAM (run.sh: APPEND=mem=3840M with MEM=4096).
# Exit status 0: all ok; 1: not; 2: could not run.
set -u
D=$(cd "$(dirname "$0")" && pwd); P=$(cd "$D/../../.." && pwd); K=${KDIR:-/lib/modules/$(uname -r)/build}
all="migrate bind daif nested nested-hammer fbzap fbzap-foreign fbrace fbctl"
[ $# = 0 ] || all="$*"
[ "$(id -u)" = 0 ] || { echo "needs root" >&2; exit 2; }
[ ! -d /sys/module/xnu ] || { echo "a hosted system is running: not beside it" >&2; exit 2; }
W=$(mktemp -d) || exit 2
hpid=
cleanup() { [ -z "$hpid" ] || kill $hpid 2>/dev/null; rmmod vmcheck 2>/dev/null; rmmod fki 2>/dev/null; rm -rf "$W"; }
trap cleanup EXIT
cp "$D/main.c" "$D/asm.S" "$D/Makefile" "$W/"; mkdir "$W/fki-ko"; cp "$P/fki-ko/fki.h" "$W/fki-ko/"
log=$(make -s -C "$K" M="$W" KBUILD_EXTRA_SYMBOLS="$P/fki-ko/Module.symvers" W=1 modules 2>&1) && [ -e "$W/vmcheck.ko" ] ||
  { echo "$log" | grep -iE "error|warning|\*\*\*" | head -10 >&2; echo "vmcheck.ko did not build" >&2; exit 2; }
cc -O2 -Wall -o "$W/affhammer" "$D/affhammer.c" && cc -O2 -Wall -I"$P/fki-ko" -pthread -o "$W/fbmap" "$D/fbmap.c" &&
  cc -O2 -Wall -Wextra -I"$P/fki-ko" -o "$W/fbctl" "$D/fbctl.c" ||
  { echo "the helpers did not build" >&2; exit 2; }
rmmod fki 2>/dev/null; insmod "$P/fki-ko/fki.ko" || { echo "fki.ko did not load" >&2; exit 2; }

status=0
fail() { [ $status = 2 ] || status=1; }
mark() { mark="vmcheck: run $$ $RANDOM $*"; echo "$mark" > /dev/kmsg; }
since() { dmesg | awk -v m="$mark" 'f { sub(/^\[[^]]*\] */, ""); print } index($0, m) { f = 1 }'; }
hammer() { "$W/affhammer" vmcheck.ko > "$W/hammer.out" 2>&1 & hpid=$!; }
mod() {		# mod TEST [param=value...]
  mark "$1"
  insmod "$W/vmcheck.ko" t="$@" 2>/dev/null
  out=$(since | grep '^vmcheck: ')
  [ -n "$out" ] || { echo "  the module did not run"; status=2; return; }
  echo "$out" | sed 's/^vmcheck: /  /'
  echo "$out" | grep -q "^vmcheck: $1: ok\$" || fail
}
unhammer() { [ -z "$hpid" ] || { wait $hpid; sed 's/^/  /' "$W/hammer.out"; hpid=; }; }
kernlog() { since | grep -E 'WARNING|BUG|Oops|Call trace|Unable to handle|refcount' | head -5 | sed 's/^/  kernel: /' | grep . && fail; }

for g in $all; do
  echo "== $g"
  case $g in
  migrate) hammer; mod migrate rounds=60 idles=10 sleep_us=2000; unhammer; kernlog;;
  bind)    hammer; mod bind; unhammer; kernlog;;
  daif)    mod daif; kernlog;;
  nested)  mod nested rounds=50; kernlog;;
  nested-hammer) hammer; mod nested rounds=200; unhammer; kernlog;;
  fbzap|fbzap-foreign|fbzap-carve|fbrace|fbctl)
    if [ $g = fbzap-carve ]; then
      grep -qw 'mem=[^ ]*' /proc/cmdline || { echo "  skipped: needs a guest booted with mem= below its RAM"; continue; }
      top=$(awk -F'[- ]' '/System RAM/ { e = $2 } END { print e }' /proc/iomem)
      base=$(printf '%#x' $(( (0x$top + 0x200000) & ~0x1fffff )))
      rmmod fki; insmod "$P/fki-ko/fki.ko" carve_base=$base carve_mb=64 || { echo "  fki.ko carve_base=$base did not load"; fail; continue; }
      echo "  (fki.ko with carve_base=$base carve_mb=64)"
    fi
    mark $g
    insmod "$W/vmcheck.ko" t=fbzap || { echo "  vmcheck.ko t=fbzap did not load"; since | sed 's/^/  /'; fail; continue; }
    since | grep '^vmcheck: fb region' | sed 's/^vmcheck: /  /'
    since | grep '^fki: carve' | cut -c1-150 | sed 's/^/  /'
    case $g in fbzap-foreign) a=regf;; fbrace) a="race 3000";; *) a=reg;; esac
    if [ $g = fbctl ]; then "$W/fbctl"; r=$?; else "$W/fbmap" $a; r=$?; fi
    [ $r = 0 ] || { fail; [ $r = 1 ] || echo "  fbmap exit $r"; }
    rmmod vmcheck || { echo "  rmmod vmcheck failed"; fail; }
    since | grep -E '^vmcheck: fb: .* -> -' | sed 's/^vmcheck: /  (refused: /; s/$/)/'
    kernlog
    [ $g != fbzap-carve ] || { rmmod fki; insmod "$P/fki-ko/fki.ko"; };;
  *) echo "no such group $g"; status=2;;
  esac
done
[ $status = 0 ] && echo "vmcheck: all ok" || echo "vmcheck: NOT all ok"
exit $status
