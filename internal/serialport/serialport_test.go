package serialport

import "testing"

func TestLineString(t *testing.T) {
	for _, c := range []struct {
		l    Line
		want string
	}{
		{DefaultLine, "115200 8N1"},
		{Line{9600, 7, ParityEven, Stop2}, "9600 7E2"},
		{Line{57600, 5, ParityOdd, Stop15}, "57600 5O1.5"},
	} {
		if got := c.l.String(); got != c.want {
			t.Errorf("got %q, want %q", got, c.want)
		}
	}
}

func TestDCBFlags(t *testing.T) {
	for _, c := range []struct {
		p        Parity
		dtr, rts bool
		want     uint32
	}{
		{ParityNone, false, false, 1},
		{ParityNone, true, true, 1 | 1<<4 | 1<<12},
		{ParityEven, true, false, 1 | 1<<1 | 1<<4},
		{ParityMark, false, true, 1 | 1<<1 | 1<<12},
	} {
		if got := dcbFlags(c.p, c.dtr, c.rts); got != c.want {
			t.Errorf("%v dtr=%v rts=%v: %#x, want %#x", c.p, c.dtr, c.rts, got, c.want)
		}
	}
	// Changing parity must not move the DTR and RTS bits.
	a, b := dcbFlags(ParityNone, true, false), dcbFlags(ParityOdd, true, false)
	if a&(1<<4|1<<12) != b&(1<<4|1<<12) {
		t.Error("parity changed the line control bits")
	}
}

func TestRetryAborted(t *testing.T) {
	for _, c := range []struct {
		name                    string
		write, aborted, closing bool
		n                       uint32
		want                    bool
	}{
		{"aborted read, nothing read", false, true, false, 0, true},
		{"aborted write is not repeated", true, true, false, 0, false},
		{"aborted read that got bytes", false, true, false, 5, false},
		{"aborted read while closing", false, true, true, 0, false},
		{"other error", false, false, false, 0, false},
	} {
		if got := retryAborted(c.write, c.aborted, c.closing, c.n); got != c.want {
			t.Errorf("%s: got %v", c.name, got)
		}
	}
}

func TestLineValidate(t *testing.T) {
	if err := DefaultLine.Validate(); err != nil {
		t.Fatal(err)
	}
	for _, l := range []Line{
		{0, 8, ParityNone, Stop1}, {5000000, 8, ParityNone, Stop1}, {9600, 4, ParityNone, Stop1},
		{9600, 9, ParityNone, Stop1}, {9600, 8, 0, Stop1}, {9600, 8, 6, Stop1}, {9600, 8, ParityNone, 0}, {9600, 8, ParityNone, 4},
	} {
		if l.Validate() == nil {
			t.Errorf("%+v accepted", l)
		}
	}
}
