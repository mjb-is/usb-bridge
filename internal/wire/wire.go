// Package wire defines what flows inside the TLS tunnel before any USB/IP
// bytes: one JSON line from the client (Hello), one JSON line back (Reply).
// For the "usbip" op the stream then carries the plain USB/IP protocol.
//
// Lines are read one byte at a time on purpose: a buffered reader could
// swallow USB/IP bytes that follow the hello.
package wire

import (
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"strings"
	"syscall"
	"time"

	"github.com/mjb-is/usb-bridge/internal/identity"
)

// ProtocolVersion of the hello exchange.
const ProtocolVersion = 1

// ALPN protocol name.
const ALPN = "usb-bridge/1"

// Ops.
const (
	OpList  = "list"
	OpUsbip = "usbip"
	OpPair  = "pair"
	// OpOffer (reverse connect): the dialling node leaves the connection open
	// for the listening node, which later sends an ordinary request (list or
	// usbip) on it. TLS runs from the dialler; requests run the other way.
	OpOffer = "offer"
	// OpSerial (ESP32 serial bridge mode): the device node drives a USB
	// serial adapter itself and the stream carries only its bytes, plain
	// (Mode "raw") or as RFC 2217 (Mode "rfc2217", line settings and modem
	// lines included). Device is the busid.
	OpSerial = "serial"
	// OpMode: a peer that may use Device (a busid) asks for it to be offered
	// as Mode (ModeUSBIP or ModeSerial) from now on. Refused while another
	// node uses the device. Nodes that know it list Modes for the device.
	OpMode = "mode"
)

// RoleUses in an OpOffer hello says the offering node can use devices too.
// RoleShares, in any hello or in a pair or list reply, says the node only ever
// shares its own devices and can never use a peer's (an ESP32 board). Older
// nodes say nothing.
const (
	RoleUses   = "uses"
	RoleShares = "shares"
)

// Serial modes for OpSerial.
const (
	SerialRaw     = "raw"
	SerialRFC2217 = "rfc2217"
)

// ModeSerial in RemoteDevice.Mode: the device is offered as a serial port
// (OpSerial), not over USB/IP. ModeUSBIP is its opposite in OpMode and in
// RemoteDevice.Modes (RemoteDevice.Mode is empty for USB/IP).
const (
	ModeSerial = "serial"
	ModeUSBIP  = "usbip"
)

// MaxLine bounds a hello or reply line.
const MaxLine = 256 << 10

// Hello is the first line a client sends.
type Hello struct {
	V     int    `json:"v"`
	Op    string `json:"op"`
	Name  string `json:"name,omitempty"`  // pairing: the client's node name
	Proof string `json:"proof,omitempty"` // pairing: client proof
	// Serial: the device (busid) and the mode (SerialRaw or SerialRFC2217).
	// Mode: the device (busid) and the mode wanted (ModeUSBIP or ModeSerial).
	Device string `json:"device,omitempty"`
	Mode   string `json:"mode,omitempty"`
	// Role is RoleUses (offer) or RoleShares (pair, offer).
	Role string `json:"role,omitempty"`
}

// RemoteDevice is a shared device as a peer sees it.
type RemoteDevice struct {
	BusID        string `json:"busid"`
	Key          string `json:"key"`
	VID          string `json:"vid"`
	PID          string `json:"pid"`
	Manufacturer string `json:"manufacturer,omitempty"`
	Product      string `json:"product,omitempty"`
	Serial       string `json:"serial,omitempty"`
	Speed        uint32 `json:"speed"`
	Class        string `json:"class,omitempty"`
	InUse        bool   `json:"in_use"`
	Present      bool   `json:"present"`
	// InUseBy is "you" when the asking peer holds the device, "another node"
	// when someone else does (other peers' names are not disclosed), or a
	// peer name in local listings.
	InUseBy string `json:"in_use_by,omitempty"`
	// Mode is ModeSerial for a device offered as a serial port (ESP32
	// serial bridge mode); empty for USB/IP.
	Mode string `json:"mode,omitempty"`
	// Modes lists the modes the asking peer may choose for the device with
	// OpMode, when there is a choice. Empty: only the mode it has now.
	Modes []string `json:"modes,omitempty"`
}

// CurrentMode is the device's mode by name: ModeSerial or ModeUSBIP.
func (d *RemoteDevice) CurrentMode() string {
	if d.Mode == ModeSerial {
		return ModeSerial
	}
	return ModeUSBIP
}

// Reply is the server's answer line.
type Reply struct {
	OK      bool           `json:"ok"`
	Err     string         `json:"err,omitempty"`
	Name    string         `json:"name,omitempty"`  // server node name
	Role    string         `json:"role,omitempty"`  // pair, list: RoleShares or nothing
	Proof   string         `json:"proof,omitempty"` // pairing: server proof
	Devices []RemoteDevice `json:"devices,omitempty"`
}

// WriteLine writes v as one JSON line.
func WriteLine(w io.Writer, v any) error {
	b, err := json.Marshal(v)
	if err != nil {
		return err
	}
	if len(b) >= MaxLine {
		return errors.New("wire: line too long")
	}
	_, err = w.Write(append(b, '\n'))
	return err
}

// ReadLine reads one JSON line into v without reading past the newline.
func ReadLine(r io.Reader, v any) error {
	var buf bytes.Buffer
	var b [1]byte
	for {
		n, err := r.Read(b[:])
		if n == 1 {
			if b[0] == '\n' {
				break
			}
			buf.WriteByte(b[0])
			if buf.Len() >= MaxLine {
				return errors.New("wire: line too long")
			}
			continue
		}
		if err != nil {
			if errors.Is(err, io.EOF) && buf.Len() > 0 {
				return io.ErrUnexpectedEOF
			}
			return err
		}
	}
	return json.Unmarshal(buf.Bytes(), v)
}

// ServerTLS builds the listener side TLS config. Any client certificate is
// accepted at the TLS layer; the daemon authorises the fingerprint per op.
func ServerTLS(id *identity.Identity) *tls.Config {
	return &tls.Config{
		Certificates: []tls.Certificate{id.Cert},
		ClientAuth:   tls.RequireAnyClientCert,
		MinVersion:   tls.VersionTLS13,
		NextProtos:   []string{ALPN},
	}
}

// ServerTLSGated is ServerTLS that ends the handshake (bad_certificate alert)
// when gate returns an error for the client key's fingerprint. Nothing from
// the client beyond its certificate is read, and no application data is
// exchanged with a refused key.
func ServerTLSGated(base *tls.Config, gate func(fp string) error) *tls.Config {
	c := base.Clone()
	c.VerifyConnection = func(cs tls.ConnectionState) error {
		if len(cs.PeerCertificates) == 0 {
			return errors.New("client sent no certificate")
		}
		return gate(identity.Fingerprint(cs.PeerCertificates[0]))
	}
	return c
}

// ErrKeyRefused is returned when the other node ended the TLS handshake
// because it does not accept this node's key.
var ErrKeyRefused = errors.New("the other node does not accept this node's key: it is not paired with this node (or no longer is) and is not accepting new pairings now; show a pairing code on it and pair again")

// refusedKey reports whether err is the alert a gated listener sends: a
// remote bad_certificate alert (crypto/tls reports remote alerts as a
// net.OpError with Op "remote error"; the alert type itself is unexported).
func refusedKey(err error) bool {
	var oe *net.OpError
	return errors.As(err, &oe) && oe.Op == "remote error" && oe.Err != nil &&
		strings.HasSuffix(oe.Err.Error(), "bad certificate")
}

// keyErr turns the gated listener's alert into ErrKeyRefused.
func keyErr(err error) error {
	if refusedKey(err) {
		return ErrKeyRefused
	}
	return err
}

// ClientTLS builds the dialer side TLS config. wantFP pins the server's key;
// an empty wantFP (pairing only) accepts any key and relies on the pairing proof.
func ClientTLS(id *identity.Identity, wantFP string) *tls.Config {
	return &tls.Config{
		Certificates:       []tls.Certificate{id.Cert},
		MinVersion:         tls.VersionTLS13,
		NextProtos:         []string{ALPN},
		InsecureSkipVerify: true, // self-signed by design; VerifyConnection pins the key
		VerifyConnection: func(cs tls.ConnectionState) error {
			if len(cs.PeerCertificates) == 0 {
				return errors.New("server sent no certificate")
			}
			if err := identity.CheckKey(cs.PeerCertificates[0]); err != nil {
				return err
			}
			if wantFP != "" {
				if got := identity.Fingerprint(cs.PeerCertificates[0]); got != wantFP {
					return fmt.Errorf("server key changed: got %s, paired with %s", identity.ShortFP(got), identity.ShortFP(wantFP))
				}
			}
			return nil
		},
	}
}

// PeerFP returns the fingerprint of the other side of an established TLS connection.
func PeerFP(c *tls.Conn) (string, *x509.Certificate, error) {
	cs := c.ConnectionState()
	if len(cs.PeerCertificates) == 0 {
		return "", nil, errors.New("peer sent no certificate")
	}
	return identity.Fingerprint(cs.PeerCertificates[0]), cs.PeerCertificates[0], nil
}

// KeepAlive is applied to tunnel sockets so a dead link is noticed without
// waiting for the OS default of hours. It is deliberately not tight: mobile
// links stall for a minute or more, and a false disconnect is worse for a
// Zigbee or serial user than slow detection. A client that reconnects first
// does not have to wait for it either: the server hands the device over when
// the same peer imports it again. SetLinkTimeout adjusts both values.
var KeepAlive = net.KeepAliveConfig{Enable: true, Idle: 20 * time.Second, Interval: 10 * time.Second, Count: 10}

// UserTimeout bounds how long sent data may stay unacknowledged before the
// connection is declared dead (TCP_USER_TIMEOUT / TCP_MAXRT). Keepalive only
// probes idle connections; this covers a link that dies mid-transfer.
var UserTimeout = 120 * time.Second

// SetLinkTimeout sets how long a stalled tunnel survives, for both idle
// (keepalive) and busy (user timeout) connections. Call before any dial or listen.
func SetLinkTimeout(d time.Duration) {
	UserTimeout = d
	KeepAlive.Idle = 20 * time.Second
	KeepAlive.Interval = 10 * time.Second
	KeepAlive.Count = int((d - KeepAlive.Idle) / KeepAlive.Interval)
	if KeepAlive.Count < 1 {
		KeepAlive.Idle, KeepAlive.Interval, KeepAlive.Count = d/2, d/4, 2
	}
}

// Listen opens the tunnel listener with keepalive and the user timeout set.
func Listen(addr string) (net.Listener, error) {
	lc := net.ListenConfig{KeepAliveConfig: KeepAlive, Control: controlSocket}
	return lc.Listen(context.Background(), "tcp", addr)
}

// TuneAccepted applies the user timeout to an accepted connection (Linux
// inherits it from the listener, Windows does not).
func TuneAccepted(c net.Conn) {
	if sc, ok := c.(syscall.Conn); ok {
		if rc, err := sc.SyscallConn(); err == nil {
			controlSocket("", "", rc)
		}
	}
}

// Dial connects to a peer and completes the TLS handshake.
func Dial(ctx context.Context, addr string, cfg *tls.Config) (*tls.Conn, error) {
	d := &net.Dialer{Timeout: 15 * time.Second, KeepAliveConfig: KeepAlive, Control: controlSocket}
	raw, err := d.DialContext(ctx, "tcp", addr)
	if err != nil {
		return nil, err
	}
	c := tls.Client(raw, cfg)
	hctx, cancel := context.WithTimeout(ctx, 20*time.Second)
	defer cancel()
	if err := c.HandshakeContext(hctx); err != nil {
		raw.Close()
		return nil, keyErr(err)
	}
	return c, nil
}

// Request sends a hello and reads the reply on an established connection.
func Request(c net.Conn, h Hello) (Reply, error) {
	return RequestContext(context.Background(), c, h)
}

// RequestContext is Request that also gives up (closing c) when ctx ends.
func RequestContext(ctx context.Context, c net.Conn, h Hello) (Reply, error) {
	h.V = ProtocolVersion
	stop := context.AfterFunc(ctx, func() { c.Close() })
	defer stop()
	c.SetDeadline(time.Now().Add(30 * time.Second))
	defer c.SetDeadline(time.Time{})
	if err := WriteLine(c, h); err != nil {
		return Reply{}, keyErr(err)
	}
	var r Reply
	if err := ReadLine(c, &r); err != nil {
		return Reply{}, keyErr(err)
	}
	if !r.OK {
		return r, &RemoteError{Msg: r.Err}
	}
	return r, nil
}

// RemoteError is an error reported by the peer.
type RemoteError struct{ Msg string }

func (e *RemoteError) Error() string { return "peer: " + e.Msg }
