// SPDX-License-Identifier: MIT

package main

import (
	"bufio"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
)

// An export is one host directory shared under a name. The guest mounts
// 192.168.77.1:/, which has each export as a subdirectory (unionFS), or
// one export alone from 192.168.77.1:/<name>.
type export struct {
	name   string
	dir    string
	nocase bool // look names up as a Mac volume does, see foldFS
}

var exportName = regexp.MustCompile(`^[A-Za-z0-9._-]+$`)

// readExports parses the exports file: one export per line, "name dir" or
// just "dir" (named after its last component), optionally followed by
// "nocase" after "name dir"; blank lines and lines starting with # are
// skipped, and a leading ~ in dir is the home directory.
func readExports(path, home string) ([]export, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	var list []export
	seen := map[string]bool{}
	s := bufio.NewScanner(f)
	for n := 1; s.Scan(); n++ {
		line := strings.TrimSpace(s.Text())
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		fields := strings.Fields(line)
		var e export
		switch {
		case len(fields) == 1:
			e.dir = fields[0]
		case len(fields) == 2:
			e.name, e.dir = fields[0], fields[1]
		case len(fields) == 3 && fields[2] == "nocase":
			e.name, e.dir, e.nocase = fields[0], fields[1], true
		default:
			return nil, fmt.Errorf("%s:%d: want \"name dir [nocase]\" or \"dir\"", path, n)
		}
		if e.dir == "~" || strings.HasPrefix(e.dir, "~/") {
			e.dir = filepath.Join(home, e.dir[1:])
		}
		if !filepath.IsAbs(e.dir) {
			return nil, fmt.Errorf("%s:%d: %s is not an absolute path", path, n, e.dir)
		}
		e.dir = filepath.Clean(e.dir)
		if e.name == "" {
			e.name = filepath.Base(e.dir)
		}
		if !exportName.MatchString(e.name) || e.name == "." || e.name == ".." {
			return nil, fmt.Errorf("%s:%d: %q is not a usable name (letters, digits, . _ -)", path, n, e.name)
		}
		if seen[e.name] {
			return nil, fmt.Errorf("%s:%d: %s is exported twice", path, n, e.name)
		}
		if fi, err := os.Stat(e.dir); err != nil || !fi.IsDir() {
			return nil, fmt.Errorf("%s:%d: %s is not a directory", path, n, e.dir)
		}
		seen[e.name] = true
		list = append(list, e)
	}
	if err := s.Err(); err != nil {
		return nil, err
	}
	if len(list) == 0 {
		return nil, fmt.Errorf("%s: no exports", path)
	}
	return list, nil
}
