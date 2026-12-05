package daemon

import (
	"net"
	"testing"
	"time"

	"github.com/mjb-is/usb-bridge/internal/wire"
)

func TestSniffSerial(t *testing.T) {
	serialSniff = 100 * time.Millisecond
	cases := []struct {
		send  []byte
		mode  string
		first []byte
	}{
		{[]byte{0xff, 0xfb, 0x2c}, wire.SerialRFC2217, []byte{0xff}},
		{[]byte{0xfe, 0x00}, wire.SerialRaw, []byte{0xfe}},
		{nil, wire.SerialRaw, nil},
	}
	for _, c := range cases {
		a, b := net.Pipe()
		if c.send != nil {
			go b.Write(c.send)
		}
		mode, first, err := sniffSerial(a)
		if err != nil || mode != c.mode || string(first) != string(c.first) {
			t.Errorf("send %x: got %s %x %v, want %s %x", c.send, mode, first, err, c.mode, c.first)
		}
		a.Close()
		b.Close()
	}
	// A client that closes at once is not a client.
	a, b := net.Pipe()
	b.Close()
	if _, _, err := sniffSerial(a); err == nil {
		t.Error("closed client: no error")
	}
	a.Close()
}
