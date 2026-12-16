// SPDX-License-Identifier: MIT

// xnu-camera-source lends a host camera to the hosted macOS on demand. It opens the camera only while the guest's
// XnuCamera extension streams (an app there has the camera on) and sends the camera's own MJPEG frames as they come,
// so the camera and its light are off the rest of the time and Linux apps can use it.
//
// Protocol, one TCP connection per stream (big-endian):
//
//	guest: "XCQ1" width:u16 height:u16 fps:u16     asks for a stream
//	host:  "XCH1" width:u16 height:u16             the size the camera gives (nearest it has)
//	host:  len:u32 jpeg[len]                       one per frame, until either side closes
//
// The camera closes when the guest closes the connection. A new connection replaces the one before, so an extension
// that restarted gets the camera back at once.
package main

import (
	"context"
	"encoding/binary"
	"errors"
	"flag"
	"io"
	"log"
	"net"
	"sync"
	"syscall"
	"time"
)

func main() {
	addr := flag.String("listen", "192.168.77.1:47133", "listen address")
	dev := flag.String("device", "/dev/video0", "V4L2 camera (MJPEG)")
	allow := flag.String("allow", "192.168.77.77", "the only peer address served (the guest)")
	verbose := flag.Bool("v", false, "log each stream's frame rate")
	flag.Parse()

	lc := net.ListenConfig{Control: func(_, _ string, c syscall.RawConn) error {
		var serr error
		// Bind 192.168.77.1 before xnulinux brings xnu0 up, as xnu-audio-sink does.
		err := c.Control(func(fd uintptr) { serr = syscall.SetsockoptInt(int(fd), syscall.SOL_IP, syscall.IP_FREEBIND, 1) })
		if err != nil {
			return err
		}
		return serr
	}}
	ln, err := lc.Listen(context.Background(), "tcp", *addr)
	if err != nil {
		log.Fatalf("xnu-camera-source: %v", err)
	}
	log.Printf("xnu-camera-source: %s on %s", *dev, *addr)

	var mu sync.Mutex
	var cur *session
	for {
		conn, err := ln.Accept()
		if err != nil {
			log.Fatalf("xnu-camera-source: accept: %v", err)
		}
		host, _, _ := net.SplitHostPort(conn.RemoteAddr().String())
		if host != *allow {
			log.Printf("xnu-camera-source: refused %s", conn.RemoteAddr())
			conn.Close()
			continue
		}
		s := &session{conn: conn, dev: *dev, verbose: *verbose, done: make(chan struct{})}
		mu.Lock()
		prev := cur
		cur = s
		mu.Unlock()
		if prev != nil {
			prev.stop() // the camera can be opened only once
		}
		go s.run()
	}
}

type session struct {
	conn    net.Conn
	dev     string
	verbose bool
	done    chan struct{}
}

func (s *session) stop() {
	s.conn.Close()
	<-s.done
}

func (s *session) run() {
	defer close(s.done)
	defer s.conn.Close()
	var req [10]byte
	s.conn.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, err := io.ReadFull(s.conn, req[:]); err != nil || string(req[:4]) != "XCQ1" {
		log.Printf("xnu-camera-source: %s: bad request", s.conn.RemoteAddr())
		return
	}
	s.conn.SetReadDeadline(time.Time{})
	be := binary.BigEndian
	w, h, fps := int(be.Uint16(req[4:])), int(be.Uint16(req[6:])), int(be.Uint16(req[8:]))
	if fps <= 0 {
		fps = 30
	}
	cam, err := openCamera(s.dev, w, h, fps)
	if err != nil {
		log.Printf("xnu-camera-source: %s: %v", s.dev, err)
		return
	}
	defer cam.close()
	log.Printf("xnu-camera-source: streaming %dx%d to %s", cam.width, cam.height, s.conn.RemoteAddr())

	var hdr [8]byte
	copy(hdr[:], "XCH1")
	be.PutUint16(hdr[4:], uint16(cam.width))
	be.PutUint16(hdr[6:], uint16(cam.height))
	if _, err := s.conn.Write(hdr[:]); err != nil {
		return
	}

	// The guest closing the connection (or replacing it) ends the stream: watch for it.
	gone := make(chan struct{})
	go func() {
		io.Copy(io.Discard, s.conn)
		close(gone)
	}()

	// One frame in flight: a guest that falls behind gets the newest frame, not a queue.
	latest := make(chan []byte, 1)
	sendErr := make(chan error, 1)
	go func() {
		var lenb [4]byte
		for f := range latest {
			be.PutUint32(lenb[:], uint32(len(f)))
			s.conn.SetWriteDeadline(time.Now().Add(3 * time.Second))
			_, err := s.conn.Write(lenb[:])
			if err == nil {
				_, err = s.conn.Write(f)
			}
			if err != nil {
				sendErr <- err
				return
			}
		}
	}()
	defer close(latest)

	frames, dropped, since := 0, 0, time.Now()
	for {
		select {
		case <-gone:
			log.Printf("xnu-camera-source: stream to %s ended", s.conn.RemoteAddr())
			return
		case err := <-sendErr:
			if !errors.Is(err, net.ErrClosed) {
				log.Printf("xnu-camera-source: %s: %v", s.conn.RemoteAddr(), err)
			}
			return
		default:
		}
		f, err := cam.next()
		if err != nil {
			log.Printf("xnu-camera-source: %s: %v", s.dev, err)
			return
		}
		if len(f) == 0 {
			continue
		}
		select {
		case latest <- f:
		default:
			select { // replace the unsent frame
			case <-latest:
				dropped++
			default:
			}
			select {
			case latest <- f:
			default:
			}
		}
		frames++
		if s.verbose && time.Since(since) >= 5*time.Second {
			log.Printf("xnu-camera-source: %.1f fps, %d dropped", float64(frames)/time.Since(since).Seconds(), dropped)
			frames, dropped, since = 0, 0, time.Now()
		}
	}
}
