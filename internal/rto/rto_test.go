package rto

import (
	"errors"
	"io"
	"log/slog"
	"net"
	"net/netip"
	"os"
	"path/filepath"
	"slices"
	"testing"
	"time"
)

type fakeKernel struct {
	root      bool
	sockErr   error
	sockCalls int
	existing  []Route
	lookup    Route
	lookupErr error
	addErr    error
	delErr    error
	added     []netip.Addr
	deleted   []netip.Addr
	min       time.Duration
}

func (f *fakeKernel) SetSocketMin(net.Conn, time.Duration) error {
	f.sockCalls++
	return f.sockErr
}
func (f *fakeKernel) Routes() ([]Route, error)         { return f.existing, nil }
func (f *fakeKernel) Lookup(netip.Addr) (Route, error) { return f.lookup, f.lookupErr }
func (f *fakeKernel) AddHostRoute(d netip.Addr, via Route, m time.Duration) error {
	if f.addErr != nil {
		return f.addErr
	}
	f.added = append(f.added, d)
	f.min = m
	return nil
}
func (f *fakeKernel) DelHostRoute(d netip.Addr) error {
	if f.delErr != nil {
		return f.delErr
	}
	f.deleted = append(f.deleted, d)
	return nil
}
func (f *fakeKernel) Root() bool { return f.root }

func newFake() *fakeKernel {
	return &fakeKernel{root: true, sockErr: ErrUnsupported,
		lookup: Route{Oif: 2, Table: 254, Gateway: netip.MustParseAddr("192.168.0.1")}}
}

type fakeConn struct {
	net.Conn
	remote string
}

func (c fakeConn) RemoteAddr() net.Addr {
	a, _ := net.ResolveTCPAddr("tcp", c.remote)
	return a
}

func newMgr(t *testing.T, k *fakeKernel) (*Manager, string) {
	t.Helper()
	sp := filepath.Join(t.TempDir(), StateName)
	m := New(k, Options{Min: 20 * time.Millisecond, StatePath: sp, Log: slog.New(slog.NewTextHandler(io.Discard, nil))})
	return m, sp
}

var board = netip.MustParseAddr("192.168.0.95")

func TestSocketOptionUsedWhenAvailable(t *testing.T) {
	k := newFake()
	k.sockErr = nil
	m, sp := newMgr(t, k)
	rel := m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	rel()
	if k.sockCalls != 1 || len(k.added) != 0 {
		t.Fatalf("sock %d added %v", k.sockCalls, k.added)
	}
	if _, err := os.Stat(sp); err == nil {
		t.Fatal("state file written without a route")
	}
}

func TestRouteFallbackRefCount(t *testing.T) {
	k := newFake()
	m, sp := newMgr(t, k)
	r1 := m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	r2 := m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	if !slices.Equal(k.added, []netip.Addr{board}) {
		t.Fatalf("added %v", k.added)
	}
	if k.min != 20*time.Millisecond {
		t.Fatalf("min %v", k.min)
	}
	if b, err := os.ReadFile(sp); err != nil || len(b) == 0 {
		t.Fatalf("state file: %v", err)
	}
	r1()
	r1() // calling twice must not release twice
	if len(k.deleted) != 0 {
		t.Fatal("route removed while a session is still using it")
	}
	r2()
	if !slices.Equal(k.deleted, []netip.Addr{board}) {
		t.Fatalf("deleted %v", k.deleted)
	}
	if _, err := os.Stat(sp); err == nil {
		t.Fatal("state file kept after the last session")
	}
	// A new session adds it again.
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	if len(k.added) != 2 {
		t.Fatalf("added %v", k.added)
	}
}

func TestSocketOptionAbsentIsRemembered(t *testing.T) {
	k := newFake()
	m, _ := newMgr(t, k)
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")()
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")()
	if k.sockCalls != 1 {
		t.Fatalf("socket option tried %d times", k.sockCalls)
	}
}

func TestOtherSocketErrorFallsBack(t *testing.T) {
	k := newFake()
	k.sockErr = errors.New("boom")
	m, _ := newMgr(t, k)
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	if k.sockCalls != 2 || len(k.added) != 1 {
		t.Fatalf("sock %d added %v", k.sockCalls, k.added)
	}
}

func TestExistingHostRouteLeftAlone(t *testing.T) {
	k := newFake()
	k.existing = []Route{{Dst: board, PrefixLen: 32, Table: 254, Proto: 4}}
	m, sp := newMgr(t, k)
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")()
	if len(k.added) != 0 || len(k.deleted) != 0 {
		t.Fatalf("touched: added %v deleted %v", k.added, k.deleted)
	}
	if _, err := os.Stat(sp); err == nil {
		t.Fatal("state file written")
	}
	// A route with our own protocol number that this run did not add is
	// not ours either: it may belong to another node on this machine.
	k.existing = []Route{{Dst: board, PrefixLen: 32, Table: 254, Proto: Protocol}}
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")()
	if len(k.added) != 0 || len(k.deleted) != 0 {
		t.Fatalf("touched: added %v deleted %v", k.added, k.deleted)
	}
}

func TestOtherRoutesDoNotBlock(t *testing.T) {
	k := newFake()
	k.existing = []Route{
		{Dst: netip.MustParseAddr("192.168.0.0"), PrefixLen: 24, Table: 254, Proto: 2},
		{Dst: netip.MustParseAddr("192.168.0.96"), PrefixLen: 32, Table: 254, Proto: 4},
	}
	m, _ := newMgr(t, k)
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	if len(k.added) != 1 {
		t.Fatalf("added %v", k.added)
	}
}

func TestNotRootSkips(t *testing.T) {
	k := newFake()
	k.root = false
	m, _ := newMgr(t, k)
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")()
	if len(k.added) != 0 {
		t.Fatal("added a route without root")
	}
}

func TestOnlyLocalIPv4(t *testing.T) {
	for _, a := range []string{"8.8.8.8:3261", "127.0.0.1:3261", "[2001:db8::1]:3261", "[fe80::1]:3261"} {
		k := newFake()
		m, _ := newMgr(t, k)
		m.Apply(fakeConn{remote: a}, "p")()
		if len(k.added) != 0 {
			t.Errorf("%s: added a route", a)
		}
	}
	for _, a := range []string{"10.1.2.3:1", "172.16.0.5:1", "169.254.1.1:1", "[::ffff:192.168.0.95]:1"} {
		k := newFake()
		m, _ := newMgr(t, k)
		m.Apply(fakeConn{remote: a}, "p")
		if len(k.added) != 1 {
			t.Errorf("%s: no route added", a)
		}
	}
}

func TestAddFailureLeavesNoRecord(t *testing.T) {
	k := newFake()
	k.addErr = errors.New("denied")
	m, sp := newMgr(t, k)
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")()
	if _, err := os.Stat(sp); err == nil {
		t.Fatal("state file kept after a failed add")
	}
}

func TestLookupProblems(t *testing.T) {
	k := newFake()
	k.lookupErr = errors.New("unreachable")
	m, _ := newMgr(t, k)
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	k2 := newFake()
	k2.lookup.Table = 100 // policy routing: not ours to copy
	m2, _ := newMgr(t, k2)
	m2.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	if len(k.added)+len(k2.added) != 0 {
		t.Fatal("added a route")
	}
}

func TestCleanupRemovesRecordedRoutesOnly(t *testing.T) {
	k := newFake()
	m, sp := newMgr(t, k)
	// An earlier run recorded one route and crashed.
	if err := os.WriteFile(sp, []byte(`{"routes":["192.168.0.95","bad"]}`), 0o600); err != nil {
		t.Fatal(err)
	}
	m.Cleanup()
	if !slices.Equal(k.deleted, []netip.Addr{board}) {
		t.Fatalf("deleted %v", k.deleted)
	}
	if _, err := os.Stat(sp); err == nil {
		t.Fatal("state file kept")
	}
	// Nothing recorded: nothing deleted.
	k.deleted = nil
	m.Cleanup()
	if len(k.deleted) != 0 {
		t.Fatalf("deleted %v", k.deleted)
	}
}

func TestCleanupKeepsRecordWhenDeleteFails(t *testing.T) {
	k := newFake()
	k.delErr = errors.New("busy")
	m, sp := newMgr(t, k)
	os.WriteFile(sp, []byte(`{"routes":["192.168.0.95"]}`), 0o600)
	m.Cleanup()
	if _, err := os.Stat(sp); err != nil {
		t.Fatal("record dropped although the route may still exist")
	}
	// A route that is already gone counts as removed.
	k.delErr = os.ErrNotExist
	m.Cleanup()
	if _, err := os.Stat(sp); err == nil {
		t.Fatal("record kept for a route that is gone")
	}
}

func TestCleanupNotRoot(t *testing.T) {
	k := newFake()
	k.root = false
	m, sp := newMgr(t, k)
	os.WriteFile(sp, []byte(`{"routes":["192.168.0.95"]}`), 0o600)
	m.Cleanup()
	if len(k.deleted) != 0 {
		t.Fatal("deleted without root")
	}
}

func TestCloseRemovesOwnRoutes(t *testing.T) {
	k := newFake()
	m, sp := newMgr(t, k)
	m.Apply(fakeConn{remote: "192.168.0.95:3261"}, "p4")
	m.Apply(fakeConn{remote: "192.168.0.96:3261"}, "p5")
	m.Close()
	if len(k.deleted) != 2 {
		t.Fatalf("deleted %v", k.deleted)
	}
	if _, err := os.Stat(sp); err == nil {
		t.Fatal("state file kept")
	}
}

func TestDisabledAndNil(t *testing.T) {
	k := newFake()
	if New(k, Options{Min: 0}) != nil {
		t.Fatal("manager made with no timeout")
	}
	if New(nil, Options{Min: time.Millisecond}) != nil {
		t.Fatal("manager made with no kernel")
	}
	var m *Manager
	m.Apply(fakeConn{remote: "192.168.0.95:1"}, "p")()
	m.Cleanup()
	m.Close()
	if k.sockCalls != 0 {
		t.Fatal("nil manager called the kernel")
	}
}
