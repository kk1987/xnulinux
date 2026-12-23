#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# scripts/xnulinux-slot: a trial boot of the other slot, its failed starts counted down to the rollback that
# xnulinux-boot.sh's _boot-failed call makes, and mark-good keeping a slot that booted. scripts/xnulinux-upgrade refuses
# a slot it would take the fallback of (it stops before it fetches anything).
. "$(dirname "$0")/lib.sh"
S=$REPO/scripts/xnulinux-slot
C=$T/slots.conf
FW=$T/fw
slot() { python3 "$S" --conf "$C" "$@" > "$T/out" 2>&1; }
get() { python3 "$S" --conf "$C" get "$1"; }

if [ "$(id -u)" = 0 ]; then	# it and xnulinux-upgrade run as the service's user, who owns slots.conf
  slot status
  check 'as root it refuses to run' eval 'grep -q "not as root" "$T/out" && [ ! -e "$C" ]'
  finish
fi

slot init --active A --version 27.2 --build 26B123 --snapshot com.apple.os.update-xnulinux-A-26B123 \
  --cryptex-a 11111111-1111-1111-1111-111111111111 --cryptex-b 22222222-2222-2222-2222-222222222222
check 'init makes A active and good' eval '[ "$(get ACTIVE_SLOT)$(get GOOD_SLOT)" = AA ]'
check '... and B the inactive slot' eval '[ "$(python3 "$S" --conf "$C" inactive)" = B ]'

slot switch B --try 2
check 'switching to a slot that has no snapshot yet is refused' eval 'grep -q "refusing switch to Slot B" "$T/out" && [ -z "$(get PENDING_SLOT)" ]'

slot set B --version 27.3 --build 26C62 --snapshot com.apple.os.update-xnulinux-B-26C62 --image "$FW/B/kc.bin" \
  --trustcache "$FW/B/trustcache.bin"
mkdir -p "$FW/B"
# a kernel collection with one entry before the kernel's, each with a UUID of its own
python3 - "$FW/B/kc.bin" <<'EOF'
import struct, sys
def macho(filetype, commands):
    body = b"".join(commands)
    return struct.pack("<8I", 0xfeedfacf, 0x100000c, 0, filetype, len(commands), len(body), 0, 0) + body
def uid(byte): return struct.pack("<2I", 0x1b, 24) + bytes([byte]) * 16
def entry(name, offset):
    name = name.encode().ljust(32, b"\0")
    return struct.pack("<2I2Q2I", 0x80000035, 32 + len(name), 0, offset, 32, 0) + name
out = bytearray(macho(12, [uid(0x11), entry("com.apple.driver.X", 512), entry("com.apple.kernel", 1024)]).ljust(2048, b"\0"))
for offset, byte in ((512, 0x22), (1024, 0x33)):
    m = macho(2, [uid(byte)]); out[offset:offset + len(m)] = m
open(sys.argv[1], "wb").write(out)
EOF
echo tc > "$FW/B/trustcache.bin"	# an absolute path stands for /lib/firmware/...
slot switch B --try 2
check 'a slot with its build and files is armed for a trial boot' \
  eval '[ "$(get PENDING_SLOT)" = B ] && [ "$(get TRIES_LEFT)" = 2 ] && [ "$(get ACTIVE_SLOT)" = A ]'

upgrade() { python3 "$REPO/scripts/xnulinux-upgrade" --conf "$C" --guest root@192.0.2.1 --version 27.4 "$@" > "$T/out" 2>&1; }
upgrade
check 'an upgrade during a pending trial is refused' eval 'grep -q "a trial boot of slot B is pending" "$T/out"'

# without --conf: $SLOTS_CONF, else SLOTS_CONF of /etc/xnulinux.conf (here the sandbox's)
sandbox_repo
sed "s|/etc/xnulinux.conf|$T/etc/xnulinux.conf|" "$REPO/scripts/xnulinux_host.py" > "$T/repo/scripts/xnulinux_host.py"
mkdir -p "$T/etc"; echo "SLOTS_CONF=$C" > "$T/etc/xnulinux.conf"
bare() { (unset SLOTS_CONF; python3 "$T/repo/scripts/xnulinux-slot" "$@") > "$T/out" 2>&1; }
bare status
check 'a bare command uses the slot file /etc/xnulinux.conf names' eval 'grep -q "^Config: *$C\$" "$T/out"'
: > "$T/etc/xnulinux.conf"; bare status; s=$?
check '... and with none named it stops, saying so' eval '[ $s = 1 ] && grep -q "sets no SLOTS_CONF" "$T/out"'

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
stub_ssh
vmstub sysctl <<'EOF'
cat "$T/kern.uuid"
EOF
echo 22222222-2222-2222-2222-222222222222 > "$T/kern.uuid"
slot mark-good --guest root@192.0.2.1
check 'mark-good refuses when the guest runs another kernel than the slot has' \
  eval '[ "$(get PENDING_SLOT)" = B ] && [ "$(get GOOD_SLOT)" = A ] && grep -q "the slot.s is 33333333-" "$T/out"'
rm "$T/kern.uuid"
slot mark-good --guest root@192.0.2.1
check '... and when it cannot ask' eval '[ "$(get PENDING_SLOT)" = B ] && grep -q "cannot ask root@192.0.2.1" "$T/out"'
echo 33333333-3333-3333-3333-333333333333 > "$T/kern.uuid"
slot mark-good --guest root@192.0.2.1
check 'mark-good keeps the trial slot' \
  eval '[ "$(get ACTIVE_SLOT)$(get GOOD_SLOT)" = BB ] && [ -z "$(get PENDING_SLOT)" ] && [ "$(get TRIES_LEFT)" = 0 ]'
check '... and keeps the other slot as it was' eval '[ "$(get SLOT_A_BUILD)" = 26B123 ]'
upgrade --slot B
check 'an upgrade into the booted slot is refused' eval 'grep -q "slot B is the booted slot" "$T/out"'
finish
