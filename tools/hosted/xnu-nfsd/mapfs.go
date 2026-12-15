// SPDX-License-Identifier: MIT

package main

import (
	"os"
	"path/filepath"
	"sync"
	"syscall"
	"time"

	securejoin "github.com/cyphar/filepath-securejoin"
	"github.com/go-git/go-billy/v5"
)

// idMap swaps this server's uid/gid with the guest user's, so the guest
// sees its own files as its own (git refuses "dubious ownership"
// otherwise) and a chown back to the guest user lands on the host user.
type idMap struct {
	hostUID, hostGID   uint32
	guestUID, guestGID uint32
}

func (m idMap) toGuest(uid, gid uint32) (uint32, uint32) {
	if uid == m.hostUID {
		uid = m.guestUID
	}
	if gid == m.hostGID {
		gid = m.guestGID
	}
	return uid, gid
}

func (m idMap) toHost(uid, gid int) (int, int) {
	if uid == int(m.guestUID) {
		uid = int(m.hostUID)
	}
	if gid == int(m.guestGID) {
		gid = int(m.hostGID)
	}
	return uid, gid
}

// mappedInfo reports a stat with the owner translated by idMap. go-nfs
// reads the owner from Sys().(*syscall.Stat_t).
type mappedInfo struct {
	os.FileInfo
	st *syscall.Stat_t
}

func (i mappedInfo) Sys() any { return i.st }

// mappedFS wraps the exported tree. Besides the owner mapping it supplies
// billy.Change, which osfs's chroot lacks: without it go-nfs answers every
// SETATTR of mode, owner or times with NOTSUPP, so chmod and touch -t fail
// in the guest.
type mappedFS struct {
	billy.Filesystem
	root   string
	ids    idMap
	permMu *sync.Mutex
}

func newMappedFS(fs billy.Filesystem, root string, ids idMap) *mappedFS {
	return &mappedFS{Filesystem: fs, root: root, ids: ids, permMu: &sync.Mutex{}}
}

func (fs *mappedFS) mapInfo(fi os.FileInfo) os.FileInfo {
	st, ok := fi.Sys().(*syscall.Stat_t)
	if !ok {
		return fi
	}
	c := *st
	c.Uid, c.Gid = fs.ids.toGuest(st.Uid, st.Gid)
	return mappedInfo{FileInfo: fi, st: &c}
}

// Stat delegates to Lstat because NFSv3 servers never follow symlinks on
// behalf of the client: go-nfs's onRemove/onCreate/onReadlink call fs.Stat,
// which otherwise fails with ENOENT on dangling symlinks (such as git's
// symlink probe) and EISDIR when unlinking a symlink to a directory.
func (fs *mappedFS) Stat(name string) (os.FileInfo, error) {
	return fs.Lstat(name)
}

func (fs *mappedFS) Lstat(name string) (os.FileInfo, error) {
	fi, err := fs.Filesystem.Lstat(name)
	if err != nil {
		return nil, err
	}
	return fs.mapInfo(fi), nil
}

func (fs *mappedFS) ReadDir(name string) ([]os.FileInfo, error) {
	list, err := fs.Filesystem.ReadDir(name)
	for i, fi := range list {
		list[i] = fs.mapInfo(fi)
	}
	return list, err
}

func (fs *mappedFS) Chroot(name string) (billy.Filesystem, error) {
	sub, err := fs.Filesystem.Chroot(name)
	if err != nil {
		return nil, err
	}
	return &mappedFS{Filesystem: sub, root: fs.Join(fs.root, name), ids: fs.ids, permMu: fs.permMu}, nil
}

// Open delegates to OpenFile so owner-override also applies to read-only opens
// on mode-0000/0200 files owned by the host user.
func (fs *mappedFS) Open(filename string) (billy.File, error) {
	return fs.OpenFile(filename, os.O_RDONLY, 0)
}

// OpenFile implements RFC 1813 NFSv3 owner-override for a non-root server:
// tools such as git index-pack create packfiles with O_CREAT|O_RDWR mode 0444
// and then issue stateless WRITE / SETATTR-size RPCs on that file. Because
// xnu-nfsd runs as hostUID (not root), Linux rejects open(O_RDWR) on a 0444
// file with EACCES. When that happens for a regular file owned by hostUID,
// briefly add the needed owner permission bits under permMu, open the fd, and
// restore the original mode before returning (POSIX keeps the opened fd
// writable/readable after chmod back to 0444).
func (fs *mappedFS) OpenFile(filename string, flag int, perm os.FileMode) (billy.File, error) {
	f, err := fs.Filesystem.OpenFile(filename, flag, perm)
	if err == nil || !os.IsPermission(err) || flag&os.O_CREATE != 0 {
		return f, err
	}
	p, rerr := fs.resolve(filename)
	if rerr != nil {
		return nil, err
	}
	var need os.FileMode
	switch flag & (os.O_RDONLY | os.O_WRONLY | os.O_RDWR) {
	case os.O_RDWR:
		need = 0o600
	case os.O_WRONLY:
		need = 0o200
	default:
		need = 0o400
	}

	fs.permMu.Lock()
	defer fs.permMu.Unlock()

	fi, serr := os.Lstat(p)
	if serr != nil || !fi.Mode().IsRegular() {
		return nil, err
	}
	st, ok := fi.Sys().(*syscall.Stat_t)
	if !ok || st.Uid != fs.ids.hostUID {
		return nil, err
	}
	origMode := fi.Mode() & (os.ModePerm | os.ModeSetuid | os.ModeSetgid | os.ModeSticky)
	if origMode&need == need {
		// Another goroutine may have already adjusted permissions, or access failed for another reason.
		return fs.Filesystem.OpenFile(filename, flag, perm)
	}
	if cerr := os.Chmod(p, origMode|need); cerr != nil {
		return nil, err
	}
	f2, err2 := fs.Filesystem.OpenFile(filename, flag, perm)
	_ = os.Chmod(p, origMode)
	return f2, err2
}

// resolve gives the host path of name, following symlinks only inside root.
func (fs *mappedFS) resolve(name string) (string, error) {
	return securejoin.SecureJoin(fs.root, name)
}

// resolveNoFollow resolves name's parent like resolve, but keeps the last
// component as is, for calls that act on a symlink itself.
func (fs *mappedFS) resolveNoFollow(name string) (string, error) {
	clean := filepath.Clean("/" + name)
	if clean == "/" {
		return fs.root, nil
	}
	dir, err := fs.resolve(filepath.Dir(clean))
	if err != nil {
		return "", err
	}
	return filepath.Join(dir, filepath.Base(clean)), nil
}

func (fs *mappedFS) Chmod(name string, mode os.FileMode) error {
	p, err := fs.resolveNoFollow(name)
	if err != nil {
		return err
	}
	fs.permMu.Lock()
	defer fs.permMu.Unlock()
	if fi, serr := os.Lstat(p); serr == nil && fi.Mode()&os.ModeSymlink != 0 {
		// Linux symlinks have no independent mode bits; following them would
		// fail on dangling symlinks (breaking NFSv3 SYMLINK sattr3) or chmod the target.
		return nil
	}
	return os.Chmod(p, mode)
}

func (fs *mappedFS) Lchown(name string, uid, gid int) error {
	p, err := fs.resolveNoFollow(name)
	if err != nil {
		return err
	}
	uid, gid = fs.ids.toHost(uid, gid)
	return os.Lchown(p, uid, gid)
}

func (fs *mappedFS) Chown(name string, uid, gid int) error {
	p, err := fs.resolveNoFollow(name)
	if err != nil {
		return err
	}
	uid, gid = fs.ids.toHost(uid, gid)
	return os.Lchown(p, uid, gid)
}

func (fs *mappedFS) Chtimes(name string, atime, mtime time.Time) error {
	p, err := fs.resolveNoFollow(name)
	if err != nil {
		return err
	}
	if fi, serr := os.Lstat(p); serr == nil && fi.Mode()&os.ModeSymlink != 0 {
		return nil
	}
	return os.Chtimes(p, atime, mtime)
}

var _ billy.Change = (*mappedFS)(nil)
