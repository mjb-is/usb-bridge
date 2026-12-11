// Package rto shortens TCP's minimum retransmission timeout for the
// connections this node uses to reach a peer.
//
// Why: an ESP32 board drops a small share of the frames it receives while a
// stream such as USB audio runs. Linux resends, but a lost frame at the end of
// a burst has no later frame to trigger a fast retransmit, so the sender waits
// for the retransmission timer, which never fires sooner than 200 ms. For USB
// audio that is an audible gap. A minimum of 20 ms on the link to the board
// cut the worst gap to about 40 ms. The default is 60 ms: board firmware sends
// its delayed ACKs within 50 ms, and a lower minimum resends to a board that is
// only slow to ACK.
//
// Two ways, tried in this order on Linux:
//
//  1. The socket option TCP_RTO_MIN_US (Linux 6.15 and later), set on the
//     connection itself.
//  2. On an older kernel, a /32 host route to the peer with the rto_min route
//     metric, the same as `ip route add PEER/32 dev ETH rto_min lock 60ms`. The
//     route copies the interface and gateway the kernel already uses for the
//     peer, so nothing is routed differently. It is added when the first
//     connection to the peer starts and removed when the last one ends. Routes
//     are marked with a routing protocol number of their own and recorded in a
//     state file, and only those are ever deleted.
//
// Other platforms do nothing; see docs/windows-tcp-rto.md.
package rto

import (
	"encoding/json"
	"errors"
	"log/slog"
	"net"
	"net/netip"
	"os"
	"sync"
	"time"
)

// DefaultMin is the minimum retransmission timeout used unless configured.
const DefaultMin = 60 * time.Millisecond

// MaxMin is the largest setting: the kernel's own default is 200 ms.
const MaxMin = 200 * time.Millisecond

// Protocol is the routing protocol number (rtm_protocol) written on routes
// this package adds, so they can be told from any other route. Numbers below
// 256 that the kernel and iproute2 do not use for anything are free for local
// use; 201 is not named in /etc/iproute2/rt_protos.
const Protocol = 201

// ErrUnsupported means the kernel has no such socket option or route metric.
var ErrUnsupported = errors.New("not supported by this kernel")

// Route is a route as far as this package needs to know it.
type Route struct {
	Dst       netip.Addr
	PrefixLen int
	Table     int
	Proto     int
	Oif       int
	Gateway   netip.Addr // invalid when the destination is on the link
	Prefsrc   netip.Addr // the source address route get chose, if any
}

// Kernel is the operating system side. The real one is in rto_linux.go; tests
// use a fake, so none of the bookkeeping needs root.
type Kernel interface {
	// SetSocketMin sets the minimum retransmission timeout of one connection.
	// It returns an error wrapping ErrUnsupported when the kernel lacks the
	// socket option.
	SetSocketMin(c net.Conn, min time.Duration) error
	// Routes lists the IPv4 routes in the main table.
	Routes() ([]Route, error)
	// Lookup returns the route the kernel would use to reach dst.
	Lookup(dst netip.Addr) (Route, error)
	// AddHostRoute adds a /32 route to dst by the interface and gateway of via,
	// marked with Protocol, with the given minimum retransmission timeout.
	AddHostRoute(dst netip.Addr, via Route, min time.Duration) error
	// DelHostRoute removes the /32 route to dst that carries Protocol.
	DelHostRoute(dst netip.Addr) error
	// Root reports whether the process may change routes.
	Root() bool
}

// Options configure a Manager.
type Options struct {
	// Min is the minimum retransmission timeout. Zero or less turns the
	// feature off.
	Min time.Duration
	// StatePath is the file recording routes this node added. Empty keeps no
	// record (tests only).
	StatePath string
	Log       *slog.Logger
}

// Manager applies the shorter timeout to connections and keeps the routes
// that the fallback needs. A nil *Manager does nothing.
type Manager struct {
	k   Kernel
	min time.Duration
	log *slog.Logger
	sp  string

	mu       sync.Mutex
	routes   map[netip.Addr]int // routes we added, with the number of users
	noted    map[netip.Addr]bool
	sockGone bool // the socket option is known not to exist here
	rootNote bool
}

// New returns a manager, or nil when o.Min is not positive.
func New(k Kernel, o Options) *Manager {
	if o.Min <= 0 || k == nil {
		return nil
	}
	if o.Log == nil {
		o.Log = slog.Default()
	}
	return &Manager{k: k, min: o.Min, log: o.Log, sp: o.StatePath,
		routes: map[netip.Addr]int{}, noted: map[netip.Addr]bool{}}
}

func noop() {}

// Apply shortens the minimum retransmission timeout for c, a connection to
// peer, and returns a function to call when the connection is finished with.
func (m *Manager) Apply(c net.Conn, peer string) func() {
	if m == nil || c == nil {
		return noop
	}
	remote := ""
	if a := c.RemoteAddr(); a != nil {
		remote = a.String()
	}
	m.mu.Lock()
	tried := !m.sockGone
	m.mu.Unlock()
	if tried {
		err := m.k.SetSocketMin(c, m.min)
		if err == nil {
			m.log.Info("tcp minimum retransmit timeout set", "method", "socket option", "peer", peer, "addr", remote, "rto_min", m.min)
			return noop
		}
		if errors.Is(err, ErrUnsupported) {
			m.mu.Lock()
			first := !m.sockGone
			m.sockGone = true
			m.mu.Unlock()
			if first {
				m.log.Info("tcp socket option for the minimum retransmit timeout is not in this kernel (needs 6.15); using a host route instead")
			}
		} else {
			m.log.Warn("tcp minimum retransmit timeout: socket option failed", "peer", peer, "addr", remote, "err", err)
		}
	}
	return m.viaRoute(peer, remote)
}

func (m *Manager) viaRoute(peer, remote string) func() {
	ap, err := netip.ParseAddrPort(remote)
	if err != nil {
		return noop
	}
	a := ap.Addr().Unmap()
	if !a.Is4() || a.IsLoopback() || !(a.IsPrivate() || a.IsLinkLocalUnicast()) {
		// Only a peer on the local network has this problem, and the route is
		// IPv4 only; a peer across the internet keeps the default.
		return noop
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if !m.k.Root() {
		if !m.rootNote {
			m.rootNote = true
			m.log.Warn("tcp minimum retransmit timeout: not running as root, cannot add a host route; skipping")
		}
		return noop
	}
	if n := m.routes[a]; n > 0 {
		m.routes[a] = n + 1
		return m.releaser(a, peer)
	}
	all, err := m.k.Routes()
	if err != nil {
		m.log.Warn("tcp minimum retransmit timeout: cannot list routes", "peer", peer, "addr", a, "err", err)
		return noop
	}
	for _, r := range all {
		if r.PrefixLen == 32 && r.Dst == a {
			if !m.noted[a] {
				m.noted[a] = true
				m.log.Info("tcp minimum retransmit timeout: a host route to this peer exists already, leaving it as it is", "peer", peer, "addr", a)
			}
			return noop
		}
	}
	via, err := m.k.Lookup(a)
	if err != nil {
		m.log.Warn("tcp minimum retransmit timeout: no route to peer", "peer", peer, "addr", a, "err", err)
		return noop
	}
	if via.Oif == 0 || via.Table != tableMain {
		m.log.Warn("tcp minimum retransmit timeout: the route to this peer is not in the main table, leaving it", "peer", peer, "addr", a)
		return noop
	}
	// Record first, add second: a crash in between leaves a record of a route
	// that is not there, which is harmless, never a route nobody knows of.
	if err := m.saveLocked(a, true); err != nil {
		m.log.Warn("tcp minimum retransmit timeout: cannot write the state file, not adding a route", "peer", peer, "err", err)
		return noop
	}
	if err := m.k.AddHostRoute(a, via, m.min); err != nil {
		m.saveLocked(a, false)
		if errors.Is(err, ErrUnsupported) {
			m.log.Warn("tcp minimum retransmit timeout: this kernel does not support the rto_min route metric", "peer", peer, "addr", a)
		} else {
			m.log.Warn("tcp minimum retransmit timeout: adding the host route failed", "peer", peer, "addr", a, "err", err)
		}
		return noop
	}
	m.routes[a] = 1
	m.log.Info("tcp minimum retransmit timeout set", "method", "host route", "peer", peer, "addr", a, "rto_min", m.min,
		"oif", via.Oif, "gateway", gwText(via.Gateway))
	return m.releaser(a, peer)
}

const tableMain = 254

func gwText(g netip.Addr) string {
	if !g.IsValid() {
		return "none"
	}
	return g.String()
}

func (m *Manager) releaser(a netip.Addr, peer string) func() {
	var once sync.Once
	return func() {
		once.Do(func() {
			m.mu.Lock()
			defer m.mu.Unlock()
			n := m.routes[a] - 1
			if n > 0 {
				m.routes[a] = n
				return
			}
			delete(m.routes, a)
			m.removeLocked(a, peer)
		})
	}
}

func (m *Manager) removeLocked(a netip.Addr, peer string) {
	if err := m.k.DelHostRoute(a); err != nil && !errors.Is(err, os.ErrNotExist) {
		m.log.Warn("tcp minimum retransmit timeout: removing the host route failed", "peer", peer, "addr", a, "err", err)
		return // keep the record, so the next start tries again
	}
	m.saveLocked(a, false)
	m.log.Info("tcp minimum retransmit timeout: host route removed", "peer", peer, "addr", a)
}

// Cleanup removes routes an earlier run recorded and did not remove (a crash,
// a kill). It deletes only routes in the state file, and only if they carry
// Protocol.
func (m *Manager) Cleanup() {
	if m == nil {
		return
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	recs := m.loadLocked()
	if len(recs) == 0 {
		return
	}
	if !m.k.Root() {
		m.log.Warn("tcp minimum retransmit timeout: not running as root, cannot remove host routes recorded by an earlier run")
		return
	}
	for _, a := range recs {
		if m.routes[a] > 0 {
			continue
		}
		m.removeLocked(a, "")
	}
}

// Close removes every route this manager added.
func (m *Manager) Close() {
	if m == nil {
		return
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	for a := range m.routes {
		delete(m.routes, a)
		m.removeLocked(a, "")
	}
}

// ---- state file ----

type stateFile struct {
	Routes []string `json:"routes"`
}

func (m *Manager) loadLocked() []netip.Addr {
	if m.sp == "" {
		return nil
	}
	b, err := os.ReadFile(m.sp)
	if err != nil {
		return nil
	}
	var s stateFile
	if json.Unmarshal(b, &s) != nil {
		return nil
	}
	var out []netip.Addr
	for _, t := range s.Routes {
		if a, err := netip.ParseAddr(t); err == nil && a.Is4() {
			out = append(out, a)
		}
	}
	return out
}

func (m *Manager) saveLocked(a netip.Addr, add bool) error {
	if m.sp == "" {
		return nil
	}
	cur := m.loadLocked()
	var next []string
	for _, c := range cur {
		if c != a {
			next = append(next, c.String())
		}
	}
	if add {
		next = append(next, a.String())
	}
	if len(next) == 0 {
		err := os.Remove(m.sp)
		if errors.Is(err, os.ErrNotExist) {
			return nil
		}
		return err
	}
	b, _ := json.Marshal(stateFile{Routes: next})
	tmp := m.sp + ".tmp"
	if err := os.WriteFile(tmp, append(b, '\n'), 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, m.sp)
}

// StateName is the file name of the state file inside a node's directory.
const StateName = "rto-routes.json"
