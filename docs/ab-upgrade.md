<!-- SPDX-License-Identifier: GPL-2.0-only -->
# macOS A/B slots

`scripts/xnulinux-slot` keeps the A/B slot state of a hosted macOS disk on the Linux host: which slot boots, trial boots
and rollback.

## Slots

A disk holds two macOS slots, A and B. A slot is:

- a root snapshot of the System volume, `com.apple.os.update-xnulinux-<SLOT>-<BUILD>` (the `com.apple.os.update-` prefix
  keeps macOS from purging it). XNU roots from it: `xnulinux-boot.sh` passes its name as `root_snapshot=`, and
  `XnuDisk` then calls its interconnect `PCI-Express` instead of `Virtual Interface`, which is what makes `apfs.kext`
  take the named snapshot as the root, with the read-only system volume and firmlinks of a Mac;
- an APFS volume of its own for the OS and App cryptexes, `Cryptex-<SLOT>`, mounted read-only at
  `/System/Volumes/Preboot/Cryptexes` before launchd starts (`cryptex_uuid=`,
  `xnu-patches/0032-linux64-cryptex-slot.patch`);
- its kernel collection, kernel and static trust cache in `/lib/firmware/xnu/slots/<SLOT>/`.

`SLOTS_CONF` in `/etc/xnulinux.conf` names the slot state file (`ACTIVE_SLOT`, `GOOD_SLOT`, `PENDING_SLOT`, `TRIES_LEFT`
and each slot's build, snapshot and cryptex volume). `xnulinux-slot switch B --try 2` boots B at most twice: a run that
ends in a panic or a failed start counts down, and at zero the next start is `GOOD_SLOT` again. `xnulinux-slot
mark-good` keeps the slot that booted. `xnulinux-slot status` shows it all.

`switch` refuses a slot whose collection or trust cache is missing (`--force` skips that), and a trial of the slot that
is already `GOOD_SLOT`. Switching slots changes nothing on the disk; the Data volume is shared. macOS's own Software
Update must stay off: it would revert or delete the slot snapshots (0032 refuses `MobileSoftwareUpdate` and
`softwareupdated` the snapshot calls for that).
