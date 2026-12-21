#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# An A/B slot's kc.bin and kernel.macho for a macOS build's kernelcache, written to the slot's directory (an existing
# one) without touching the other slot or /lib/firmware/xnu itself: vm-xnu-rebuild.sh with KC_IN, OUT_DIR and SLOT_KC.
#
#   scripts/build-slot.sh --kc PATH/to/kernelcache.bin --out /lib/firmware/xnu/slots/B --amfi-platform 27 [--jobs N]
#
# The build tree is vm-xnu-build.sh's ~/w/dvm. With BUILD_IMAGE in /etc/xnulinux.conf the build runs in that Docker
# image, BUILD_HOME mounted as its home (scripts/xnulinux_host.py); without, on this host. XNU_ASSERTIONS,
# XNU_LEAN and KEXT_LENIENT reach vm-xnu-rebuild.sh either way.
set -euo pipefail

KC_IN=""
OUT_DIR=""
AMFI_PLATFORM=""
JOBS="${JOBS:-$(nproc)}"
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"

while [ $# -gt 0 ]; do
  case "$1" in
    --kc) KC_IN="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --amfi-platform) AMFI_PLATFORM="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    *) echo "build-slot.sh: unknown argument $1" >&2; exit 2 ;;
  esac
done

[ -s "$KC_IN" ] || { echo "build-slot.sh: missing or empty --kc $KC_IN" >&2; exit 2; }
[ -d "$OUT_DIR" ] || { echo "build-slot.sh: --out $OUT_DIR is not a directory (the caller makes it)" >&2; exit 2; }
[ -n "$AMFI_PLATFORM" ] || { echo "build-slot.sh: --amfi-platform is required (the macOS major version)" >&2; exit 2; }

conf() { bash -c '[ ! -f /etc/xnulinux.conf ] || . /etc/xnulinux.conf >/dev/null; printf %s "${!1-}"' conf "$1"; }
BUILD_IMAGE=$(conf BUILD_IMAGE)
BUILD_HOME=$(conf BUILD_HOME)

KC_DIR="$(cd "$(dirname "$KC_IN")" && pwd)"
KC_BASE="$(basename "$KC_IN")"
OUT_ABS="$(cd "$OUT_DIR" && pwd)"

echo "build-slot: KC=$KC_DIR/$KC_BASE -> OUT=$OUT_ABS (AMFI_PLATFORM=$AMFI_PLATFORM, XNU_ASSERTIONS=${XNU_ASSERTIONS:-1}, XNU_LEAN=${XNU_LEAN:-0}, JOBS=$JOBS${BUILD_IMAGE:+, in $BUILD_IMAGE})"
if [ -z "$BUILD_IMAGE" ]; then
  POC=$REPO_ROOT KC_IN="$KC_DIR/$KC_BASE" OUT_DIR="$OUT_ABS" AMFI_PLATFORM=$AMFI_PLATFORM JOBS=$JOBS SLOT_KC=1 KEXT_LENIENT=${KEXT_LENIENT:-0} \
    XNU_ASSERTIONS=${XNU_ASSERTIONS:-1} XNU_LEAN=${XNU_LEAN:-0} \
    bash "$REPO_ROOT/scripts/vm-xnu-rebuild.sh"
  exit
fi
[ -n "$BUILD_HOME" ] || { echo "build-slot.sh: /etc/xnulinux.conf sets BUILD_IMAGE but no BUILD_HOME" >&2; exit 2; }
CHOME=$(docker run --rm "$BUILD_IMAGE" sh -c 'printf %s "$HOME"')
docker run --rm \
  -v "$BUILD_HOME:$CHOME" \
  -v "$REPO_ROOT:$CHOME/w/poc" \
  -v "$KC_DIR:/in-kc:ro" \
  -v "$OUT_ABS:/out-slot" \
  -e "POC=$CHOME/w/poc" \
  -e "KC_IN=/in-kc/$KC_BASE" \
  -e "OUT_DIR=/out-slot" \
  -e "AMFI_PLATFORM=$AMFI_PLATFORM" \
  -e "JOBS=$JOBS" \
  -e "SLOT_KC=1" \
  -e "KEXT_LENIENT=${KEXT_LENIENT:-0}" \
  -e "XNU_ASSERTIONS=${XNU_ASSERTIONS:-1}" \
  -e "XNU_LEAN=${XNU_LEAN:-0}" \
  "$BUILD_IMAGE" \
  bash "$CHOME/w/poc/scripts/vm-xnu-rebuild.sh"
