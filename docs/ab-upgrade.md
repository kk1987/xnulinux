<!-- SPDX-License-Identifier: GPL-2.0-only -->
# macOS updates, fresh disks, factory reset and export

These tools run on the Linux host and need no Mac once a hosted macOS runs. They run as the user `xnulinux.service`
runs as (`User=` of its unit, `scripts/install-service.sh`), who owns the install and its `slots.conf` and whose ssh key
the guest takes, and use sudo for `/lib/firmware` and the service; they refuse to run as root.

| Tool | What it does |
|---|---|
| `scripts/xnulinux-slot` | The A/B slot state (`slots.conf`): which slot boots, trial boots and rollback |
| `scripts/xnulinux-upgrade` | Installs another macOS build into the inactive slot of the running disk and boots it on trial |
| `scripts/xnulinux-mkimage` | Makes a new macOS disk from an IPSW: a clean install with one user |
| `scripts/xnulinux-powerwash` | Replaces the install with a clean one of the same macOS version, from a saved factory image or newly made |
| `scripts/xnulinux-export` | Packs a disk and its slot firmware for another Linux host |
| `scripts/ipsw-tool.py` | What the others fetch with: the parts of an IPSW they need, by HTTP range requests, decrypted |

## 1. Slots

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
mark-good` keeps the slot that booted: it asks the guest (`GUEST_SSH`) for `kern.uuid` and refuses when that is not the
UUID of the kernel in the slot's collection, as after a rollback or a collection installed without a restart (`--force`
skips it). `xnulinux-slot status` shows it all.

`switch` refuses a slot whose collection or trust cache is missing (`--force` skips that), and a trial of the slot that
is already `GOOD_SLOT`. Switching slots changes nothing on the disk; the Data volume is shared. macOS's own Software
Update must stay off: it would revert or delete the slot snapshots (0032 refuses `MobileSoftwareUpdate` and
`softwareupdated` the snapshot calls for that).

## 2. What the host needs

- In `/etc/xnulinux.conf`, besides the boot settings (`scripts/xnulinux_host.py` reads them):
  ```
  SLOTS_CONF=/var/lib/xnulinux/slots.conf
  GUEST_SSH=root@192.168.77.2              # the running guest, for the tools that work in it
  IPSW_CACHE=/var/cache/xnulinux/ipsw      # the default, writable by the service user; about 30 GB per build
  BUILD_IMAGE=xnulinux-build               # optional: a Docker image with vm-xnu-build.sh's build tree
  BUILD_HOME=/srv/xnulinux-build/home      # its home directory (~/w/dvm), with BUILD_IMAGE
  ```
  Without `BUILD_IMAGE` the kernel collection is built on the host itself, in the `~/w/dvm` tree `vm-xnu-build.sh`
  made there.
  `BUILD_IMAGE` is for a host that is not Ubuntu. Make the image and, once, the tree in its home, from the repository's
  root:
  ```sh
  docker build -t xnulinux-build --build-arg UID=$(id -u) scripts/build-image
  mkdir -p /srv/xnulinux-build/home/w/poc  # as that UID (docker would make w/poc as root); about 6 GB when built
  docker run --rm -v /srv/xnulinux-build/home:/home/builder -v "$PWD:/home/builder/w/poc" \
    xnulinux-build bash /home/builder/w/poc/scripts/vm-xnu-build.sh
  ```
- blacktop's [`ipsw`](https://github.com/blacktop/ipsw) in `PATH` or in `BUILD_IMAGE`, for the kernelcache's IM4P and
  the AEA disk images' keys.
- `xnu-nfsd` in `PATH`, the user-space NFSv3 server of `tools/hosted/xnu-nfsd` (`go build`, its README). The tools run
  a private one on another port for each job: the IPSW's disk images reach the guest through it, read-only, without a
  copy into its disk.
- In the guest: `python3` (Xcode's command line tools) and `tools/hosted/xnu-apfs`, built and trusted:
  ```
  tools/hosted/xnu-apfs/build-darwin.sh            # on a Mac or in the guest; prints the cdhash
  sudo install -m 755 tools/hosted/xnu-apfs/dist/xnu-apfs /usr/local/libexec/   # in the guest
  sudo mkdir -p /etc/xnulinux                                     # on the host
  echo CDHASH | sudo tee -a /etc/xnulinux/local-cdhashes.txt
  ```
  then add the cdhash to the running trust cache (the booted slot's, or `TRUSTCACHE` on a disk without slots,
  `scripts/add-trustcache.py`) and restart. Every slot these
  tools install gets the cdhashes of `local-cdhashes.txt`. `xnu-apfs` takes the slot snapshots, which `apfs.kext`
  allows on a System volume without a seal only for `com.apple.private.vfs.snapshot` (Apple's `apfs_systemsnapshot`
  works only on a sealed one), and adds the xART volume of a new disk (`com.apple.private.apfs.xart`, which
  `newfs_apfs` has but does not use for that). Both are restricted entitlements: without the trust cache entry the
  tool is refused, and rebuilding it changes its cdhash.

## 3. Updating macOS: `xnulinux-upgrade`

```
scripts/xnulinux-upgrade --version 27.3      # or a build (26C62), latest, or --ipsw URL|FILE
```

It refuses while a trial boot is pending (`xnulinux-slot mark-good` or `rollback` first), and a `--slot` that is the
booted or the good slot.

1. Picks the inactive slot and fetches the build's kernelcache, static trust cache, OS image and cryptexes into
   `IPSW_CACHE/<BUILD>` (`ipsw-tool.py fetch`), decrypting the AEA images with their published keys.
2. Builds the slot's kernel collection (`scripts/build-slot.sh`, which runs `vm-xnu-rebuild.sh` with `KC_IN`,
   `OUT_DIR` and `SLOT_KC=1`: a slot's collection also has APFS's root snapshot check patched,
   `kc-amfi-platform.py --root-snapshot`) and its trust cache into `/lib/firmware/xnu/slots/<SLOT>/`.
3. In the running guest (`tools/hosted/xnu-stage-slot.py`), with the images mounted over NFS: brings the live System
   volume to the new build, takes the slot snapshot, deletes the slot's old one and fills `Cryptex-<SLOT>`. A build
   that adds firmlinks cannot be staged (only a new volume gets them): it needs a new disk (§4).
4. Records the slot and arms a trial boot (`--try 2`), restarts `xnulinux.service` and checks `sw_vers` and
   `kern.uuid`. `--mark-good` keeps it at once.

## 4. A new disk: `xnulinux-mkimage`

```
scripts/xnulinux-mkimage --version 27.3 --out DIR --ssh-pubkey ~/.ssh/id_ed25519.pub [--user xnu --password xnulinux]
```

`DIR` must not be the running install's directory. It refuses a `DIR` that already has a disk; `--force` replaces the
files of an earlier mkimage there (`mac.img`, `mac.conf`, `slots.conf`, `build-info.json`, `slots/A/`) and nothing else.
It writes the Apple silicon partition table to a sparse `DIR/mac.img` (64 GB by default) and restarts the guest with it
as a second disk (`DISK2`, `xnu.ko disk2=`, `xnu-patches/0034-linux64-disk2.patch`). The guest
(`tools/hosted/xnu-mkimage-guest.py`) then makes the containers and volumes a Mac has: iSCPreboot, xART and Hardware in
the iBoot system container (launchd's `mount-phase-1` stops the boot without xART), System, Preboot, Recovery, VM, Data,
`Cryptex-A` and `Cryptex-B`. It restores the OS image to the System volume (`asr`), merges the OS cryptex's non-dyld
files into it, takes slot A's snapshot, fills `Cryptex-A`, and makes the Data volume from the system's own template with
one administrator who logs in automatically, `xnu-apfs`, the guest's Metal plugin and audio driver where the running
guest has them (`--no-guest-tools`: neither), and Remote Login for the key given, by key only. Back on the host, mkimage
joins System and Data into one volume group, which `asr` leaves apart, and writes `mac.conf`, `slots.conf` (slot A) and
`slots/A/`. The guest restarts on its own disk.

The new disk has no recoveryOS and is not personalized: like every xnulinux disk it boots only through `xnu.ko`.

### A host's first slot disk

The first disk of a host still comes from a Mac (`scripts/mk-macvm-disk.sh`). It has no slots (no `Cryptex-A` or
`Cryptex-B`, no slot snapshot, no `slots.conf`), so neither `xnulinux-upgrade` nor `xnulinux-powerwash` works on it.
Running on it, make a disk with slots and install it in a directory of its own:

```
sudo install -d -o "$USER" /var/lib/xnulinux
scripts/xnulinux-mkimage --version 27.3 --out /var/lib/xnulinux --ssh-pubkey ~/.ssh/id_ed25519.pub
sudo mkdir -p /lib/firmware/xnu/slots && sudo cp -a /var/lib/xnulinux/slots/A /lib/firmware/xnu/slots/
```

then point `/etc/xnulinux.conf` at it, under these names (the key store and NVRAM are made at the first boot; these are
the names `xnulinux-powerwash` requires, §5), and `sudo systemctl restart xnulinux`:

```
DISK=/var/lib/xnulinux/mac.img
MAC_CONF=/var/lib/xnulinux/mac.conf
SLOTS_CONF=/var/lib/xnulinux/slots.conf
KEYSTORE=/var/lib/xnulinux/xnu-keystore.bin
NVRAM=/var/lib/xnulinux/xnu-nvram.bin
```

## 5. Factory reset: `xnulinux-powerwash`

The install is the directory of `DISK`. `/etc/xnulinux.conf` must name its files under these names in that directory, as
§4 sets them up: `DISK` `mac.img`, `MAC_CONF` `mac.conf`, `SLOTS_CONF` `slots.conf`, `KEYSTORE` `xnu-keystore.bin` and
`NVRAM` `xnu-nvram.bin`; the tool refuses otherwise.

```
scripts/xnulinux-powerwash save-factory --from DIR     # keep a mkimage output as a factory image
scripts/xnulinux-powerwash list
scripts/xnulinux-powerwash restore --factory macos-27.3-26C62 --yes
scripts/xnulinux-powerwash rebuild --yes [--save-factory]   # mkimage of the running slot's build, then the same swap
```

Both keep the old install as a read-only snapshot in `/var/lib/xnulinux-snapshots/pre-powerwash-<time>` (or move it
there off btrfs; `--no-backup` drops it), with the slot firmware it booted in its `firmware-slots/`, put the clean disk
in its place with a new key store and NVRAM, install its slot A firmware and start the service. The system version
stays; the user, their files and settings are the factory image's. On btrfs, factory images are read-only subvolumes and
restoring one is a reflink copy.

## 6. Another host: `xnulinux-export`

```
scripts/xnulinux-export --src /var/lib/xnulinux-factory/macos-27.3-26C62 --out macos-27.3.tar.zst
```

The bundle has the sparse disk, `mac.conf`, a `slots.conf` with no trial pending, the firmware of the slots `--slot`
picks (all with a build, the default; `good`; `A` or `B`), and boots the good slot or the one named. It also has
`SHA256SUMS` and a `README.txt` with the steps on the other host. The key store and NVRAM stay behind. An install can be
exported while the service is stopped; its keychain items do not open on the other host without that key store. The
other host derives the same serial number and ECID from the disk's boot UUID unless its `/etc/xnulinux.conf` sets
`SERIAL` and `ECID`.
