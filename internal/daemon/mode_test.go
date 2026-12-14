package daemon

import (
	"context"
	"errors"
	"net"
	"strings"
	"testing"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

func askModeRaw(t *testing.T, n *node, busid, mode string) string {
	t.Helper()
	conn, _, err := n.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	_, err = wire.RequestContext(context.Background(), conn, wire.Hello{Op: wire.OpMode, Device: busid, Mode: mode})
	var re *wire.RemoteError
	if errors.As(err, &re) {
		return re.Msg
	}
	if err != nil {
		t.Fatal(err)
	}
	return ""
}

// The using node asks for a serial port, then for USB/IP, and gets both; the
// allow list and the baud rate of the share stay as they were.
func TestAttachChoosesMode(t *testing.T) {
	_, srv, c1, _ := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", []string{"cli1"}, config.ModeSerial, 9600); err != nil {
		t.Fatal(err)
	}
	const dev = "10c4:ea60:AAA"
	devs, err := c1.d.RemoteList(context.Background(), "srv")
	if err != nil || len(devs) != 1 || len(devs[0].Modes) != 2 {
		t.Fatalf("list %+v %v, want two modes", devs, err)
	}
	if err := c1.d.AddAttachmentMode("srv", dev, "", config.ModeUSBIP); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "attached over USB/IP", func() bool {
		a := c1.d.Attachments()
		return len(a) == 1 && a[0].State == "attached" && !strings.Contains(a[0].Where, "tcp://")
	})
	if sh := srv.d.Store.Get().Shares[0]; sh.Serial() || sh.Baud != 9600 || len(sh.Allow) != 1 {
		t.Fatalf("share after USB/IP was chosen: %+v", sh)
	}
	if err := c1.d.RemoveAttachment("srv", dev); err != nil {
		t.Fatal(err)
	}
	if err := c1.d.AddAttachmentMode("srv", dev, "127.0.0.1:0", config.ModeSerial); err != nil {
		t.Fatal(err)
	}
	conn, err := net.Dial("tcp", waitAttachAddr(t, c1, "srv", dev))
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	conn.Write([]byte("hi"))
	readN(t, conn, 2)
	if sh := srv.d.Store.Get().Shares[0]; !sh.Serial() || sh.Baud != 9600 || len(sh.Allow) != 1 || sh.Allow[0] != "cli1" {
		t.Fatalf("share after serial was chosen: %+v", sh)
	}
}

// A serial port needs no USB/IP driver on the using node.
func TestSerialWithoutDriver(t *testing.T) {
	_, srv, c1, _ := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeUSBIP, 0); err != nil {
		t.Fatal(err)
	}
	const dev, missing = "10c4:ea60:AAA", "Using devices needs the test client."
	c1.d.Client = &gatedClient{fakeClient: &fakeClient{}, missing: missing}
	for _, mode := range []string{"", config.ModeUSBIP} {
		if err := c1.d.AddAttachmentMode("srv", dev, "", mode); err == nil || err.Error() != missing {
			t.Fatalf("mode %q without the driver: %v", mode, err)
		}
	}
	for _, mode := range []string{config.ModeSerial, ""} { // the second time it is offered as one already
		if err := c1.d.AddAttachmentMode("srv", dev, "127.0.0.1:0", mode); err != nil {
			t.Fatalf("mode %q: %v", mode, err)
		}
		waitAttachAddr(t, c1, "srv", dev)
		if err := c1.d.RemoveAttachment("srv", dev); err != nil {
			t.Fatal(err)
		}
	}
	// Attached before, and the driver has gone: it says so, and the device
	// is not switched over for nothing.
	if err := c1.d.Store.Update(func(cfg *config.Config) error {
		cfg.Attach = append(cfg.Attach, config.Attachment{Peer: "srv", Device: dev, Mode: config.ModeUSBIP})
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	c1.d.syncAttachments()
	waitFor(t, "the reason", func() bool {
		a := c1.d.Attachments()
		return len(a) == 1 && a[0].State == "waiting" && a[0].LastErr == missing
	})
	if !srv.d.Store.Get().Shares[0].Serial() {
		t.Fatal("the device was switched to USB/IP")
	}
}

func TestModeRefusals(t *testing.T) {
	_, srv, c1, c2 := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	if _, err := srv.d.ShareMode("46f4:0001", []string{"cli1"}, config.ModeUSBIP, 0); err != nil {
		t.Fatal(err)
	}
	// Another node uses the device: it keeps it, and its mode.
	conn, err := net.Dial("tcp", attachSerial(t, c1, "srv", "10c4:ea60:AAA"))
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	conn.Write([]byte("x"))
	readN(t, conn, 1)
	if m := askModeRaw(t, c2, "1-1", wire.ModeUSBIP); !strings.Contains(m, "another node") {
		t.Fatalf("in use: %q", m)
	}
	if !srv.d.Store.Get().Shares[0].Serial() || len(srv.d.Sessions()) != 1 {
		t.Fatal("the user of the device lost it")
	}
	// A device that is no serial adapter, one not shared with the asker, and nonsense.
	if m := askModeRaw(t, c1, "1-2", wire.ModeSerial); !strings.Contains(m, "cannot be shared as a serial port") {
		t.Fatalf("stick as serial: %q", m)
	}
	if m := askModeRaw(t, c2, "1-2", wire.ModeSerial); m != "no such device" {
		t.Fatalf("not allowed: %q", m)
	}
	if m := askModeRaw(t, c1, "1-1", "bogus"); !strings.Contains(m, "unknown mode") {
		t.Fatalf("bogus: %q", m)
	}
	if err := c1.d.AddAttachmentMode("srv", "x", "", "bogus"); err == nil {
		t.Fatal("bogus mode accepted")
	}
}

// A peer that lists no choice (an older one) gives a clear reason.
func TestModeOlderPeer(t *testing.T) {
	_, _, c1, _ := serialTrio(t)
	err := c1.d.askMode(context.Background(), "srv", &wire.RemoteDevice{BusID: "1-1", Present: true}, wire.ModeSerial)
	if err == nil || !strings.Contains(err.Error(), "older than 0.4.0") {
		t.Fatalf("got %v", err)
	}
	if err := c1.d.askMode(context.Background(), "srv", &wire.RemoteDevice{BusID: "1-1", Present: true}, wire.ModeUSBIP); err != nil {
		t.Fatalf("already in that mode: %v", err)
	}
}

// Pairing both ways: each node uses the other's devices. Turning it off takes
// back the access of the node that gave the code, not the other way round.
func TestBothWays(t *testing.T) {
	a := startNode(t, "a", "", "127.0.0.1:0", newFakeHost(), &fakeClient{}) // gives the code
	b := startNode(t, "b", "", "127.0.0.1:0", newFakeHost(), &fakeClient{}) // the code is typed here
	for _, n := range []*node{a, b} {
		if _, err := n.d.Share("46f4:0001:BBB", nil); err != nil {
			t.Fatal(err)
		}
	}
	list := func(n *node, peer string) int {
		d, err := n.d.RemoteList(context.Background(), peer)
		if err != nil {
			return -1
		}
		return len(d)
	}
	reversePair(t, a, b)
	waitFor(t, "a sees that b can use devices", func() bool {
		for _, l := range a.d.Links() {
			if l.Direction == "in" && l.Uses {
				return true
			}
		}
		return false
	})
	if list(b, "a") != 1 || list(a, "b") != 1 {
		t.Fatal("both nodes should see the other's device")
	}
	if err := a.d.AddAttachment("b", "46f4:0001:BBB"); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "a uses b's device", func() bool { return len(b.d.Sessions()) == 1 })
	if err := b.d.SetBothWays("a", false); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "a lost b's device", func() bool { return len(b.d.Sessions()) == 0 })
	if p, _ := b.d.Store.Get().PeerByName("a"); p.Trusted || p.Reverse {
		t.Fatalf("b still trusts a: %+v", p)
	}
	if list(b, "a") != 1 {
		t.Fatal("b should still see a's device")
	}
	if err := a.d.SetBothWays("b", false); err == nil {
		t.Fatal("a has no address for b: unpair is the way")
	}
	if err := b.d.SetBothWays("a", true); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "a sees b's device again", func() bool { return list(a, "b") == 1 })
}
