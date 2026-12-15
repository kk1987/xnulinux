// SPDX-License-Identifier: MIT

package main

import (
	"errors"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"sort"
	"strings"
	"time"

	"github.com/go-git/go-billy/v5"
)

// foldFS gives an export the name lookup of a Mac's default volume, which
// ignores case: a path component that names nothing exactly stands for an
// entry of the same name in another case. Mac apps count on it; 3DMark
// writes its results to ~/Documents/3DMark/Results and reads them back from
// .../results, which on the case-sensitive host fails with ENOENT and ends
// every run with "No scores". An exact name always wins, so a directory
// holding both "a" and "A" keeps both reachable; when only other-case
// spellings exist, the first in sorted order is taken. A miss costs a read
// of the directory, so this is for exports like Documents, not source
// trees, whose builds probe many names that don't exist (and git, which
// expects case to matter on Linux-made checkouts).
type foldFS struct {
	billy.Filesystem // a *mappedFS
	root             string
}

func newFoldFS(inner billy.Filesystem, root string) *foldFS {
	return &foldFS{Filesystem: inner, root: root}
}

// canon gives name with each component that names nothing exactly
// replaced by an existing entry that differs only in case. Components
// past the first that matches nothing are kept as given, so a new file in
// an existing directory of another case lands in that directory.
func (f *foldFS) canon(name string) string {
	clean := path.Clean("/" + filepath.ToSlash(name))
	if clean == "/" {
		return name
	}
	if _, err := os.Lstat(filepath.Join(f.root, clean)); err == nil || !errors.Is(err, fs.ErrNotExist) {
		return name
	}
	parts := strings.Split(clean[1:], "/")
	dir := f.root
	for i, p := range parts {
		next := filepath.Join(dir, p)
		if _, err := os.Lstat(next); err == nil {
			dir = next
			continue
		}
		m := foldMatch(dir, p)
		if m == "" {
			break
		}
		parts[i] = m
		dir = filepath.Join(dir, m)
	}
	return strings.Join(parts, "/")
}

// foldMatch gives the entry of dir whose name equals name but for case,
// or "" if there is none.
func foldMatch(dir, name string) string {
	ents, err := os.ReadDir(dir)
	if err != nil {
		return ""
	}
	var found []string
	for _, e := range ents {
		if strings.EqualFold(e.Name(), name) {
			found = append(found, e.Name())
		}
	}
	if len(found) == 0 {
		return ""
	}
	sort.Strings(found)
	return found[0]
}

// canonPath lets the handle table key a file by its name on disk, so both
// spellings give the guest one handle, and one cache entry, for one file.
func (f *foldFS) canonPath(p string) string { return f.canon(p) }

func (f *foldFS) Create(name string) (billy.File, error) { return f.Filesystem.Create(f.canon(name)) }
func (f *foldFS) Open(name string) (billy.File, error)   { return f.Filesystem.Open(f.canon(name)) }
func (f *foldFS) OpenFile(name string, flag int, perm os.FileMode) (billy.File, error) {
	return f.Filesystem.OpenFile(f.canon(name), flag, perm)
}
func (f *foldFS) Stat(name string) (os.FileInfo, error)  { return f.Filesystem.Stat(f.canon(name)) }
func (f *foldFS) Lstat(name string) (os.FileInfo, error) { return f.Filesystem.Lstat(f.canon(name)) }
func (f *foldFS) ReadDir(name string) ([]os.FileInfo, error) {
	return f.Filesystem.ReadDir(f.canon(name))
}
func (f *foldFS) Readlink(name string) (string, error) { return f.Filesystem.Readlink(f.canon(name)) }
func (f *foldFS) Remove(name string) error             { return f.Filesystem.Remove(f.canon(name)) }
func (f *foldFS) MkdirAll(name string, perm os.FileMode) error {
	return f.Filesystem.MkdirAll(f.canon(name), perm)
}
func (f *foldFS) Symlink(target, link string) error {
	return f.Filesystem.Symlink(target, f.canon(link))
}
func (f *foldFS) TempFile(dir, prefix string) (billy.File, error) {
	return f.Filesystem.TempFile(f.canon(dir), prefix)
}

// Rename onto another spelling of the same entry is a change of case,
// which needs the target's own spelling, not the one on disk.
func (f *foldFS) Rename(from, to string) error {
	from = f.canon(from)
	t := f.canon(to)
	if t == from {
		clean := path.Clean("/" + filepath.ToSlash(to))
		t = path.Join(f.canon(path.Dir(clean)), path.Base(clean))
		t = strings.TrimPrefix(t, "/")
	}
	return f.Filesystem.Rename(from, t)
}

func (f *foldFS) Chroot(name string) (billy.Filesystem, error) {
	c := f.canon(name)
	sub, err := f.Filesystem.Chroot(c)
	if err != nil {
		return nil, err
	}
	return newFoldFS(sub, filepath.Join(f.root, c)), nil
}

func (f *foldFS) change() billy.Change {
	ch, _ := f.Filesystem.(billy.Change)
	return ch
}

func (f *foldFS) Chmod(name string, mode os.FileMode) error {
	return f.change().Chmod(f.canon(name), mode)
}
func (f *foldFS) Lchown(name string, uid, gid int) error {
	return f.change().Lchown(f.canon(name), uid, gid)
}
func (f *foldFS) Chown(name string, uid, gid int) error {
	return f.change().Chown(f.canon(name), uid, gid)
}
func (f *foldFS) Chtimes(name string, atime, mtime time.Time) error {
	return f.change().Chtimes(f.canon(name), atime, mtime)
}

var _ billy.Change = (*foldFS)(nil)
