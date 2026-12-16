// SPDX-License-Identifier: MIT

package main

import (
	"encoding/binary"
	"errors"
	"fmt"
	"syscall"
	"time"
	"unsafe"
)

// Linux arm64/amd64 (LP64) ioctl numbers and struct layouts from <linux/videodev2.h>.
const (
	vidiocSFmt      = 0xc0d05605
	vidiocSParm     = 0xc0cc5616
	vidiocReqbufs   = 0xc0145608
	vidiocQuerybuf  = 0xc0585609
	vidiocQbuf      = 0xc058560f
	vidiocDqbuf     = 0xc0585611
	vidiocStreamon  = 0x40045612
	vidiocStreamoff = 0x40045613

	bufTypeVideoCapture = 1
	memoryMmap          = 1
	fieldNone           = 1
	pixFmtMJPEG         = 'M' | 'J'<<8 | 'P'<<16 | 'G'<<24

	sizeofFormat   = 208
	sizeofParm     = 204
	sizeofReqbufs  = 20
	sizeofBuffer   = 88
	bufOffBytes    = 8
	bufOffMemory   = 60
	bufOffM        = 64
	bufOffLength   = 72
	formatOffPix   = 8
	parmOffTPF     = 12 // parm.capture.timeperframe
	nBuffers       = 4
	dequeueTimeout = 2 * time.Second
)

var le = binary.LittleEndian

func ioctl(fd int, req uintptr, arg []byte) error {
	for {
		_, _, e := syscall.Syscall(syscall.SYS_IOCTL, uintptr(fd), req, uintptr(unsafe.Pointer(&arg[0])))
		if e == syscall.EINTR {
			continue
		}
		if e != 0 {
			return e
		}
		return nil
	}
}

// camera is a V4L2 capture device streaming MJPEG through mmap'ed buffers.
type camera struct {
	fd            int
	width, height int
	bufs          [][]byte
}

// openCamera opens dev for MJPEG at about width x height and fps. The driver picks the nearest size it has, which
// camera.width/height report.
func openCamera(dev string, width, height, fps int) (*camera, error) {
	fd, err := syscall.Open(dev, syscall.O_RDWR|syscall.O_NONBLOCK|syscall.O_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	c := &camera{fd: fd}
	if err := c.setup(width, height, fps); err != nil {
		c.close()
		return nil, err
	}
	return c, nil
}

func (c *camera) setup(width, height, fps int) error {
	f := make([]byte, sizeofFormat)
	le.PutUint32(f[0:], bufTypeVideoCapture)
	p := f[formatOffPix:]
	le.PutUint32(p[0:], uint32(width))
	le.PutUint32(p[4:], uint32(height))
	le.PutUint32(p[8:], pixFmtMJPEG)
	le.PutUint32(p[12:], fieldNone)
	if err := ioctl(c.fd, vidiocSFmt, f); err != nil {
		return fmt.Errorf("VIDIOC_S_FMT: %w", err)
	}
	if le.Uint32(p[8:]) != pixFmtMJPEG {
		return errors.New("the device has no MJPEG format")
	}
	c.width, c.height = int(le.Uint32(p[0:])), int(le.Uint32(p[4:]))

	parm := make([]byte, sizeofParm)
	le.PutUint32(parm[0:], bufTypeVideoCapture)
	le.PutUint32(parm[parmOffTPF:], 1)
	le.PutUint32(parm[parmOffTPF+4:], uint32(fps))
	_ = ioctl(c.fd, vidiocSParm, parm) // a camera with one rate refuses; that's fine

	rb := make([]byte, sizeofReqbufs)
	le.PutUint32(rb[0:], nBuffers)
	le.PutUint32(rb[4:], bufTypeVideoCapture)
	le.PutUint32(rb[8:], memoryMmap)
	if err := ioctl(c.fd, vidiocReqbufs, rb); err != nil {
		return fmt.Errorf("VIDIOC_REQBUFS: %w", err)
	}
	n := int(le.Uint32(rb[0:]))
	for i := 0; i < n; i++ {
		b := c.newBuf(i)
		if err := ioctl(c.fd, vidiocQuerybuf, b); err != nil {
			return fmt.Errorf("VIDIOC_QUERYBUF: %w", err)
		}
		m, err := syscall.Mmap(c.fd, int64(le.Uint32(b[bufOffM:])), int(le.Uint32(b[bufOffLength:])),
			syscall.PROT_READ, syscall.MAP_SHARED)
		if err != nil {
			return fmt.Errorf("mmap: %w", err)
		}
		c.bufs = append(c.bufs, m)
		if err := ioctl(c.fd, vidiocQbuf, b); err != nil {
			return fmt.Errorf("VIDIOC_QBUF: %w", err)
		}
	}
	t := make([]byte, 4)
	le.PutUint32(t, bufTypeVideoCapture)
	if err := ioctl(c.fd, vidiocStreamon, t); err != nil {
		return fmt.Errorf("VIDIOC_STREAMON: %w", err)
	}
	return nil
}

func (c *camera) newBuf(i int) []byte {
	b := make([]byte, sizeofBuffer)
	le.PutUint32(b[0:], uint32(i))
	le.PutUint32(b[4:], bufTypeVideoCapture)
	le.PutUint32(b[bufOffMemory:], memoryMmap)
	return b
}

// next waits for the next frame and returns a copy of it.
func (c *camera) next() ([]byte, error) {
	b := c.newBuf(0)
	deadline := time.Now().Add(dequeueTimeout)
	for {
		err := ioctl(c.fd, vidiocDqbuf, b)
		if err == nil {
			break
		}
		if err != syscall.EAGAIN {
			return nil, fmt.Errorf("VIDIOC_DQBUF: %w", err)
		}
		left := time.Until(deadline)
		if left <= 0 {
			return nil, errors.New("no frame from the camera for 2 s")
		}
		pfd := []pollFd{{fd: int32(c.fd), events: pollIn}}
		if err := poll(pfd, left); err != nil {
			return nil, err
		}
	}
	i := int(le.Uint32(b[0:]))
	n := int(le.Uint32(b[bufOffBytes:]))
	var frame []byte
	if i < len(c.bufs) && n <= len(c.bufs[i]) {
		frame = append([]byte(nil), c.bufs[i][:n]...)
	}
	if err := ioctl(c.fd, vidiocQbuf, b); err != nil {
		return nil, fmt.Errorf("VIDIOC_QBUF: %w", err)
	}
	return frame, nil
}

func (c *camera) close() {
	t := make([]byte, 4)
	le.PutUint32(t, bufTypeVideoCapture)
	_ = ioctl(c.fd, vidiocStreamoff, t)
	for _, m := range c.bufs {
		_ = syscall.Munmap(m)
	}
	c.bufs = nil
	_ = syscall.Close(c.fd)
}

const pollIn = 0x1

type pollFd struct {
	fd      int32
	events  int16
	revents int16
}

func poll(fds []pollFd, timeout time.Duration) error {
	ts := syscall.NsecToTimespec(int64(timeout))
	for {
		_, _, e := syscall.Syscall6(syscall.SYS_PPOLL, uintptr(unsafe.Pointer(&fds[0])), uintptr(len(fds)),
			uintptr(unsafe.Pointer(&ts)), 0, 0, 0)
		if e == syscall.EINTR {
			continue
		}
		if e != 0 {
			return e
		}
		return nil
	}
}
