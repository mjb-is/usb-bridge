// Package client talks to a running usb-bridge daemon over its control
// socket. The CLI, the TUI and the GUI all use it.
package client

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"time"

	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// Client is a control API client.
type Client struct {
	hc *http.Client
}

// New returns a client for the control socket at path.
func New(socket string) *Client {
	return &Client{hc: &http.Client{
		Timeout: 90 * time.Second,
		Transport: &http.Transport{DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) {
			var d net.Dialer
			return d.DialContext(ctx, "unix", socket)
		}},
	}}
}

// ErrNoDaemon wraps failures to reach the daemon at all.
var ErrNoDaemon = errors.New("cannot reach the usbbridge daemon (is it running? are you root/Administrator or in the usb-bridge group?)")

func (c *Client) do(method, path string, in, out any) error {
	return c.doCtx(context.Background(), method, path, in, out)
}

func (c *Client) doCtx(ctx context.Context, method, path string, in, out any) error {
	var body io.Reader
	if in != nil {
		b, err := json.Marshal(in)
		if err != nil {
			return err
		}
		body = bytes.NewReader(b)
	}
	req, err := http.NewRequestWithContext(ctx, method, "http://usbbridge"+path, body)
	if err != nil {
		return err
	}
	resp, err := c.hc.Do(req)
	if err != nil {
		var ne *net.OpError
		if errors.As(err, &ne) {
			return fmt.Errorf("%w: %v", ErrNoDaemon, err)
		}
		return err
	}
	defer resp.Body.Close()
	b, err := io.ReadAll(io.LimitReader(resp.Body, 16<<20))
	if err != nil {
		return err
	}
	if resp.StatusCode != http.StatusOK {
		var e struct{ Error string }
		if json.Unmarshal(b, &e) == nil && e.Error != "" {
			return errors.New(e.Error)
		}
		return fmt.Errorf("daemon returned %s", resp.Status)
	}
	if out != nil {
		return json.Unmarshal(b, out)
	}
	return nil
}

// Status returns the node status.
func (c *Client) Status() (daemon.StatusReply, error) {
	var s daemon.StatusReply
	return s, c.do("GET", "/status", nil, &s)
}

// Local lists local USB devices.
func (c *Client) Local() ([]daemon.LocalDevice, error) {
	var d []daemon.LocalDevice
	return d, c.do("GET", "/local", nil, &d)
}

// Remote lists the devices peer shares with this node.
func (c *Client) Remote(peer string) ([]wire.RemoteDevice, error) {
	var d []wire.RemoteDevice
	return d, c.do("GET", "/remote?peer="+url.QueryEscape(peer), nil, &d)
}

// RemoteCtx is Remote that gives up when ctx ends (a node that does not answer
// must not hold up a list of every node's devices).
func (c *Client) RemoteCtx(ctx context.Context, peer string) ([]wire.RemoteDevice, error) {
	var d []wire.RemoteDevice
	return d, c.doCtx(ctx, "GET", "/remote?peer="+url.QueryEscape(peer), nil, &d)
}

// Share shares a device and returns the identifier stored for it.
func (c *Client) Share(device string, allow []string) (string, error) {
	return c.ShareMode(device, allow, "", 0)
}

// ShareMode is Share with a mode ("usbip", "serial", or "" to keep the mode
// an existing share has) and the baud rate for plain socket clients in serial
// mode (0 keeps the stored one).
func (c *Client) ShareMode(device string, allow []string, mode string, baud int) (string, error) {
	var r daemon.DeviceReq
	err := c.do("POST", "/share", daemon.ShareReq{Device: device, Allow: allow, Mode: mode, Baud: baud}, &r)
	return r.Device, err
}

// SetShareMode changes the mode of a share (or makes a new one) and keeps the
// allow list of an existing share as it is.
func (c *Client) SetShareMode(device, mode string, baud int) (string, error) {
	var r daemon.DeviceReq
	err := c.do("POST", "/share", daemon.ShareReq{Device: device, Mode: mode, Baud: baud, KeepAllow: true}, &r)
	return r.Device, err
}

// Unshare stops sharing a device.
func (c *Client) Unshare(device string) error {
	return c.do("POST", "/unshare", daemon.DeviceReq{Device: device}, nil)
}

// PairCode issues a pairing code.
func (c *Client) PairCode() (daemon.PairCode, error) {
	var p daemon.PairCode
	return p, c.do("POST", "/pair-code", nil, &p)
}

// Pair pairs with the node at addr and returns its name. With reverse, this
// node also keeps connections open to that node so it can use this node's
// shares without being able to connect here.
func (c *Client) Pair(addr, code string, reverse bool) (string, error) {
	var r daemon.NameReq
	err := c.do("POST", "/pair", daemon.PairReq{Addr: addr, Code: code, Reverse: reverse}, &r)
	return r.Name, err
}

// SetReverse turns reverse connect to a peer on or off.
func (c *Client) SetReverse(peer string, on bool) error {
	return c.do("POST", "/reverse", daemon.ReverseReq{Name: peer, On: on}, nil)
}

// SetBothWays sets whether a peer this node paired with may use this node's
// devices in return; off also ends what it is using.
func (c *Client) SetBothWays(peer string, on bool) error {
	return c.do("POST", "/both-ways", daemon.ReverseReq{Name: peer, On: on}, nil)
}

// SetPairedOnly turns the paired only listener on or off.
func (c *Client) SetPairedOnly(on bool) error {
	return c.do("POST", "/settings", daemon.SettingsReq{PairedOnly: &on}, nil)
}

// Unpair forgets a peer.
func (c *Client) Unpair(name string) error {
	return c.do("POST", "/unpair", daemon.NameReq{Name: name}, nil)
}

// Attach attaches a remote device and keeps it attached.
func (c *Client) Attach(peer, device string) error {
	return c.AttachListen(peer, device, "")
}

// AttachListen is Attach with the local address a device in serial mode is
// offered on ("" picks one).
func (c *Client) AttachListen(peer, device, listen string) error {
	return c.AttachMode(peer, device, listen, "")
}

// AttachMode is AttachListen with the mode wanted: "usbip", "serial", or "" to
// take the device as the peer offers it.
func (c *Client) AttachMode(peer, device, listen, mode string) error {
	return c.do("POST", "/attach", daemon.AttachReq{Peer: peer, Device: device, Listen: listen, Mode: mode}, nil)
}

// Detach detaches a remote device.
func (c *Client) Detach(peer, device string) error {
	return c.do("POST", "/detach", daemon.AttachReq{Peer: peer, Device: device}, nil)
}
