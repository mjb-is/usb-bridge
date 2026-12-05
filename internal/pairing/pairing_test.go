package pairing

import (
	"errors"
	"strings"
	"testing"
	"time"
)

func TestCodeFormat(t *testing.T) {
	seen := map[string]bool{}
	for i := 0; i < 200; i++ {
		c, err := NewCode()
		if err != nil {
			t.Fatal(err)
		}
		if len(c) != 14 || c[4] != '-' || c[9] != '-' {
			t.Fatalf("bad format %q", c)
		}
		if Normalize(c) == "" {
			t.Fatalf("%q does not normalize", c)
		}
		if seen[c] {
			t.Fatalf("duplicate code %q", c)
		}
		seen[c] = true
	}
}

func TestNormalize(t *testing.T) {
	if got := Normalize("k7qd 9mxa-3trw"); got != "K7QD9MXA3TRW" {
		t.Fatalf("got %q", got)
	}
	if got := Normalize("IOL0-0000-0000"); got != "101000000000" {
		t.Fatalf("I, O and L should map to 1, 0, 1: got %q", got)
	}
	for _, bad := range []string{"", "ABC", "K7QD-9MXA-3TRWX", "K7QD-9MXA-3TR!"} {
		if Normalize(bad) != "" {
			t.Errorf("%q should be rejected", bad)
		}
	}
}

func TestProofBindsFingerprints(t *testing.T) {
	code := "K7QD-9MXA-3TRW"
	p := ClientProof(code, "sha256:s", "sha256:c")
	if !Equal(p, ClientProof(strings.ToLower(code), "sha256:s", "sha256:c")) {
		t.Fatal("proof should not depend on case")
	}
	if Equal(p, ClientProof(code, "sha256:mitm", "sha256:c")) {
		t.Fatal("proof must change with the server fingerprint")
	}
	if Equal(p, ServerProof(code, "sha256:s", "sha256:c")) {
		t.Fatal("client and server proofs must differ")
	}
}

func TestCodesLifecycle(t *testing.T) {
	now := time.Unix(1000, 0)
	c := NewCodes()
	c.now = func() time.Time { return now }
	if _, err := c.Check("ip", "x", "s", "c"); !errors.Is(err, ErrNoCode) {
		t.Fatalf("want ErrNoCode, got %v", err)
	}
	code, _, _ := c.Issue()
	got, err := c.Check("ip", ClientProof(code, "s", "c"), "s", "c")
	if err != nil || got != code {
		t.Fatalf("good proof rejected: %v", err)
	}
	if _, err := c.Check("ip", ClientProof(code, "s", "c"), "s", "c"); !errors.Is(err, ErrNoCode) {
		t.Fatal("code must be single use")
	}
	code, _, _ = c.Issue()
	now = now.Add(Lifetime + time.Second)
	if _, err := c.Check("ip", ClientProof(code, "s", "c"), "s", "c"); !errors.Is(err, ErrNoCode) {
		t.Fatal("expired code accepted")
	}
}

func TestCodesPerSourceLimit(t *testing.T) {
	c := NewCodes()
	code, _, _ := c.Issue()
	for i := 0; i < MaxFailuresPerSource; i++ {
		if _, err := c.Check("bad", "wrong", "s", "c"); !errors.Is(err, ErrBadProof) {
			t.Fatalf("attempt %d: %v", i, err)
		}
	}
	if _, err := c.Check("bad", ClientProof(code, "s", "c"), "s", "c"); !errors.Is(err, ErrTooMany) {
		t.Fatal("a source over its limit must be refused even with the right code")
	}
	if _, err := c.Check("good", ClientProof(code, "s", "c"), "s", "c"); err != nil {
		t.Fatalf("another source should still pair: %v", err)
	}
}

// The pairing window (Active) opens with a code and closes when the code is
// used, expires or is burned.
func TestCodesActiveWindow(t *testing.T) {
	now := time.Unix(1000, 0)
	c := NewCodes()
	c.now = func() time.Time { return now }
	if on, _ := c.Active(); on {
		t.Fatal("active with no code")
	}
	code, exp, _ := c.Issue()
	if on, until := c.Active(); !on || !until.Equal(exp) {
		t.Fatalf("not active after Issue: %v %v", on, until)
	}
	c.Check("ip", ClientProof(code, "s", "c"), "s", "c")
	if on, _ := c.Active(); on {
		t.Fatal("still active after the code was used")
	}
	c.Issue()
	now = now.Add(Lifetime + time.Second)
	if on, _ := c.Active(); on {
		t.Fatal("still active after expiry")
	}
	now = time.Unix(5000, 0)
	c.Issue()
	for i := 0; i < MaxFailures; i++ {
		c.Check(string(rune('a'+i)), "wrong", "s", "c")
	}
	if on, _ := c.Active(); on {
		t.Fatal("still active after the code was burned")
	}
}

func TestCodesBurnAfterFailures(t *testing.T) {
	c := NewCodes()
	code, _, _ := c.Issue()
	for i := 0; i < MaxFailures; i++ {
		src := string(rune('a' + i)) // many sources
		if _, err := c.Check(src, "wrong", "s", "c"); !errors.Is(err, ErrBadProof) {
			t.Fatalf("attempt %d: %v", i, err)
		}
	}
	if _, err := c.Check("z", ClientProof(code, "s", "c"), "s", "c"); !errors.Is(err, ErrNoCode) {
		t.Fatal("code should be burned after too many failures in total")
	}
}
