package main

import (
	"regexp"
	"testing"
)

func TestPairArg(t *testing.T) {
	cases := []struct {
		args []string
		want string
	}{
		{nil, ""},
		{[]string{"--pair", "192.168.0.5:3241"}, "192.168.0.5:3241"},
		{[]string{"-pair=host:3241"}, "host:3241"},
		{[]string{"--dir", "/tmp/x", "--pair", "a:1"}, "a:1"},
		{[]string{"--bogus"}, ""},
	}
	for _, c := range cases {
		if got := pairArg(c.args); got != c.want {
			t.Errorf("pairArg(%q) = %q, want %q", c.args, got, c.want)
		}
	}
}

func TestInstanceID(t *testing.T) {
	ok := regexp.MustCompile(`^[A-Za-z][A-Za-z0-9_]*$`)
	a, b, c := instanceID(""), instanceID("/tmp/one"), instanceID("/tmp/two")
	for _, id := range []string{a, b, c} {
		if !ok.MatchString(id) {
			t.Errorf("%q is not usable in a D-Bus name", id)
		}
	}
	if a == b || b == c {
		t.Errorf("ids should differ: %q %q %q", a, b, c)
	}
	if instanceID("/tmp/one") != b {
		t.Error("id should be stable")
	}
}
