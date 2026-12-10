package pump

import (
	"bytes"
	"encoding/binary"
	"io"
	"net"
	"testing"
	"time"
)

// isoSubmit builds a USB/IP CMD_SUBMIT for an isochronous OUT URB as Linux
// vhci_hcd sends it: the 48 byte header, the data, then one 16 byte
// descriptor per packet (offset, length, actual_length, status).
func isoSubmit(seq uint32, packets int, size int) []byte {
	var b bytes.Buffer
	h := make([]byte, 48)
	be := binary.BigEndian
	be.PutUint32(h[0:], 1)   // CMD_SUBMIT
	be.PutUint32(h[4:], seq) // seqnum
	be.PutUint32(h[8:], 0x10002)
	be.PutUint32(h[12:], 0) // OUT
	be.PutUint32(h[16:], 3) // endpoint 3
	be.PutUint32(h[20:], 2) // URB_ISO_ASAP
	be.PutUint32(h[24:], uint32(packets*size))
	be.PutUint32(h[28:], 0)               // start_frame
	be.PutUint32(h[32:], uint32(packets)) // number_of_packets
	be.PutUint32(h[36:], 1)               // interval
	b.Write(h)
	for i := 0; i < packets*size; i++ {
		b.WriteByte(byte(i*7 + int(seq)))
	}
	d := make([]byte, 16)
	for i := 0; i < packets; i++ {
		be.PutUint32(d[0:], uint32(i*size))
		be.PutUint32(d[4:], uint32(size))
		be.PutUint32(d[8:], 0)
		be.PutUint32(d[12:], 0)
		b.Write(d)
	}
	return b.Bytes()
}

// isoReturn builds the board's RET_SUBMIT for it: header and descriptors,
// one packet missed (-EXDEV), as the firmware reports a late packet.
func isoReturn(seq uint32, packets int, size int) []byte {
	var b bytes.Buffer
	h := make([]byte, 48)
	be := binary.BigEndian
	be.PutUint32(h[0:], 3) // RET_SUBMIT
	be.PutUint32(h[4:], seq)
	be.PutUint32(h[24:], uint32((packets-1)*size)) // actual_length
	be.PutUint32(h[32:], uint32(packets))
	be.PutUint32(h[36:], 1) // error_count
	b.Write(h)
	d := make([]byte, 16)
	for i := 0; i < packets; i++ {
		be.PutUint32(d[0:], uint32(i*size))
		be.PutUint32(d[4:], uint32(size))
		st, got := int32(0), uint32(size)
		if i == 2 {
			st, got = -18, 0
		}
		be.PutUint32(d[8:], got)
		be.PutUint32(d[12:], uint32(st))
		b.Write(d)
	}
	return b.Bytes()
}

// The node does not parse URB traffic after the import: isochronous URBs
// (number_of_packets, packet descriptors, per packet status) go through
// byte for byte in both directions, however the stream is cut into writes.
func TestRunRelaysIsochronousURBsUnchanged(t *testing.T) {
	vhci, nodeA := net.Pipe()
	nodeB, board := net.Pipe()
	st := &Stats{}
	done := make(chan error, 1)
	go func() { done <- Run(nodeA, nodeB, st) }()

	var up, down bytes.Buffer
	for seq := uint32(1); seq <= 20; seq++ {
		up.Write(isoSubmit(seq, 6, 196))
		down.Write(isoReturn(seq, 6, 196))
	}
	want := up.Bytes()
	wantBack := down.Bytes()

	// vhci side writes in odd sized pieces; the board reads everything.
	go func() {
		for p := want; len(p) > 0; {
			n := 333
			if n > len(p) {
				n = len(p)
			}
			if _, err := vhci.Write(p[:n]); err != nil {
				return
			}
			p = p[n:]
		}
	}()
	got := make([]byte, len(want))
	board.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, err := io.ReadFull(board, got); err != nil {
		t.Fatalf("board read: %v", err)
	}
	if !bytes.Equal(got, want) {
		t.Fatal("CMD_SUBMIT stream changed on the way to the board")
	}

	go func() {
		for p := wantBack; len(p) > 0; {
			n := 100
			if n > len(p) {
				n = len(p)
			}
			if _, err := board.Write(p[:n]); err != nil {
				return
			}
			p = p[n:]
		}
	}()
	back := make([]byte, len(wantBack))
	vhci.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, err := io.ReadFull(vhci, back); err != nil {
		t.Fatalf("vhci read: %v", err)
	}
	if !bytes.Equal(back, wantBack) {
		t.Fatal("RET_SUBMIT stream changed on the way back")
	}
	vhci.Close()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("Run: %v", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("Run did not end when one side closed")
	}
	// Counted once Run has ended: a copier adds after its write returns.
	if st.AtoB.Load() != int64(len(want)) || st.BtoA.Load() != int64(len(wantBack)) {
		t.Fatalf("counters %d/%d, want %d/%d", st.AtoB.Load(), st.BtoA.Load(), len(want), len(wantBack))
	}
}
