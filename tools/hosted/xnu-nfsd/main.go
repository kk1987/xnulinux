// SPDX-License-Identifier: MIT

// xnu-nfsd is a user-space NFSv3 server that shares host directories with
// the hosted macOS. It runs as the host user, without root and without the
// kernel's NFS server, and listens on the host's end of the guest network
// (xnu0, 192.168.77.1) only. The guest mounts each export with mount_nfs
// (README.md). xnulinux-upgrade and xnulinux-mkimage also start a private
// one to serve an IPSW's disk images to the guest (scripts/xnulinux_host.py).
package main

import (
	"flag"
	"log"
	"net"
	"os"
	"path/filepath"

	"github.com/go-git/go-billy/v5"
	"github.com/go-git/go-billy/v5/osfs"
	nfs "github.com/willscott/go-nfs"
)

func main() {
	home, err := os.UserHomeDir()
	if err != nil {
		log.Fatalf("xnu-nfsd: %v", err)
	}
	addr := flag.String("listen", "192.168.77.1:12049", "listen address")
	exportsPath := flag.String("exports", filepath.Join(home, ".config/xnu-nfsd/exports"),
		`exports file: one "name dir [nocase]" (or just "dir") per line; the guest mounts each at ~/name`)
	guestUID := flag.Uint("guest-uid", 501, "guest uid that files owned by this server's uid are shown as")
	guestGID := flag.Uint("guest-gid", 20, "guest gid that files owned by this server's gid are shown as")
	handles := flag.String("handles", filepath.Join(home, ".local/state/xnu-nfsd/handles"), "file that keeps the file handles across restarts")
	flag.Parse()

	list, err := readExports(*exportsPath, home)
	if err != nil {
		log.Fatalf("xnu-nfsd: %v", err)
	}
	ids := idMap{
		hostUID: uint32(os.Getuid()), hostGID: uint32(os.Getgid()),
		guestUID: uint32(*guestUID), guestGID: uint32(*guestGID),
	}
	fss := map[string]billy.Filesystem{}
	for _, e := range list {
		var f billy.Filesystem = newMappedFS(osfs.New(e.dir), e.dir, ids)
		if e.nocase {
			f = newFoldFS(f, e.dir)
		}
		fss[e.name] = f
		log.Printf("xnu-nfsd: export /%s = %s (nocase %v)", e.name, e.dir, e.nocase)
	}
	index, err := newIndexFS(list)
	if err != nil {
		log.Fatalf("xnu-nfsd: %v", err)
	}
	handler, err := newHandleHandler(fss, index, *handles)
	if err != nil {
		log.Fatalf("xnu-nfsd: handles: %v", err)
	}

	listener, err := net.Listen("tcp", *addr)
	if err != nil {
		log.Fatalf("xnu-nfsd: listen %s: %v", *addr, err)
	}
	log.Printf("xnu-nfsd: serving %d exports on %s, uid %d<->%d, gid %d<->%d",
		len(list), *addr, ids.hostUID, ids.guestUID, ids.hostGID, ids.guestGID)
	if err := nfs.Serve(listener, handler); err != nil {
		log.Fatalf("xnu-nfsd: serve: %v", err)
	}
}
