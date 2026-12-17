// SPDX-License-Identifier: MIT

package main

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/go-git/go-billy/v5"
	"github.com/go-git/go-billy/v5/osfs"
)

func TestUnionFS(t *testing.T) {
	code, docs := t.TempDir(), t.TempDir()
	ids := idMap{hostUID: uint32(os.Getuid()), hostGID: uint32(os.Getgid()), guestUID: 501, guestGID: 20}
	u := newUnionFS(map[string]billy.Filesystem{
		"code":      newMappedFS(osfs.New(code), code, ids),
		"Documents": newFoldFS(newMappedFS(osfs.New(docs), docs, ids), docs),
	})
	if err := os.MkdirAll(filepath.Join(docs, "Results"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(code, "a.txt"), []byte("abc"), 0o644); err != nil {
		t.Fatal(err)
	}

	ents, err := u.ReadDir("")
	if err != nil || len(ents) != 2 || ents[0].Name() != "Documents" || ents[1].Name() != "code" || !ents[1].IsDir() {
		t.Fatalf("ReadDir root: %v %v", ents, err)
	}
	if fi, err := u.Lstat("code/a.txt"); err != nil || fi.Size() != 3 {
		t.Fatalf("Lstat code/a.txt: %v", err)
	}
	if _, err := u.Lstat("Documents/results"); err != nil {
		t.Fatalf("nocase export lost case folding: %v", err)
	}
	if got := u.canonPath("Documents/results/x"); got != "Documents/Results/x" {
		t.Fatalf("canonPath = %q", got)
	}
	if _, err := u.Lstat("nope"); !os.IsNotExist(err) {
		t.Fatalf("Lstat of a name that is no export: %v", err)
	}

	// The root and the exports' roots can't change.
	if _, err := u.Create("new"); !os.IsPermission(err) {
		t.Fatalf("Create at root: %v", err)
	}
	if err := u.Remove("code"); !os.IsPermission(err) {
		t.Fatalf("Remove of an export: %v", err)
	}
	if err := u.Rename("code", "code2"); !os.IsPermission(err) {
		t.Fatalf("Rename of an export: %v", err)
	}

	// A rename from one export to another moves the host file.
	if err := u.Rename("code/a.txt", "Documents/results/a.txt"); err != nil {
		t.Fatalf("Rename across exports: %v", err)
	}
	if _, err := os.Stat(filepath.Join(docs, "Results", "a.txt")); err != nil {
		t.Fatalf("file did not move: %v", err)
	}
	if _, err := os.Stat(filepath.Join(code, "a.txt")); !os.IsNotExist(err) {
		t.Fatalf("source still there: %v", err)
	}

	f, err := u.Create("code/b.txt")
	if err != nil {
		t.Fatal(err)
	}
	f.Close()
	if err := u.Chmod("code/b.txt", 0o600); err != nil {
		t.Fatal(err)
	}
	if fi, _ := os.Stat(filepath.Join(code, "b.txt")); fi.Mode().Perm() != 0o600 {
		t.Fatalf("Chmod: mode %v", fi.Mode())
	}
}
