#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Write a copy of a static trust cache (v2) with extra code directory hashes added.

    add-trustcache.py IN OUT CDHASH...

CDHASH: the 40 hex digits of `codesign -dvvv BINARY | grep ^CDHash=` (SHA-256, truncated to 20 bytes). Code whose
cdhash is in the static trust cache is platform code: AMFI accepts its entitlements, restricted ones included, where
an ad-hoc signature with restricted entitlements is refused ("adhoc signed but contains restricted entitlements",
-424) and the kernel then answers every entitlement check for that process with no. The entries are added with hash
type 2 (SHA-256), no flags and launch constraint category 0 (none). Pass OUT to xnulinux-boot.sh as TRUSTCACHE.
"""
import struct, sys

if len(sys.argv) < 4:
    sys.exit(__doc__.strip().splitlines()[2])
b = open(sys.argv[1], 'rb').read()
version, count = struct.unpack_from('<I', b, 0)[0], struct.unpack_from('<I', b, 20)[0]
if version != 2 or len(b) != 24 + count * 24:
    sys.exit(f'{sys.argv[1]}: expected a v2 trust cache, got version {version}, {count} entries, {len(b)} bytes')
entries = {b[24 + i * 24:24 + i * 24 + 20]: b[24 + i * 24 + 20:24 + i * 24 + 24] for i in range(count)}
added = 0
for h in sys.argv[3:]:
    cd = bytes.fromhex(h)
    if len(cd) != 20:
        sys.exit(f'{h}: a cdhash is 20 bytes (40 hex digits)')
    if cd not in entries:
        entries[cd] = bytes([2, 0, 0, 0])
        added += 1
out = bytearray(b[:20]) + struct.pack('<I', len(entries))
for cd in sorted(entries):
    out += cd + entries[cd]
open(sys.argv[2], 'wb').write(out)
print(f'{sys.argv[2]}: {len(entries)} entries ({added} added)')
