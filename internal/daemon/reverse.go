package daemon

// Reverse connect: a node that cannot accept connections (behind NAT, on a
// mobile network) keeps a few TLS connections open to a peer it can reach.
// The peer uses those connections exactly as if it had dialled: it sends an
// ordinary request (list or usbip) and the offering node serves it. Only the
// direction of the TCP and TLS setup changes; the requests, the checks and
// the USB/IP traffic are the same as for a normal connection.
//
// Offering side: one offerLoop per peer with Reverse set, each running
// standbySlots goroutines that keep one idle connection open apiece. When a
// request arrives on an idle connection, it is served and a new idle
// connection is opened.
//
// Receiving side: idle connections wait in d.standby. A goroutine reads from
// each one so a dead connection is noticed and dropped; taking a connection
// stops that read with a deadline and hands the connection to the caller.

import (
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"net"
	"sort"
	"sync"
	"sync/atomic"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

const (
	// standbySlots is how many idle connections an offering node keeps open
	// to each peer. Attaching by key needs two in quick succession (list,
	// then usbip); a used one is replaced at once.
	standbySlots = 2
	// maxStandbyPerPeer and maxStandby bound idle connections we hold.
	maxStandbyPerPeer = 4
	maxStandby        = 64
)

// standbyWait is how long a request to a peer without an address waits for
// one of its connections to arrive. A variable so tests can shorten it.
var standbyWait = 10 * time.Second

// ---- receiving side ----

type standby struct {
	c      *tls.Conn
	fp     string
	uses   bool      // the peer said it can use devices too
	taken  bool      // guarded by Daemon.mu
	handed chan bool // the watcher's verdict once taken: true if usable
}

// holdStandby keeps an offered connection until it is taken (it returns true:
// the taker owns the connection now) or it dies (false: the caller closes it).
func (d *Daemon) holdStandby(ctx context.Context, c *tls.Conn, peer config.Peer, uses bool, remote string, reply func(wire.Reply) error) bool {
	d.mu.Lock()
	total := 0
	for fp, l := range d.standby {
		if fp != peer.FP {
			total += len(l)
		}
	}
	d.mu.Unlock()
	if total >= maxStandby {
		reply(wire.Reply{Err: "too many waiting connections"})
		return false
	}
	if err := reply(wire.Reply{OK: true}); err != nil {
		return false
	}
	// From here on nothing may change the read deadline except a taker.
	c.SetDeadline(time.Time{})
	s := &standby{c: c, fp: peer.FP, uses: uses, handed: make(chan bool, 1)}
	d.mu.Lock()
	d.standby[peer.FP] = append(d.standby[peer.FP], s)
	// A peer over its limit is usually one whose earlier connections died
	// unnoticed (a mobile link dropped): make room by closing its oldest.
	var evict []*standby
	for l := d.standby[peer.FP]; len(l) > maxStandbyPerPeer; l = d.standby[peer.FP] {
		evict = append(evict, l[0])
		d.removeStandbyLocked(l[0])
	}
	d.mu.Unlock()
	for _, e := range evict {
		e.c.Close()
	}
	d.Log.Debug("reverse connection waiting", "peer", peer.Name, "remote", remote)

	stop := context.AfterFunc(ctx, func() { c.Close() })
	// The peer sends nothing on an idle connection, so this read only
	// returns when the connection dies or a taker sets a deadline.
	var b [1]byte
	_, err := c.Read(b[:])
	d.mu.Lock()
	taken := s.taken
	if !taken {
		d.removeStandbyLocked(s)
	}
	d.mu.Unlock()
	if !taken {
		stop()
		d.Log.Debug("reverse connection closed", "peer", peer.Name, "err", errText(err))
		return false
	}
	var ne net.Error
	ok := errors.As(err, &ne) && ne.Timeout() && stop()
	s.handed <- ok
	return ok
}

func (d *Daemon) removeStandbyLocked(s *standby) {
	l := d.standby[s.fp]
	for i := range l {
		if l[i] == s {
			l = append(l[:i], l[i+1:]...)
			break
		}
	}
	if len(l) == 0 {
		delete(d.standby, s.fp)
	} else {
		d.standby[s.fp] = l
	}
}

// takeStandby returns an idle connection from the peer with fingerprint fp,
// or nil when there is none.
func (d *Daemon) takeStandby(fp string) *tls.Conn {
	for {
		d.mu.Lock()
		l := d.standby[fp]
		if len(l) == 0 {
			d.mu.Unlock()
			return nil
		}
		// Newest first: the oldest is the likeliest to have died unnoticed.
		s := l[len(l)-1]
		d.removeStandbyLocked(s)
		s.taken = true
		d.mu.Unlock()
		s.c.SetReadDeadline(time.Unix(1, 0))
		if <-s.handed {
			s.c.SetReadDeadline(time.Time{})
			return s.c
		}
	}
}

// dropStandby closes every idle connection from the peer with fingerprint fp.
func (d *Daemon) dropStandby(fp string) {
	d.mu.Lock()
	l := d.standby[fp]
	delete(d.standby, fp)
	d.mu.Unlock()
	for _, s := range l {
		s.c.Close()
	}
}

// ---- offering side ----

type offerLoop struct {
	peer   string
	fp     string
	addr   string
	cancel context.CancelFunc
	wg     sync.WaitGroup
	idle   atomic.Int32

	mu      sync.Mutex
	lastErr string
}

func (o *offerLoop) stop() {
	o.cancel()
	o.wg.Wait()
}

func (o *offerLoop) setErr(s string) {
	o.mu.Lock()
	o.lastErr = s
	o.mu.Unlock()
}

// syncOffers starts reverse connect loops for peers with Reverse set and
// stops the rest. It does nothing before Run.
func (d *Daemon) syncOffers() {
	d.syncMu.Lock()
	defer d.syncMu.Unlock()
	d.mu.Lock()
	ctx := d.runCtx
	d.mu.Unlock()
	if ctx == nil || ctx.Err() != nil {
		return
	}
	cfg := d.Store.Get()
	want := map[string]config.Peer{}
	if d.Host != nil {
		for _, p := range cfg.Peers {
			if p.Reverse && p.Addr != "" {
				want[p.FP+"|"+p.Addr] = p
			}
		}
	}
	d.mu.Lock()
	var stops []*offerLoop
	for k, o := range d.offers {
		if _, ok := want[k]; !ok {
			stops = append(stops, o)
			delete(d.offers, k)
		}
	}
	for k, p := range want {
		if o, ok := d.offers[k]; ok {
			o.peer = p.Name // a rename keeps the loop
			continue
		}
		lctx, cancel := context.WithCancel(ctx)
		o := &offerLoop{peer: p.Name, fp: p.FP, addr: p.Addr, cancel: cancel}
		d.offers[k] = o
		for i := 0; i < standbySlots; i++ {
			o.wg.Add(1)
			go d.runOfferSlot(lctx, o)
		}
		d.Log.Info("reverse connect on", "peer", p.Name, "addr", p.Addr)
	}
	d.mu.Unlock()
	for _, o := range stops {
		o.stop()
		d.Log.Info("reverse connect off", "peer", o.peer)
	}
}

func (d *Daemon) runOfferSlot(ctx context.Context, o *offerLoop) {
	defer o.wg.Done()
	fail := 0
	for ctx.Err() == nil {
		err := d.offerOnce(ctx, o)
		if ctx.Err() != nil {
			return
		}
		if err == nil {
			fail = 0
			continue
		}
		o.setErr(err.Error())
		if fail < 3 || fail%10 == 0 {
			d.Log.Warn("reverse connect", "peer", o.peer, "addr", o.addr, "err", err)
		}
		wait := backoff[min(fail, len(backoff)-1)]
		if errors.Is(err, wire.ErrKeyRefused) {
			// The peer no longer accepts this node's key: retrying quickly
			// changes nothing and would get this address blocked there,
			// which would hide the clear error behind a dropped connection.
			wait = backoff[len(backoff)-1]
		}
		fail++
		select {
		case <-ctx.Done():
		case <-time.After(wait):
		}
	}
}

// offerOnce opens one connection to the peer, waits for a request on it and
// starts serving it. It returns nil once a request has arrived.
func (d *Daemon) offerOnce(ctx context.Context, o *offerLoop) error {
	c, err := wire.Dial(ctx, o.addr, wire.ClientTLS(d.ID, o.fp))
	if err != nil {
		return err
	}
	hello := wire.Hello{Op: wire.OpOffer}
	if d.Client != nil {
		hello.Role = wire.RoleUses
	}
	if _, err := wire.RequestContext(ctx, c, hello); err != nil {
		c.Close()
		return err
	}
	o.setErr("")
	o.idle.Add(1)
	stop := context.AfterFunc(ctx, func() { c.Close() })
	var h wire.Hello
	err = wire.ReadLine(c, &h)
	o.idle.Add(-1)
	if !stop() {
		c.Close()
		return ctx.Err()
	}
	if err != nil {
		c.Close()
		return fmt.Errorf("waiting connection lost: %w", err)
	}
	go d.serveReverse(c, o.fp, h)
	return nil
}

// serveReverse answers a request the peer sent on a connection we opened.
// Sessions hang off the daemon, not the offer loop: turning reverse connect
// off stops new connections but does not cut a device in use.
func (d *Daemon) serveReverse(c *tls.Conn, fp string, h wire.Hello) {
	defer c.Close()
	cfg := d.Store.Get()
	reply := func(r wire.Reply) error {
		r.Name = cfg.Name
		return wire.WriteLine(c, r)
	}
	c.SetDeadline(time.Now().Add(30 * time.Second))
	peer, ok := cfg.PeerByFP(fp)
	if !ok || !peer.Reverse {
		reply(wire.Reply{Err: "this node no longer offers devices to you"})
		return
	}
	if h.V != wire.ProtocolVersion {
		reply(wire.Reply{Err: fmt.Sprintf("unsupported protocol version %d", h.V)})
		return
	}
	d.serveOp(d.baseCtx(), c, h, peer, c.RemoteAddr().String(), reply, func() {})
}

// ---- status ----

// LinkStatus describes reverse connect with one peer.
type LinkStatus struct {
	Peer string `json:"peer"`
	// Direction is "out" when this node connects to the peer, "in" when the
	// peer connects to this node.
	Direction string `json:"direction"`
	Waiting   int    `json:"waiting"` // idle connections open now
	LastErr   string `json:"last_error,omitempty"`
	// Uses ("in" only): the peer said it can use devices too, so it is not a
	// board that only shares.
	Uses bool `json:"uses,omitempty"`
}

// Links reports reverse connections in both directions.
func (d *Daemon) Links() []LinkStatus {
	cfg := d.Store.Get()
	d.mu.Lock()
	var out []LinkStatus
	for _, o := range d.offers {
		o.mu.Lock()
		ls := LinkStatus{Peer: o.peer, Direction: "out", Waiting: int(o.idle.Load()), LastErr: o.lastErr}
		o.mu.Unlock()
		if ls.Waiting > 0 {
			ls.LastErr = ""
		}
		out = append(out, ls)
	}
	for fp, l := range d.standby {
		if p, ok := cfg.PeerByFP(fp); ok {
			out = append(out, LinkStatus{Peer: p.Name, Direction: "in", Waiting: len(l), Uses: len(l) > 0 && l[len(l)-1].uses})
		}
	}
	d.mu.Unlock()
	sort.Slice(out, func(i, j int) bool {
		if out[i].Peer != out[j].Peer {
			return out[i].Peer < out[j].Peer
		}
		return out[i].Direction < out[j].Direction
	})
	return out
}
