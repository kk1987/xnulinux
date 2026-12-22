// SPDX-License-Identifier: MIT
package main

import (
	"bytes"
	"testing"
)

// frames cuts n SCO packets of 48 bytes into isochronous packets of 17 bytes, as macOS does for CVSD.
func frames(n int) (out [][]byte) {
	for i := range n {
		pkt := append([]byte{0x00, 0x0e, 0x30}, bytes.Repeat([]byte{byte(i + 1)}, 48)...)
		out = append(out, pkt[:17], pkt[17:34], pkt[34:])
	}
	return out
}

func TestSCORealigns(t *testing.T) {
	const n = 10
	for lost := -1; lost < 3*n; lost++ {
		s := &btServer{}
		s.trackSCO([]byte{0x2c, 0x11, 0x00, 0x00, 0x0e})
		var got [][]byte
		for i, f := range frames(n) {
			if i != lost {
				got = append(got, s.scoPackets(f)...)
			}
		}
		want := n - 1
		if lost < 0 {
			want = n
		}
		if len(got) != want {
			t.Errorf("frame %d lost: %d packets, want %d", lost, len(got), want)
		}
		for _, p := range got {
			if len(p) != 52 || !bytes.Equal(p[:4], []byte{hciPktSCO, 0x00, 0x0e, 0x30}) ||
				!bytes.Equal(p[4:], bytes.Repeat(p[4:5], 48)) {
				t.Errorf("frame %d lost: bad packet %x", lost, p)
			}
		}
	}
}

func TestSCOWithoutLink(t *testing.T) {
	s := &btServer{}
	s.trackSCO([]byte{0x2c, 0x11, 0x00, 0x00, 0x0e})
	s.trackSCO([]byte{0x05, 0x04, 0x00, 0x00, 0x0e, 0x16})
	for _, f := range frames(3) {
		if p := s.scoPackets(f); len(p) != 0 {
			t.Fatalf("packet for a link that is gone: %x", p)
		}
	}
}

func TestReadClockHandle(t *testing.T) {
	s := &btServer{}
	s.filterCommand([]byte{0x07, 0x14, 0x03, 0x32, 0x00, 0x00})
	evt := []byte{0x0e, 0x0c, 0x01, 0x07, 0x14, 0x00, 0x00, 0x00, 0x5e, 0x91, 0x0a, 0x02, 0x00, 0x00}
	s.fixReadClock(evt)
	if evt[6] != 0x32 || evt[7] != 0 || evt[8] != 0x5e {
		t.Fatalf("reply %x", evt)
	}
}
