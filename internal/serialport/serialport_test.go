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
