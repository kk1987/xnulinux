// SPDX-License-Identifier: MIT

package main

import (
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"

	"github.com/go-git/go-billy/v5/osfs"
)

func newTestMappedFS(t *testing.T) (*mappedFS, string) {
	t.Helper()
	dir := t.TempDir()
	ids := idMap{
		hostUID: uint32(os.Getuid()), hostGID: uint32(os.Getgid()),
		guestUID: 501, guestGID: 20,
	}
	return newMappedFS(osfs.New(dir), dir, ids), dir
}

func TestMappedFSReadOnlyOwnerWriteOverride(t *testing.T) {
	fs, dir := newTestMappedFS(t)

	f, err := fs.Create("tmp_pack")
	if err != nil {
		t.Fatalf("Create: %v", err)
	}
	if err := f.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	if err := fs.Chmod("tmp_pack", 0o444); err != nil {
		t.Fatalf("Chmod 0444: %v", err)
	}

	// Concurrent writes to a 0444 file (as macOS NFSv3 async WRITE RPCs do during git index-pack).
	var wg sync.WaitGroup
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func(off int64) {
			defer wg.Done()
			wf, err := fs.OpenFile("tmp_pack", os.O_RDWR, 0o444)
			if err != nil {
				t.Errorf("OpenFile O_RDWR on 0444 failed: %v", err)
				return
			}
			if _, err := wf.Write([]byte("pack")); err != nil {
				t.Errorf("Write failed: %v", err)
			}
			_ = wf.Close()
		}(int64(g * 4))
	}
	wg.Wait()

	// Truncate (SETATTR size path: O_WRONLY|O_EXCL).
	tf, err := fs.OpenFile("tmp_pack", os.O_WRONLY|os.O_EXCL, 0)
	if err != nil {
		t.Fatalf("OpenFile O_WRONLY|O_EXCL on 0444 failed: %v", err)
	}
	if err := tf.Truncate(2); err != nil {
		t.Fatalf("Truncate failed: %v", err)
	}
	_ = tf.Close()

	fi, err := os.Lstat(filepath.Join(dir, "tmp_pack"))
	if err != nil {
		t.Fatalf("Lstat: %v", err)
	}
	if got := fi.Mode().Perm(); got != 0o444 {
		t.Fatalf("mode changed after owner-override write: got %#o, want 0444", got)
	}
	if fi.Size() != 2 {
		t.Fatalf("size got %d, want 2", fi.Size())
	}
}

func TestMappedFSDanglingAndDirSymlinks(t *testing.T) {
	fs, _ := newTestMappedFS(t)

	if err := fs.Symlink("nonexistent-target", "dangling"); err != nil {
		t.Fatalf("Symlink dangling: %v", err)
	}
	if err := fs.Chmod("dangling", 0o755); err != nil {
		t.Fatalf("Chmod dangling symlink should be no-op, got: %v", err)
	}
	if err := fs.Chtimes("dangling", time.Now(), time.Now()); err != nil {
		t.Fatalf("Chtimes dangling symlink should be no-op, got: %v", err)
	}
	fi, err := fs.Stat("dangling")
	if err != nil {
		t.Fatalf("Stat dangling symlink: %v", err)
	}
	if fi.Mode()&os.ModeSymlink == 0 {
		t.Fatalf("Stat dangling symlink did not report ModeSymlink: %v", fi.Mode())
	}
	if err := fs.Remove("dangling"); err != nil {
		t.Fatalf("Remove dangling symlink: %v", err)
	}

	if err := fs.MkdirAll("sub", 0o755); err != nil {
		t.Fatalf("MkdirAll: %v", err)
	}
	if err := fs.Symlink("sub", "dirlink"); err != nil {
		t.Fatalf("Symlink dirlink: %v", err)
	}
	fi, err = fs.Stat("dirlink")
	if err != nil {
		t.Fatalf("Stat dirlink: %v", err)
	}
	if fi.IsDir() || fi.Mode()&os.ModeSymlink == 0 {
		t.Fatalf("Stat dirlink should report symlink, not dir: mode=%v", fi.Mode())
	}
	if err := fs.Remove("dirlink"); err != nil {
		t.Fatalf("Remove dirlink: %v", err)
	}
}
