package daemon

import (
	"errors"
	"io"
	"log/slog"
	"net"
	"sync"
	"time"
)

// Paired only listener: the TLS handshake finishes only for keys of paired
// nodes, and for new keys only while a pairing code is active (the pairing
// window). Everything else gets a bad_certificate alert before any
// application data is read.
//
// Addresses that keep presenting unknown keys are then refused before TLS
// starts (no key exchange, no signature), and refusals are summarised in the
// log at most once a minute, so neither the CPU nor the log can be flooded
// from outside.

const (
	// refuseWindow and refuseBurst: this many refused handshakes from one
	// address within the window block that address for a while.
	refuseWindow = time.Minute
	refuseBurst  = 5
	// blockFirst is the first block; each new block for the same address
	// doubles it up to blockMax.
	blockFirst = time.Minute
	blockMax   = 15 * time.Minute
	// goodFor: an address where a paired node authenticated is never blocked
	// for this long afterwards (a paired node behind the same NAT as a
	// misbehaving one keeps working).
	goodFor = 24 * time.Hour
	// maxTracked bounds the memory used by the tracker.
	maxTracked = 4096
	// logEvery is the shortest gap between two refusal summaries in the log.
	logEvery = time.Minute
	// blockedPass: a blocked address still gets one handshake this often.
	blockedPass = 10 * time.Second
)

// lingerClose ends a refused connection so the client reads the TLS alert.
// The client's Finished and first request line are still unread here, and
// closing a socket with unread data sends a TCP reset, which on Windows makes
// the client drop the alert and report "connection forcibly closed" instead.
// So shut down our side and read what is left (at most 64 KiB, 1 second).
func lingerClose(c net.Conn) {
	if tc, ok := c.(*net.TCPConn); ok {
		tc.CloseWrite()
		c.SetReadDeadline(time.Now().Add(time.Second))
		io.Copy(io.Discard, io.LimitReader(c, 64<<10))
	}
	c.Close()
}

// limitedLog logs a warning of one kind at most once every logGap; the
// rest go to the debug log with a count, so peers that have not proved who
// they are cannot flood the log.
type limitedLog struct {
	mu     sync.Mutex
	last   map[string]time.Time
	missed map[string]int
}

const logGap = 10 * time.Second

func (l *limitedLog) warn(log *slog.Logger, kind, msg string, args ...any) {
	l.mu.Lock()
	if l.last == nil {
		l.last, l.missed = map[string]time.Time{}, map[string]int{}
	}
	now := time.Now()
	if now.Sub(l.last[kind]) < logGap {
		l.missed[kind]++
		l.mu.Unlock()
		log.Debug(msg, args...)
		return
	}
	missed := l.missed[kind]
	l.last[kind], l.missed[kind] = now, 0
	l.mu.Unlock()
	if missed > 0 {
		args = append(args, "similar_not_logged", missed)
	}
	log.Warn(msg, args...)
}

// errNotPaired is what the gate returns (only the local log could ever show it;
// the other side sees a TLS alert).
var errNotPaired = errors.New("key not paired and no pairing code active")

type refusalRec struct {
	start   time.Time // start of the current counting window
	count   int       // refusals in the window
	until   time.Time // blocked until
	strikes int       // blocks so far, for the doubling
	last    time.Time
	pass    time.Time // last connection let through while blocked
}

// refusals tracks refused handshakes per address.
type refusals struct {
	mu   sync.Mutex
	now  func() time.Time
	ip   map[string]*refusalRec
	good map[string]time.Time

	total, blockedConns uint64 // since start, for status

	// Pending log summary.
	pendRefused, pendBlocked int
	pendAddrs                map[string]bool
	lastLog                  time.Time
}

func newRefusals() *refusals {
	return &refusals{now: time.Now, ip: map[string]*refusalRec{}, good: map[string]time.Time{}, pendAddrs: map[string]bool{}}
}

// addrKey groups addresses the way one user holds them: an IPv4 address as
// is, an IPv6 address by its /64 (one host usually has a whole /64).
func addrKey(ip string) string {
	a := net.ParseIP(ip)
	if a == nil || a.To4() != nil {
		return ip
	}
	return a.Mask(net.CIDRMask(64, 128)).String() + "/64"
}

// blocked reports whether connections from ip should be closed before TLS.
// A blocked address still gets one handshake every blockedPass, so a paired
// node that shares the address (mobile carrier NAT) gets in within seconds
// and lifts the block by authenticating.
func (r *refusals) blocked(ip string) bool {
	ip = addrKey(ip)
	r.mu.Lock()
	defer r.mu.Unlock()
	now := r.now()
	if t, ok := r.good[ip]; ok && now.Sub(t) < goodFor {
		return false
	}
	rec := r.ip[ip]
	if rec == nil || !now.Before(rec.until) {
		return false
	}
	if now.Sub(rec.pass) >= blockedPass {
		rec.pass = now
		return false
	}
	r.blockedConns++
	r.pendBlocked++
	r.addPendAddr(ip)
	return true
}

// refused records one refused handshake from ip. It returns true when the
// address has just been blocked.
func (r *refusals) refused(ip string) bool {
	ip = addrKey(ip)
	r.mu.Lock()
	defer r.mu.Unlock()
	now := r.now()
	r.total++
	r.pendRefused++
	r.addPendAddr(ip)
	rec := r.ip[ip]
	if rec == nil {
		r.makeRoom(now)
		rec = &refusalRec{start: now}
		r.ip[ip] = rec
	}
	rec.last = now
	if now.Sub(rec.start) > refuseWindow {
		rec.start, rec.count = now, 0
	}
	rec.count++
	if rec.count < refuseBurst {
		return false
	}
	if t, ok := r.good[ip]; ok && now.Sub(t) < goodFor {
		return false
	}
	d := blockFirst << min(rec.strikes, 4)
	if d > blockMax {
		d = blockMax
	}
	rec.strikes++
	rec.until = now.Add(d)
	rec.start, rec.count = now, 0
	return true
}

// ok records a successful authentication of a paired node from ip.
func (r *refusals) ok(ip string) {
	ip = addrKey(ip)
	r.mu.Lock()
	defer r.mu.Unlock()
	now := r.now()
	delete(r.ip, ip) // a paired node got in from here: lift any block
	if _, seen := r.good[ip]; !seen && len(r.good) >= maxTracked {
		for k, t := range r.good {
			if now.Sub(t) >= goodFor {
				delete(r.good, k)
			}
		}
		if len(r.good) >= maxTracked {
			return
		}
	}
	r.good[ip] = now
}

func (r *refusals) addPendAddr(ip string) {
	if len(r.pendAddrs) < 1000 {
		r.pendAddrs[ip] = true
	}
}

// makeRoom drops stale records when the table is full; if every record is
// live, it drops one at random (map order), which an attacker with many
// addresses can use only to shorten blocks, not to grow memory.
func (r *refusals) makeRoom(now time.Time) {
	if len(r.ip) < maxTracked {
		return
	}
	for k, rec := range r.ip {
		if !now.Before(rec.until) && now.Sub(rec.last) > refuseWindow {
			delete(r.ip, k)
		}
	}
	for k := range r.ip {
		if len(r.ip) < maxTracked {
			break
		}
		delete(r.ip, k)
	}
}

// flush writes the pending summary if there is one and the last summary is
// at least logEvery old (force ignores the age, for shutdown).
func (r *refusals) flush(log *slog.Logger, force bool) {
	r.mu.Lock()
	now := r.now()
	if r.pendRefused == 0 && r.pendBlocked == 0 || !force && now.Sub(r.lastLog) < logEvery {
		r.mu.Unlock()
		return
	}
	refused, blocked, addrs := r.pendRefused, r.pendBlocked, len(r.pendAddrs)
	var one string
	for k := range r.pendAddrs {
		one = k
		break
	}
	r.pendRefused, r.pendBlocked, r.lastLog = 0, 0, now
	r.pendAddrs = map[string]bool{}
	r.mu.Unlock()
	log.Warn("refused connections from unpaired keys (paired only listener)",
		"refused", refused, "dropped_before_tls", blocked, "addresses", addrs, "example", one)
}

// counts returns totals since start and the number of addresses blocked now.
func (r *refusals) counts() (refused, dropped uint64, blockedNow int) {
	r.mu.Lock()
	defer r.mu.Unlock()
	now := r.now()
	for _, rec := range r.ip {
		if now.Before(rec.until) {
			blockedNow++
		}
	}
	return r.total, r.blockedConns, blockedNow
}
