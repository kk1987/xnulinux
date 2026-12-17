// SPDX-License-Identifier: MIT

package main

import (
	"bufio"
	"context"
	"crypto/sha256"
	"io"
	"io/fs"
	"log"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"

	"github.com/go-git/go-billy/v5"
	lru "github.com/hashicorp/golang-lru/v2"
	nfs "github.com/willscott/go-nfs"
)

// handleHandler is the server's nfs.Handler. It mounts each export by name
// and all of them at / (unionFS), and replaces go-nfs's CachingHandler. That
// one hands out random handles from a 4096-entry LRU, so a git status over
// a tree with more files than that evicts the handles the guest still holds
// (.git, .git/objects/pack), and a restart of the server loses all of them:
// both show up in the guest as "Stale NFS file handle".
//
// Here a handle is the first 16 bytes of SHA-256 of "export:path", kept in
// a map that is never evicted, and every such key is appended to a file
// that is read back at start, so handles stay valid across restarts. Keys
// of the union at / have an empty export name.
type handleHandler struct {
	exports map[string]billy.Filesystem
	index   billy.Filesystem
	names   map[billy.Filesystem]string

	mu    sync.RWMutex
	paths map[[16]byte]string
	log   *os.File

	verifiers *lru.Cache[uint64, []fs.FileInfo]
}

const handleSize = 16

func handleOf(key string) [16]byte {
	sum := sha256.Sum256([]byte(key))
	var h [16]byte
	copy(h[:], sum[:handleSize])
	return h
}

func joinPath(path []string) string {
	var parts []string
	for _, p := range path {
		if p != "" && p != "." && p != "/" {
			parts = append(parts, p)
		}
	}
	return strings.Join(parts, "/")
}

// fsOf gives the filesystem and path of a key, or false for an export that
// is not (or no longer) in the list.
func (c *handleHandler) fsOf(key string) (billy.Filesystem, string, bool) {
	name, p, ok := strings.Cut(key, ":")
	if !ok {
		return nil, "", false
	}
	if name == "" {
		return c.index, p, true
	}
	f, ok := c.exports[name]
	return f, p, ok
}

func (c *handleHandler) exists(key string) bool {
	f, p, ok := c.fsOf(key)
	if !ok {
		return false
	}
	if p == "" {
		return true
	}
	_, err := f.Lstat(p)
	return err == nil
}

// newHandleHandler loads the keys in logPath, keeps those that still name
// an existing file of a listed export, rewrites the file with them and
// appends to it from then on. Keys are NUL-separated, since a path can't
// contain NUL.
func newHandleHandler(exports map[string]billy.Filesystem, index billy.Filesystem, logPath string) (*handleHandler, error) {
	c := &handleHandler{exports: exports, index: index, names: map[billy.Filesystem]string{index: ""}, paths: map[[16]byte]string{}}
	for name, f := range exports {
		c.names[f] = name
		c.paths[handleOf(name+":")] = name + ":"
	}
	c.paths[handleOf(":")] = ":"
	verifiers, err := lru.New[uint64, []fs.FileInfo](1024)
	if err != nil {
		return nil, err
	}
	c.verifiers = verifiers

	if err := os.MkdirAll(filepath.Dir(logPath), 0o700); err != nil {
		return nil, err
	}
	if f, err := os.Open(logPath); err == nil {
		r := bufio.NewReaderSize(f, 1<<20)
		for {
			k, err := r.ReadString(0)
			if err == io.EOF {
				break
			}
			if err != nil {
				f.Close()
				return nil, err
			}
			k = strings.TrimSuffix(k, "\x00")
			if c.exists(k) {
				c.paths[handleOf(k)] = k
			}
		}
		f.Close()
	}

	tmp := logPath + ".tmp"
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return nil, err
	}
	w := bufio.NewWriterSize(f, 1<<20)
	for _, k := range c.paths {
		w.WriteString(k)
		w.WriteByte(0)
	}
	if err := w.Flush(); err != nil {
		f.Close()
		return nil, err
	}
	if err := f.Close(); err != nil {
		return nil, err
	}
	if err := os.Rename(tmp, logPath); err != nil {
		return nil, err
	}
	c.log, err = os.OpenFile(logPath, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		return nil, err
	}
	log.Printf("xnu-nfsd: %d file handles from %s", len(c.paths), logPath)
	return c, nil
}

// Mount gives / (every export, as subdirectories) or /<name> (one export).
func (c *handleHandler) Mount(_ context.Context, _ net.Conn, req nfs.MountRequest) (nfs.MountStatus, billy.Filesystem, []nfs.AuthFlavor) {
	name := strings.Trim(string(req.Dirpath), "/")
	if name == "" {
		return nfs.MountStatusOk, c.index, []nfs.AuthFlavor{nfs.AuthFlavorNull}
	}
	if f, ok := c.exports[name]; ok {
		return nfs.MountStatusOk, f, []nfs.AuthFlavor{nfs.AuthFlavorNull}
	}
	return nfs.MountStatusErrNoEnt, nil, nil
}

func (c *handleHandler) Change(f billy.Filesystem) billy.Change {
	if ch, ok := f.(billy.Change); ok {
		return ch
	}
	return nil
}

func (c *handleHandler) FSStat(context.Context, billy.Filesystem, *nfs.FSStat) error { return nil }

func (c *handleHandler) ToHandle(f billy.Filesystem, path []string) []byte {
	name, ok := c.names[f]
	if !ok {
		return nil
	}
	p := joinPath(path)
	if cf, ok := f.(interface{ canonPath(string) string }); ok && p != "" {
		p = cf.canonPath(p)
	}
	k := name + ":" + p
	h := handleOf(k)
	c.mu.RLock()
	_, ok = c.paths[h]
	c.mu.RUnlock()
	if !ok {
		c.mu.Lock()
		if _, ok := c.paths[h]; !ok {
			c.paths[h] = k
			if _, err := c.log.Write([]byte(k + "\x00")); err != nil {
				log.Printf("xnu-nfsd: handle log: %v", err)
			}
		}
		c.mu.Unlock()
	}
	return h[:]
}

func (c *handleHandler) FromHandle(fh []byte) (billy.Filesystem, []string, error) {
	stale := &nfs.NFSStatusError{NFSStatus: nfs.NFSStatusStale}
	if len(fh) != handleSize {
		return nil, nil, stale
	}
	var h [16]byte
	copy(h[:], fh)
	c.mu.RLock()
	k, ok := c.paths[h]
	c.mu.RUnlock()
	if !ok || !c.exists(k) {
		return nil, nil, stale
	}
	f, p, _ := c.fsOf(k)
	if p == "" {
		return f, []string{}, nil
	}
	return f, strings.Split(p, "/"), nil
}

// InvalidateHandle forgets a removed or renamed path. The log keeps it
// until the next start, which drops paths that no longer exist.
func (c *handleHandler) InvalidateHandle(_ billy.Filesystem, fh []byte) error {
	if len(fh) != handleSize {
		return nil
	}
	var h [16]byte
	copy(h[:], fh)
	c.mu.Lock()
	if k, ok := c.paths[h]; ok && !strings.HasSuffix(k, ":") {
		delete(c.paths, h)
	}
	c.mu.Unlock()
	return nil
}

// HandleLimit only sizes READDIR replies in go-nfs (half of it is the
// most entries per reply); there is no limit on handles.
func (c *handleHandler) HandleLimit() int { return 1 << 20 }

// VerifierFor and DataForVerifier keep directory listings for READDIR
// continuations, as go-nfs's CachingHandler does.
func (c *handleHandler) VerifierFor(path string, contents []fs.FileInfo) uint64 {
	s := sha256.New()
	s.Write([]byte(path))
	s.Write([]byte{0})
	for _, fi := range contents {
		s.Write([]byte(fi.Name()))
		s.Write([]byte{0})
	}
	sum := s.Sum(nil)
	var v uint64
	for _, b := range sum[:8] {
		v = v<<8 | uint64(b)
	}
	c.verifiers.Add(v, contents)
	return v
}

func (c *handleHandler) DataForVerifier(_ string, v uint64) []fs.FileInfo {
	if contents, ok := c.verifiers.Get(v); ok {
		return contents
	}
	return nil
}

var (
	_ nfs.Handler        = (*handleHandler)(nil)
	_ nfs.CachingHandler = (*handleHandler)(nil)
)
