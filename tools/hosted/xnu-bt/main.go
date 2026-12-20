// SPDX-License-Identifier: MIT

// xnu-bt-usbip gives the hosted macOS the host's Bluetooth controller. It takes the controller from Linux through a
// raw HCI user channel (HCI_CHANNEL_USER, so BlueZ lets go of it) and serves it over USB/IP as a USB Bluetooth
// dongle, an ASUS USB-BT500 (0b05:190e), which macOS's bluetoothd accepts as an external controller. The guest's
// sing-usbip client (usbci-host, AppleUSBUserHCI) imports it; HCI commands arrive as class requests on endpoint 0,
// events leave on interrupt endpoint 0x81, ACL data goes both ways on bulk endpoints 0x02 and 0x82, SCO data (the
// voice of a headset in calls) on isochronous endpoints 0x03 and 0x83. The isochronous transfers complete one frame
// (1 ms) after another, as on a real bus. SCO needs Linux's btusb to follow the links on the user channel, which it
// does not do by itself (README.md).
//
// One guest at a time. The user channel stays open between guest sessions, so a guest restart doesn't reset the
// chip. When the channel fails (the controller was removed or reset by Linux), the program exits for its service
// manager to start it again.
//
// The controller is a Bluetooth 5 one, and bluetoothd talks to it as macOS talks to its own: one thing it does
// differently is set an advertising set's random address (LE_Set_Advertising_Set_Random_Address) before the set
// exists, which a 5.x controller refuses (0x42, invalid parameters). Such a command is answered here with success,
// and sent to the controller when the set is enabled.
package main

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"os"
	"os/signal"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

const (
	usbipVersion uint16 = 0x0111
	opReqDevList uint16 = 0x8005
	opRepDevList uint16 = 0x0005
	opReqImport  uint16 = 0x8003
	opRepImport  uint16 = 0x0003

	cmdSubmit uint32 = 0x00000001
	cmdUnlink uint32 = 0x00000002
	retSubmit uint32 = 0x00000003
	retUnlink uint32 = 0x00000004

	dirOut uint32 = 0
	dirIn  uint32 = 1

	speedFull uint32 = 2

	afBluetooth    = 31
	btprotoHCI     = 1
	hciChannelUser = 1
	hciDevDown     = 0x400448ca // _IOW('H', 202, int)
	hciGetDevInfo  = 0x800448d3 // _IOR('H', 211, int)

	hciPktCmd = 0x01
	hciPktACL = 0x02
	hciPktSCO = 0x03
	hciPktEvt = 0x04

	// ASUS USB-BT500: on the list of USB dongles that macOS's bluetoothd drives
	defaultVID uint16 = 0x0b05
	defaultPID uint16 = 0x190e

	busID = "99-1"

	maxQueued = 256 // packets held for an endpoint while the guest has no transfer waiting on it

	isoSlack = 20 * time.Millisecond

	maxSCOQueued = 8192 // bytes of SCO data held for the guest, about half a second of a voice link
)

type sockaddrHCI struct {
	Family  uint16
	Dev     uint16
	Channel uint16
}

type hciSocket struct {
	fd int
	mu sync.Mutex
}

// controllerAddress reads the controller's BD_ADDR (HCIGETDEVINFO), formatted as in a USB serial number.
func controllerAddress(devIdx uint16) (string, error) {
	ctl, err := syscall.Socket(afBluetooth, syscall.SOCK_RAW|syscall.SOCK_CLOEXEC, btprotoHCI)
	if err != nil {
		return "", err
	}
	defer syscall.Close(ctl)
	var info [92]byte // struct hci_dev_info: dev_id u16, name[8], bdaddr[6], ...
	binary.LittleEndian.PutUint16(info[0:2], devIdx)
	if _, _, errno := syscall.Syscall(syscall.SYS_IOCTL, uintptr(ctl), hciGetDevInfo, uintptr(unsafe.Pointer(&info[0]))); errno != 0 {
		return "", errno
	}
	var b strings.Builder
	for i := 15; i >= 10; i-- { // bdaddr_t is little-endian
		fmt.Fprintf(&b, "%02X", info[i])
	}
	return b.String(), nil
}

func openHCIUser(devIdx uint16) (*hciSocket, error) {
	// The user channel binds only to a controller that is down
	ctl, err := syscall.Socket(afBluetooth, syscall.SOCK_RAW|syscall.SOCK_CLOEXEC, btprotoHCI)
	if err != nil {
		return nil, fmt.Errorf("socket(AF_BLUETOOTH): %w", err)
	}
	_, _, errno := syscall.Syscall(syscall.SYS_IOCTL, uintptr(ctl), hciDevDown, uintptr(devIdx))
	_ = syscall.Close(ctl)
	if errno != 0 && errno != syscall.EALREADY {
		log.Printf("HCIDEVDOWN hci%d: %v (continuing)", devIdx, errno)
	}

	fd, err := syscall.Socket(afBluetooth, syscall.SOCK_RAW|syscall.SOCK_CLOEXEC, btprotoHCI)
	if err != nil {
		return nil, fmt.Errorf("socket(AF_BLUETOOTH): %w", err)
	}
	sa := sockaddrHCI{Family: afBluetooth, Dev: devIdx, Channel: hciChannelUser}
	_, _, errno = syscall.Syscall(syscall.SYS_BIND, uintptr(fd), uintptr(unsafe.Pointer(&sa)), unsafe.Sizeof(sa))
	if errno != 0 {
		_ = syscall.Close(fd)
		return nil, fmt.Errorf("bind(HCI_CHANNEL_USER hci%d): %w", devIdx, errno)
	}
	return &hciSocket{fd: fd}, nil
}

func (h *hciSocket) WritePacket(pkt []byte) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	_, err := syscall.Write(h.fd, pkt)
	return err
}

func (h *hciSocket) ReadPacket(buf []byte) (int, error) {
	return syscall.Read(h.fd, buf)
}

func buildDeviceDescriptor(vid, pid uint16) []byte {
	b := make([]byte, 18)
	b[0] = 18   // bLength
	b[1] = 0x01 // DEVICE
	b[2] = 0x00 // bcdUSB 2.00
	b[3] = 0x02
	b[4] = 0xE0 // Wireless Controller
	b[5] = 0x01 // RF Controller
	b[6] = 0x01 // Bluetooth Primary Controller
	b[7] = 64   // bMaxPacketSize0
	binary.LittleEndian.PutUint16(b[8:10], vid)
	binary.LittleEndian.PutUint16(b[10:12], pid)
	binary.LittleEndian.PutUint16(b[12:14], 0x0200) // bcdDevice
	b[14] = 1                                       // iManufacturer
	b[15] = 2                                       // iProduct
	b[16] = 3                                       // iSerialNumber
	b[17] = 1                                       // bNumConfigurations
	return b
}

func buildConfigDescriptor() []byte {
	var body bytes.Buffer
	// Interface 0: HCI events (interrupt IN 0x81) and ACL data (bulk OUT 0x02, bulk IN 0x82)
	body.Write([]byte{
		9, 0x04, 0, 0, 3, 0xE0, 0x01, 0x01, 0,
		7, 0x05, 0x81, 0x03, 64, 0x00, 1,
		7, 0x05, 0x02, 0x02, 64, 0x00, 0,
		7, 0x05, 0x82, 0x02, 64, 0x00, 0,
	})
	// Interface 1, alternate settings 0-6: SCO, isochronous 0x03 and 0x83 (Bluetooth Core, USB transport).
	// bluetoothd's FoundBluetoothInterfaces() wants all of them, each with its two endpoints.
	for alt, pktSize := range []uint16{9, 9, 17, 25, 33, 49, 63} {
		body.Write([]byte{
			9, 0x04, 1, byte(alt), 2, 0xE0, 0x01, 0x01, 0,
			7, 0x05, 0x03, 0x01, byte(pktSize & 0xff), byte(pktSize >> 8), 1,
			7, 0x05, 0x83, 0x01, byte(pktSize & 0xff), byte(pktSize >> 8), 1,
		})
	}
	totalLen := 9 + body.Len()
	hdr := []byte{
		9, 0x02, byte(totalLen & 0xff), byte(totalLen >> 8),
		2,    // bNumInterfaces
		1,    // bConfigurationValue
		0,    // iConfiguration
		0xE0, // self-powered, remote wakeup
		50,   // 100 mA
	}
	return append(hdr, body.Bytes()...)
}

func buildStringDescriptor(idx byte, serial string) []byte {
	var s string
	switch idx {
	case 0:
		return []byte{4, 0x03, 0x09, 0x04} // en-US
	case 1:
		s = "ASUSTek Computer Inc."
	case 2:
		s = "ASUS USB-BT500"
	case 3:
		s = serial
	default:
		return nil
	}
	b := make([]byte, 2+len(s)*2)
	b[0] = byte(len(b))
	b[1] = 0x03
	for i := 0; i < len(s); i++ {
		b[2+i*2] = s[i]
	}
	return b
}

type pendingURB struct {
	seqNum uint32
	maxLen int
}

// inPipe matches the packets of an IN endpoint with the guest's transfers on it. A packet longer than a transfer
// continues in the next one, as on a real USB device.
type inPipe struct {
	name    string
	pending []pendingURB
	queued  [][]byte
	dropped uint64
}

// packet takes a packet from the controller: the transfer to complete and the part of the packet it gets, if a
// transfer is waiting.
func (p *inPipe) packet(payload []byte) (pendingURB, []byte, bool) {
	if len(p.pending) == 0 {
		if len(p.queued) >= maxQueued {
			p.dropped++
			if p.dropped == 1 || p.dropped%100 == 0 {
				log.Printf("%s: guest not reading, %d packets dropped", p.name, p.dropped)
			}
			return pendingURB{}, nil, false
		}
		p.queued = append(p.queued, payload)
		return pendingURB{}, nil, false
	}
	u := p.pending[0]
	p.pending = p.pending[1:]
	return u, p.split(payload, u.maxLen), true
}

// transfer takes a transfer from the guest: the data it completes with, if a packet is waiting.
func (p *inPipe) transfer(u pendingURB) ([]byte, bool) {
	if len(p.queued) == 0 {
		p.pending = append(p.pending, u)
		return nil, false
	}
	payload := p.queued[0]
	p.queued = p.queued[1:]
	return p.split(payload, u.maxLen), true
}

func (p *inPipe) split(payload []byte, maxLen int) []byte {
	if maxLen > 0 && len(payload) > maxLen {
		p.queued = append([][]byte{payload[maxLen:]}, p.queued...)
		return payload[:maxLen]
	}
	return payload
}

func (p *inPipe) unlink(seq uint32) bool {
	for i, u := range p.pending {
		if u.seqNum == seq {
			p.pending = append(p.pending[:i], p.pending[i+1:]...)
			return true
		}
	}
	return false
}

type btServer struct {
	vid         uint16
	pid         uint16
	hciDev      uint16
	serial      string
	verbose     bool
	noDupFilter bool
	hci         *hciSocket
	evtCh       chan []byte
	aclCh       chan []byte

	sessionMu sync.Mutex
	active    bool

	advMu          sync.Mutex
	advRandAddr    map[byte][6]byte
	advRandPushed  map[byte]bool
	advConfigured  map[byte]bool
	lastGlobalRand [6]byte
	hasGlobalRand  bool
	injectOp       uint16
	injectCC       chan byte

	// SCO data from the controller, whole HCI packets, the first one partly sent
	scoMu       sync.Mutex
	scoIn       [][]byte
	scoInBytes  int
	scoOut      []byte // SCO data from the guest, not yet a whole HCI packet
	scoTx       uint64
	scoRx       uint64
	scoDropped  uint64
	scoGuestIn  uint64 // bytes the guest took in isochronous IN frames
	scoGuestOut uint64 // bytes the guest sent in isochronous OUT frames
}

// logSCO logs the SCO traffic every few seconds while it moves (-v).
func (s *btServer) logSCO() {
	var last [5]uint64
	for range time.Tick(5 * time.Second) {
		s.scoMu.Lock()
		cur := [5]uint64{s.scoTx, s.scoRx, s.scoDropped, s.scoGuestIn, s.scoGuestOut}
		s.scoMu.Unlock()
		if cur != last {
			log.Printf("SCO: %d packets to the controller, %d from it, %d dropped; guest took %d bytes, sent %d",
				cur[0], cur[1], cur[2], cur[3], cur[4])
			last = cur
		}
	}
}

// queueSCO keeps a SCO packet from the controller for the guest's isochronous IN transfers, dropping the oldest
// ones when the guest doesn't take them.
func (s *btServer) queueSCO(pkt []byte) {
	s.scoMu.Lock()
	defer s.scoMu.Unlock()
	s.scoRx++
	s.scoIn = append(s.scoIn, pkt)
	s.scoInBytes += len(pkt)
	for s.scoInBytes > maxSCOQueued && len(s.scoIn) > 1 {
		s.scoInBytes -= len(s.scoIn[0])
		s.scoIn = s.scoIn[1:]
		s.scoDropped++
	}
}

// takeSCO fills an isochronous IN frame of up to n bytes from the controller's SCO data, as a stream: the guest
// puts the packets together again by their headers.
func (s *btServer) takeSCO(n int) []byte {
	s.scoMu.Lock()
	defer s.scoMu.Unlock()
	var out []byte
	for len(out) < n && len(s.scoIn) > 0 {
		head := s.scoIn[0]
		k := min(n-len(out), len(head))
		out = append(out, head[:k]...)
		s.scoInBytes -= k
		if k == len(head) {
			s.scoIn = s.scoIn[1:]
		} else {
			s.scoIn[0] = head[k:]
		}
	}
	s.scoGuestIn += uint64(len(out))
	return out
}

// sendSCO sends the whole HCI packets in the guest's isochronous OUT data to the controller.
func (s *btServer) sendSCO(data []byte) {
	s.scoMu.Lock()
	s.scoGuestOut += uint64(len(data))
	s.scoOut = append(s.scoOut, data...)
	var pkts [][]byte
	for len(s.scoOut) >= 3 && len(s.scoOut) >= 3+int(s.scoOut[2]) {
		n := 3 + int(s.scoOut[2])
		pkts = append(pkts, append([]byte{hciPktSCO}, s.scoOut[:n]...))
		s.scoOut = s.scoOut[n:]
	}
	s.scoTx += uint64(len(pkts))
	s.scoMu.Unlock()
	for _, pkt := range pkts {
		if err := s.hci.WritePacket(pkt); err != nil {
			log.Printf("SCO to the controller: %v", err)
		}
	}
}

// resetSCO drops the SCO data in flight when the guest changes the SCO interface's setting, as a link comes or goes,
// so that a partial packet can't misalign the next link's data.
func (s *btServer) resetSCO(alt uint16) {
	s.scoMu.Lock()
	defer s.scoMu.Unlock()
	if s.verbose {
		log.Printf("SCO interface at alt %d: %d packets to the controller, %d from it, %d dropped so far",
			alt, s.scoTx, s.scoRx, s.scoDropped)
	}
	s.scoIn, s.scoInBytes, s.scoOut = nil, 0, nil
}

func (s *btServer) pushEvent(payload []byte) {
	s.logHCIEvent(payload)
	select {
	case s.evtCh <- payload:
	default:
		log.Printf("event queue full, event %#02x dropped", payload[0])
	}
}

// injectHCICommand sends a command of its own to the controller and waits for its Command Complete, which the
// guest doesn't see.
func (s *btServer) injectHCICommand(op uint16, params []byte) byte {
	pkt := make([]byte, 4+len(params))
	pkt[0] = hciPktCmd
	binary.LittleEndian.PutUint16(pkt[1:3], op)
	pkt[3] = byte(len(params))
	copy(pkt[4:], params)

	s.advMu.Lock()
	s.injectOp = op
	s.advMu.Unlock()
	if err := s.hci.WritePacket(pkt); err != nil {
		s.advMu.Lock()
		s.injectOp = 0
		s.advMu.Unlock()
		log.Printf("HCI command %#04x of our own: %v", op, err)
		return 0xff
	}
	select {
	case st := <-s.injectCC:
		return st
	case <-time.After(500 * time.Millisecond):
		s.advMu.Lock()
		s.injectOp = 0
		s.advMu.Unlock()
		log.Printf("HCI command %#04x of our own: no Command Complete", op)
		return 0xff
	}
}

// readHCI forwards the controller's events and ACL data until the channel fails, and returns that error.
func (s *btServer) readHCI() error {
	buf := make([]byte, 4096)
	for {
		n, err := s.hci.ReadPacket(buf)
		if err != nil {
			if err == syscall.EINTR {
				continue
			}
			return err
		}
		if n < 2 {
			continue
		}
		payload := append([]byte(nil), buf[1:n]...)
		switch buf[0] {
		case hciPktEvt:
			if payload[0] == 0x0e && len(payload) >= 6 { // Command Complete of a command of our own?
				op := binary.LittleEndian.Uint16(payload[3:5])
				s.advMu.Lock()
				if s.injectOp != 0 && op == s.injectOp {
					s.injectOp = 0
					s.advMu.Unlock()
					select {
					case s.injectCC <- payload[5]:
					default:
					}
					continue
				}
				s.advMu.Unlock()
			}
			s.pushEvent(payload)
		case hciPktACL:
			select {
			case s.aclCh <- payload:
			default:
				log.Printf("ACL queue full, %d bytes dropped", len(payload))
			}
		case hciPktSCO:
			s.queueSCO(payload)
		}
	}
}

func (s *btServer) deviceInfoWire() []byte {
	var buf bytes.Buffer
	var path [256]byte
	copy(path[:], "/sys/devices/virtual/xnu-bt-hci")
	var busid [32]byte
	copy(busid[:], busID)
	buf.Write(path[:])
	buf.Write(busid[:])
	_ = binary.Write(&buf, binary.BigEndian, uint32(99))     // busnum
	_ = binary.Write(&buf, binary.BigEndian, uint32(1))      // devnum
	_ = binary.Write(&buf, binary.BigEndian, speedFull)      // speed
	_ = binary.Write(&buf, binary.BigEndian, s.vid)          // idVendor
	_ = binary.Write(&buf, binary.BigEndian, s.pid)          // idProduct
	_ = binary.Write(&buf, binary.BigEndian, uint16(0x0200)) // bcdDevice
	buf.Write([]byte{0xE0, 0x01, 0x01, 1, 1, 2})             // class, subclass, protocol, configuration, configurations, interfaces
	return buf.Bytes()
}

// controlSnapshotJSON is the device list of sing-usbip's control protocol, which the guest's client asks for first.
func (s *btServer) controlSnapshotJSON() []byte {
	s.sessionMu.Lock()
	state := 0
	if s.active {
		state = 1
	}
	s.sessionMu.Unlock()
	snap := map[string]any{
		"devices": []map[string]any{{
			"busid":               busID,
			"stable_id":           "xnu-bt-hci",
			"backend":             2,
			"path":                "/sys/devices/virtual/xnu-bt-hci",
			"serial":              s.serial,
			"product":             "ASUS USB-BT500",
			"vendor_id":           s.vid,
			"product_id":          s.pid,
			"bcd_device":          0x0200,
			"busnum":              99,
			"devnum":              1,
			"speed":               speedFull,
			"device_class":        0xE0,
			"device_subclass":     0x01,
			"device_protocol":     0x01,
			"configuration_value": 1,
			"num_configurations":  1,
			"num_interfaces":      2,
			"interfaces": []map[string]any{
				{"class": 0xE0, "subclass": 0x01, "protocol": 0x01},
				{"class": 0xE0, "subclass": 0x01, "protocol": 0x01},
			},
			"state": state,
		}},
	}
	b, _ := json.Marshal(snap)
	return b
}

func (s *btServer) handleConn(conn net.Conn) {
	defer conn.Close()
	var hdr [8]byte
	if _, err := io.ReadFull(conn, hdr[:]); err != nil {
		return
	}
	if string(hdr[:]) == "SBUSBIP1" { // sing-usbip's control protocol
		s.handleControl(conn)
		return
	}
	if binary.BigEndian.Uint16(hdr[0:2]) != usbipVersion {
		log.Printf("%s: not USB/IP (%x)", conn.RemoteAddr(), hdr)
		return
	}
	switch code := binary.BigEndian.Uint16(hdr[2:4]); code {
	case opReqDevList:
		s.handleDevList(conn)
	case opReqImport:
		s.handleImport(conn)
	default:
		log.Printf("%s: unknown USB/IP operation %#x", conn.RemoteAddr(), code)
	}
}

func (s *btServer) handleControl(conn net.Conn) {
	for {
		var fh [4]byte
		if _, err := io.ReadFull(conn, fh[:]); err != nil {
			return
		}
		ftype, fver := fh[0], fh[1]
		if flen := binary.BigEndian.Uint16(fh[2:4]); flen > 0 {
			if _, err := io.CopyN(io.Discard, conn, int64(flen)); err != nil {
				return
			}
		}
		switch ftype {
		case 1: // Hello: Ack and the device list
			snap := s.controlSnapshotJSON()
			out := []byte{2, fver, 0, 0, 5, 1, 0, 0}
			binary.BigEndian.PutUint16(out[6:8], uint16(len(snap)))
			if _, err := conn.Write(append(out, snap...)); err != nil {
				return
			}
		case 3: // Ping
			if _, err := conn.Write([]byte{4, 1, 0, 0}); err != nil {
				return
			}
		}
	}
}

func (s *btServer) handleDevList(conn net.Conn) {
	s.sessionMu.Lock()
	busy := s.active
	s.sessionMu.Unlock()
	var out bytes.Buffer
	_ = binary.Write(&out, binary.BigEndian, usbipVersion)
	_ = binary.Write(&out, binary.BigEndian, opRepDevList)
	_ = binary.Write(&out, binary.BigEndian, uint32(0))
	if busy {
		_ = binary.Write(&out, binary.BigEndian, uint32(0))
	} else {
		_ = binary.Write(&out, binary.BigEndian, uint32(1))
		out.Write(s.deviceInfoWire())
		out.Write([]byte{0xE0, 0x01, 0x01, 0})
		out.Write([]byte{0xE0, 0x01, 0x01, 0})
	}
	_, _ = conn.Write(out.Bytes())
}

func (s *btServer) handleImport(conn net.Conn) {
	var busField [32]byte
	if _, err := io.ReadFull(conn, busField[:]); err != nil {
		return
	}
	want := string(bytes.TrimRight(busField[:], "\x00"))

	s.sessionMu.Lock()
	if s.active || want != busID {
		s.sessionMu.Unlock()
		log.Printf("%s: import of %q refused (busy %v)", conn.RemoteAddr(), want, s.active)
		var out bytes.Buffer
		_ = binary.Write(&out, binary.BigEndian, usbipVersion)
		_ = binary.Write(&out, binary.BigEndian, opRepImport)
		_ = binary.Write(&out, binary.BigEndian, uint32(2))
		_, _ = conn.Write(out.Bytes())
		return
	}
	s.active = true
	s.sessionMu.Unlock()
	log.Printf("%s: guest attached", conn.RemoteAddr())
	defer func() {
		s.sessionMu.Lock()
		s.active = false
		s.sessionMu.Unlock()
		log.Printf("%s: guest detached", conn.RemoteAddr())
	}()

	// What the controller sent while no guest was attached is of no use to the next one
	for drained := false; !drained; {
		select {
		case <-s.evtCh:
		case <-s.aclCh:
		default:
			drained = true
		}
	}
	s.resetSCO(0)

	var rep bytes.Buffer
	_ = binary.Write(&rep, binary.BigEndian, usbipVersion)
	_ = binary.Write(&rep, binary.BigEndian, opRepImport)
	_ = binary.Write(&rep, binary.BigEndian, uint32(0))
	rep.Write(s.deviceInfoWire())
	if _, err := conn.Write(rep.Bytes()); err != nil {
		return
	}
	s.runDataSession(conn)
}

func writeRetSubmit(w io.Writer, wmu *sync.Mutex, seqNum uint32, status int32, dir uint32, data []byte) error {
	var hdr [48]byte
	binary.BigEndian.PutUint32(hdr[0:4], retSubmit)
	binary.BigEndian.PutUint32(hdr[4:8], seqNum)
	binary.BigEndian.PutUint32(hdr[20:24], uint32(status))
	binary.BigEndian.PutUint32(hdr[24:28], uint32(len(data))) // actual_length
	binary.BigEndian.PutUint32(hdr[32:36], 0xffffffff)        // number_of_packets: not isochronous
	wmu.Lock()
	defer wmu.Unlock()
	if _, err := w.Write(hdr[:]); err != nil {
		return err
	}
	if dir == dirIn && len(data) > 0 {
		if _, err := w.Write(data); err != nil {
			return err
		}
	}
	return nil
}

type isoPacket struct {
	offset, length, actual int
}

// writeRetSubmitIso completes an isochronous transfer: the data of its packets, packed, then their descriptors.
func writeRetSubmitIso(w io.Writer, wmu *sync.Mutex, seqNum uint32, dir uint32, packets []isoPacket, data []byte) error {
	actual := 0
	for _, p := range packets {
		actual += p.actual
	}
	buf := make([]byte, 48, 48+len(data)+16*len(packets))
	binary.BigEndian.PutUint32(buf[0:4], retSubmit)
	binary.BigEndian.PutUint32(buf[4:8], seqNum)
	binary.BigEndian.PutUint32(buf[24:28], uint32(actual))
	binary.BigEndian.PutUint32(buf[32:36], uint32(len(packets)))
	if dir == dirIn {
		buf = append(buf, data...)
	}
	for _, p := range packets {
		buf = binary.BigEndian.AppendUint32(buf, uint32(p.offset))
		buf = binary.BigEndian.AppendUint32(buf, uint32(p.length))
		buf = binary.BigEndian.AppendUint32(buf, uint32(p.actual))
		buf = binary.BigEndian.AppendUint32(buf, 0)
	}
	wmu.Lock()
	defer wmu.Unlock()
	_, err := w.Write(buf)
	return err
}

type isoTransfer struct {
	seq     uint32
	dir     uint32
	packets []isoPacket
}

// isoPipe completes an isochronous endpoint's transfers on a 1 ms frame clock, in order: completing them at once
// would have the guest spin. The guest's client has one transfer of an endpoint on the wire at a time, so the clock
// doesn't wait out the round trip: a transfer that comes in late completes at once, until the clock is more than
// isoSlack behind (an idle endpoint) and starts again.
type isoPipe struct {
	mu      sync.Mutex
	pending map[uint32]bool
	ch      chan isoTransfer
}

func newIsoPipe() *isoPipe {
	return &isoPipe{pending: make(map[uint32]bool), ch: make(chan isoTransfer, 1024)}
}

func (p *isoPipe) submit(t isoTransfer) bool {
	p.mu.Lock()
	p.pending[t.seq] = true
	p.mu.Unlock()
	select {
	case p.ch <- t:
		return true
	default:
		p.claim(t.seq)
		return false
	}
}

// claim takes a transfer for completion or unlinking, whichever comes first.
func (p *isoPipe) claim(seq uint32) bool {
	p.mu.Lock()
	defer p.mu.Unlock()
	if !p.pending[seq] {
		return false
	}
	delete(p.pending, seq)
	return true
}

func (p *isoPipe) run(done <-chan struct{}, complete func(isoTransfer)) {
	next := time.Now()
	for {
		var t isoTransfer
		select {
		case <-done:
			return
		case t = <-p.ch:
		}
		if now := time.Now(); next.Before(now.Add(-isoSlack)) {
			next = now
		}
		next = next.Add(time.Duration(len(t.packets)) * time.Millisecond)
		select {
		case <-done:
			return
		case <-time.After(time.Until(next)):
		}
		if p.claim(t.seq) {
			complete(t)
		}
	}
}

func writeRetUnlink(w io.Writer, wmu *sync.Mutex, seqNum uint32, status int32) error {
	var hdr [48]byte
	binary.BigEndian.PutUint32(hdr[0:4], retUnlink)
	binary.BigEndian.PutUint32(hdr[4:8], seqNum)
	binary.BigEndian.PutUint32(hdr[20:24], uint32(status))
	wmu.Lock()
	defer wmu.Unlock()
	_, err := w.Write(hdr[:])
	return err
}

func (s *btServer) runDataSession(conn net.Conn) {
	var wmu sync.Mutex // one USB/IP reply at a time
	// qmu guards both pipes and is held while a completion is written, so the guest gets an endpoint's data in the
	// order of its transfers
	var qmu sync.Mutex
	evt := &inPipe{name: "events"}
	acl := &inPipe{name: "ACL in"}
	done := make(chan struct{})
	defer close(done)

	scoOutPipe, scoInPipe := newIsoPipe(), newIsoPipe()
	go scoOutPipe.run(done, func(t isoTransfer) {
		for i := range t.packets {
			t.packets[i].actual = t.packets[i].length
		}
		_ = writeRetSubmitIso(conn, &wmu, t.seq, dirOut, t.packets, nil)
	})
	go scoInPipe.run(done, func(t isoTransfer) {
		var data []byte
		for i := range t.packets {
			chunk := s.takeSCO(t.packets[i].length)
			t.packets[i].actual = len(chunk)
			data = append(data, chunk...)
		}
		_ = writeRetSubmitIso(conn, &wmu, t.seq, dirIn, t.packets, data)
	})

	go func() {
		for {
			var pipe *inPipe
			var payload []byte
			select {
			case <-done:
				return
			case payload = <-s.evtCh:
				pipe = evt
			case payload = <-s.aclCh:
				pipe = acl
			}
			qmu.Lock()
			u, chunk, ok := pipe.packet(payload)
			if ok {
				err := writeRetSubmit(conn, &wmu, u.seqNum, 0, dirIn, chunk)
				if err != nil {
					qmu.Unlock()
					return
				}
			}
			qmu.Unlock()
		}
	}()

	devDesc := buildDeviceDescriptor(s.vid, s.pid)
	cfgDesc := buildConfigDescriptor()

	for {
		var hdr [20]byte
		if _, err := io.ReadFull(conn, hdr[:]); err != nil {
			return
		}
		cmd := binary.BigEndian.Uint32(hdr[0:4])
		seq := binary.BigEndian.Uint32(hdr[4:8])
		dir := binary.BigEndian.Uint32(hdr[12:16])
		ep := binary.BigEndian.Uint32(hdr[16:20])

		switch cmd {
		case cmdUnlink:
			var body [28]byte
			if _, err := io.ReadFull(conn, body[:]); err != nil {
				return
			}
			target := binary.BigEndian.Uint32(body[0:4])
			qmu.Lock()
			found := evt.unlink(target) || acl.unlink(target)
			qmu.Unlock()
			found = found || scoOutPipe.claim(target) || scoInPipe.claim(target)
			if found {
				_ = writeRetSubmit(conn, &wmu, target, -int32(syscall.ECONNRESET), dirIn, nil)
				_ = writeRetUnlink(conn, &wmu, seq, -int32(syscall.ECONNRESET))
			} else {
				_ = writeRetUnlink(conn, &wmu, seq, 0)
			}

		case cmdSubmit:
			var body [28]byte
			if _, err := io.ReadFull(conn, body[:]); err != nil {
				return
			}
			bufLen := int(int32(binary.BigEndian.Uint32(body[4:8])))
			numPkts := int(int32(binary.BigEndian.Uint32(body[12:16])))
			setup := body[20:28]
			var outData []byte
			if dir == dirOut && bufLen > 0 {
				outData = make([]byte, bufLen)
				if _, err := io.ReadFull(conn, outData); err != nil {
					return
				}
			}
			var isoPkts []isoPacket
			if numPkts > 0 { // isochronous packet descriptors
				if numPkts > 1024 {
					log.Printf("isochronous transfer of %d packets", numPkts)
					return
				}
				raw := make([]byte, numPkts*16)
				if _, err := io.ReadFull(conn, raw); err != nil {
					return
				}
				for i := 0; i < numPkts; i++ {
					d := raw[i*16:]
					p := isoPacket{
						offset: int(binary.BigEndian.Uint32(d[0:4])),
						length: int(binary.BigEndian.Uint32(d[4:8])),
					}
					if p.offset < 0 || p.length < 0 || p.offset+p.length > max(bufLen, 0) {
						log.Printf("isochronous packet %d out of its transfer", i)
						return
					}
					isoPkts = append(isoPkts, p)
				}
			}

			switch {
			case ep == 0:
				s.handleEP0(conn, &wmu, seq, dir, bufLen, setup, outData, devDesc, cfgDesc)
			case (ep == 1 || ep == 2) && dir == dirIn:
				pipe := evt
				if ep == 2 {
					pipe = acl
				}
				qmu.Lock()
				if chunk, ok := pipe.transfer(pendingURB{seqNum: seq, maxLen: bufLen}); ok {
					_ = writeRetSubmit(conn, &wmu, seq, 0, dirIn, chunk)
				}
				qmu.Unlock()
			case ep == 2 && dir == dirOut:
				pkt := append([]byte{hciPktACL}, outData...)
				if err := s.hci.WritePacket(pkt); err != nil {
					log.Printf("ACL to the controller: %v", err)
					_ = writeRetSubmit(conn, &wmu, seq, -int32(syscall.EIO), dirOut, nil)
				} else {
					_ = writeRetSubmit(conn, &wmu, seq, 0, dirOut, outData)
				}
			case ep == 3 && len(isoPkts) > 0:
				pipe := scoInPipe
				if dir == dirOut {
					for _, p := range isoPkts {
						s.sendSCO(outData[p.offset : p.offset+p.length])
					}
					pipe = scoOutPipe
				}
				if !pipe.submit(isoTransfer{seq: seq, dir: dir, packets: isoPkts}) {
					_ = writeRetSubmit(conn, &wmu, seq, -int32(syscall.EAGAIN), dir, nil)
				}
			default:
				_ = writeRetSubmit(conn, &wmu, seq, -int32(syscall.EPIPE), dir, nil)
			}
		default:
			log.Printf("unknown USB/IP command %#x", cmd)
			return
		}
	}
}

// filterCommand keeps track of advertising sets and holds back a set's random address until the set exists. It
// returns the command to send to the controller, or nil when the command was answered here.
func (s *btServer) filterCommand(outData []byte) []byte {
	if len(outData) < 3 {
		return outData
	}
	op := binary.LittleEndian.Uint16(outData[0:2])
	s.advMu.Lock()
	defer s.advMu.Unlock()
	switch op {
	case 0x0c03, 0x203d: // HCI_Reset, LE_Clear_Advertising_Sets
		s.advConfigured = make(map[byte]bool)
		s.advRandPushed = make(map[byte]bool)
	case 0x2005: // LE_Set_Random_Address
		if len(outData) >= 9 {
			copy(s.lastGlobalRand[:], outData[3:9])
			s.hasGlobalRand = true
		}
	case 0x2035: // LE_Set_Advertising_Set_Random_Address
		if len(outData) >= 10 {
			h := outData[3]
			var addr [6]byte
			copy(addr[:], outData[4:10])
			s.advRandAddr[h] = addr
			s.advRandPushed[h] = s.advConfigured[h]
			if !s.advConfigured[h] {
				return nil
			}
		}
	case 0x2036: // LE_Set_Extended_Advertising_Parameters
		if len(outData) >= 4 {
			s.advConfigured[outData[3]] = true
			s.advRandPushed[outData[3]] = false
		}
	case 0x2037, 0x2038: // LE_Set_Extended_Advertising_Data, LE_Set_Extended_Scan_Response_Data
		if len(outData) >= 4 && !s.advConfigured[outData[3]] {
			return nil
		}
	case 0x203c: // LE_Remove_Advertising_Set
		if len(outData) >= 4 {
			delete(s.advConfigured, outData[3])
			delete(s.advRandPushed, outData[3])
		}
	case 0x2042: // LE_Set_Extended_Scan_Enable
		if s.noDupFilter && len(outData) >= 5 && outData[3] == 0x01 && outData[4] != 0x00 {
			// No duplicate filter, so a changed Continuity advertisement from the same address arrives at once
			outData = append([]byte(nil), outData...)
			outData[4] = 0x00
		}
	}
	return outData
}

// pushRandomAddresses sends the random addresses held back for the sets an LE_Set_Extended_Advertising_Enable
// enables, before it.
func (s *btServer) pushRandomAddresses(outData []byte) {
	if len(outData) < 5 || binary.LittleEndian.Uint16(outData[0:2]) != 0x2039 || outData[3] != 0x01 {
		return
	}
	numSets := int(outData[4])
	for i := 0; i < numSets && 5+i*4 < len(outData); i++ {
		h := outData[5+i*4]
		s.advMu.Lock()
		pushed := s.advRandPushed[h]
		addr, ok := s.advRandAddr[h]
		if !ok && s.hasGlobalRand {
			addr, ok = s.lastGlobalRand, true
		}
		s.advMu.Unlock()
		if pushed || !ok {
			continue
		}
		params := append([]byte{h}, addr[:]...)
		st := s.injectHCICommand(0x2035, params)
		if s.verbose || st != 0 {
			log.Printf("advertising set %d: random address %x sent, status %#02x", h, addr, st)
		}
		if st == 0 {
			s.advMu.Lock()
			s.advRandPushed[h] = true
			s.advMu.Unlock()
		}
	}
}

func (s *btServer) handleEP0(conn net.Conn, wmu *sync.Mutex, seq, dir uint32, bufLen int, setup, outData, devDesc, cfgDesc []byte) {
	bmReqType := setup[0]
	bReq := setup[1]
	wVal := binary.LittleEndian.Uint16(setup[2:4])
	wIdx := binary.LittleEndian.Uint16(setup[4:6])
	wLen := int(binary.LittleEndian.Uint16(setup[6:8]))

	// An HCI command: a class request to the device or the interface
	if (bmReqType == 0x20 || bmReqType == 0x21) && bReq == 0x00 {
		s.logHCICommand(outData)
		cmd := s.filterCommand(outData)
		if cmd == nil { // answered here
			_ = writeRetSubmit(conn, wmu, seq, 0, dirOut, outData)
			op := binary.LittleEndian.Uint16(outData[0:2])
			s.pushEvent([]byte{0x0e, 0x04, 0x01, byte(op), byte(op >> 8), 0x00})
			return
		}
		s.pushRandomAddresses(cmd)
		if err := s.hci.WritePacket(append([]byte{hciPktCmd}, cmd...)); err != nil {
			log.Printf("HCI command to the controller: %v", err)
			_ = writeRetSubmit(conn, wmu, seq, -int32(syscall.EIO), dirOut, nil)
		} else {
			_ = writeRetSubmit(conn, wmu, seq, 0, dirOut, outData)
		}
		return
	}

	switch {
	case bmReqType == 0x80 && bReq == 0x06: // GET_DESCRIPTOR
		var resp []byte
		switch byte(wVal >> 8) {
		case 0x01:
			resp = devDesc
		case 0x02:
			resp = cfgDesc
		case 0x03:
			resp = buildStringDescriptor(byte(wVal), s.serial)
		}
		if resp == nil {
			_ = writeRetSubmit(conn, wmu, seq, -int32(syscall.EPIPE), dirIn, nil)
			return
		}
		limit := min(wLen, bufLen)
		if len(resp) > limit {
			resp = resp[:limit]
		}
		_ = writeRetSubmit(conn, wmu, seq, 0, dirIn, resp)
	case bmReqType == 0x00 && bReq == 0x09: // SET_CONFIGURATION
		_ = writeRetSubmit(conn, wmu, seq, 0, dirOut, nil)
	case bmReqType == 0x80 && bReq == 0x08: // GET_CONFIGURATION
		_ = writeRetSubmit(conn, wmu, seq, 0, dirIn, []byte{1})
	case bmReqType == 0x01 && bReq == 0x0B: // SET_INTERFACE
		if s.verbose {
			log.Printf("SET_INTERFACE(%d, alt %d)", wIdx, wVal)
		}
		if wIdx == 1 {
			s.resetSCO(wVal)
		}
		_ = writeRetSubmit(conn, wmu, seq, 0, dirOut, nil)
	case (bmReqType == 0x80 || bmReqType == 0x81 || bmReqType == 0x82) && bReq == 0x00: // GET_STATUS
		_ = writeRetSubmit(conn, wmu, seq, 0, dirIn, []byte{0x01, 0x00})
	case bmReqType == 0x23 && bReq == 0x03: // SET_FEATURE(PORT_RESET), which sing-usbip sends on attach
		_ = writeRetSubmit(conn, wmu, seq, 0, dirOut, nil)
	case (bmReqType == 0x00 || bmReqType == 0x02) && (bReq == 0x01 || bReq == 0x03): // CLEAR_FEATURE, SET_FEATURE
		_ = writeRetSubmit(conn, wmu, seq, 0, dirOut, nil)
	default:
		log.Printf("control request %#02x %#02x (%#04x, %#04x, %d) not handled", bmReqType, bReq, wVal, wIdx, wLen)
		_ = writeRetSubmit(conn, wmu, seq, -int32(syscall.EPIPE), dir, nil)
	}
}

func (s *btServer) logHCICommand(data []byte) {
	if !s.verbose || len(data) < 3 {
		return
	}
	extra := hex.EncodeToString(data[3:])
	if len(extra) > 96 {
		extra = extra[:96] + "..."
	}
	log.Printf("HCI command %#04x (%d) %s", binary.LittleEndian.Uint16(data[0:2]), data[2], extra)
}

// logHCIEvent logs failed commands and hardware errors, and with -v every Command Complete and Command Status.
func (s *btServer) logHCIEvent(data []byte) {
	if len(data) < 2 {
		return
	}
	switch {
	case data[0] == 0x0e && len(data) >= 6: // Command Complete
		if status := data[5]; status != 0 || s.verbose {
			log.Printf("HCI command %#04x complete, status %#02x %s", binary.LittleEndian.Uint16(data[3:5]), status,
				hex.EncodeToString(data[6:]))
		}
	case data[0] == 0x0f && len(data) >= 6: // Command Status
		if status := data[2]; status != 0 || s.verbose {
			log.Printf("HCI command %#04x status %#02x", binary.LittleEndian.Uint16(data[4:6]), status)
		}
	case data[0] == 0x10: // Hardware Error
		log.Printf("controller hardware error %s", hex.EncodeToString(data))
	}
}

func main() {
	listen := flag.String("listen", "192.168.77.1:3242", "USB/IP address to serve the guest on")
	hciDev := flag.Uint("hci", 0, "the controller, as Linux's hciN")
	vid := flag.Uint("vid", uint(defaultVID), "USB vendor ID to show")
	pid := flag.Uint("pid", uint(defaultPID), "USB product ID to show")
	verbose := flag.Bool("v", false, "log every HCI command and its completion")
	noDupFilter := flag.Bool("no-dup-filter", true, "turn off the controller's duplicate filter when the guest scans")
	flag.Parse()
	log.SetFlags(0) // the journal has the time

	serial, err := controllerAddress(uint16(*hciDev))
	if err != nil {
		log.Printf("hci%d: no address (%v), using a fixed serial number", *hciDev, err)
		serial = "000000000001"
	}
	hci, err := openHCIUser(uint16(*hciDev))
	if err != nil {
		log.Fatal(err)
	}

	srv := &btServer{
		vid:           uint16(*vid),
		pid:           uint16(*pid),
		hciDev:        uint16(*hciDev),
		serial:        serial,
		verbose:       *verbose,
		noDupFilter:   *noDupFilter,
		hci:           hci,
		evtCh:         make(chan []byte, maxQueued),
		aclCh:         make(chan []byte, maxQueued),
		advRandAddr:   make(map[byte][6]byte),
		advRandPushed: make(map[byte]bool),
		advConfigured: make(map[byte]bool),
		injectCC:      make(chan byte, 4),
	}

	ln, err := net.Listen("tcp", *listen)
	if err != nil {
		log.Fatal(err)
	}
	log.Printf("serving hci%d (%s) on %s as USB %04x:%04x", srv.hciDev, serial, *listen, srv.vid, srv.pid)

	go func() {
		err := srv.readHCI()
		log.Fatalf("hci%d: %v", srv.hciDev, err) // the service manager starts us again
	}()
	if srv.verbose {
		go srv.logSCO()
	}
	go func() {
		sig := make(chan os.Signal, 1)
		signal.Notify(sig, syscall.SIGINT, syscall.SIGTERM)
		<-sig
		os.Exit(0)
	}()

	for {
		conn, err := ln.Accept()
		if err != nil {
			log.Fatal(err)
		}
		go srv.handleConn(conn)
	}
}
