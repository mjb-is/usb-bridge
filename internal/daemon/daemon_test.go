package daemon

import (
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"io"
	"log/slog"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/identity"
	"github.com/mjb-is/usb-bridge/internal/pairing"
	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// ---- fakes ----

type fakeHost struct {
	mu       sync.Mutex
	devs     []HostDevice
	prepared map[string]int
	exports  atomic.Int32
}

func newFakeHost() *fakeHost {
	mk := func(busid, vid, pid, serial string) HostDevice {
		return HostDevice{
			RemoteDevice: wire.RemoteDevice{BusID: busid, VID: vid, PID: pid, Serial: serial, Key: vid + ":" + pid + ":" + serial, Present: true},
			Dev:          usbip.Device{BusID: busid, BusNum: 1, DevNum: 2, Speed: usbip.SpeedHigh},
		}
	}
	return &fakeHost{
		devs:     []HostDevice{mk("1-1", "10c4", "ea60", "AAA"), mk("1-2", "46f4", "0001", "BBB")},
		prepared: map[string]int{},
	}
}

func (f *fakeHost) Devices() ([]HostDevice, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	return append([]HostDevice(nil), f.devs...), nil
}

func (f *fakeHost) Prepare(busid string) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.prepared[busid]++
	return nil
}

func (f *fakeHost) Release(string) error { return nil }

// Export replies OK and then echoes everything back, like a loopback device.
func (f *fakeHost) Export(ctx context.Context, conn net.Conn, busid string) error {
	f.exports.Add(1)
	devs, _ := f.Devices()
	for _, d := range devs {
		if d.BusID == busid {
			dev := d.Dev
			if err := usbip.WriteRepImport(conn, usbip.StOK, &dev); err != nil {
				return err
			}
			stop := context.AfterFunc(ctx, func() { conn.Close() })
			defer stop()
			_, err := io.Copy(conn, conn)
			return err
		}
	}
	return usbip.WriteRepImport(conn, usbip.StNoDev, nil)
}

type fakeAttached struct {
	conn net.Conn
	done chan struct{}
	once sync.Once
	err  error
}

func (a *fakeAttached) Done() <-chan struct{} { return a.done }
func (a *fakeAttached) Err() error            { <-a.done; return a.err }
func (a *fakeAttached) Where() string         { return "fake" }
func (a *fakeAttached) Detach() error {
	a.once.Do(func() { a.conn.Close() })
	<-a.done
	return nil
}

type fakeClient struct {
	mu       sync.Mutex
	attached []*fakeAttached
}

func (c *fakeClient) Attach(ctx context.Context, conn net.Conn, busid string) (Attached, error) {
	if _, err := usbip.Import(conn, busid); err != nil {
		conn.Close()
		return nil, err
	}
	a := &fakeAttached{conn: conn, done: make(chan struct{})}
	go func() {
		// Prove the data path: one echo round trip, then hold until closed.
		msg := []byte("ping")
		conn.Write(msg)
		buf := make([]byte, 4)
		if _, err := io.ReadFull(conn, buf); err != nil || string(buf) != "ping" {
			a.err = errors.New("echo failed")
		}
		io.Copy(io.Discard, conn)
		close(a.done)
	}()
	c.mu.Lock()
	c.attached = append(c.attached, a)
	c.mu.Unlock()
	return a, nil
}

func (c *fakeClient) count() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.attached)
}

// ---- harness ----

type node struct {
	d      *Daemon
	cancel context.CancelFunc
	done   chan error
	dir    string
}

func quietLog() *slog.Logger {
	return slog.New(slog.NewTextHandler(io.Discard, nil))
}

func startNode(t *testing.T, name, dir, listen string, host HostBackend, client ClientBackend) *node {
	t.Helper()
	if dir == "" {
		dir = t.TempDir()
	}
	store, err := config.Open(filepath.Join(dir, "config.json"), name)
	if err != nil {
		t.Fatal(err)
	}
	store.Update(func(c *config.Config) error { c.Listen = listen; return nil })
	id, err := identity.LoadOrCreate(dir, name)
	if err != nil {
		t.Fatal(err)
	}
	d := New(store, id, host, client, quietLog())
	ctx, cancel := context.WithCancel(context.Background())
	n := &node{d: d, cancel: cancel, done: make(chan error, 1), dir: dir}
	go func() { n.done <- d.Run(ctx) }()
	for i := 0; i < 200 && d.Addr() == ""; i++ {
		time.Sleep(5 * time.Millisecond)
	}
	if d.Addr() == "" {
		t.Fatal("daemon did not start")
	}
	t.Cleanup(n.stop)
	return n
}

func (n *node) stop() {
	n.cancel()
	select {
	case <-n.done:
	case <-time.After(5 * time.Second):
	}
}

func pairNodes(t *testing.T, srv, cli *node) {
	t.Helper()
	code, _, err := srv.d.IssuePairCode()
	if err != nil {
		t.Fatal(err)
	}
	name, err := cli.d.Pair(context.Background(), srv.d.Addr(), code, false)
	if err != nil {
		t.Fatalf("pair: %v", err)
	}
	if name != srv.d.Store.Get().Name {
		t.Fatalf("paired name %q", name)
	}
}

func waitFor(t *testing.T, what string, f func() bool) {
	t.Helper()
	deadline := time.Now().Add(10 * time.Second)
	for time.Now().Before(deadline) {
		if f() {
			return
		}
		time.Sleep(20 * time.Millisecond)
	}
	t.Fatalf("timed out waiting for %s", what)
}

// ---- tests ----

func TestPairAndList(t *testing.T) {
	host := newFakeHost()
	srv := startNode(t, "srv", "", "127.0.0.1:0", host, nil)
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, &fakeClient{})
	pairNodes(t, srv, cli)

	if _, ok := srv.d.Store.Get().PeerByName("cli"); !ok {
		t.Fatal("server did not record the client")
	}
	p, ok := cli.d.Store.Get().PeerByName("srv")
	if !ok || p.Addr == "" || p.FP != srv.d.ID.FP {
		t.Fatalf("client peer record %+v", p)
	}
	if _, err := srv.d.Share("10c4:ea60", nil); err != nil {
		t.Fatal(err)
	}
	if host.prepared["1-1"] != 1 {
		t.Fatal("share should prepare the device")
	}
	devs, err := cli.d.RemoteList(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	if len(devs) != 1 || devs[0].BusID != "1-1" || devs[0].Key != "10c4:ea60:AAA" {
		t.Fatalf("remote list %+v", devs)
	}
}

func TestPairCodeSingleUseAndWrongCode(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, nil)
	code, _, _ := srv.d.IssuePairCode()
	if _, err := cli.d.Pair(context.Background(), srv.d.Addr(), "AAAA-BBBB-CCCC", false); err == nil {
		t.Fatal("wrong code paired")
	}
	if _, err := cli.d.Pair(context.Background(), srv.d.Addr(), code, false); err != nil {
		t.Fatalf("right code after one failure: %v", err)
	}
	other := startNode(t, "other", "", "127.0.0.1:0", nil, nil)
	if _, err := other.d.Pair(context.Background(), srv.d.Addr(), code, false); err == nil {
		t.Fatal("code reused")
	}
	if _, err := cli.d.Pair(context.Background(), srv.d.Addr(), "not a code", false); err == nil {
		t.Fatal("malformed code accepted")
	}
}

func TestUnpairedRefused(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	srv.d.Share("1-1", nil)
	stranger := startNode(t, "stranger", "", "127.0.0.1:0", nil, nil)
	// Craft a peer record by hand: the stranger knows the server's key but never paired.
	stranger.d.Store.Update(func(c *config.Config) error {
		c.Peers = append(c.Peers, config.Peer{Name: "srv", FP: srv.d.ID.FP, Addr: srv.d.Addr()})
		return nil
	})
	if _, err := stranger.d.RemoteList(context.Background(), "srv"); err == nil || !strings.Contains(err.Error(), "not paired") {
		t.Fatalf("list from unpaired node: %v", err)
	}
	c, _, err := stranger.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	if _, err := wire.Request(c, wire.Hello{Op: wire.OpUsbip}); err == nil {
		t.Fatal("usbip op allowed for unpaired node")
	}
}

func TestACLAndImportRefusal(t *testing.T) {
	host := newFakeHost()
	srv := startNode(t, "srv", "", "127.0.0.1:0", host, nil)
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, nil)
	pairNodes(t, srv, cli)
	if _, err := srv.d.Share("1-1", []string{"someone-else"}); err != nil {
		t.Fatal(err)
	}
	if _, err := srv.d.Share("1-2", []string{"cli"}); err != nil {
		t.Fatal(err)
	}
	devs, err := cli.d.RemoteList(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	if len(devs) != 1 || devs[0].BusID != "1-2" {
		t.Fatalf("ACL not applied to list: %+v", devs)
	}
	// Importing the device reserved for someone else must fail like a missing device.
	c, _, err := cli.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	if _, err := wire.Request(c, wire.Hello{Op: wire.OpUsbip}); err != nil {
		t.Fatal(err)
	}
	_, err = usbip.Import(c, "1-1")
	var se *usbip.StatusError
	if !errors.As(err, &se) || se.Status != usbip.StNoDev {
		t.Fatalf("import of a device not allowed: %v", err)
	}
	if host.exports.Load() != 0 {
		t.Fatal("export ran for a refused import")
	}
}

func TestPinnedKey(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, nil)
	pairNodes(t, srv, cli)
	// An impostor on the same address with a fresh key must be rejected.
	addr := srv.d.Addr()
	srv.stop()
	imp := startNode(t, "srv", "", addr, newFakeHost(), nil)
	_ = imp
	_, err := cli.d.RemoteList(context.Background(), "srv")
	if err == nil || !strings.Contains(err.Error(), "key changed") {
		t.Fatalf("impostor accepted: %v", err)
	}
}

func TestAttachReconnects(t *testing.T) {
	host := newFakeHost()
	srvDir := t.TempDir()
	srv := startNode(t, "srv", srvDir, "127.0.0.1:0", host, nil)
	fc := &fakeClient{}
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, fc)
	pairNodes(t, srv, cli)
	if _, err := srv.d.Share("46f4:0001:BBB", nil); err != nil {
		t.Fatal(err)
	}
	if err := cli.d.AddAttachment("srv", "46f4:0001:BBB"); err != nil {
		t.Fatal(err)
	}
	state := func() string {
		a := cli.d.Attachments()
		if len(a) != 1 {
			return ""
		}
		return a[0].State
	}
	waitFor(t, "first attach", func() bool { return state() == "attached" })
	if fc.count() != 1 {
		t.Fatalf("attach count %d", fc.count())
	}
	devs, err := cli.d.RemoteList(context.Background(), "srv")
	if err != nil || len(devs) != 1 || !devs[0].InUse || devs[0].InUseBy != "you" {
		t.Fatalf("remote list should say in use by you: %+v %v", devs, err)
	}
	// Server goes away: the attachment is lost and retried.
	addr := srv.d.Addr()
	srv.stop()
	waitFor(t, "loss noticed", func() bool { s := state(); return s == "waiting" || s == "lost" || s == "connecting" })
	// Server returns with the same identity and address: the client reattaches by itself.
	srv2 := startNode(t, "srv", srvDir, addr, host, nil)
	_ = srv2
	waitFor(t, "reattach", func() bool { return state() == "attached" && fc.count() >= 2 })
	// Detach stops the loop for good.
	if err := cli.d.RemoveAttachment("srv", "46f4:0001:BBB"); err != nil {
		t.Fatal(err)
	}
	if n := len(cli.d.Attachments()); n != 0 {
		t.Fatalf("%d attachments after detach", n)
	}
}

// A peer that imports a device it already holds (its old connection died
// without the server noticing) takes it over instead of getting "busy".
func TestReimportTakesOver(t *testing.T) {
	host := newFakeHost()
	srv := startNode(t, "srv", "", "127.0.0.1:0", host, nil)
	fc := &fakeClient{}
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, fc)
	pairNodes(t, srv, cli)
	srv.d.Share("1-1", nil)
	first, err := cli.d.attachOnce(context.Background(), "srv", "1-1")
	if err != nil {
		t.Fatal(err)
	}
	waitFor(t, "first session", func() bool { return len(srv.d.Sessions()) == 1 })
	second, err := cli.d.attachOnce(context.Background(), "srv", "1-1")
	if err != nil {
		t.Fatalf("re-import by the same peer: %v", err)
	}
	select {
	case <-first.Done():
	case <-time.After(5 * time.Second):
		t.Fatal("old session was not ended by the re-import")
	}
	waitFor(t, "exactly one session", func() bool { return len(srv.d.Sessions()) == 1 })
	second.Detach()
}

// Two attachment specs for one device must not fight over it.
func TestDuplicateSpecDoesNotFlap(t *testing.T) {
	host := newFakeHost()
	srv := startNode(t, "srv", "", "127.0.0.1:0", host, nil)
	fc := &fakeClient{}
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, fc)
	pairNodes(t, srv, cli)
	srv.d.Share("1-1", nil)
	if err := cli.d.AddAttachment("srv", "1-1"); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "first attached", func() bool {
		a := cli.d.Attachments()
		return len(a) == 1 && a[0].State == "attached"
	})
	if err := cli.d.AddAttachment("srv", "10c4:ea60:AAA"); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "second refused", func() bool {
		for _, a := range cli.d.Attachments() {
			if a.Device == "10c4:ea60:AAA" && a.State == "waiting" && strings.Contains(a.LastErr, "already attached") {
				return true
			}
		}
		return false
	})
	time.Sleep(500 * time.Millisecond)
	if n := host.exports.Load(); n != 1 {
		t.Fatalf("device was exported %d times: the two specs fought over it", n)
	}
}

func TestUnpairDropsAttachments(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, &fakeClient{})
	pairNodes(t, srv, cli)
	srv.d.Share("1-1", nil)
	cli.d.AddAttachment("srv", "1-1")
	waitFor(t, "attached", func() bool { a := cli.d.Attachments(); return len(a) == 1 && a[0].State == "attached" })
	if err := cli.d.Unpair(context.Background(), "srv"); err != nil {
		t.Fatal(err)
	}
	if len(cli.d.Attachments()) != 0 || len(cli.d.Store.Get().Attach) != 0 {
		t.Fatal("attachments survived unpair")
	}
	// The server side: unpairing the client ends its export session.
	waitFor(t, "session started", func() bool { return true })
	if err := srv.d.Unpair(context.Background(), "cli"); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "session ended", func() bool { return len(srv.d.Sessions()) == 0 })
}

// Pairing outwards must not give the other node access to our devices.
func TestTrustIsOneWay(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	cliHost := newFakeHost()
	cli := startNode(t, "cli", "", "127.0.0.1:0", cliHost, nil)
	pairNodes(t, srv, cli) // cli used srv's code: srv trusts cli, not the reverse
	if _, err := cli.d.Share("1-1", nil); err != nil {
		t.Fatal(err)
	}
	// srv knows cli but has no address for it, so connect by hand.
	srv.d.Store.Update(func(c *config.Config) error {
		for i := range c.Peers {
			if c.Peers[i].Name == "cli" {
				c.Peers[i].Addr = cli.d.Addr()
			}
		}
		return nil
	})
	devs, err := srv.d.RemoteList(context.Background(), "cli")
	if err != nil {
		t.Fatal(err)
	}
	if len(devs) != 0 {
		t.Fatalf("server sees the client's open share without being trusted: %+v", devs)
	}
	// Naming it explicitly grants access.
	if _, err := cli.d.Share("1-1", []string{"srv"}); err != nil {
		t.Fatal(err)
	}
	devs, _ = srv.d.RemoteList(context.Background(), "cli")
	if len(devs) != 1 {
		t.Fatalf("explicit allow did not grant access: %+v", devs)
	}
}

func TestUnshareByBusIDAndSerialless(t *testing.T) {
	host := newFakeHost()
	host.devs = append(host.devs, HostDevice{
		RemoteDevice: wire.RemoteDevice{BusID: "2-1", VID: "0403", PID: "6001", Key: "0403:6001", Present: true},
	})
	srv := startNode(t, "srv", "", "127.0.0.1:0", host, nil)
	id, err := srv.d.Share("1-1", nil)
	if err != nil || id != "10c4:ea60:AAA" {
		t.Fatalf("share by busid stored %q, %v", id, err)
	}
	if err := srv.d.Unshare("1-1"); err != nil {
		t.Fatalf("unshare by busid: %v", err)
	}
	if n := len(srv.d.Store.Get().Shares); n != 0 {
		t.Fatalf("%d shares left after unshare", n)
	}
	id, err = srv.d.Share("0403:6001", nil)
	if err != nil || id != "2-1" {
		t.Fatalf("serial-less device should be shared by port, got %q, %v", id, err)
	}
	if err := srv.d.Unshare("0403:6001"); err != nil {
		t.Fatalf("unshare by key: %v", err)
	}
	if err := srv.d.Unshare("0403:6001"); err == nil {
		t.Fatal("second unshare should report not shared")
	}
}

func TestPreAuthLimitPerIP(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	var conns []net.Conn
	for i := 0; i < maxPreAuthPerIP+4; i++ {
		c, err := net.Dial("tcp", srv.d.Addr())
		if err != nil {
			t.Fatal(err)
		}
		conns = append(conns, c)
	}
	defer func() {
		for _, c := range conns {
			c.Close()
		}
	}()
	// Idle connections hold slots; past the per-IP limit new ones are closed at once.
	waitFor(t, "extra connections refused", func() bool {
		last := conns[len(conns)-1]
		last.SetReadDeadline(time.Now().Add(50 * time.Millisecond))
		_, err := last.Read(make([]byte, 1))
		return err == io.EOF
	})
}

// A node presenting anything but an ECDSA P-256 key is refused, even for pairing.
func TestRejectsOtherKeyTypes(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	code, _, _ := srv.d.IssuePairCode()
	_, priv, _ := ed25519.GenerateKey(rand.Reader)
	tmpl := &x509.Certificate{SerialNumber: big.NewInt(1), NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(time.Hour)}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, priv.Public(), priv)
	if err != nil {
		t.Fatal(err)
	}
	cfg := &tls.Config{
		Certificates:       []tls.Certificate{{Certificate: [][]byte{der}, PrivateKey: priv}},
		InsecureSkipVerify: true,
		MinVersion:         tls.VersionTLS13,
	}
	c, err := tls.Dial("tcp", srv.d.Addr(), cfg)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	serverFP := identity.Fingerprint(c.ConnectionState().PeerCertificates[0])
	_, err = wire.Request(c, wire.Hello{Op: wire.OpPair, Name: "old", Proof: pairing.ClientProof(code, serverFP, "x")})
	if err == nil || !strings.Contains(err.Error(), "P-256") {
		t.Fatalf("Ed25519 node not refused: %v", err)
	}
	if n := len(srv.d.Store.Get().Peers); n != 0 {
		t.Fatalf("%d peers after refused pairing", n)
	}
}

func TestMatchDevice(t *testing.T) {
	d := &wire.RemoteDevice{BusID: "3-1", VID: "0403", PID: "6001", Serial: "1-0000:00:04.0-3"}
	for spec, want := range map[string]bool{
		"3-1": true, "3-2": false, "0403:6001": true, "0403:6001:1-0000:00:04.0-3": true,
		"0403:6001:other": false, "0403:6002": false, "": false, "0403": false,
	} {
		if got := matchDevice(spec, d); got != want {
			t.Errorf("matchDevice(%q) = %v, want %v", spec, got, want)
		}
	}
}

func TestTwinKeys(t *testing.T) {
	devs := []HostDevice{
		{RemoteDevice: wire.RemoteDevice{BusID: "1-1", VID: "0a12", PID: "0001", Key: "0a12:0001"}},
		{RemoteDevice: wire.RemoteDevice{BusID: "1-2", VID: "0a12", PID: "0001", Key: "0a12:0001"}},
		{RemoteDevice: wire.RemoteDevice{BusID: "1-3", VID: "0a12", PID: "0001", Serial: "x", Key: "0a12:0001:x"}},
		{RemoteDevice: wire.RemoteDevice{BusID: "1-4", VID: "046d", PID: "c548", Key: "046d:c548"}},
	}
	MarkTwins(devs)
	for i, want := range []string{"0a12:0001@1-1", "0a12:0001@1-2", "0a12:0001:x", "046d:c548"} {
		if devs[i].Key != want {
			t.Errorf("device %d key %q, want %q", i, devs[i].Key, want)
		}
	}
	// A twin key selects its own socket only; the plain key (from before the
	// twin came) still selects both, and never one with a serial number.
	for spec, want := range map[string][4]bool{
		"0a12:0001@1-1": {true, false, false, false},
		"0a12:0001@1-2": {false, true, false, false},
		"0a12:0001@1-3": {false, false, false, false},
		"0a12:0001":     {true, true, true, false},
		"046d:c548@1-4": {false, false, false, true},
	} {
		for i := range devs {
			if got := matchDevice(spec, &devs[i].RemoteDevice); got != want[i] {
				t.Errorf("matchDevice(%q, %s) = %v, want %v", spec, devs[i].BusID, got, want[i])
			}
		}
	}
}

func TestMain(m *testing.M) {
	// Shorten reconnect backoff so the reconnect test runs quickly.
	backoff = []time.Duration{50 * time.Millisecond, 100 * time.Millisecond}
	standbyWait = time.Second
	os.Exit(m.Run())
}
