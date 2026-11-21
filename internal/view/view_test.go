package view

import (
	"testing"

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
