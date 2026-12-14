// Package config is the daemon's persistent state: node name, listen address,
// shared devices, paired peers and wanted attachments. The daemon owns the
// file; the CLI changes it through the daemon's control API.
package config

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
	"sync"

	"github.com/mjb-is/usb-bridge/internal/identity"
)

// DefaultPort is the TCP port the daemon listens on. 3240 is the plain
// USB/IP port; we use the next one so both can run on one machine.
const DefaultPort = 3241

// Share is a local device offered to peers.
type Share struct {
	// Device identifies the device: a stable key "vid:pid[:serial]" or a busid.
	Device string `json:"device"`
	// Allow lists peer names that may use it. Empty means every paired peer.
	Allow []string `json:"allow,omitempty"`
	// Mode is "" or "usbip" (the default: the device is plugged into the
	// other machine over USB/IP) or "serial" (this node opens the adapter's
	// serial port itself and carries only its data, like the ESP32 serial
	// bridge mode).
	Mode string `json:"mode,omitempty"`
	// Baud is the rate a plain socket client gets in serial mode (0 means
	// 115200). RFC 2217 clients set their own.
	Baud int `json:"baud,omitempty"`
}

// Share modes.
const (
	ModeUSBIP  = "usbip"
	ModeSerial = "serial"
)

// Serial reports whether the share is in serial mode.
func (sh *Share) Serial() bool { return sh.Mode == ModeSerial }

// Peer is a paired node.
type Peer struct {
	Name string `json:"name"`
	FP   string `json:"fingerprint"`
	// Addr is host:port to dial. Empty for peers that only connect to us.
	Addr string `json:"addr,omitempty"`
	// Trusted peers may use shares that have no allow list. A node trusts the
	// peers that paired with a code it issued; pairing outwards does not give
	// the other side access to this node's devices.
	Trusted bool `json:"trusted,omitempty"`
	// Reverse makes this node keep connections open to the peer (at Addr) so
	// the peer can use this node's shares even though it cannot reach this
	// node: for a machine behind NAT or a mobile connection.
	Reverse bool `json:"reverse,omitempty"`
	// ShareOnly: the peer said it only shares its own devices (an ESP32
	// board). It is never trusted with this node's, and cannot pair both ways.
	ShareOnly bool `json:"share_only,omitempty"`
}

// Attachment is a remote device this node wants attached locally.
type Attachment struct {
	Peer   string `json:"peer"`
	Device string `json:"device"` // key or busid on the peer
	// Listen is the local TCP address a device in serial mode is offered
	// on (host:port). Empty: 127.0.0.1 and the first free port from 7000,
	// chosen once and kept here.
	Listen string `json:"listen,omitempty"`
	// Mode is how this node wants the device: ModeUSBIP or ModeSerial. The
	// peer is asked to switch it when it is offered the other way. Empty: take
	// it as the peer offers it.
	Mode string `json:"mode,omitempty"`
}

// DefaultLinkTimeout is how long, in seconds, a tunnel may go without
// acknowledgements before it is declared dead.
const DefaultLinkTimeout = 120

// Config is the whole file.
type Config struct {
	Name   string `json:"name"`
	Listen string `json:"listen"`
	// LinkTimeout (seconds) is how long a stalled tunnel is kept before it is
	// declared dead. Mobile links can stall for over a minute; while stalled
	// the remote device stays plugged in and resumes when the link returns.
	// 0 means the default. Range 20 to 900.
	LinkTimeout int `json:"link_timeout,omitempty"`
	// PairedOnly makes the listener finish TLS handshakes only for keys of
	// paired nodes, and for new keys only while a pairing code is active.
	// Unset means on (the default); false lets any key complete the handshake
	// and be refused afterwards, as before.
	PairedOnly *bool `json:"paired_only,omitempty"`
	// RTOMinMs is the minimum TCP retransmit timeout, in milliseconds, this
	// node sets on its connections to peers it attaches devices from (Linux
	// only). Absent: 20. 0: off. Range 1 to 200.
	RTOMinMs *int         `json:"rto_min_ms,omitempty"`
	Shares   []Share      `json:"shares"`
	Peers    []Peer       `json:"peers"`
	Attach   []Attachment `json:"attach"`
}

var nameRe = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$`)

// ValidName reports whether s is acceptable as a node name.
func ValidName(s string) bool { return nameRe.MatchString(s) }

// Store guards a Config and its file.
type Store struct {
	mu   sync.Mutex
	path string
	c    Config
}

// Open loads path, creating defaults when it does not exist.
func Open(path, defaultName string) (*Store, error) {
	s := &Store{path: path}
	b, err := os.ReadFile(path)
	switch {
	case errors.Is(err, os.ErrNotExist):
		s.c = Config{Name: defaultName, Listen: fmt.Sprintf(":%d", DefaultPort)}
		if err := s.saveLocked(); err != nil {
			return nil, err
		}
	case err != nil:
		return nil, err
	default:
		if err := json.Unmarshal(b, &s.c); err != nil {
			return nil, fmt.Errorf("%s: %w", path, err)
		}
	}
	if s.c.Name == "" {
		s.c.Name = defaultName
	}
	if !ValidName(s.c.Name) {
		return nil, fmt.Errorf("%s: invalid node name %q", path, s.c.Name)
	}
	if s.c.Listen == "" {
		s.c.Listen = fmt.Sprintf(":%d", DefaultPort)
	}
	if s.c.LinkTimeout != 0 && (s.c.LinkTimeout < 20 || s.c.LinkTimeout > 900) {
		return nil, fmt.Errorf("%s: link_timeout %d out of range 20 to 900 seconds", path, s.c.LinkTimeout)
	}
	if v := s.c.RTOMinMs; v != nil && (*v < 0 || *v > MaxRTOMinMs) {
		return nil, fmt.Errorf("%s: rto_min_ms %d out of range 0 to %d", path, *v, MaxRTOMinMs)
	}
	return s, nil
}

// Limits of RTOMinMs.
const (
	DefaultRTOMinMs = 60
	MaxRTOMinMs     = 200
)

// RTOMin returns the minimum TCP retransmit timeout in milliseconds; 0 means off.
func (c Config) RTOMin() int {
	if c.RTOMinMs == nil {
		return DefaultRTOMinMs
	}
	return *c.RTOMinMs
}

// LinkTimeoutSeconds returns the effective link timeout.
func (c Config) LinkTimeoutSeconds() int {
	if c.LinkTimeout == 0 {
		return DefaultLinkTimeout
	}
	return c.LinkTimeout
}

// PairedOnlyOn reports whether the listener accepts only paired keys (plus
// new keys while a pairing code is active). On unless set to false.
func (c Config) PairedOnlyOn() bool { return c.PairedOnly == nil || *c.PairedOnly }

// KeyAllowed answers, without copying the config, the question the listener
// asks during every TLS handshake: may this key finish it? It returns true
// for a paired key, or for any key when paired only mode is off.
func (s *Store) KeyAllowed(fp string) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	if !s.c.PairedOnlyOn() {
		return true
	}
	for i := range s.c.Peers {
		if s.c.Peers[i].FP == fp {
			return true
		}
	}
	return false
}

func (s *Store) saveLocked() error {
	b, err := json.MarshalIndent(s.c, "", "  ")
	if err != nil {
		return err
	}
	return identity.WriteFileAtomic(s.path, append(b, '\n'), 0o600)
}

// Get returns a deep copy of the config.
func (s *Store) Get() Config {
	s.mu.Lock()
	defer s.mu.Unlock()
	return clone(s.c)
}

func clone(c Config) Config {
	out := c
	out.Shares = make([]Share, len(c.Shares))
	for i, sh := range c.Shares {
		sh.Allow = slices.Clone(sh.Allow)
		out.Shares[i] = sh
	}
	if c.PairedOnly != nil {
		v := *c.PairedOnly
		out.PairedOnly = &v
	}
	if c.RTOMinMs != nil {
		v := *c.RTOMinMs
		out.RTOMinMs = &v
	}
	out.Peers = slices.Clone(c.Peers)
	out.Attach = slices.Clone(c.Attach)
	return out
}

// Update applies f to a copy and saves it; nothing changes if f or the save fails.
func (s *Store) Update(f func(*Config) error) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	c := clone(s.c)
	if err := f(&c); err != nil {
		return err
	}
	old := s.c
	s.c = c
	if err := s.saveLocked(); err != nil {
		s.c = old
		return err
	}
	return nil
}

// PeerByName finds a peer.
func (c Config) PeerByName(name string) (Peer, bool) {
	for _, p := range c.Peers {
		if strings.EqualFold(p.Name, name) {
			return p, true
		}
	}
	return Peer{}, false
}

// PeerByFP finds a peer by fingerprint.
func (c Config) PeerByFP(fp string) (Peer, bool) {
	for _, p := range c.Peers {
		if p.FP == fp {
			return p, true
		}
	}
	return Peer{}, false
}

// Allowed reports whether peer may use share: named in its allow list, or
// trusted when the share has no allow list.
func (sh *Share) Allowed(p Peer) bool {
	if len(sh.Allow) == 0 {
		return p.Trusted
	}
	for _, a := range sh.Allow {
		if strings.EqualFold(a, p.Name) {
			return true
		}
	}
	return false
}

// Path helpers.
func (s *Store) Path() string { return s.path }

// Dir returns the directory of the config file.
func (s *Store) Dir() string { return filepath.Dir(s.path) }
