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

Mounting the server's `/` shows one empty directory per export; each export is mounted from `/<name>`:

```
mkdir -p ~/code
sudo mount_nfs -o vers=3,tcp,port=12049,mountport=12049,nolocks,soft,intr 192.168.77.1:/code ~/code
```
