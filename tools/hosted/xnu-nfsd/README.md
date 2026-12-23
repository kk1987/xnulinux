<!-- SPDX-License-Identifier: MIT -->
# xnu-nfsd: host directories in the hosted macOS

A user-space NFSv3 server (Go, [go-nfs](https://github.com/willscott/go-nfs)) that shares directories of the host
user with the hosted macOS. It runs as that user, needs neither root nor the kernel's NFS server, and listens on the
host's end of the guest network only (`xnu0`, `192.168.77.1`, `scripts/vm-net-up.sh`).

`scripts/xnulinux-upgrade` and `scripts/xnulinux-mkimage` start a private one of their own on another port to serve an
IPSW's disk images to the guest read-only (`docs/ab-upgrade.md`); they find `xnu-nfsd` in `PATH`.

## Build and install

Go as `go.mod` names it, on the host:

```
cd tools/hosted/xnu-nfsd
go build -o ~/.local/bin/xnu-nfsd .
go vet ./... && go test ./...
```

As a user service (`xnu-nfsd.service` starts `~/.local/bin/xnu-nfsd -listen 192.168.77.1:12049`):

```
install -D -m 644 xnu-nfsd.service ~/.config/systemd/user/xnu-nfsd.service
systemctl --user enable --now xnu-nfsd
```

The server has no authentication: whoever reaches `192.168.77.1:12049` reads and writes the shared directories as the
host user. On a host that routes `192.168.77.0/24` for its LAN, drop packets to `192.168.77.1` that neither come in on
`xnu0` nor come from the host itself.

## Exports

`~/.config/xnu-nfsd/exports` (`-exports`) holds one export per line, `name dir`, or just `dir` to name it after its
last component; a leading `~` is the home directory, `#` starts a comment. `nocase` after `name dir` looks names up
ignoring case, as a Mac volume does: some Mac apps write a path in one case and read it back in another. Keep it off
source trees, whose builds probe many names that do not exist and where git expects case to matter.

```
code       ~/code
Documents  ~/Documents  nocase
```

Restart the service after a change. Files owned by the host user are shown to the guest as uid 501, gid 20 (the first
macOS user; `-guest-uid`, `-guest-gid`), and a chown to that user lands on the host user. File handles are kept in
`~/.local/state/xnu-nfsd/handles` (`-handles`), so a restart of the server does not make the guest's mounts stale.

## In the guest

Mount the server's `/` once, where Finder does not look, and link a home folder to each export in it. `/` holds every
export as a subdirectory (`unionfs.go`): Finder puts an eject button on the root of every mounted volume, `nobrowse` or
not, so a mount per export would put one on each of `~/code`, `~/Documents` and their sidebar items.

```
sudo mkdir -p /private/var/xnu-host-shares
sudo mount_nfs -o vers=3,tcp,port=12049,mountport=12049,nolocks,noresvport,soft,intr,nobrowse \
    192.168.77.1:/ /private/var/xnu-host-shares
ln -s /private/var/xnu-host-shares/code ~/code
```

A single export can still be mounted on its own, from `192.168.77.1:/<name>`.

Finder's sidebar does not take drops on an item that is such a link (dragging into the open folder works). A sidebar
item whose bookmark names `/private/var/xnu-host-shares/<name>` itself takes them.

## Limits, and the kernel's NFSv4 server instead

NFSv3 has no creation time: the macOS client reports none, and Finder shows every shared file as created on
1 January 2001 (zero in Core Foundation's reference date); a kernel with `xnu-patches/0040` shows the modification
time instead. The kernel's NFS server serves the creation time over NFSv4 (`FATTR4_TIME_CREATE` from `statx` birth
times, on filesystems that keep them, such as btrfs and ext4). macOS mounts NFSv4.0 only. What it takes, and what it
costs compared with xnu-nfsd:

- `vers4.0=y` in `/etc/nfs.conf` (`[nfsd]`): nfsd turns 4.0 off by default. A guest mount refused for the minor
  version has been seen to stop the hosted kernel on a NULL dereference in the NFS client's error path.
- One export with `crossmnt` whose subdirectories are bind mounts of the shared directories, all on one filesystem:
  the guest then sees one volume. A directory on another filesystem has its own fsid, and macOS reaches it with a
  mirror mount, which it performs with the user's credentials and refuses (EPERM) unless root triggers it, and which
  it unmounts again when idle. The export cannot be a directory under a home the squashed guest user cannot enter.
- `all_squash,anonuid=,anongid=` set to the host user, and `insecure` (the macOS client uses a non-reserved port);
  with that, restrict port 2049 to `xnu0` and the host.
- Owners travel as names: the same NFSv4 domain in `/etc/idmapd.conf` (`Domain`) and in the guest's `/etc/nfs.conf`
  (`nfs.client.default_nfs4domain`), `nfs4_disable_idmapping=N` for the `nfsd` module, and a guest group of the host
  user's group name: a name the guest cannot map is looked up again on every reply, and creating or removing small
  files becomes several times slower.
- Lost against xnu-nfsd: `nocase`; sharing directories from several filesystems as one volume; file handles that
  reach only the exported directories (the kernel's handles name inodes, so a client that guesses one reaches the
  whole filesystem); running without root.

Speed is about the same for metadata (git status, find, creating and removing small files); NFSv4 writes large files
faster. The upgrade tools keep using xnu-nfsd for the IPSW's disk images either way.
