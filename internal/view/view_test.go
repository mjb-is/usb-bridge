package view

import (
	"testing"

	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

func TestRemoteState(t *testing.T) {
	cases := []struct {
		d    wire.RemoteDevice
		want string
	}{
		{wire.RemoteDevice{Present: false}, "unplugged"},
		{wire.RemoteDevice{Present: true}, "free"},
		{wire.RemoteDevice{Present: true, InUse: true}, "in use"},
		{wire.RemoteDevice{Present: true, InUse: true, InUseBy: "you"}, "in use (by you)"},
	}
	for _, c := range cases {
		if got := RemoteState(&c.d); got != c.want {
			t.Errorf("%+v: got %q want %q", c.d, got, c.want)
		}
	}
}

func TestRemoteStateHere(t *testing.T) {
	d := wire.RemoteDevice{BusID: "1-1", Key: "10c4:ea60:S1", Present: true}
	att := func(peer, dev, state string) []daemon.AttachmentStatus {
		return []daemon.AttachmentStatus{{Peer: peer, Device: dev, State: state}}
	}
	for _, c := range []struct {
		atts []daemon.AttachmentStatus
		want string
	}{
		{nil, "free"},
		{att("board", "10c4:ea60:S1", "attached"), "in use (by you)"},
		{att("Board", "1-1", "attached"), "in use (by you)"},
		{att("other", "10c4:ea60:S1", "attached"), "free"},
		{att("board", "10c4:ea60:S1", "waiting"), "free"},
	} {
		if got := RemoteStateHere(&d, "board", c.atts); got != c.want {
			t.Errorf("%+v: got %q want %q", c.atts, got, c.want)
		}
	}
	taken := wire.RemoteDevice{Key: "k", Present: true, InUse: true, InUseBy: "another node"}
	if got := RemoteStateHere(&taken, "board", att("board", "k", "attached")); got != "in use (by another node)" {
		t.Errorf("held by another node: %q", got)
	}
}

func TestAvailability(t *testing.T) {
	cases := []struct {
		d    wire.RemoteDevice
		here bool
		want string
	}{
		{wire.RemoteDevice{Present: true}, false, Available},
		{wire.RemoteDevice{Present: true}, true, AttachedHere},
		{wire.RemoteDevice{Present: true, InUse: true, InUseBy: "you"}, false, AttachedHere},
		{wire.RemoteDevice{Present: true, InUse: true, InUseBy: "another node"}, false, InUseElsewhere},
		{wire.RemoteDevice{Present: true, InUse: true}, false, InUseElsewhere},
		{wire.RemoteDevice{Present: false}, false, Unplugged},
		// Attached here but unplugged on its node: still this computer's, so it
		// can be detached.
		{wire.RemoteDevice{Present: false}, true, AttachedHere},
	}
	for _, c := range cases {
		if got := Availability(&c.d, c.here); got != c.want {
			t.Errorf("%+v here=%v: got %q want %q", c.d, c.here, got, c.want)
		}
	}
	if AvailabilityText(InUseElsewhere) != "In use by another machine" || AvailabilityText("x") != "x" {
		t.Fatal("AvailabilityText")
	}
}

func TestSplitNamesAndAllow(t *testing.T) {
	if got := SplitNames(" a, ,b,"); len(got) != 2 || got[0] != "a" || got[1] != "b" {
		t.Fatalf("got %v", got)
	}
	if AllowText(nil) != "all trusted peers" || AllowText([]string{"x", "y"}) != "x, y" {
		t.Fatal("AllowText")
	}
	if Speed(2) != "12M" || Speed(99) != "-" || Dash("") != "-" || Yes(true) != "yes" {
		t.Fatal("small helpers")
	}
}
