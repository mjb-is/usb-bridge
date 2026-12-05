package daemon

import (
	"encoding/json"
	"net/http/httptest"
	"sync"
	"testing"
)

// gatedHost is a fake host whose driver can be "installed" while the daemon
// runs (Availability), and which asks for its devices back at stop.
type gatedHost struct {
	*fakeHost
	mu       sync.Mutex
	missing  string
	released []string
}

func (g *gatedHost) Missing() string {
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.missing
}

func (g *gatedHost) setMissing(s string) {
	g.mu.Lock()
	g.missing = s
	g.mu.Unlock()
}

func (g *gatedHost) ReleaseOnStop() bool { return true }

func (g *gatedHost) Release(busid string) error {
	g.mu.Lock()
	g.released = append(g.released, busid)
	g.mu.Unlock()
	return nil
}

type gatedClient struct {
	*fakeClient
	missing string
}

func (g *gatedClient) Missing() string { return g.missing }

func status(t *testing.T, d *Daemon) StatusReply {
	t.Helper()
	rec := httptest.NewRecorder()
	d.Handler().ServeHTTP(rec, httptest.NewRequest("GET", "/status", nil))
	var st StatusReply
	if err := json.Unmarshal(rec.Body.Bytes(), &st); err != nil {
		t.Fatalf("status: %v (%s)", err, rec.Body.String())
	}
	return st
}

func TestSharingOff(t *testing.T) {
	if SharingOff(nil) != nil {
		t.Fatal("SharingOff(nil) should stay nil (platform cannot share)")
	}
	n := startNode(t, "srv", "", "127.0.0.1:0", SharingOff(newFakeHost()), &fakeClient{})
	st := status(t, n.d)
	if st.CanShare || st.ShareNote != SharingOffNote || !st.CanAttach {
		t.Fatalf("sharing off: can_share %v note %q can_attach %v", st.CanShare, st.ShareNote, st.CanAttach)
	}
	if _, err := n.d.Share("1-1", nil); err == nil || err.Error() != SharingOffNote {
		t.Fatalf("share while off: %v", err)
	}
}

func TestDriverInstalledWhileRunning(t *testing.T) {
	const note = "Sharing needs the test driver."
	h := &gatedHost{fakeHost: newFakeHost(), missing: note}
	c := &gatedClient{fakeClient: &fakeClient{}, missing: "Using devices needs the test client."}
	n := startNode(t, "srv", "", "127.0.0.1:0", h, c)

	st := status(t, n.d)
	if st.CanShare || st.ShareNote != note {
		t.Fatalf("missing driver: can_share %v note %q", st.CanShare, st.ShareNote)
	}
	if st.CanAttach || st.AttachNote != c.missing {
		t.Fatalf("missing client: can_attach %v note %q", st.CanAttach, st.AttachNote)
	}
	if _, err := n.d.Share("1-1", nil); err == nil || err.Error() != note {
		t.Fatalf("share without the driver: %v", err)
	}
	rec := httptest.NewRecorder()
	n.d.Handler().ServeHTTP(rec, httptest.NewRequest("GET", "/local", nil))
	if rec.Code == 200 {
		t.Fatalf("/local without the driver answered 200: %s", rec.Body.String())
	}
	if err := n.d.AddAttachment("nobody", "1-1"); err == nil || err.Error() != c.missing {
		t.Fatalf("attach without the client: %v", err)
	}

	// The driver arrives: sharing works at once, no restart.
	h.setMissing("")
	st = status(t, n.d)
	if !st.CanShare || st.ShareNote != "" {
		t.Fatalf("driver present: can_share %v note %q", st.CanShare, st.ShareNote)
	}
	if _, err := n.d.Share("1-1", nil); err != nil {
		t.Fatalf("share with the driver: %v", err)
	}
	h.fakeHost.mu.Lock()
	prepared := h.prepared["1-1"]
	h.fakeHost.mu.Unlock()
	if prepared == 0 {
		t.Fatal("device was not prepared")
	}

	// Stopping gives the bound device back (ReleaseOnStop).
	n.cancel()
	err := <-n.done
	n.done <- err // for the cleanup's stop
	if _, err := n.d.Share("1-2", nil); err == nil {
		t.Fatal("share after stop was accepted (would stay bound)")
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	found := false
	for _, b := range h.released {
		found = found || b == "1-1"
	}
	if !found {
		t.Fatalf("device not released at stop: %v", h.released)
	}
}
