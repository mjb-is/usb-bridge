// Package daemon runs a usb-bridge node: the TLS listener that shares local
// devices, the attachment loops that keep remote devices plugged in, and the
// local control API the CLI talks to.
package daemon

import (
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net"
	"sort"
	"strings"
	"sync"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/identity"
	"github.com/mjb-is/usb-bridge/internal/pairing"
	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// Version is set by the main package.
var Version = "dev"

// maxConns bounds concurrent tunnel connections.
const maxConns = 64

// Daemon is one node.
type Daemon struct {
	Store  *config.Store
	ID     *identity.Identity
	Host   HostBackend   // nil when this platform cannot share
	Client ClientBackend // nil when this platform cannot attach
	Log    *slog.Logger

	codes *pairing.Codes
	sem   chan struct{}

	mu       sync.Mutex
	sessions map[*session]struct{}  // export sessions in progress
	attach   map[string]*attachLoop // keyed by peer|device
	ln       net.Listener
	runCtx   context.Context // lives as long as Run; attachment loops hang off it
}

func (d *Daemon) baseCtx() context.Context {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.runCtx == nil {
		return context.Background()
	}
	return d.runCtx
}

type session struct {
	peer, busid string
	started     time.Time
	cancel      context.CancelFunc
}

// New builds a daemon.
func New(store *config.Store, id *identity.Identity, host HostBackend, client ClientBackend, log *slog.Logger) *Daemon {
	return &Daemon{
		Store: store, ID: id, Host: host, Client: client, Log: log,
		codes:    pairing.NewCodes(),
		sem:      make(chan struct{}, maxConns),
		sessions: map[*session]struct{}{},
		attach:   map[string]*attachLoop{},
	}
}

// Run listens and serves until ctx ends.
func (d *Daemon) Run(ctx context.Context) error {
	cfg := d.Store.Get()
	ln, err := net.Listen("tcp", cfg.Listen)
	if err != nil {
		return fmt.Errorf("listen %s: %w", cfg.Listen, err)
	}
	d.mu.Lock()
	d.ln = ln
	d.runCtx = ctx
	d.mu.Unlock()
	d.Log.Info("listening", "addr", ln.Addr().String(), "name", cfg.Name, "fingerprint", identity.ShortFP(d.ID.FP), "version", Version)

	go d.reconcileLoop(ctx)
	d.syncAttachments(ctx)

	go func() {
		<-ctx.Done()
		ln.Close()
	}()
	tcfg := wire.ServerTLS(d.ID)
	for {
		c, err := ln.Accept()
		if err != nil {
			if ctx.Err() != nil {
				d.stopAll()
				return nil
			}
			if errors.Is(err, net.ErrClosed) {
				return err
			}
			d.Log.Warn("accept", "err", err)
			time.Sleep(100 * time.Millisecond)
			continue
		}
		select {
		case d.sem <- struct{}{}:
		default:
			d.Log.Warn("too many connections, refusing", "remote", c.RemoteAddr().String())
			c.Close()
			continue
		}
		if tc, ok := c.(*net.TCPConn); ok {
			tc.SetKeepAliveConfig(wire.KeepAlive)
		}
		go func() {
			defer func() { <-d.sem }()
			d.serveConn(ctx, tls.Server(c, tcfg))
		}()
	}
}

// Addr returns the bound listen address (useful when listening on port 0).
func (d *Daemon) Addr() string {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.ln == nil {
		return ""
	}
	return d.ln.Addr().String()
}

func (d *Daemon) stopAll() {
	d.mu.Lock()
	loops := make([]*attachLoop, 0, len(d.attach))
	for _, l := range d.attach {
		loops = append(loops, l)
	}
	d.attach = map[string]*attachLoop{}
	d.mu.Unlock()
	for _, l := range loops {
		l.stop()
	}
}

func (d *Daemon) serveConn(ctx context.Context, c *tls.Conn) {
	defer c.Close()
	remote := c.RemoteAddr().String()
	c.SetDeadline(time.Now().Add(30 * time.Second))
	hctx, cancel := context.WithTimeout(ctx, 20*time.Second)
	err := c.HandshakeContext(hctx)
	cancel()
	if err != nil {
		d.Log.Debug("tls handshake failed", "remote", remote, "err", err)
		return
	}
	fp, _, err := wire.PeerFP(c)
	if err != nil {
		return
	}
	var h wire.Hello
	if err := wire.ReadLine(c, &h); err != nil {
		d.Log.Debug("bad hello", "remote", remote, "err", err)
		return
	}
	reply := func(r wire.Reply) error {
		r.Name = d.Store.Get().Name
		return wire.WriteLine(c, r)
	}
	if h.V != wire.ProtocolVersion {
		reply(wire.Reply{Err: fmt.Sprintf("unsupported protocol version %d", h.V)})
		return
	}
	if h.Op == wire.OpPair {
		d.handlePair(c, fp, h, remote)
		return
	}
	cfg := d.Store.Get()
	peer, ok := cfg.PeerByFP(fp)
	if !ok {
		d.Log.Warn("connection from unpaired node refused", "remote", remote, "fingerprint", identity.ShortFP(fp))
		reply(wire.Reply{Err: "this node is not paired with " + cfg.Name})
		return
	}
	switch h.Op {
	case wire.OpList:
		devs, err := d.sharedFor(peer.Name)
		if err != nil {
			reply(wire.Reply{Err: err.Error()})
			return
		}
		reply(wire.Reply{OK: true, Devices: devs})
	case wire.OpUsbip:
		if d.Host == nil {
			reply(wire.Reply{Err: "sharing is not supported on this platform"})
			return
		}
		if err := reply(wire.Reply{OK: true}); err != nil {
			return
		}
		c.SetDeadline(time.Now().Add(30 * time.Second))
		d.serveUsbip(ctx, c, peer.Name, remote)
	default:
		reply(wire.Reply{Err: "unknown op " + h.Op})
	}
}

func (d *Daemon) handlePair(c *tls.Conn, clientFP string, h wire.Hello, remote string) {
	name := d.Store.Get().Name
	if !config.ValidName(h.Name) {
		wire.WriteLine(c, wire.Reply{Name: name, Err: "invalid node name"})
		return
	}
	code, err := d.codes.Check(h.Proof, d.ID.FP, clientFP)
	if err != nil {
		d.Log.Warn("pairing refused", "remote", remote, "peer", h.Name, "err", err)
		wire.WriteLine(c, wire.Reply{Name: name, Err: err.Error()})
		return
	}
	err = d.Store.Update(func(cfg *config.Config) error {
		if p, ok := cfg.PeerByName(h.Name); ok && p.FP != clientFP {
			return fmt.Errorf("a different node is already paired as %q (unpair it first)", h.Name)
		}
		for i := range cfg.Peers {
			if cfg.Peers[i].FP == clientFP {
				cfg.Peers[i].Name = h.Name
				return nil
			}
		}
		cfg.Peers = append(cfg.Peers, config.Peer{Name: h.Name, FP: clientFP})
		return nil
	})
	if err != nil {
		wire.WriteLine(c, wire.Reply{Name: name, Err: err.Error()})
		return
	}
	d.Log.Info("paired", "peer", h.Name, "remote", remote, "fingerprint", identity.ShortFP(clientFP))
	wire.WriteLine(c, wire.Reply{OK: true, Name: name, Proof: pairing.ServerProof(code, d.ID.FP, clientFP)})
}

// sharedFor lists shared devices the peer may use, including shares whose
// device is currently unplugged (Present false) so the client can wait for it.
func (d *Daemon) sharedFor(peer string) ([]wire.RemoteDevice, error) {
	if d.Host == nil {
		return nil, nil
	}
	devs, err := d.Host.Devices()
	if err != nil {
		return nil, err
	}
	cfg := d.Store.Get()
	var out []wire.RemoteDevice
	for _, sh := range cfg.Shares {
		if !sh.Allowed(peer) {
			continue
		}
		found := false
		for i := range devs {
			if matchDevice(sh.Device, &devs[i].RemoteDevice) {
				out = append(out, devs[i].RemoteDevice)
				found = true
			}
		}
		if !found {
			out = append(out, wire.RemoteDevice{Key: sh.Device, Present: false})
		}
	}
	return out, nil
}

// shareFor finds the share entry that covers busid for peer.
func (d *Daemon) allowedBusID(peer, busid string) (HostDevice, bool, error) {
	devs, err := d.Host.Devices()
	if err != nil {
		return HostDevice{}, false, err
	}
	cfg := d.Store.Get()
	for i := range devs {
		if devs[i].BusID != busid {
			continue
		}
		for _, sh := range cfg.Shares {
			if sh.Allowed(peer) && matchDevice(sh.Device, &devs[i].RemoteDevice) {
				return devs[i], true, nil
			}
		}
		return devs[i], false, nil
	}
	return HostDevice{}, false, nil
}

func (d *Daemon) serveUsbip(ctx context.Context, c net.Conn, peer, remote string) {
	h, err := usbip.ReadHeader(c)
	if err != nil {
		return
	}
	switch h.Code {
	case usbip.OpReqDevlist:
		shared, err := d.sharedFor(peer)
		if err != nil {
			usbip.WriteHeader(c, usbip.OpRepDevlist, usbip.StError)
			return
		}
		all, _ := d.Host.Devices()
		var recs []usbip.Device
		for _, s := range shared {
			for i := range all {
				if s.Present && all[i].BusID == s.BusID {
					recs = append(recs, all[i].Dev)
				}
			}
		}
		usbip.WriteRepDevlist(c, recs)
	case usbip.OpReqImport:
		busid, err := usbip.ReadReqImportBody(c)
		if err != nil {
			return
		}
		_, ok, err := d.allowedBusID(peer, busid)
		if err != nil || !ok {
			// Same answer for "not shared" and "not there": do not leak what is plugged in.
			usbip.WriteRepImport(c, usbip.StNoDev, nil)
			d.Log.Warn("import refused", "peer", peer, "busid", busid, "err", err)
			return
		}
		c.SetDeadline(time.Time{})
		sctx, cancel := context.WithCancel(ctx)
		s := &session{peer: peer, busid: busid, started: time.Now(), cancel: cancel}
		d.mu.Lock()
		d.sessions[s] = struct{}{}
		d.mu.Unlock()
		d.Log.Info("export started", "peer", peer, "busid", busid, "remote", remote)
		err = d.Host.Export(sctx, c, busid)
		cancel()
		d.mu.Lock()
		delete(d.sessions, s)
		d.mu.Unlock()
		d.Log.Info("export ended", "peer", peer, "busid", busid, "after", time.Since(s.started).Round(time.Second).String(), "err", errText(err))
	default:
		d.Log.Warn("unexpected usbip op", "peer", peer, "code", fmt.Sprintf("%#04x", h.Code))
	}
}

func errText(err error) string {
	if err == nil || errors.Is(err, io.EOF) {
		return ""
	}
	return err.Error()
}

// reconcileLoop keeps shared devices bound to the export driver, so a device
// that is unplugged and plugged back in is shared again without user action.
func (d *Daemon) reconcileLoop(ctx context.Context) {
	if d.Host == nil {
		return
	}
	t := time.NewTicker(2 * time.Second)
	defer t.Stop()
	failed := map[string]string{} // busid -> last error, to avoid log spam
	for {
		d.reconcile(failed)
		select {
		case <-ctx.Done():
			return
		case <-t.C:
		}
	}
}

func (d *Daemon) reconcile(failed map[string]string) {
	devs, err := d.Host.Devices()
	if err != nil {
		return
	}
	cfg := d.Store.Get()
	for i := range devs {
		for _, sh := range cfg.Shares {
			if !matchDevice(sh.Device, &devs[i].RemoteDevice) {
				continue
			}
			if devs[i].Driver == "usbip-host" || devs[i].Driver == "shared" {
				delete(failed, devs[i].BusID)
				break
			}
			err := d.Host.Prepare(devs[i].BusID)
			msg := errText(err)
			if failed[devs[i].BusID] != msg {
				if err != nil {
					d.Log.Warn("could not prepare shared device", "busid", devs[i].BusID, "device", sh.Device, "err", err)
				} else {
					d.Log.Info("shared device ready", "busid", devs[i].BusID, "device", sh.Device)
				}
			}
			if err != nil {
				failed[devs[i].BusID] = msg
			} else {
				delete(failed, devs[i].BusID)
			}
			break
		}
	}
}

// ---- attachments (client role) ----

type attachLoop struct {
	peer, device string
	cancel       context.CancelFunc
	done         chan struct{}

	mu       sync.Mutex
	state    string
	where    string
	lastErr  string
	since    time.Time
	attempts int
}

func (l *attachLoop) stop() {
	l.cancel()
	<-l.done
}

func (l *attachLoop) set(state, where, lastErr string) {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.state, l.where = state, where
	if lastErr != "" {
		l.lastErr = lastErr
	}
	l.since = time.Now()
}

// AttachmentStatus is reported by the control API.
type AttachmentStatus struct {
	Peer     string    `json:"peer"`
	Device   string    `json:"device"`
	State    string    `json:"state"`
	Where    string    `json:"where,omitempty"`
	LastErr  string    `json:"last_error,omitempty"`
	Since    time.Time `json:"since"`
	Attempts int       `json:"attempts"`
}

func attachKey(peer, device string) string { return strings.ToLower(peer) + "|" + device }

// syncAttachments starts loops for new config entries and stops removed ones.
// Loops always hang off the daemon's run context, never a request context.
func (d *Daemon) syncAttachments(_ context.Context) {
	ctx := d.baseCtx()
	if ctx.Err() != nil {
		return
	}
	cfg := d.Store.Get()
	want := map[string]config.Attachment{}
	for _, a := range cfg.Attach {
		want[attachKey(a.Peer, a.Device)] = a
	}
	d.mu.Lock()
	var stops []*attachLoop
	for k, l := range d.attach {
		if _, ok := want[k]; !ok {
			stops = append(stops, l)
			delete(d.attach, k)
		}
	}
	for k, a := range want {
		if _, ok := d.attach[k]; ok {
			continue
		}
		if d.Client == nil {
			continue
		}
		lctx, cancel := context.WithCancel(ctx)
		l := &attachLoop{peer: a.Peer, device: a.Device, cancel: cancel, done: make(chan struct{}), state: "starting", since: time.Now()}
		d.attach[k] = l
		go d.runAttach(lctx, l)
	}
	d.mu.Unlock()
	for _, l := range stops {
		l.stop()
	}
}

// Attachments reports the state of every attachment loop.
func (d *Daemon) Attachments() []AttachmentStatus {
	d.mu.Lock()
	defer d.mu.Unlock()
	var out []AttachmentStatus
	for _, l := range d.attach {
		l.mu.Lock()
		out = append(out, AttachmentStatus{Peer: l.peer, Device: l.device, State: l.state, Where: l.where, LastErr: l.lastErr, Since: l.since, Attempts: l.attempts})
		l.mu.Unlock()
	}
	sort.Slice(out, func(i, j int) bool {
		return attachKey(out[i].Peer, out[i].Device) < attachKey(out[j].Peer, out[j].Device)
	})
	return out
}

// Backoff steps between reconnect attempts.
var backoff = []time.Duration{time.Second, 2 * time.Second, 4 * time.Second, 8 * time.Second, 15 * time.Second, 30 * time.Second}

func (d *Daemon) runAttach(ctx context.Context, l *attachLoop) {
	defer close(l.done)
	fail := 0
	for ctx.Err() == nil {
		l.mu.Lock()
		l.attempts++
		l.mu.Unlock()
		l.set("connecting", "", "")
		a, err := d.attachOnce(ctx, l.peer, l.device)
		if err != nil {
			l.set("waiting", "", err.Error())
			if fail < 3 || fail%10 == 0 {
				d.Log.Warn("attach failed", "peer", l.peer, "device", l.device, "err", err)
			}
			wait := backoff[min(fail, len(backoff)-1)]
			fail++
			select {
			case <-ctx.Done():
			case <-time.After(wait):
			}
			continue
		}
		fail = 0
		l.set("attached", a.Where(), "")
		d.Log.Info("attached", "peer", l.peer, "device", l.device, "where", a.Where())
		select {
		case <-ctx.Done():
			a.Detach()
			l.set("detached", "", "")
			d.Log.Info("detached", "peer", l.peer, "device", l.device)
			return
		case <-a.Done():
			msg := errText(a.Err())
			l.set("lost", "", msg)
			d.Log.Warn("attachment lost, reconnecting", "peer", l.peer, "device", l.device, "err", msg)
			select {
			case <-ctx.Done():
			case <-time.After(time.Second):
			}
		}
	}
}

// dialPeer opens a tunnel to a paired peer.
func (d *Daemon) dialPeer(ctx context.Context, name string) (*tls.Conn, config.Peer, error) {
	cfg := d.Store.Get()
	p, ok := cfg.PeerByName(name)
	if !ok {
		return nil, p, fmt.Errorf("no paired peer %q", name)
	}
	if p.Addr == "" {
		return nil, p, fmt.Errorf("peer %q has no address (it paired with us, not the other way round)", name)
	}
	c, err := wire.Dial(ctx, p.Addr, wire.ClientTLS(d.ID, p.FP))
	return c, p, err
}

// RemoteList asks a peer for the devices it shares with us.
func (d *Daemon) RemoteList(ctx context.Context, peer string) ([]wire.RemoteDevice, error) {
	c, _, err := d.dialPeer(ctx, peer)
	if err != nil {
		return nil, err
	}
	defer c.Close()
	r, err := wire.Request(c, wire.Hello{Op: wire.OpList})
	if err != nil {
		return nil, err
	}
	return r.Devices, nil
}

func (d *Daemon) attachOnce(ctx context.Context, peer, device string) (Attached, error) {
	busid := device
	if strings.Contains(device, ":") {
		devs, err := d.RemoteList(ctx, peer)
		if err != nil {
			return nil, err
		}
		busid = ""
		for i := range devs {
			if devs[i].Present && matchDevice(device, &devs[i]) {
				busid = devs[i].BusID
				break
			}
		}
		if busid == "" {
			return nil, fmt.Errorf("%s does not currently share a device matching %s", peer, device)
		}
	}
	c, _, err := d.dialPeer(ctx, peer)
	if err != nil {
		return nil, err
	}
	if _, err := wire.Request(c, wire.Hello{Op: wire.OpUsbip}); err != nil {
		c.Close()
		return nil, err
	}
	return d.Client.Attach(ctx, c, busid)
}

// ---- operations used by the control API ----

// IssuePairCode creates a pairing code.
func (d *Daemon) IssuePairCode() (string, time.Time, error) { return d.codes.Issue() }

// Pair connects to addr and pairs using code. It returns the peer's name.
func (d *Daemon) Pair(ctx context.Context, addr, code string) (string, error) {
	if pairing.Normalize(code) == "" {
		return "", errors.New("that does not look like a pairing code (expected XXXX-XXXX-XXXX)")
	}
	if !strings.Contains(addr, ":") || strings.HasSuffix(addr, "]") {
		addr = net.JoinHostPort(strings.Trim(addr, "[]"), fmt.Sprint(config.DefaultPort))
	}
	c, err := wire.Dial(ctx, addr, wire.ClientTLS(d.ID, ""))
	if err != nil {
		return "", err
	}
	defer c.Close()
	serverFP, _, err := wire.PeerFP(c)
	if err != nil {
		return "", err
	}
	me := d.Store.Get().Name
	r, err := wire.Request(c, wire.Hello{Op: wire.OpPair, Name: me, Proof: pairing.ClientProof(code, serverFP, d.ID.FP)})
	if err != nil {
		return "", err
	}
	if !pairing.Equal(r.Proof, pairing.ServerProof(code, serverFP, d.ID.FP)) {
		return "", errors.New("server could not prove it knows the code: possible interception, not paired")
	}
	if !config.ValidName(r.Name) {
		return "", fmt.Errorf("server sent an invalid name %q", r.Name)
	}
	err = d.Store.Update(func(cfg *config.Config) error {
		for i := range cfg.Peers {
			if cfg.Peers[i].FP == serverFP {
				cfg.Peers[i].Name, cfg.Peers[i].Addr = r.Name, addr
				return nil
			}
		}
		if p, ok := cfg.PeerByName(r.Name); ok && p.FP != serverFP {
			return fmt.Errorf("a different node is already paired as %q (unpair it first)", r.Name)
		}
		cfg.Peers = append(cfg.Peers, config.Peer{Name: r.Name, FP: serverFP, Addr: addr})
		return nil
	})
	if err != nil {
		return "", err
	}
	d.Log.Info("paired", "peer", r.Name, "addr", addr, "fingerprint", identity.ShortFP(serverFP))
	return r.Name, nil
}

// Unpair forgets a peer and drops attachments to it.
func (d *Daemon) Unpair(ctx context.Context, name string) error {
	err := d.Store.Update(func(cfg *config.Config) error {
		p, ok := cfg.PeerByName(name)
		if !ok {
			return fmt.Errorf("no paired peer %q", name)
		}
		peers := cfg.Peers[:0]
		for _, q := range cfg.Peers {
			if q.FP != p.FP {
				peers = append(peers, q)
			}
		}
		cfg.Peers = peers
		att := cfg.Attach[:0]
		for _, a := range cfg.Attach {
			if !strings.EqualFold(a.Peer, p.Name) {
				att = append(att, a)
			}
		}
		cfg.Attach = att
		return nil
	})
	if err != nil {
		return err
	}
	d.syncAttachments(ctx)
	// End sessions the forgotten peer still holds.
	d.mu.Lock()
	for s := range d.sessions {
		if strings.EqualFold(s.peer, name) {
			s.cancel()
		}
	}
	d.mu.Unlock()
	return nil
}

// Share adds or updates a share and prepares the device.
func (d *Daemon) Share(spec string, allow []string) error {
	if d.Host == nil {
		return errors.New("sharing is not supported on this platform")
	}
	spec = strings.TrimSpace(spec)
	devs, err := d.Host.Devices()
	if err != nil {
		return err
	}
	var hit *HostDevice
	for i := range devs {
		if matchDevice(spec, &devs[i].RemoteDevice) {
			if hit != nil {
				return fmt.Errorf("%q matches more than one device; use the full key with serial, or the busid", spec)
			}
			hit = &devs[i]
		}
	}
	if hit == nil {
		return fmt.Errorf("no local device matches %q (see 'usbbridge local')", spec)
	}
	// Store the stable key so the share follows the device across ports.
	key := hit.Key
	err = d.Store.Update(func(cfg *config.Config) error {
		for i := range cfg.Shares {
			if cfg.Shares[i].Device == key {
				cfg.Shares[i].Allow = allow
				return nil
			}
		}
		cfg.Shares = append(cfg.Shares, config.Share{Device: key, Allow: allow})
		return nil
	})
	if err != nil {
		return err
	}
	return d.Host.Prepare(hit.BusID)
}

// Unshare removes a share, ends its sessions and gives the device back.
func (d *Daemon) Unshare(spec string) error {
	if d.Host == nil {
		return errors.New("sharing is not supported on this platform")
	}
	var removed []string
	err := d.Store.Update(func(cfg *config.Config) error {
		keep := cfg.Shares[:0]
		for _, sh := range cfg.Shares {
			if sh.Device == spec {
				removed = append(removed, sh.Device)
				continue
			}
			keep = append(keep, sh)
		}
		cfg.Shares = keep
		return nil
	})
	if err != nil {
		return err
	}
	devs, _ := d.Host.Devices()
	var busids []string
	for i := range devs {
		if matchDevice(spec, &devs[i].RemoteDevice) {
			busids = append(busids, devs[i].BusID)
		}
	}
	for i := range devs {
		for _, r := range removed {
			if matchDevice(r, &devs[i].RemoteDevice) {
				busids = append(busids, devs[i].BusID)
			}
		}
	}
	if len(removed) == 0 && len(busids) == 0 {
		return fmt.Errorf("%q is not shared", spec)
	}
	d.mu.Lock()
	for s := range d.sessions {
		for _, b := range busids {
			if s.busid == b {
				s.cancel()
			}
		}
	}
	d.mu.Unlock()
	var errs []error
	seen := map[string]bool{}
	for _, b := range busids {
		if seen[b] {
			continue
		}
		seen[b] = true
		if err := d.Host.Release(b); err != nil {
			errs = append(errs, err)
		}
	}
	if len(removed) == 0 {
		errs = append(errs, fmt.Errorf("%q was not in the share list (released it anyway)", spec))
	}
	return errors.Join(errs...)
}

// AddAttachment records a wanted attachment and starts it.
func (d *Daemon) AddAttachment(ctx context.Context, peer, device string) error {
	if d.Client == nil {
		return errors.New("attaching is not supported on this platform")
	}
	err := d.Store.Update(func(cfg *config.Config) error {
		p, ok := cfg.PeerByName(peer)
		if !ok {
			return fmt.Errorf("no paired peer %q", peer)
		}
		for _, a := range cfg.Attach {
			if strings.EqualFold(a.Peer, p.Name) && a.Device == device {
				return fmt.Errorf("already attaching %s from %s", device, p.Name)
			}
		}
		cfg.Attach = append(cfg.Attach, config.Attachment{Peer: p.Name, Device: device})
		return nil
	})
	if err != nil {
		return err
	}
	d.syncAttachments(ctx)
	return nil
}

// RemoveAttachment detaches and forgets an attachment.
func (d *Daemon) RemoveAttachment(ctx context.Context, peer, device string) error {
	found := false
	err := d.Store.Update(func(cfg *config.Config) error {
		keep := cfg.Attach[:0]
		for _, a := range cfg.Attach {
			if strings.EqualFold(a.Peer, peer) && a.Device == device {
				found = true
				continue
			}
			keep = append(keep, a)
		}
		cfg.Attach = keep
		if !found {
			return fmt.Errorf("not attaching %s from %s", device, peer)
		}
		return nil
	})
	if err != nil {
		return err
	}
	d.syncAttachments(ctx)
	return nil
}

// SessionStatus describes an export in progress.
type SessionStatus struct {
	Peer    string    `json:"peer"`
	BusID   string    `json:"busid"`
	Started time.Time `json:"started"`
}

// Sessions lists exports in progress.
func (d *Daemon) Sessions() []SessionStatus {
	d.mu.Lock()
	defer d.mu.Unlock()
	var out []SessionStatus
	for s := range d.sessions {
		out = append(out, SessionStatus{Peer: s.peer, BusID: s.busid, Started: s.started})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].BusID < out[j].BusID })
	return out
}
