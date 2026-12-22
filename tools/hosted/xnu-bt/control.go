// SPDX-License-Identifier: MIT

// The controller's owner: the guest ("mac") or Linux ("linux"), switched at run time. For Linux the user channel is
// closed, which gives the controller back to the kernel and so to BlueZ, and the guest's client is told the device
// is gone; for the guest it is taken again. The owner is changed through a small control protocol, one command per
// line and one JSON line back, as sing-usbip's passthrough control does:
//
//	status          {"ok":true,"owner":"mac","attached":true,"address":"00:11:22:33:44:55"}
//	owner mac|linux the same, after the change
//
// on a TCP port for the guest's menu bar item (-control-listen) and a Unix socket for `xnu-bt-usbip ctl`.
package main

import (
	"bufio"
	"encoding/json"
	"flag"
	"fmt"
	"log"
	"net"
	"os"
	"os/user"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

const (
	ownerMac   = "mac"
	ownerLinux = "linux"

	defaultControlPath = "/run/xnu-bt/control.sock"
)

func (s *btServer) savedOwner() string {
	if s.ownerFile == "" {
		return ownerMac
	}
	b, err := os.ReadFile(s.ownerFile)
	if err == nil && strings.TrimSpace(string(b)) == ownerLinux {
		return ownerLinux
	}
	return ownerMac
}

func (s *btServer) saveOwner(owner string) {
	if s.ownerFile == "" {
		return
	}
	if err := os.WriteFile(s.ownerFile, []byte(owner+"\n"), 0o644); err != nil {
		log.Printf("%s: %v", s.ownerFile, err)
	}
}

// setOwner gives the controller to the guest or to Linux.
func (s *btServer) setOwner(owner string) error {
	if owner != ownerMac && owner != ownerLinux {
		return fmt.Errorf("unknown owner %q (mac or linux)", owner)
	}
	s.ownMu.Lock()
	defer s.ownMu.Unlock()
	s.sessionMu.Lock()
	cur := s.owner
	s.sessionMu.Unlock()
	if owner == cur {
		return nil
	}
	if owner == ownerMac {
		fd, err := openHCIUser(s.hciDev)
		if err != nil {
			return err
		}
		s.hci.attach(fd)
		s.sessionMu.Lock()
		s.owner = ownerMac
		s.sessionMu.Unlock()
		log.Printf("hci%d taken from Linux for the guest", s.hciDev)
	} else {
		s.sessionMu.Lock()
		s.owner = ownerLinux
		conn := s.dataConn
		s.sessionMu.Unlock()
		if conn != nil { // the guest sees the dongle unplugged
			_ = conn.Close()
		}
		s.hci.release()
		log.Printf("hci%d given back to Linux", s.hciDev)
	}
	s.saveOwner(owner)
	s.pushSnapshot()
	return nil
}

func (s *btServer) statusReply() map[string]any {
	s.sessionMu.Lock()
	defer s.sessionMu.Unlock()
	addr := s.serial
	if len(addr) == 12 {
		var parts []string
		for i := 0; i < 12; i += 2 {
			parts = append(parts, addr[i:i+2])
		}
		addr = strings.Join(parts, ":")
	}
	return map[string]any{"ok": true, "owner": s.owner, "attached": s.active, "address": addr}
}

func (s *btServer) serveControl(ln net.Listener) {
	for {
		conn, err := ln.Accept()
		if err != nil {
			log.Printf("control %s: %v", ln.Addr(), err)
			return
		}
		go s.handleOwnerControl(conn)
	}
}

func (s *btServer) handleOwnerControl(conn net.Conn) {
	defer conn.Close()
	sc := bufio.NewScanner(conn)
	for {
		_ = conn.SetReadDeadline(time.Now().Add(time.Minute))
		if !sc.Scan() {
			return
		}
		f := strings.Fields(sc.Text())
		var reply map[string]any
		switch {
		case len(f) == 1 && f[0] == "status":
			reply = s.statusReply()
		case len(f) == 2 && f[0] == "owner":
			if err := s.setOwner(f[1]); err != nil {
				reply = map[string]any{"ok": false, "error": err.Error()}
			} else {
				reply = s.statusReply()
			}
		default:
			reply = map[string]any{"ok": false, "error": "commands: status, owner mac|linux"}
		}
		b, _ := json.Marshal(reply)
		if _, err := conn.Write(append(b, '\n')); err != nil {
			return
		}
	}
}

// listenUnix makes the Unix control socket, for root and, if given, a group.
func listenUnix(path, group string) (net.Listener, error) {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return nil, err
	}
	_ = os.Remove(path)
	ln, err := net.Listen("unix", path)
	if err != nil {
		return nil, err
	}
	mode := os.FileMode(0o600)
	if group != "" {
		g, err := user.LookupGroup(group)
		if err != nil {
			ln.Close()
			return nil, err
		}
		gid, _ := strconv.Atoi(g.Gid)
		if err := os.Chown(path, 0, gid); err != nil {
			ln.Close()
			return nil, err
		}
		mode = 0o660
	}
	if err := os.Chmod(path, mode); err != nil {
		ln.Close()
		return nil, err
	}
	return ln, nil
}

// runCtl is `xnu-bt-usbip ctl [-control PATH] status | owner mac|linux`.
func runCtl(args []string) int {
	fs := flag.NewFlagSet("ctl", flag.ExitOnError)
	path := fs.String("control", defaultControlPath, "the bridge's Unix control socket")
	fs.Usage = func() {
		fmt.Fprintln(os.Stderr, "usage: xnu-bt-usbip ctl [-control PATH] status | owner mac|linux")
	}
	_ = fs.Parse(args)
	if fs.NArg() == 0 {
		fs.Usage()
		return 2
	}
	conn, err := net.DialTimeout("unix", *path, 2*time.Second)
	if err != nil {
		fmt.Fprintf(os.Stderr, "%v (is xnu-bt-usbip running? it runs with xnulinux)\n", err)
		return 1
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(15 * time.Second))
	if _, err := fmt.Fprintln(conn, strings.Join(fs.Args(), " ")); err != nil {
		fmt.Fprintln(os.Stderr, err)
		return 1
	}
	line, err := bufio.NewReader(conn).ReadString('\n')
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return 1
	}
	fmt.Print(line)
	var reply struct {
		OK bool `json:"ok"`
	}
	if json.Unmarshal([]byte(line), &reply) != nil || !reply.OK {
		return 1
	}
	return 0
}
