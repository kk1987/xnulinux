// SPDX-License-Identifier: MIT

package main

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/go-git/go-billy/v5/osfs"
)

func newTestFoldFS(t *testing.T) (*foldFS, string) {
	t.Helper()
	dir := t.TempDir()
	ids := idMap{hostUID: uint32(os.Getuid()), hostGID: uint32(os.Getgid()), guestUID: 501, guestGID: 20}
	return newFoldFS(newMappedFS(osfs.New(dir), dir, ids), dir), dir
}

func TestFoldFSLookup(t *testing.T) {
	f, dir := newTestFoldFS(t)
	if err := os.MkdirAll(filepath.Join(dir, "3DMark", "Results"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "3DMark", "Results", "a.zip"), []byte("x"), 0o644); err != nil {
		t.Fatal(err)
	}
	fi, err := f.Lstat("3DMark/results/A.ZIP")
	if err != nil || fi.Size() != 1 {
		t.Fatalf("Lstat other case: %v", err)
	}
	ents, err := f.ReadDir("3dmark/results")
	if err != nil || len(ents) != 1 || ents[0].Name() != "a.zip" {
		t.Fatalf("ReadDir other case: %v %v", ents, err)
	}
	if got := f.canonPath("3dmark/results/new"); got != "3DMark/Results/new" {
		t.Fatalf("canonPath = %q", got)
	}
	nf, err := f.Create("3dmark/RESULTS/new.txt")
	if err != nil {
		t.Fatal(err)
	}
	nf.Close()
	if _, err := os.Stat(filepath.Join(dir, "3DMark", "Results", "new.txt")); err != nil {
		t.Fatalf("create landed elsewhere: %v", err)
	}
	if _, err := f.Lstat("nothere/x"); !os.IsNotExist(err) {
		t.Fatalf("missing path: %v", err)
	}
}

func TestFoldFSExactWins(t *testing.T) {
	f, dir := newTestFoldFS(t)
	os.WriteFile(filepath.Join(dir, "a"), []byte("1"), 0o644)
	os.WriteFile(filepath.Join(dir, "A"), []byte("22"), 0o644)
	if fi, _ := f.Lstat("a"); fi.Size() != 1 {
		t.Fatal("a")
	}
	if fi, _ := f.Lstat("A"); fi.Size() != 2 {
		t.Fatal("A")
	}
}

func TestFoldFSCaseRename(t *testing.T) {
	f, dir := newTestFoldFS(t)
	os.MkdirAll(filepath.Join(dir, "Sub"), 0o755)
	os.WriteFile(filepath.Join(dir, "Sub", "readme"), nil, 0o644)
	if err := f.Rename("sub/readme", "sub/README"); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Lstat(filepath.Join(dir, "Sub", "README")); err != nil {
		t.Fatalf("case rename: %v", err)
	}
	if _, err := os.Lstat(filepath.Join(dir, "Sub", "readme")); !os.IsNotExist(err) {
		t.Fatalf("old name left: %v", err)
	}
}
