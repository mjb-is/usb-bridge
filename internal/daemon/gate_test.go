package daemon

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// stranger returns a node that knows srv's address and key but never paired.
func stranger(t *testing.T, srv *node) *node {
	t.Helper()
	s := startNode(t, "stranger", "", "127.0.0.1:0", nil, nil)
	s.d.Store.Update(func(c *config.Config) error {
		c.Peers = append(c.Peers, config.Peer{Name: "srv", FP: srv.d.ID.FP, Addr: srv.d.Addr()})
		return nil
	})
	return s
}

func TestPairedOnlyIsDefault(t *testing.T) {
	dir := t.TempDir()
	s, err := config.Open(filepath.Join(dir, "c.json"), "n")
	if err != nil {
		t.Fatal(err)
	}
	if !s.Get().PairedOnlyOn() {
		t.Fatal("paired only should be on by default")
	}
	if s.KeyAllowed("sha256:unknown") {
		t.Fatal("unknown key allowed by default")
	}
	off := false
	s.Update(func(c *config.Config) error { c.PairedOnly = &off; return nil })
	if !s.KeyAllowed("sha256:unknown") {
		t.Fatal("unknown key refused with paired only off")
	}
	s2, err := config.Open(filepath.Join(dir, "c.json"), "n")
	if err != nil {
		t.Fatal(err)
	}
	if s2.Get().PairedOnlyOn() {
		t.Fatal("paired only off was not saved")
	}
}

// An unpaired key is turned away in the TLS handshake; with paired only off
// it gets through TLS and is refused by the reply, as before.
func TestPairedOnlyRefusesUnknownKeyInHandshake(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	srv.d.Share("1-1", nil)
	st := stranger(t, srv)
	_, err := st.d.RemoteList(context.Background(), "srv")
	if !errors.Is(err, wire.ErrKeyRefused) {
		t.Fatalf("paired only: want ErrKeyRefused, got %v", err)
	}
	if r, _, _ := srv.d.ref.counts(); r != 1 {
		t.Fatalf("refused count %d, want 1", r)
	}
	if err := srv.d.SetPairedOnly(false); err != nil {
		t.Fatal(err)
	}
	_, err = st.d.RemoteList(context.Background(), "srv")
	var re *wire.RemoteError
	if !errors.As(err, &re) || !strings.Contains(err.Error(), "not paired with srv") {
		t.Fatalf("paired only off: want the reply refusal, got %v", err)
	}
	srv.d.SetPairedOnly(true)
	if _, err = st.d.RemoteList(context.Background(), "srv"); !errors.Is(err, wire.ErrKeyRefused) {
		t.Fatalf("paired only back on: %v", err)
	}
}

// Paired peers, plain and reverse, keep working with paired only on.
func TestPairedOnlyPairedAndReverseWork(t *testing.T) {
	host := newFakeHost()
	srv := startNode(t, "srv", "", "127.0.0.1:0", host, nil)
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, &fakeClient{})
	pairNodes(t, srv, cli)
	srv.d.Share("1-1", nil)
	if devs, err := cli.d.RemoteList(context.Background(), "srv"); err != nil || len(devs) != 1 {
		t.Fatalf("paired list: %v %v", devs, err)
	}
	// Reverse: the device node pairs out to home and keeps connections open.
	home := startNode(t, "home", "", "127.0.0.1:0", nil, &fakeClient{})
	field := startNode(t, "field", "", "127.0.0.1:0", newFakeHost(), nil)
	code, _, _ := home.d.IssuePairCode()
	if _, err := field.d.Pair(context.Background(), home.d.Addr(), code, true); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "standby links", func() bool { return links(home.d, "in") == standbySlots })
	field.d.Share("1-1", nil)
	if devs, err := home.d.RemoteList(context.Background(), "field"); err != nil || len(devs) != 1 {
		t.Fatalf("reverse list: %v %v", devs, err)
	}
	if r, _, _ := home.d.ref.counts(); r != 0 {
		t.Fatalf("home refused %d connections from its paired peer", r)
	}
}

// Pairing is possible only while a code is active, and the window closes
// when the code is used.
func TestPairingWindow(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, nil)
	if _, err := cli.d.Pair(context.Background(), srv.d.Addr(), "AAAA-BBBB-CCCC", false); err == nil || !strings.Contains(err.Error(), "not accepting pairing") {
		t.Fatalf("pairing with no code active: %v", err)
	}
	code, _, _ := srv.d.IssuePairCode()
	if open, _ := srv.d.PairingOpen(); !open {
		t.Fatal("window should be open")
	}
	if _, err := cli.d.Pair(context.Background(), srv.d.Addr(), code, false); err != nil {
		t.Fatalf("pairing inside the window: %v", err)
	}
	if open, _ := srv.d.PairingOpen(); open {
		t.Fatal("window should close after a successful pairing")
	}
	other := startNode(t, "other", "", "127.0.0.1:0", nil, nil)
	if _, err := other.d.Pair(context.Background(), srv.d.Addr(), code, false); err == nil || !strings.Contains(err.Error(), "not accepting pairing") {
		t.Fatalf("pairing after the window closed: %v", err)
	}
	// The paired node is still fine (and may re-pair while a code is active).
	if _, err := cli.d.RemoteList(context.Background(), "srv"); err != nil {
		t.Fatal(err)
	}
}

// An address that keeps presenting unknown keys is dropped before TLS.
func TestBlockedAddressDroppedBeforeTLS(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	st := stranger(t, srv)
	for i := 0; i < refuseBurst; i++ {
		if _, err := st.d.RemoteList(context.Background(), "srv"); !errors.Is(err, wire.ErrKeyRefused) {
			t.Fatalf("attempt %d: %v", i, err)
		}
	}
	if _, _, b := srv.d.ref.counts(); b != 1 {
		t.Fatalf("blocked addresses %d, want 1", b)
	}
	// One connection per blockedPass still gets a handshake (so a paired node
	// behind the same address can get in); the next is dropped before TLS.
	c, err := tls.Dial("tcp", srv.d.Addr(), wire.ClientTLS(st.d.ID, ""))
	if err != nil {
		t.Fatalf("the throttled pass should get a handshake: %v", err)
	}
	c.Close()
	if _, err = tls.Dial("tcp", srv.d.Addr(), wire.ClientTLS(st.d.ID, "")); err == nil {
		t.Fatal("handshake from a blocked address completed")
	}
	if _, d, _ := srv.d.ref.counts(); d < 1 {
		t.Fatalf("dropped count %d", d)
	}
}

func TestRefusalsTracker(t *testing.T) {
	now := time.Unix(1_000_000, 0)
	r := newRefusals()
	r.now = func() time.Time { return now }
	// blockedNow skips the throttled pass a blocked address gets.
	blockedNow := func(ip string) bool { r.blocked(ip); return r.blocked(ip) }
	for i := 0; i < refuseBurst-1; i++ {
		if r.refused("1.2.3.4") {
			t.Fatal("blocked too early")
		}
	}
	if r.blocked("1.2.3.4") {
		t.Fatal("blocked below the burst")
	}
	// Spread out (one per window) never blocks.
	now = now.Add(2 * refuseWindow)
	if r.refused("1.2.3.4") || r.blocked("1.2.3.4") {
		t.Fatal("slow refusals should not block")
	}
	for i := 0; i < refuseBurst-1; i++ {
		r.refused("1.2.3.4")
	}
	if r.blocked("1.2.3.4") {
		t.Fatal("the first connection while blocked should get the throttled pass")
	}
	if !r.blocked("1.2.3.4") {
		t.Fatal("burst should block")
	}
	now = now.Add(blockedPass)
	if r.blocked("1.2.3.4") || !r.blocked("1.2.3.4") {
		t.Fatal("one pass per blockedPass while blocked")
	}
	now = now.Add(blockFirst + time.Second)
	if blockedNow("1.2.3.4") {
		t.Fatal("block should end")
	}
	// Second block is longer.
	for i := 0; i < refuseBurst; i++ {
		r.refused("1.2.3.4")
	}
	now = now.Add(blockFirst + time.Second)
	if !blockedNow("1.2.3.4") {
		t.Fatal("second block should last longer than the first")
	}
	// A paired node authenticating from the address lifts the block.
	r.ok("1.2.3.4")
	if blockedNow("1.2.3.4") {
		t.Fatal("block survived a paired node authenticating")
	}
	delete(r.good, "1.2.3.4")
	// IPv6 addresses are grouped by /64.
	for i := 0; i < refuseBurst; i++ {
		r.refused(fmt.Sprintf("2001:db8:1:2::%x", i+1))
	}
	if !blockedNow("2001:db8:1:2::ffff") {
		t.Fatal("IPv6 /64 not blocked as one")
	}
	if blockedNow("2001:db8:1:3::1") {
		t.Fatal("another /64 blocked")
	}
	// Blocks never exceed blockMax.
	for k := 0; k < 10; k++ {
		now = now.Add(blockMax + time.Second)
		for i := 0; i < refuseBurst; i++ {
			r.refused("1.2.3.4")
		}
	}
	now = now.Add(blockMax + time.Second)
	if blockedNow("1.2.3.4") {
		t.Fatal("block longer than blockMax")
	}
	// An address where a paired node authenticated is never blocked.
	r.ok("5.6.7.8")
	for i := 0; i < 3*refuseBurst; i++ {
		r.refused("5.6.7.8")
	}
	if blockedNow("5.6.7.8") {
		t.Fatal("good address blocked")
	}
	// Memory stays bounded however many addresses there are.
	for i := 0; i < 3*maxTracked; i++ {
		r.refused(fmt.Sprintf("10.%d.%d.%d", i>>16&255, i>>8&255, i&255))
	}
	if len(r.ip) > maxTracked {
		t.Fatalf("tracker holds %d addresses, limit %d", len(r.ip), maxTracked)
	}
}

type lockedBuf struct {
	mu sync.Mutex
	b  bytes.Buffer
}

func (l *lockedBuf) Write(p []byte) (int, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.b.Write(p)
}

func (l *lockedBuf) lines() int {
	l.mu.Lock()
	defer l.mu.Unlock()
	return strings.Count(l.b.String(), "\n")
}

// A flood of refusals gives at most one log line a minute.
func TestRefusalLogIsRateLimited(t *testing.T) {
	now := time.Unix(1_000_000, 0)
	r := newRefusals()
	r.now = func() time.Time { return now }
	var buf lockedBuf
	log := slog.New(slog.NewTextHandler(&buf, nil))
	for s := 0; s < 300; s++ { // five minutes, a thousand refusals a second
		for i := 0; i < 1000; i++ {
			r.refused(fmt.Sprintf("192.0.2.%d", i%250))
		}
		r.blocked("192.0.2.1")
		r.flush(log, false)
		now = now.Add(time.Second)
	}
	r.flush(log, true)
	if n := buf.lines(); n < 5 || n > 6 {
		t.Fatalf("%d log lines for five minutes of flooding, want 5 or 6", n)
	}
	if !strings.Contains(buf.b.String(), "refused=") {
		t.Fatalf("summary missing counts: %s", buf.b.String())
	}
	r.flush(log, true)
	if n := buf.lines(); n > 6 {
		t.Fatal("empty flush wrote a line")
	}
}

// GET /status reports the setting, the window and the counters, and
// POST /settings changes the setting.
func TestStatusAndSettingsAPI(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	h := srv.d.Handler()
	get := func() StatusReply {
		w := httptest.NewRecorder()
		h.ServeHTTP(w, httptest.NewRequest("GET", "/status", nil))
		var s StatusReply
		if err := json.Unmarshal(w.Body.Bytes(), &s); err != nil {
			t.Fatal(err)
		}
		return s
	}
	s := get()
	if !s.PairedOnly || s.PairingUntil != nil {
		t.Fatalf("initial status %+v", s)
	}
	srv.d.IssuePairCode()
	if s = get(); s.PairingUntil == nil || time.Until(*s.PairingUntil) < 9*time.Minute {
		t.Fatalf("pairing window not reported: %+v", s.PairingUntil)
	}
	w := httptest.NewRecorder()
	h.ServeHTTP(w, httptest.NewRequest("POST", "/settings", strings.NewReader(`{"paired_only":false}`)))
	if w.Code != http.StatusOK {
		t.Fatalf("settings: %d %s", w.Code, w.Body.String())
	}
	if s = get(); s.PairedOnly {
		t.Fatal("paired only still on after POST /settings")
	}
	w = httptest.NewRecorder()
	h.ServeHTTP(w, httptest.NewRequest("POST", "/settings", strings.NewReader(`{"bogus":1}`)))
	if w.Code == http.StatusOK {
		t.Fatal("unknown setting accepted")
	}
}
