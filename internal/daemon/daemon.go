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
	"github.com/mjb-is/usb-bridge/internal/rto"
	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// Version is set by the main package.
var Version = "dev"

const (
	// maxPreAuth bounds connections that have not yet proved who they are.
	maxPreAuth = 32
	// maxPreAuthPerIP stops one address from taking every pre-auth slot.
	maxPreAuthPerIP = 8
	// maxSessions bounds authorised long-lived USB/IP sessions.
	maxSessions = 64
	// preAuthTimeout covers the TLS handshake plus the hello line.
	preAuthTimeout = 10 * time.Second
)

// Daemon is one node.
type Daemon struct {
	Store  *config.Store
	ID     *identity.Identity
	Host   HostBackend   // nil when this platform cannot share
	Client ClientBackend // nil when this platform cannot attach
	Log    *slog.Logger
	// RTO shortens TCP's minimum retransmit timeout on connections used to
	// attach a peer's USB/IP device. Nil: not done.
	RTO *rto.Manager

	codes    *pairing.Codes
	ref      *refusals
	warns    limitedLog
	preAuth  chan struct{}
	sessSlot chan struct{}

	// shareMu serialises everything that binds or releases local devices:
	// reconcile, Share and Unshare.
	shareMu sync.Mutex
	bound   map[string]bool // busids this daemon bound for export
	missing map[string]int  // consecutive scans a bound busid was absent

	// syncMu serialises syncAttachments end to end.
	syncMu sync.Mutex

	mu       sync.Mutex
	sessions map[*session]struct{}  // export sessions in progress
	attach   map[string]*attachLoop // keyed by peer|device
	perIP    map[string]int         // pre-auth connections per remote IP
	standby  map[string][]*standby  // reverse: idle connections peers opened to us, by fingerprint
	offers   map[string]*offerLoop  // reverse: loops keeping connections open to peers, by fingerprint
	ln       net.Listener
	runCtx   context.Context // lives as long as Run; attachment loops hang off it
}

type session struct {
	peer, fp, busid string
	serial          bool // a serial mode session, not USB/IP
	started         time.Time
	cancel          context.CancelFunc
}

// New builds a daemon.
func New(store *config.Store, id *identity.Identity, host HostBackend, client ClientBackend, log *slog.Logger) *Daemon {
	return &Daemon{
		Store: store, ID: id, Host: host, Client: client, Log: log,
		codes:    pairing.NewCodes(),
		ref:      newRefusals(),
		preAuth:  make(chan struct{}, maxPreAuth),
		sessSlot: make(chan struct{}, maxSessions),
		bound:    map[string]bool{},
		missing:  map[string]int{},
		sessions: map[*session]struct{}{},
		attach:   map[string]*attachLoop{},
		perIP:    map[string]int{},
		standby:  map[string][]*standby{},
		offers:   map[string]*offerLoop{},
	}
}

func (d *Daemon) baseCtx() context.Context {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.runCtx == nil {
		return context.Background()
	}
	return d.runCtx
}

// Run listens and serves until ctx ends.
func (d *Daemon) Run(ctx context.Context) error {
	cfg := d.Store.Get()
	ln, err := wire.Listen(cfg.Listen)
	if err != nil {
		return fmt.Errorf("listen %s: %w", cfg.Listen, err)
	}
	d.mu.Lock()
	d.ln = ln
	d.runCtx = ctx
	d.mu.Unlock()
	d.Log.Info("listening", "addr", ln.Addr().String(), "name", cfg.Name, "fingerprint", identity.ShortFP(d.ID.FP),
		"version", Version, "paired_only", cfg.PairedOnlyOn())

	go d.reconcileLoop(ctx)
	d.syncAttachments()
	d.syncOffers()

	go func() {
		t := time.NewTicker(10 * time.Second)
		defer t.Stop()
		for {
			select {
			case <-ctx.Done():
				ln.Close()
				d.ref.flush(d.Log, true)
				return
			case <-t.C:
				d.ref.flush(d.Log, false)
			}
		}
	}()
	tcfg := wire.ServerTLS(d.ID)
	for {
		c, err := ln.Accept()
		if err != nil {
			if ctx.Err() != nil {
				d.stopAll()
				d.releaseBound()
				return nil
			}
			if errors.Is(err, net.ErrClosed) {
				return err
			}
			d.Log.Warn("accept", "err", err)
			time.Sleep(100 * time.Millisecond)
			continue
		}
		ip := remoteIP(c)
		if d.ref.blocked(ip) {
			// This address kept presenting unknown keys: drop it before any
			// TLS work. Counted and summarised in the log, not logged per
			// connection.
			c.Close()
			continue
		}
		if !d.takePreAuth(ip) {
			d.Log.Debug("too many unauthenticated connections, refusing", "remote", c.RemoteAddr().String())
			c.Close()
			continue
		}
		wire.TuneAccepted(c)
		go d.serveConn(ctx, tls.Server(c, wire.ServerTLSGated(tcfg, d.gate(ip))), ip)
	}
}

// gate decides, during the TLS handshake, whether the client key may finish
// it: always when paired only mode is off; otherwise for paired keys, and for
// any key while a pairing code is active.
func (d *Daemon) gate(ip string) func(fp string) error {
	return func(fp string) error {
		if d.Store.KeyAllowed(fp) {
			return nil
		}
		if open, _ := d.codes.Active(); open {
			return nil
		}
		d.ref.refused(ip)
		d.Log.Debug("handshake refused: key not paired and no pairing code active", "remote", ip, "fingerprint", identity.ShortFP(fp))
		return errNotPaired
	}
}

// PairingOpen reports whether a pairing code is active, and until when.
func (d *Daemon) PairingOpen() (bool, time.Time) { return d.codes.Active() }

// ShareMissing returns "" when this node can share its devices now, otherwise
// why not and what to add.
func (d *Daemon) ShareMissing() string {
	if d.Host == nil {
		return "Sharing is not supported on this platform."
	}
	return missingOf(d.Host)
}

// AttachMissing returns "" when this node can use devices from other nodes
// now, otherwise why not and what to add.
func (d *Daemon) AttachMissing() string {
	if d.Client == nil {
		return "Using devices from other machines is not supported on this platform."
	}
	return missingOf(d.Client)
}

// releaseBound gives back every device this daemon bound for export, for host
// backends that ask for it when the daemon stops (see ReleaseOnStop).
func (d *Daemon) releaseBound() {
	r, ok := d.Host.(ReleaseOnStop)
	if !ok || !r.ReleaseOnStop() {
		return
	}
	d.shareMu.Lock()
	defer d.shareMu.Unlock()
	// The service manager waits only so long for a stop: give up after 10 s.
	deadline := time.Now().Add(10 * time.Second)
	for busid := range d.bound {
		if time.Now().After(deadline) {
			d.Log.Warn("stopping: not all devices given back in time", "left", len(d.bound))
			return
		}
		if err := d.Host.Release(busid); err != nil {
			d.Log.Warn("could not release device at stop", "busid", busid, "err", err)
			continue
		}
		delete(d.bound, busid)
	}
}

// SetPairedOnly turns the paired only listener on or off (saved). It applies
// to the next handshake; established connections are not affected.
func (d *Daemon) SetPairedOnly(on bool) error {
	err := d.Store.Update(func(c *config.Config) error { c.PairedOnly = &on; return nil })
	if err == nil {
		d.Log.Info("paired only listener changed", "paired_only", on)
	}
	return err
}

func remoteIP(c net.Conn) string {
	if a, ok := c.RemoteAddr().(*net.TCPAddr); ok {
		return a.IP.String()
	}
	return c.RemoteAddr().String()
}

func (d *Daemon) takePreAuth(ip string) bool {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.perIP[ip] >= maxPreAuthPerIP {
		return false
	}
	select {
	case d.preAuth <- struct{}{}:
	default:
		return false
	}
	d.perIP[ip]++
	return true
}

func (d *Daemon) releasePreAuth(ip string) {
	d.mu.Lock()
	defer d.mu.Unlock()
	<-d.preAuth
	if d.perIP[ip]--; d.perIP[ip] <= 0 {
		delete(d.perIP, ip)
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
	d.syncMu.Lock()
	d.mu.Lock()
	loops := make([]*attachLoop, 0, len(d.attach))
	for _, l := range d.attach {
		loops = append(loops, l)
	}
	d.attach = map[string]*attachLoop{}
	offers := make([]*offerLoop, 0, len(d.offers))
	for _, o := range d.offers {
		offers = append(offers, o)
	}
	d.offers = map[string]*offerLoop{}
	d.mu.Unlock()
	d.syncMu.Unlock()
	for _, l := range loops {
		l.stop()
	}
	for _, o := range offers {
		o.stop()
	}
}

func (d *Daemon) serveConn(ctx context.Context, c *tls.Conn, ip string) {
	keep := false // true once the connection is handed over as a reverse standby
	defer func() {
		if !keep {
			c.Close()
		}
	}()
	preAuthHeld := true
	defer func() {
		if preAuthHeld {
			d.releasePreAuth(ip)
		}
	}()
	remote := c.RemoteAddr().String()
	c.SetDeadline(time.Now().Add(preAuthTimeout))
	hctx, cancel := context.WithTimeout(ctx, preAuthTimeout)
	err := c.HandshakeContext(hctx)
	cancel()
	if errors.Is(err, errNotPaired) {
		lingerClose(c.NetConn())
		return
	}
	if err != nil {
		d.Log.Debug("tls handshake failed", "remote", remote, "err", err)
		return
	}
	fp, peerCert, err := wire.PeerFP(c)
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
	if err := identity.CheckKey(peerCert); err != nil {
		d.warns.warn(d.Log, "keytype", "connection with unsupported key type refused", "remote", remote)
		reply(wire.Reply{Err: "this node only accepts ECDSA P-256 keys; update usb-bridge on the connecting machine"})
		return
	}
	if h.Op == wire.OpPair {
		d.handlePair(c, ip, fp, h, remote)
		return
	}
	cfg := d.Store.Get()
	peer, ok := cfg.PeerByFP(fp)
	if !ok {
		// Counted and summarised like handshake refusals, so it cannot flood
		// the log either (paired only off, or during a pairing window).
		d.ref.refused(ip)
		d.Log.Debug("connection from unpaired node refused", "remote", remote, "fingerprint", identity.ShortFP(fp))
		reply(wire.Reply{Err: "this node is not paired with " + cfg.Name})
		return
	}
	d.ref.ok(ip)
	// Authorised: a long-lived connection gives its pre-auth slot back.
	authorised := func() {
		if preAuthHeld {
			d.releasePreAuth(ip)
			preAuthHeld = false
		}
	}
	if h.Op == wire.OpOffer {
		// The peer connects out to us so we can reach its shares through it.
		// The connection is ours to keep (or close) from here on.
		authorised()
		d.noteRole(peer, h.Role)
		keep = d.holdStandby(ctx, c, peer, h.Role == wire.RoleUses, remote, reply)
		return
	}
	d.serveOp(ctx, c, h, peer, remote, reply, authorised)
}

// serveOp answers one request from an authenticated peer: on a connection the
// peer opened to us, or on a standby connection we opened to it (reverse).
func (d *Daemon) serveOp(ctx context.Context, c *tls.Conn, h wire.Hello, peer config.Peer, remote string, reply func(wire.Reply) error, authorised func()) {
	switch h.Op {
	case wire.OpList:
		devs, err := d.sharedFor(peer)
		if err != nil {
			reply(wire.Reply{Err: err.Error()})
			return
		}
		reply(wire.Reply{OK: true, Devices: devs})
	case wire.OpMode:
		c.SetDeadline(time.Now().Add(30 * time.Second)) // rebinding a device takes a moment
		d.serveMode(h, peer, reply)
	case wire.OpSerial:
		d.serveSerial(ctx, c, h, peer, remote, reply, authorised)
	case wire.OpUsbip:
		if m := d.ShareMissing(); m != "" {
			reply(wire.Reply{Err: m})
			return
		}
		select {
		case d.sessSlot <- struct{}{}:
		default:
			reply(wire.Reply{Err: "too many sessions"})
			return
		}
		defer func() { <-d.sessSlot }()
		authorised()
		if err := reply(wire.Reply{OK: true}); err != nil {
			return
		}
		c.SetDeadline(time.Now().Add(30 * time.Second))
		d.serveUsbip(ctx, c, peer, remote)
	default:
		reply(wire.Reply{Err: "unknown op " + h.Op})
	}
}

func (d *Daemon) handlePair(c *tls.Conn, ip, clientFP string, h wire.Hello, remote string) {
	name := d.Store.Get().Name
	if !config.ValidName(h.Name) {
		wire.WriteLine(c, wire.Reply{Name: name, Err: "invalid node name"})
		return
	}
	code, err := d.codes.Check(ip, h.Proof, d.ID.FP, clientFP)
	if err != nil {
		d.warns.warn(d.Log, "pairing", "pairing refused", "remote", remote, "peer", h.Name, "err", err)
		wire.WriteLine(c, wire.Reply{Name: name, Err: err.Error()})
		return
	}
	shareOnly := h.Role == wire.RoleShares
	err = d.Store.Update(func(cfg *config.Config) error {
		if p, ok := cfg.PeerByName(h.Name); ok && p.FP != clientFP {
			return fmt.Errorf("a different node is already paired as %q (unpair it first)", h.Name)
		}
		// The peer proved it holds a code we issued: it may use our shares,
		// unless it only shares its own.
		for i := range cfg.Peers {
			if p := &cfg.Peers[i]; p.FP == clientFP {
				p.Name, p.Trusted, p.ShareOnly = h.Name, !shareOnly, shareOnly
				return nil
			}
		}
		cfg.Peers = append(cfg.Peers, config.Peer{Name: h.Name, FP: clientFP, Trusted: !shareOnly, ShareOnly: shareOnly})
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
func (d *Daemon) sharedFor(peer config.Peer) ([]wire.RemoteDevice, error) {
	if d.ShareMissing() != "" {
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
				rd := devs[i].RemoteDevice
				if sh.Serial() {
					rd.Mode = wire.ModeSerial
					rd.InUse, rd.InUseBy = false, "" // the USB/IP state means nothing here
				}
				if can, _ := d.serialChoice(devs[i], sh.Serial()); can {
					rd.Modes = []string{wire.ModeUSBIP, wire.ModeSerial}
				}
				out = append(out, rd)
				found = true
			}
		}
		if !found {
			out = append(out, wire.RemoteDevice{Key: sh.Device, Present: false})
		}
	}
	holders := d.sessionHolders()
	for i := range out {
		if fp, ok := holders[out[i].BusID]; ok && out[i].Present {
			out[i].InUse = true
			if fp == peer.FP {
				out[i].InUseBy = "you"
			} else {
				out[i].InUseBy = "another node"
			}
		}
	}
	return out, nil
}

// sessionHolders maps busid to the fingerprint of the peer exporting it now.
func (d *Daemon) sessionHolders() map[string]string {
	d.mu.Lock()
	defer d.mu.Unlock()
	m := map[string]string{}
	for s := range d.sessions {
		m[s.busid] = s.fp
	}
	return m
}

// SessionPeer returns the peer name holding busid, or "".
func (d *Daemon) SessionPeer(busid string) string {
	d.mu.Lock()
	defer d.mu.Unlock()
	for s := range d.sessions {
		if s.busid == busid {
			return s.peer
		}
	}
	return ""
}

// allowed reports whether the peer with fingerprint fp may use busid right now,
// reading the peer record fresh so revocations take effect.
func (d *Daemon) allowed(fp, busid string) (bool, error) { return d.allowedMode(fp, busid, false) }

// allowedMode is allowed for a share in the given mode: a device shared in
// serial mode cannot be imported over USB/IP, and the other way round.
func (d *Daemon) allowedMode(fp, busid string, serial bool) (bool, error) {
	cfg := d.Store.Get()
	peer, ok := cfg.PeerByFP(fp)
	if !ok || d.Host == nil {
		return false, nil
	}
	devs, err := d.Host.Devices()
	if err != nil {
		return false, err
	}
	for i := range devs {
		if devs[i].BusID != busid {
			continue
		}
		for _, sh := range cfg.Shares {
			if sh.Allowed(peer) && sh.Serial() == serial && matchDevice(sh.Device, &devs[i].RemoteDevice) {
				return true, nil
			}
		}
		return false, nil
	}
	return false, nil
}

func (d *Daemon) serveUsbip(ctx context.Context, c net.Conn, peer config.Peer, remote string) {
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
				if s.Present && s.Mode != wire.ModeSerial && all[i].BusID == s.BusID {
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
		ok, err := d.allowed(peer.FP, busid)
		if err != nil || !ok {
			// Same answer for "not shared" and "not there": do not leak what is plugged in.
			usbip.WriteRepImport(c, usbip.StNoDev, nil)
			d.Log.Warn("import refused", "peer", peer.Name, "busid", busid, "err", err)
			return
		}
		// The same peer asking again for a device it already holds means its
		// old connection is dead (it would not import twice otherwise): end
		// that session now instead of waiting for TCP to notice.
		d.takeOver(busid, peer.FP)
		c.SetDeadline(time.Time{})
		sctx, cancel := context.WithCancel(ctx)
		defer cancel()
		s := &session{peer: peer.Name, fp: peer.FP, busid: busid, started: time.Now(), cancel: cancel}
		d.mu.Lock()
		d.sessions[s] = struct{}{}
		d.mu.Unlock()
		defer func() {
			d.mu.Lock()
			delete(d.sessions, s)
			d.mu.Unlock()
		}()
		// Re-check now the session is visible: an unpair or unshare that ran
		// between the first check and registration would otherwise miss it.
		if ok, _ := d.allowed(peer.FP, busid); !ok {
			usbip.WriteRepImport(c, usbip.StNoDev, nil)
			return
		}
		d.Log.Info("export started", "peer", peer.Name, "busid", busid, "remote", remote)
		err = d.Host.Export(sctx, c, busid)
		d.Log.Info("export ended", "peer", peer.Name, "busid", busid, "after", time.Since(s.started).Round(time.Second).String(), "err", errText(err))
	default:
		d.Log.Warn("unexpected usbip op", "peer", peer.Name, "code", fmt.Sprintf("%#04x", h.Code))
	}
}

// takeOver ends any session on busid held by the peer with fingerprint fp and
// waits (up to 5 s) for it to finish, so the device is free for a new import.
func (d *Daemon) takeOver(busid, fp string) {
	var old []*session
	d.mu.Lock()
	for s := range d.sessions {
		if s.busid == busid && s.fp == fp {
			old = append(old, s)
		}
	}
	d.mu.Unlock()
	if len(old) == 0 {
		return
	}
	d.Log.Info("peer reconnected: replacing its previous session", "peer", old[0].peer, "busid", busid)
	for _, s := range old {
		s.cancel()
	}
	deadline := time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		gone := true
		d.mu.Lock()
		for _, s := range old {
			if _, ok := d.sessions[s]; ok {
				gone = false
			}
		}
		d.mu.Unlock()
		if gone {
			return
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// enforceSessions ends sessions whose peer is no longer allowed the device.
func (d *Daemon) enforceSessions() {
	d.mu.Lock()
	list := make([]*session, 0, len(d.sessions))
	for s := range d.sessions {
		list = append(list, s)
	}
	d.mu.Unlock()
	for _, s := range list {
		if ok, err := d.allowedMode(s.fp, s.busid, s.serial); err == nil && !ok {
			d.Log.Info("ending session no longer allowed", "peer", s.peer, "busid", s.busid)
			s.cancel()
		}
	}
}

func errText(err error) string {
	if err == nil || errors.Is(err, io.EOF) || errors.Is(err, net.ErrClosed) {
		return ""
	}
	return err.Error()
}

// reconcileLoop keeps shared devices bound to the export driver, so a device
// that is unplugged and plugged back in is shared again without user action,
// and gives back devices that were bound for a share that no longer applies.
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

func isBoundForExport(drv string) bool { return drv == "usbip-host" || drv == "shared" }

func (d *Daemon) reconcile(failed map[string]string) {
	d.shareMu.Lock()
	defer d.shareMu.Unlock()
	if d.baseCtx().Err() != nil {
		return // stopping: releaseBound may already have run
	}
	devs, err := d.Host.Devices()
	if err != nil {
		return
	}
	cfg := d.Store.Get()
	present := map[string]bool{}
	for i := range devs {
		dev := &devs[i]
		present[dev.BusID] = true
		shared, serial := false, false
		for _, sh := range cfg.Shares {
			if matchDevice(sh.Device, &dev.RemoteDevice) {
				shared, serial = true, sh.Serial()
				break
			}
		}
		switch {
		case shared && serial:
			// A device in serial mode belongs to its serial driver: it must not
			// stay bound to the export driver (usbip-host, usbipd-win).
			if isBoundForExport(dev.Driver) {
				err := d.Host.Release(dev.BusID)
				msg := errText(err)
				if failed[dev.BusID] != msg {
					if err != nil {
						d.Log.Warn("could not release a device shared in serial mode", "busid", dev.BusID, "device", dev.Key, "err", err)
					} else {
						d.Log.Info("device released for serial mode", "busid", dev.BusID, "device", dev.Key)
					}
				}
				if err != nil {
					failed[dev.BusID] = msg
				} else {
					delete(failed, dev.BusID)
				}
			} else {
				delete(failed, dev.BusID)
			}
			delete(d.bound, dev.BusID)
		case shared && !isBoundForExport(dev.Driver):
			err := d.Host.Prepare(dev.BusID)
			msg := errText(err)
			if failed[dev.BusID] != msg {
				if err != nil {
					d.Log.Warn("could not prepare shared device", "busid", dev.BusID, "device", dev.Key, "err", err)
				} else {
					d.Log.Info("shared device ready", "busid", dev.BusID, "device", dev.Key)
				}
			}
			if err != nil {
				failed[dev.BusID] = msg
			} else {
				delete(failed, dev.BusID)
				d.bound[dev.BusID] = true
			}
		case shared:
			d.bound[dev.BusID] = true
			delete(failed, dev.BusID)
		case !shared && isBoundForExport(dev.Driver) && d.bound[dev.BusID] && !d.inSession(dev.BusID):
			// We bound this port for a share that no longer matches what is
			// plugged in (unshared, or a different device in the same port).
			if err := d.Host.Release(dev.BusID); err != nil {
				d.Log.Warn("could not release device", "busid", dev.BusID, "err", err)
			} else {
				d.Log.Info("released device that is not shared", "busid", dev.BusID, "device", dev.Key)
				delete(d.bound, dev.BusID)
			}
		}
	}
	for busid := range d.bound {
		if present[busid] || d.inSession(busid) {
			d.missing[busid] = 0
			continue
		}
		// Require two scans in a row: a device can be skipped by one scan
		// while it is being re-enumerated.
		if d.missing[busid]++; d.missing[busid] < 2 {
			continue
		}
		// The shared device left this port. Forget the port binding so
		// whatever is plugged in next goes to its normal driver. Keep the
		// entry if that fails, to try again on the next pass.
		if err := d.Host.Release(busid); err != nil {
			d.Log.Debug("release of absent device failed", "busid", busid, "err", err)
			continue
		}
		delete(d.bound, busid)
		delete(d.missing, busid)
	}
}

func (d *Daemon) inSession(busid string) bool {
	d.mu.Lock()
	defer d.mu.Unlock()
	for s := range d.sessions {
		if s.busid == busid {
			return true
		}
	}
	return false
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
	busid    string // remote busid while attached
}

func (l *attachLoop) setBusID(b string) {
	l.mu.Lock()
	l.busid = b
	l.mu.Unlock()
}

// heldByOtherLoop reports whether another attachment loop to the same peer
// currently holds busid (two specs, e.g. "1-1" and "vid:pid:serial", for one
// device). Without this check the two loops would keep taking the device
// from each other, since the server hands it to a re-importing peer.
func (d *Daemon) heldByOtherLoop(self *attachLoop, peer, busid string) string {
	d.mu.Lock()
	defer d.mu.Unlock()
	for _, l := range d.attach {
		if l == self || !strings.EqualFold(l.peer, peer) {
			continue
		}
		l.mu.Lock()
		held := l.busid == busid
		spec := l.device
		l.mu.Unlock()
		if held {
			return spec
		}
	}
	return ""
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
func (d *Daemon) syncAttachments() {
	d.syncMu.Lock()
	defer d.syncMu.Unlock()
	ctx := d.baseCtx()
	if ctx.Err() != nil {
		return
	}
	cfg := d.Store.Get() // read under syncMu so concurrent syncs apply in order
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
		// Without a USB/IP client here, attachments still run: a device in
		// serial mode needs none (USB/IP ones fail with a clear reason).
		if _, ok := d.attach[k]; ok {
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
		a, busid, err := d.attachFor(ctx, l, l.peer, l.device)
		if err != nil {
			if ctx.Err() != nil {
				return
			}
			l.set("waiting", "", err.Error())
			if _, ok := err.(missingError); ok {
				d.waitForDriver(ctx)
				continue
			}
			if fail < 3 || fail%10 == 0 {
				d.Log.Warn("attach failed", "peer", l.peer, "device", l.device, "err", err)
			}
			wait := backoff[min(fail, len(backoff)-1)]
			if errors.Is(err, wire.ErrKeyRefused) {
				// Not paired there (any more): retry slowly, so this address
				// is not blocked by the peer and the clear error stays.
				wait = backoff[len(backoff)-1]
			}
			fail++
			select {
			case <-ctx.Done():
			case <-time.After(wait):
			}
			continue
		}
		fail = 0
		l.setBusID(busid)
		l.set("attached", a.Where(), "")
		d.Log.Info("attached", "peer", l.peer, "device", l.device, "where", a.Where())
		select {
		case <-ctx.Done():
			a.Detach()
			l.setBusID("")
			l.set("detached", "", "")
			d.Log.Info("detached", "peer", l.peer, "device", l.device)
			return
		case <-a.Done():
			l.setBusID("")
			msg := errText(a.Err())
			if msg == "" {
				msg = "connection closed"
			}
			l.set("lost", "", msg)
			d.Log.Warn("attachment lost, reconnecting", "peer", l.peer, "device", l.device, "err", msg)
			select {
			case <-ctx.Done():
			case <-time.After(backoff[0]):
			}
		}
	}
}

// dialPeer opens a tunnel to a paired peer. A standby connection the peer
// opened to us (reverse connect) is used first; otherwise the peer's address
// is dialled. A peer without an address can only be reached through standby
// connections, so wait a little for one to arrive.
func (d *Daemon) dialPeer(ctx context.Context, name string) (*tls.Conn, config.Peer, error) {
	cfg := d.Store.Get()
	p, ok := cfg.PeerByName(name)
	if !ok {
		return nil, p, fmt.Errorf("no paired peer %q", name)
	}
	if c := d.takeStandby(p.FP); c != nil {
		return c, p, nil
	}
	if p.Addr != "" {
		c, err := wire.Dial(ctx, p.Addr, wire.ClientTLS(d.ID, p.FP))
		return c, p, err
	}
	wait := time.NewTimer(standbyWait)
	defer wait.Stop()
	tick := time.NewTicker(100 * time.Millisecond)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil, p, ctx.Err()
		case <-wait.C:
			return nil, p, fmt.Errorf("%s is not connected: it has no address here, so it must connect to this node (on %s: usbbridge reverse %s on)", p.Name, p.Name, cfg.Name)
		case <-tick.C:
			if c := d.takeStandby(p.FP); c != nil {
				return c, p, nil
			}
		}
	}
}

// RemoteList asks a peer for the devices it shares with us.
func (d *Daemon) RemoteList(ctx context.Context, peer string) ([]wire.RemoteDevice, error) {
	c, p, err := d.dialPeer(ctx, peer)
	if err != nil {
		return nil, err
	}
	defer c.Close()
	r, err := wire.RequestContext(ctx, c, wire.Hello{Op: wire.OpList})
	if err != nil {
		return nil, err
	}
	d.noteRole(p, r.Role)
	return r.Devices, nil
}

// noteRole remembers that a peer said it only shares its own devices (a board
// paired before it could say so, for one), and takes back any access it was
// given to this node's, which it could never use.
func (d *Daemon) noteRole(peer config.Peer, role string) {
	if role != wire.RoleShares || peer.ShareOnly {
		return
	}
	err := d.Store.Update(func(cfg *config.Config) error {
		for i := range cfg.Peers {
			if p := &cfg.Peers[i]; p.FP == peer.FP {
				p.ShareOnly, p.Trusted, p.Reverse = true, false, false
			}
		}
		return nil
	})
	if err != nil {
		d.Log.Warn("could not save that a peer only shares devices", "peer", peer.Name, "err", err)
		return
	}
	if peer.Reverse {
		d.syncOffers()
	}
}

func (d *Daemon) attachOnce(ctx context.Context, peer, device string) (Attached, error) {
	a, _, err := d.attachFor(ctx, nil, peer, device)
	return a, err
}

// attachFor resolves device to a busid on peer and attaches it. self is the
// calling loop (nil outside a loop); it returns the busid attached.
func (d *Daemon) attachFor(ctx context.Context, self *attachLoop, peer, device string) (Attached, string, error) {
	// The list gives the busid for a key, and the mode (USB/IP or serial).
	// A busid needs no list; without one it is attached over USB/IP.
	busid, mode := device, ""
	devs, lerr := d.RemoteList(ctx, peer)
	byKey := strings.Contains(device, ":")
	want := d.wantedMode(peer, device)
	if (byKey || want != "") && lerr != nil {
		return nil, "", lerr
	}
	var dev *wire.RemoteDevice
	if lerr == nil {
		for i := range devs {
			if devs[i].Present && matchDevice(device, &devs[i]) {
				dev = &devs[i]
				busid, mode = dev.BusID, dev.Mode
				break
			}
		}
		if dev == nil && byKey {
			return nil, "", fmt.Errorf("%s does not currently share a device matching %s", peer, device)
		}
	}
	if other := d.heldByOtherLoop(self, peer, busid); other != "" {
		return nil, "", fmt.Errorf("this device is already attached from %s as %s", peer, other)
	}
	if want != "" && dev != nil {
		// Do not switch a device over that cannot be attached that way here.
		if m := d.AttachMissing(); m != "" && want == wire.ModeUSBIP {
			return nil, "", missingError(m)
		}
		if err := d.askMode(ctx, peer, dev, want); err != nil {
			return nil, "", err
		}
		mode = want
	}
	if mode == wire.ModeSerial {
		a, err := d.serialAttach(ctx, peer, device, busid)
		return a, busid, err
	}
	if m := d.AttachMissing(); m != "" {
		return nil, "", missingError(m)
	}
	c, _, err := d.dialPeer(ctx, peer)
	if err != nil {
		return nil, "", err
	}
	// A short minimum retransmit timeout, so a lost frame at the end of a
	// burst (an ESP32 board drops a few) is resent in tens of milliseconds,
	// not 200. Released when the attachment ends.
	releaseRTO := d.RTO.Apply(c, peer)
	if _, err := wire.RequestContext(ctx, c, wire.Hello{Op: wire.OpUsbip}); err != nil {
		releaseRTO()
		c.Close()
		return nil, "", err
	}
	// Abort the import handshake promptly if the attachment is cancelled.
	stop := context.AfterFunc(ctx, func() { c.Close() })
	a, err := d.Client.Attach(ctx, c, busid)
	stop()
	if err != nil {
		releaseRTO()
		return a, busid, err
	}
	go func() {
		<-a.Done()
		releaseRTO()
	}()
	return a, busid, err
}

// ---- operations used by the control API ----

// IssuePairCode creates a pairing code.
func (d *Daemon) IssuePairCode() (string, time.Time, error) { return d.codes.Issue() }

// Pair connects to addr and pairs using code. It returns the peer's name.
// The other node will trust us; we do not trust it automatically, unless
// reverse is set: then this node keeps connections open to the peer so the
// peer can use this node's shares without being able to reach it, and trusts
// it as if it had paired with a code from here.
func (d *Daemon) Pair(ctx context.Context, addr, code string, reverse bool) (string, error) {
	if pairing.Normalize(code) == "" {
		return "", errors.New("that does not look like a pairing code (expected XXXX-XXXX-XXXX)")
	}
	if _, _, err := net.SplitHostPort(addr); err != nil {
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
	r, err := wire.RequestContext(ctx, c, wire.Hello{Op: wire.OpPair, Name: me, Proof: pairing.ClientProof(code, serverFP, d.ID.FP)})
	if errors.Is(err, wire.ErrKeyRefused) {
		return "", errors.New("the other node is not accepting pairing now: show a new pairing code on it and try again (a code works once, for 10 minutes)")
	}
	if err != nil {
		return "", err
	}
	if !pairing.Equal(r.Proof, pairing.ServerProof(code, serverFP, d.ID.FP)) {
		return "", errors.New("server could not prove it knows the code: possible interception, not paired")
	}
	if !config.ValidName(r.Name) {
		return "", fmt.Errorf("server sent an invalid name %q", r.Name)
	}
	// A node that only shares cannot use ours: pair with it one way.
	shareOnly := r.Role == wire.RoleShares
	reverse = reverse && !shareOnly
	err = d.Store.Update(func(cfg *config.Config) error {
		if p, ok := cfg.PeerByName(r.Name); ok && p.FP != serverFP {
			return fmt.Errorf("a different node is already paired as %q (unpair it first)", r.Name)
		}
		for i := range cfg.Peers {
			if p := &cfg.Peers[i]; p.FP == serverFP {
				p.Name, p.Addr, p.ShareOnly = r.Name, addr, shareOnly
				if reverse {
					p.Reverse, p.Trusted = true, true
				}
				if shareOnly {
					p.Reverse, p.Trusted = false, false
				}
				return nil
			}
		}
		cfg.Peers = append(cfg.Peers, config.Peer{Name: r.Name, FP: serverFP, Addr: addr, Reverse: reverse, Trusted: reverse, ShareOnly: shareOnly})
		return nil
	})
	if err != nil {
		return "", err
	}
	d.Log.Info("paired", "peer", r.Name, "addr", addr, "fingerprint", identity.ShortFP(serverFP), "reverse", reverse)
	d.syncOffers()
	return r.Name, nil
}

// SetReverse turns reverse connect to a peer on or off. On keeps connections
// open to the peer so it can use this node's shares, and trusts it; off stops
// connecting out but leaves the trust (unpair to remove that).
func (d *Daemon) SetReverse(name string, on bool) error {
	err := d.Store.Update(func(cfg *config.Config) error {
		for i := range cfg.Peers {
			p := &cfg.Peers[i]
			if !strings.EqualFold(p.Name, name) {
				continue
			}
			if on && p.ShareOnly {
				return fmt.Errorf("%s only shares its own devices; it cannot use devices from other machines", p.Name)
			}
			if on && p.Addr == "" {
				return fmt.Errorf("no address for %s: this node can only connect out to a peer it paired with ('usbbridge pair HOST CODE --reverse')", p.Name)
			}
			p.Reverse = on
			if on {
				p.Trusted = true
			}
			return nil
		}
		return fmt.Errorf("no paired peer %q", name)
	})
	if err != nil {
		return err
	}
	d.syncOffers()
	return nil
}

// SetBothWays sets whether a peer this node paired with may use this node's
// devices in return. On is SetReverse on. Off also takes back the trust, which
// SetReverse leaves, and ends what the peer is using: after it, the peer can
// use only devices whose allow list names it.
func (d *Daemon) SetBothWays(name string, on bool) error {
	if on {
		return d.SetReverse(name, true)
	}
	err := d.Store.Update(func(cfg *config.Config) error {
		for i := range cfg.Peers {
			if p := &cfg.Peers[i]; strings.EqualFold(p.Name, name) {
				if p.Addr == "" {
					return fmt.Errorf("%s paired with this node to use its devices; unpair it to stop that", p.Name)
				}
				p.Reverse, p.Trusted = false, false
				return nil
			}
		}
		return fmt.Errorf("no paired peer %q", name)
	})
	if err != nil {
		return err
	}
	d.syncOffers()
	d.enforceSessions()
	return nil
}

// Unpair forgets a peer, removes it from allow lists, drops attachments to it
// and ends sessions it holds.
func (d *Daemon) Unpair(ctx context.Context, name string) error {
	var fp string
	err := d.Store.Update(func(cfg *config.Config) error {
		p, ok := cfg.PeerByName(name)
		if !ok {
			return fmt.Errorf("no paired peer %q", name)
		}
		fp = p.FP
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
		// A node paired later under the same name must not inherit access.
		for i := range cfg.Shares {
			allow := cfg.Shares[i].Allow[:0]
			for _, a := range cfg.Shares[i].Allow {
				if !strings.EqualFold(a, p.Name) {
					allow = append(allow, a)
				}
			}
			if len(allow) == 0 && len(cfg.Shares[i].Allow) > 0 {
				// The share was limited to this peer alone: keep it limited
				// (to nobody) rather than opening it to every trusted peer.
				allow = []string{"-"}
			}
			cfg.Shares[i].Allow = allow
		}
		return nil
	})
	if err != nil {
		return err
	}
	d.syncAttachments()
	d.syncOffers()
	d.dropStandby(fp)
	d.enforceSessions()
	return nil
}

// Share adds or updates a share and prepares the device. It returns the
// identifier stored for the share.
func (d *Daemon) Share(spec string, allow []string) (string, error) {
	return d.ShareMode(spec, allow, "", 0)
}

// ShareMode is Share with a mode: config.ModeUSBIP, config.ModeSerial, or ""
// to keep the mode an existing share has (USB/IP for a new one). baud is the
// rate plain socket clients get in serial mode (0 keeps the stored one).
// Changing the mode ends the sessions of the old one.
func (d *Daemon) ShareMode(spec string, allow []string, mode string, baud int) (string, error) {
	return d.ShareWith(spec, ShareOpts{Allow: allow, Mode: mode, Baud: baud})
}

// ShareOpts are the settings of a share.
type ShareOpts struct {
	Allow []string
	// KeepAllow leaves the allow list of an existing share as it is (Allow is
	// ignored), for changing the mode alone.
	KeepAllow bool
	// KeepBaud keeps the stored baud rate when the mode becomes USB/IP, so it
	// is still there when the device goes back to serial mode.
	KeepBaud bool
	Mode     string
	Baud     int
	// For is the fingerprint of the peer asking for the change ("" when it is
	// made on this node): it is refused while another peer uses the device.
	For string
}

// errUsedByOther refuses a change of mode asked for by a peer.
var errUsedByOther = errors.New("another node is using the device now")

// ShareWith is ShareMode with all the settings.
func (d *Daemon) ShareWith(spec string, o ShareOpts) (string, error) {
	allow, mode, baud := o.Allow, o.Mode, o.Baud
	if m := d.ShareMissing(); m != "" {
		return "", errors.New(m)
	}
	switch mode {
	case "", config.ModeUSBIP, config.ModeSerial:
	default:
		return "", fmt.Errorf("unknown share mode %q (use usbip or serial)", mode)
	}
	if baud < 0 || baud > 4000000 {
		return "", fmt.Errorf("baud rate %d out of range", baud)
	}
	if _, ok := d.Host.(SerialHost); !ok && mode == config.ModeSerial {
		return "", errors.New("serial mode is not supported on this computer")
	}
	d.shareMu.Lock()
	defer d.shareMu.Unlock()
	if d.baseCtx().Err() != nil {
		// Stopping: releaseBound may already have run and would not undo a new bind.
		return "", errors.New("usb-bridge is stopping")
	}
	spec = strings.TrimSpace(spec)
	devs, err := d.Host.Devices()
	if err != nil {
		return "", err
	}
	var hit *HostDevice
	for i := range devs {
		if matchDevice(spec, &devs[i].RemoteDevice) {
			if hit != nil {
				return "", fmt.Errorf("%q matches more than one device; use the busid or the full key with serial", spec)
			}
			hit = &devs[i]
		}
	}
	if hit == nil {
		return "", fmt.Errorf("no local device matches %q (see 'usbbridge local')", spec)
	}
	if o.For != "" && d.heldByOther(hit.BusID, o.For) {
		return "", errUsedByOther
	}
	if mode == config.ModeSerial {
		// Do not take a device away from USB/IP to share a serial port it
		// does not have. One bound to usbip-host has no port to look for, so
		// only a device that does not look like an adapter is refused.
		if sh, ok := d.Host.(SerialHost); ok {
			if _, err := sh.SerialName(*hit); err != nil && !errors.Is(err, errPortRemembered) && !SerialLikely(hit.VID, hit.Class) {
				return "", fmt.Errorf("%q does not look like a USB serial adapter and has no serial port on this computer, so it can only be shared over USB/IP", spec)
			}
		}
	}
	// Store the stable key (vid:pid:serial) so the share follows the device
	// across ports. Without a serial a vid:pid key would capture every
	// identical device, so pin the share to the port instead.
	id := hit.Key
	if hit.Serial == "" {
		id = hit.BusID
	}
	prevMode, newMode := "", mode
	err = d.Store.Update(func(cfg *config.Config) error {
		for i := range cfg.Shares {
			sh := &cfg.Shares[i]
			if sh.Device == id || matchDevice(sh.Device, &hit.RemoteDevice) {
				prevMode = sh.Mode
				if mode == "" {
					newMode = sh.Mode
				}
				sh.Device = id
				if !o.KeepAllow {
					sh.Allow = allow
				}
				sh.Mode = storedMode(newMode)
				if sh.Mode == "" {
					if !o.KeepBaud {
						sh.Baud = 0
					}
				} else if baud != 0 {
					sh.Baud = baud
				}
				return nil
			}
		}
		sh := config.Share{Device: id, Allow: allow, Mode: storedMode(newMode)}
		if sh.Serial() {
			sh.Baud = baud
		}
		cfg.Shares = append(cfg.Shares, sh)
		return nil
	})
	if err != nil {
		return "", err
	}
	if newMode == config.ModeSerial {
		// The serial driver must have the device, not the export driver.
		if prevMode != config.ModeSerial {
			d.cancelSessions(hit.BusID)
		}
		if isBoundForExport(hit.Driver) {
			// The share is saved, so a failure is not reported as a failed
			// share: the reconcile loop keeps trying to release the device.
			if err := d.Host.Release(hit.BusID); err != nil {
				d.Log.Warn("could not release a device shared in serial mode yet; will retry", "busid", hit.BusID, "err", err)
			}
		}
		delete(d.bound, hit.BusID)
		go d.enforceSessions()
		return id, nil
	}
	if prevMode == config.ModeSerial {
		d.cancelSessions(hit.BusID)
	}
	if err := d.Host.Prepare(hit.BusID); err != nil {
		return id, err
	}
	d.bound[hit.BusID] = true
	go d.enforceSessions() // an allow list may have shrunk
	return id, nil
}

// Unshare removes the share for a device (given as the stored identifier, a
// busid or a key), ends its sessions and gives the device back.
func (d *Daemon) Unshare(spec string) error {
	if d.Host == nil {
		return errors.New("sharing is not supported on this platform")
	}
	d.shareMu.Lock()
	defer d.shareMu.Unlock()
	spec = strings.TrimSpace(spec)
	devs, _ := d.Host.Devices()
	// Devices the user means: those matching the spec directly.
	var targets []*HostDevice
	for i := range devs {
		if matchDevice(spec, &devs[i].RemoteDevice) {
			targets = append(targets, &devs[i])
		}
	}
	removed := 0
	err := d.Store.Update(func(cfg *config.Config) error {
		keep := cfg.Shares[:0]
		for _, sh := range cfg.Shares {
			drop := sh.Device == spec
			for _, t := range targets {
				if matchDevice(sh.Device, &t.RemoteDevice) {
					drop = true
				}
			}
			if drop {
				removed++
				continue
			}
			keep = append(keep, sh)
		}
		cfg.Shares = keep
		if removed == 0 {
			return fmt.Errorf("%q is not shared", spec)
		}
		return nil
	})
	if err != nil {
		return err
	}
	// Release devices that this daemon bound and that are no longer shared.
	// A device bound by something else (usbipd for WSL, the stock usbip
	// tools) is left alone.
	cfg := d.Store.Get()
	var errs []error
	for i := range devs {
		dev := &devs[i]
		if !d.bound[dev.BusID] {
			// Not bound by us, but a session in serial mode may be open.
			if d.sessionIsSerial(dev.BusID) && !shareMatches(cfg.Shares, &dev.RemoteDevice) {
				d.cancelSessions(dev.BusID)
			}
			continue
		}
		still := shareMatches(cfg.Shares, &dev.RemoteDevice)
		if still {
			continue
		}
		d.cancelSessions(dev.BusID)
		if err := d.Host.Release(dev.BusID); err != nil {
			errs = append(errs, err) // keep it in d.bound: reconcile retries
			continue
		}
		delete(d.bound, dev.BusID)
	}
	return errors.Join(errs...)
}

func (d *Daemon) cancelSessions(busid string) {
	d.mu.Lock()
	defer d.mu.Unlock()
	for s := range d.sessions {
		if s.busid == busid {
			s.cancel()
		}
	}
}

// AddAttachment records a wanted attachment and starts it.
func (d *Daemon) AddAttachment(peer, device string) error {
	return d.AddAttachmentListen(peer, device, "")
}

// AddAttachmentListen is AddAttachment with the local address a device in
// serial mode is offered on ("" picks one).
func (d *Daemon) AddAttachmentListen(peer, device, listen string) error {
	return d.AddAttachmentMode(peer, device, listen, "")
}

// AddAttachmentMode is AddAttachmentListen with the mode wanted:
// config.ModeUSBIP, config.ModeSerial, or "" to take the device as offered.
func (d *Daemon) AddAttachmentMode(peer, device, listen, mode string) error {
	switch mode {
	case "", config.ModeUSBIP, config.ModeSerial:
	default:
		return fmt.Errorf("unknown mode %q (use usbip or serial)", mode)
	}
	if listen != "" && mode == config.ModeUSBIP {
		return errors.New("a listen address only applies to a device attached as a serial port")
	}
	if m := d.AttachMissing(); m != "" && mode != config.ModeSerial && !(mode == "" && d.offeredAsSerial(peer, device)) {
		return errors.New(m)
	}
	if listen != "" {
		if _, _, err := net.SplitHostPort(listen); err != nil {
			return fmt.Errorf("listen address %q: expected HOST:PORT, e.g. 127.0.0.1:7000", listen)
		}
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
		cfg.Attach = append(cfg.Attach, config.Attachment{Peer: p.Name, Device: device, Listen: listen, Mode: mode})
		return nil
	})
	if err != nil {
		return err
	}
	d.syncAttachments()
	return nil
}

// RemoveAttachment detaches and forgets an attachment.
func (d *Daemon) RemoveAttachment(peer, device string) error {
	err := d.Store.Update(func(cfg *config.Config) error {
		found := false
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
	d.syncAttachments()
	return nil
}

// SessionStatus describes an export in progress.
type SessionStatus struct {
	Peer    string    `json:"peer"`
	BusID   string    `json:"busid"`
	Started time.Time `json:"started"`
	// Serial: the session carries a serial port, not USB/IP.
	Serial bool `json:"serial,omitempty"`
}

// Sessions lists exports in progress.
func (d *Daemon) Sessions() []SessionStatus {
	d.mu.Lock()
	defer d.mu.Unlock()
	var out []SessionStatus
	for s := range d.sessions {
		out = append(out, SessionStatus{Peer: s.peer, BusID: s.busid, Started: s.started, Serial: s.serial})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].BusID < out[j].BusID })
	return out
}
