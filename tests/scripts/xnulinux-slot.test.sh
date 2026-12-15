#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# scripts/xnulinux-slot: a trial boot of the other slot, its failed starts counted down to the rollback that
# xnulinux-boot.sh's _boot-failed call makes, and mark-good keeping a slot that booted.
. "$(dirname "$0")/lib.sh"
S=$REPO/scripts/xnulinux-slot
C=$T/slots.conf
FW=$T/fw
slot() { python3 "$S" --conf "$C" "$@" > "$T/out" 2>&1; }
get() { python3 "$S" --conf "$C" get "$1"; }

slot init --active A --version 27.2 --build 26B123 --snapshot com.apple.os.update-xnulinux-A-26B123 \
  --cryptex-a 11111111-1111-1111-1111-111111111111 --cryptex-b 22222222-2222-2222-2222-222222222222
check 'init makes A active and good' eval '[ "$(get ACTIVE_SLOT)$(get GOOD_SLOT)" = AA ]'
check '... and B the inactive slot' eval '[ "$(python3 "$S" --conf "$C" inactive)" = B ]'

slot switch B --try 2
check 'switching to a slot that has no snapshot yet is refused' eval 'grep -q "refusing switch to Slot B" "$T/out" && [ -z "$(get PENDING_SLOT)" ]'

slot set B --version 27.3 --build 26C62 --snapshot com.apple.os.update-xnulinux-B-26C62 --image "$FW/B/kc.bin" \
  --trustcache "$FW/B/trustcache.bin"
mkdir -p "$FW/B"; echo kc > "$FW/B/kc.bin"; echo tc > "$FW/B/trustcache.bin"	# an absolute path stands for /lib/firmware/...
slot switch B --try 2
check 'a slot with its build and files is armed for a trial boot' \
  eval '[ "$(get PENDING_SLOT)" = B ] && [ "$(get TRIES_LEFT)" = 2 ] && [ "$(get ACTIVE_SLOT)" = A ]'

slot _boot-failed B 3
check 'a failed start of the trial slot counts down' eval '[ "$(get PENDING_SLOT)" = B ] && [ "$(get TRIES_LEFT)" = 1 ]'
slot _boot-failed A 3
check '... a failed start of another slot does not' eval '[ "$(get TRIES_LEFT)" = 1 ]'
slot _boot-failed B 2
check '... and the last one rolls back to the good slot' \
  eval '[ -z "$(get PENDING_SLOT)" ] && [ "$(get ACTIVE_SLOT)" = A ] && grep -q "auto-rolled back to GOOD Slot A" "$T/out"'

slot switch A --try 2
check 'a trial boot of the good slot is refused' eval 'grep -q "Slot A is GOOD_SLOT" "$T/out" && [ -z "$(get PENDING_SLOT)" ]'

slot switch B --try 2
slot mark-good
check 'mark-good keeps the trial slot' \
  eval '[ "$(get ACTIVE_SLOT)$(get GOOD_SLOT)" = BB ] && [ -z "$(get PENDING_SLOT)" ] && [ "$(get TRIES_LEFT)" = 0 ]'
check '... and keeps the other slot as it was' eval '[ "$(get SLOT_A_BUILD)" = 26B123 ]'
finish
