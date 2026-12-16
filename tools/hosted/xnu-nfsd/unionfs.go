// SPDX-License-Identifier: MIT

package main

import (
	"errors"
	"os"
	"path"
	"path/filepath"
	"sort"
	"strings"
	"time"

	"github.com/go-git/go-billy/v5"
)

// unionFS is what the guest gets when it mounts /: every export as a
// subdirectory of one tree. The guest mounts that once, somewhere Finder
// does not look, and links ~/<name> to its subdirectories. Finder shows an
// eject button on the root of every mounted volume, nobrowse or not, so a
// mount per export puts one on ~/code, ~/Documents and their sidebar
// entries; a subdirectory of a hidden mount has none.
//
// The root is read-only and lists the exports; a path below /<name> goes to
// that export's filesystem, so nocase and the owner mapping still apply per
// export. Since all of it is one filesystem to go-nfs, a rename from one
// export to another reaches Rename here, which renames the host files.
type unionFS struct {
	names []string
	fss   map[string]billy.Filesystem
}

func newUnionFS(fss map[string]billy.Filesystem) *unionFS {
	u := &unionFS{fss: fss}
	for n := range fss {
		u.names = append(u.names, n)
	}
	sort.Strings(u.names)
	return u
}

// split gives the export and the path inside it of a union path; ok is
// false for the root and for a name that is not an export.
func (u *unionFS) split(name string) (billy.Filesystem, string, string, bool) {
	clean := path.Clean("/" + filepath.ToSlash(name))
	if clean == "/" {
		return nil, "", "", false
	}
	first, rest, _ := strings.Cut(clean[1:], "/")
	f, ok := u.fss[first]
	if rest == "" {
		rest = "."
	}
	return f, first, rest, ok
}

func isRoot(name string) bool { return path.Clean("/"+filepath.ToSlash(name)) == "/" }

func (u *unionFS) route(name string) (billy.Filesystem, string, error) {
	f, _, rest, ok := u.split(name)
	if !ok {
		if isRoot(name) {
			return nil, "", os.ErrPermission
		}
		return nil, "", os.ErrNotExist
	}
	return f, rest, nil
}

// routeChild is route for calls that create, remove or rename an entry:
// the root's entries, the exports, can't change.
func (u *unionFS) routeChild(name string) (billy.Filesystem, string, error) {
	f, _, rest, ok := u.split(name)
	if !ok || rest == "." {
		if isRoot(name) || !strings.Contains(strings.Trim(filepath.ToSlash(name), "/"), "/") {
			return nil, "", os.ErrPermission
		}
		return nil, "", os.ErrNotExist
	}
	return f, rest, nil
}

// rootInfo is the root of the union: a read-only directory.
type rootInfo struct{}

func (rootInfo) Name() string       { return "/" }
func (rootInfo) Size() int64        { return 0 }
func (rootInfo) Mode() os.FileMode  { return os.ModeDir | 0o555 }
func (rootInfo) ModTime() time.Time { return time.Unix(0, 0) }
func (rootInfo) IsDir() bool        { return true }
func (rootInfo) Sys() any           { return nil }

// namedInfo is an export's root shown under the export's name.
type namedInfo struct {
	os.FileInfo
	name string
}

func (i namedInfo) Name() string { return i.name }

func (u *unionFS) Lstat(name string) (os.FileInfo, error) {
	if isRoot(name) {
		return rootInfo{}, nil
	}
	f, first, rest, ok := u.split(name)
	if !ok {
		return nil, os.ErrNotExist
	}
	fi, err := f.Lstat(rest)
	if err != nil || rest != "." {
		return fi, err
	}
	return namedInfo{fi, first}, nil
}

func (u *unionFS) Stat(name string) (os.FileInfo, error) { return u.Lstat(name) }

func (u *unionFS) ReadDir(name string) ([]os.FileInfo, error) {
	if !isRoot(name) {
		f, rest, err := u.route(name)
		if err != nil {
			return nil, err
		}
		return f.ReadDir(rest)
	}
	var list []os.FileInfo
	for _, n := range u.names {
		if fi, err := u.Lstat(n); err == nil {
			list = append(list, fi)
		}
	}
	return list, nil
}

func (u *unionFS) Create(name string) (billy.File, error) {
	return u.OpenFile(name, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o666)
}

func (u *unionFS) Open(name string) (billy.File, error) { return u.OpenFile(name, os.O_RDONLY, 0) }

func (u *unionFS) OpenFile(name string, flag int, perm os.FileMode) (billy.File, error) {
	route := u.route
	if flag&os.O_CREATE != 0 {
		route = u.routeChild
	}
	f, rest, err := route(name)
	if err != nil {
		return nil, err
	}
	return f.OpenFile(rest, flag, perm)
}

func (u *unionFS) Remove(name string) error {
	f, rest, err := u.routeChild(name)
	if err != nil {
		return err
	}
	return f.Remove(rest)
}

func (u *unionFS) Rename(from, to string) error {
	ff, fname, frest, fok := u.split(from)
	tf, tname, trest, tok := u.split(to)
	if !fok || !tok || frest == "." || trest == "." {
		return os.ErrPermission
	}
	if fname == tname {
		return ff.Rename(frest, trest)
	}
	fp, err := hostPathOf(ff, frest)
	if err != nil {
		return err
	}
	tp, err := hostPathOf(tf, trest)
	if err != nil {
		return err
	}
	return os.Rename(fp, tp)
}

func (u *unionFS) MkdirAll(name string, perm os.FileMode) error {
	f, rest, err := u.routeChild(name)
	if err != nil {
		return err
	}
	return f.MkdirAll(rest, perm)
}

func (u *unionFS) Symlink(target, link string) error {
	f, rest, err := u.routeChild(link)
	if err != nil {
		return err
	}
	return f.Symlink(target, rest)
}

func (u *unionFS) Readlink(name string) (string, error) {
	f, rest, err := u.route(name)
	if err != nil {
		return "", err
	}
	return f.Readlink(rest)
}

func (u *unionFS) TempFile(dir, prefix string) (billy.File, error) {
	f, rest, err := u.route(dir)
	if err != nil {
		return nil, err
	}
	return f.TempFile(rest, prefix)
}

func (u *unionFS) Join(elem ...string) string { return path.Join(elem...) }
func (u *unionFS) Root() string               { return "/" }

func (u *unionFS) Chroot(string) (billy.Filesystem, error) {
	return nil, errors.New("xnu-nfsd: no chroot in the union of exports")
}

// canonPath keys handles by the name on disk, as foldFS does for one
// export.
func (u *unionFS) canonPath(p string) string {
	f, first, rest, ok := u.split(p)
	if !ok || rest == "." {
		return p
	}
	if cf, ok := f.(interface{ canonPath(string) string }); ok {
		rest = cf.canonPath(rest)
	}
	return first + "/" + rest
}

func (u *unionFS) change(name string) (billy.Change, string, error) {
	f, rest, err := u.route(name)
	if err != nil {
		return nil, "", err
	}
	ch, ok := f.(billy.Change)
	if !ok {
		return nil, "", os.ErrPermission
	}
	return ch, rest, nil
}

func (u *unionFS) Chmod(name string, mode os.FileMode) error {
	ch, rest, err := u.change(name)
	if err != nil {
		return err
	}
	return ch.Chmod(rest, mode)
}

func (u *unionFS) Lchown(name string, uid, gid int) error {
	ch, rest, err := u.change(name)
	if err != nil {
		return err
	}
	return ch.Lchown(rest, uid, gid)
}

func (u *unionFS) Chown(name string, uid, gid int) error {
	ch, rest, err := u.change(name)
	if err != nil {
		return err
	}
	return ch.Chown(rest, uid, gid)
}

func (u *unionFS) Chtimes(name string, atime, mtime time.Time) error {
	ch, rest, err := u.change(name)
	if err != nil {
		return err
	}
	return ch.Chtimes(rest, atime, mtime)
}

// hostPathOf gives the host path of name in an export's filesystem,
// resolving it as that filesystem would (case folding included), without
// following a symlink in the last component.
func hostPathOf(f billy.Filesystem, name string) (string, error) {
	switch f := f.(type) {
	case *foldFS:
		clean := path.Clean("/" + filepath.ToSlash(name))
		dir := f.canon(path.Dir(clean))
		return hostPathOf(f.Filesystem, path.Join(dir, path.Base(clean)))
	case *mappedFS:
		return f.resolveNoFollow(name)
	}
	return "", errors.New("xnu-nfsd: no host path for this filesystem")
}

var (
	_ billy.Filesystem = (*unionFS)(nil)
	_ billy.Change     = (*unionFS)(nil)
)
