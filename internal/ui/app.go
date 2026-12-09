// Package ui is the graphical front end shared by the desktop app (Wails) and
// the built in web page (used by the Home Assistant app). App is a thin layer
// over the control API client, adding the display strings the CLI and TUI use.
package ui

import (
	"context"
	"embed"
	"errors"
	"fmt"
	"io/fs"
	"strings"
	"time"

	"github.com/mjb-is/usb-bridge/internal/client"
	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/identity"
	"github.com/mjb-is/usb-bridge/internal/mdns"
	"github.com/mjb-is/usb-bridge/internal/view"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

//go:embed all:frontend
var assets embed.FS

// Frontend returns the HTML, CSS and JavaScript of the interface, with
// index.html at the root.
func Frontend() fs.FS {
	f, err := fs.Sub(assets, "frontend")
	if err != nil {
		panic(err)
	}
	return f
}

// App is what the front end calls: every exported method is callable from
// JavaScript, through Wails bindings or the web API.
type App struct {
	api *client.Client
	// NoDaemon is shown when the service cannot be reached.
	NoDaemon string
}

// New returns an App using the control socket at socket.
func New(socket string) *App {
	return &App{api: client.New(socket), NoDaemon: "The usb-bridge service is not running, or this account may not use it. " +
		"Start the service; on Linux add your user to the usb-bridge group and log in again; " +
		"on Windows run this program as Administrator."}
}

// Overview is what the front end shows in its header and Overview page.
type Overview struct {
	Reachable   bool                      `json:"reachable"`
	Error       string                    `json:"error,omitempty"`
	Name        string                    `json:"name"`
	Key         string                    `json:"key"`
	Version     string                    `json:"version"`
	Listen      string                    `json:"listen"`
	CanShare    bool                      `json:"canShare"`
	CanAttach   bool                      `json:"canAttach"`
	ShareNote   string                    `json:"shareNote,omitempty"`  // why sharing is not possible now
	AttachNote  string                    `json:"attachNote,omitempty"` // why using devices is not possible now
	PairedOnly  bool                      `json:"pairedOnly"`
	Accepts     string                    `json:"accepts"`
	PairingOpen string                    `json:"pairingOpen,omitempty"` // "15:04:05" while a code is active
	Refused     string                    `json:"refused,omitempty"`
	Peers       []PeerRow                 `json:"peers"`
	Shares      []ShareRow                `json:"shares"`
	Sessions    []daemon.SessionStatus    `json:"sessions"`
	Attachments []daemon.AttachmentStatus `json:"attachments"`
}

// PeerRow is a peer with a human description of the relationship.
type PeerRow struct {
	Name     string `json:"name"`
	Addr     string `json:"addr"`
	Key      string `json:"key"`
	Relation string `json:"relation"`
	CanList  bool   `json:"canList"`
	// Reverse: this machine connects to the peer and lets it use the devices
	// shared here. CanReverse is false for peers with no address here.
	Reverse    bool   `json:"reverse"`
	CanReverse bool   `json:"canReverse"`
	Link       string `json:"link"`
}

// ShareRow is a share with its allow list as text.
type ShareRow struct {
	Device string `json:"device"`
	Allow  string `json:"allow"`
	Mode   string `json:"mode"` // "usbip" or "serial"
}

// DeviceRow is a local or remote device with display strings.
type DeviceRow struct {
	BusID       string `json:"busid"`
	Key         string `json:"key"`
	Description string `json:"description"`
	Class       string `json:"class"`
	Speed       string `json:"speed"`
	Shared      bool   `json:"shared"`
	State       string `json:"state"`
	Present     bool   `json:"present"`
	// Mode is "serial" for a device offered as a network serial port, else "usbip".
	Mode string `json:"mode"`
	// CanSerial: a local device that can be shared as a serial port;
	// SerialPort is the port the operating system made for it (local only).
	CanSerial  bool   `json:"canSerial"`
	SerialPort string `json:"serialPort,omitempty"`
}

// GetOverview returns the node status, or Reachable=false with the reason.
func (a *App) GetOverview() Overview {
	s, err := a.api.Status()
	if err != nil {
		return Overview{Error: a.friendly(err)}
	}
	o := Overview{
		Reachable: true, Name: s.Name, Key: identity.ShortFP(s.Fingerprint), Version: s.Version,
		Listen: s.Listen, CanShare: s.CanShare, CanAttach: s.CanAttach,
		ShareNote: s.ShareNote, AttachNote: s.AttachNote,
		Sessions: s.Sessions, Attachments: s.Attachments,
		PairedOnly: s.PairedOnly, Accepts: view.AcceptText(s.PairedOnly, s.PairingUntil),
	}
	if s.PairingUntil != nil {
		o.PairingOpen = s.PairingUntil.Local().Format("15:04:05")
	}
	if s.Refused > 0 {
		o.Refused = fmt.Sprintf("%d since the service started", s.Refused)
		if s.Blocked > 0 {
			o.Refused += fmt.Sprintf("; %d address(es) blocked for a while", s.Blocked)
		}
	}
	for _, p := range s.Peers {
		in := connectsIn(p.Name, s.Links)
		rel := "Uses this machine's devices"
		switch {
		case p.Addr == "" && in:
			rel = "Both ways (it connects here)"
		case p.Addr != "" && p.Trusted:
			rel = "Both ways"
		case p.Addr != "":
			rel = "This machine uses its devices"
		}
		o.Peers = append(o.Peers, PeerRow{Name: p.Name, Addr: p.Addr, Key: identity.ShortFP(p.FP), Relation: rel,
			CanList: p.Addr != "" || in, Reverse: p.Reverse, CanReverse: p.Addr != "", Link: view.LinkText(p, s.Links)})
	}
	for _, sh := range s.Shares {
		mode := "usbip"
		if sh.Serial() {
			mode = "serial"
		}
		o.Shares = append(o.Shares, ShareRow{Device: sh.Device, Allow: view.AllowText(sh.Allow), Mode: mode})
	}
	return o
}

func row(d *wire.RemoteDevice) DeviceRow {
	desc := view.Describe(d)
	if desc == "-" {
		desc = d.Key
	}
	mode := "usbip"
	if d.Mode == wire.ModeSerial {
		mode = "serial"
	}
	return DeviceRow{BusID: d.BusID, Key: d.Key, Description: desc, Class: view.Dash(d.Class),
		Speed: view.Speed(d.Speed), State: view.RemoteState(d), Present: d.Present, Mode: mode}
}

// GetLocal lists this machine's USB devices.
func (a *App) GetLocal() ([]DeviceRow, error) {
	devs, err := a.api.Local()
	if err != nil {
		return nil, errors.New(a.friendly(err))
	}
	out := make([]DeviceRow, 0, len(devs))
	for i := range devs {
		r := row(&devs[i].RemoteDevice)
		r.Shared = devs[i].Shared
		r.CanSerial, r.SerialPort = devs[i].CanSerial, devs[i].SerialPort
		r.State = "-"
		if devs[i].InUseBy != "" {
			r.State = "in use by " + devs[i].InUseBy
		}
		out = append(out, r)
	}
	return out, nil
}

// GetRemote lists the devices a peer shares with this machine.
func (a *App) GetRemote(peer string) ([]DeviceRow, error) {
	devs, err := a.api.Remote(peer)
	if err != nil {
		return nil, errors.New(a.friendly(err))
	}
	out := make([]DeviceRow, 0, len(devs))
	for i := range devs {
		out = append(out, row(&devs[i]))
	}
	return out, nil
}

// Share shares a device; allow is a comma separated list (empty: trusted
// peers). mode is "usbip" or "serial" (empty keeps the mode of an existing
// share); baud is the rate plain socket clients get in serial mode (0 keeps it).
func (a *App) Share(device, allow, mode string, baud int) (string, error) {
	id, err := a.api.ShareMode(device, view.SplitNames(allow), mode, baud)
	return id, a.wrap(err)
}

// SetShareMode changes how a shared device is offered ("usbip" or "serial")
// and keeps the machines that may use it.
func (a *App) SetShareMode(device, mode string, baud int) error {
	_, err := a.api.SetShareMode(device, mode, baud)
	return a.wrap(err)
}

// Unshare stops sharing a device.
func (a *App) Unshare(device string) error { return a.wrap(a.api.Unshare(device)) }

// PairCode issues a pairing code; returns the code and its expiry as text.
func (a *App) PairCode() (map[string]string, error) {
	c, err := a.api.PairCode()
	if err != nil {
		return nil, a.wrap(err)
	}
	return map[string]string{"code": c.Code, "expires": c.Expires.Local().Format("15:04:05")}, nil
}

// Pair pairs with another machine and returns its name. With reverse, this
// machine also connects to it and lets it use the devices shared here.
func (a *App) Pair(addr, code string, reverse bool) (string, error) {
	name, err := a.api.Pair(strings.TrimSpace(addr), strings.TrimSpace(code), reverse)
	return name, a.wrap(err)
}

// SetReverse turns reverse connect to a peer on or off.
func (a *App) SetReverse(peer string, on bool) error { return a.wrap(a.api.SetReverse(peer, on)) }

// SetPairedOnly sets whether only paired machines may connect (new machines
// only while a pairing code is shown).
func (a *App) SetPairedOnly(on bool) error { return a.wrap(a.api.SetPairedOnly(on)) }

func connectsIn(peer string, links []daemon.LinkStatus) bool {
	for _, l := range links {
		if l.Direction == "in" && strings.EqualFold(l.Peer, peer) && l.Waiting > 0 {
			return true
		}
	}
	return false
}

// Found is a usb-bridge node found on the local network.
type Found struct {
	Name string `json:"name"`
	Addr string `json:"addr"`
	Role string `json:"role"`
	Key  string `json:"key"`
	Web  string `json:"web"`
}

// Discover lists usb-bridge nodes on the local network (mDNS, 2 seconds):
// other machines and ESP32 boards, with the address to pair with.
func (a *App) Discover() ([]Found, error) {
	nodes, err := mdns.Browse(context.Background(), 2*time.Second)
	if err != nil {
		return nil, err
	}
	out := make([]Found, 0, len(nodes))
	for _, n := range nodes {
		out = append(out, Found{Name: n.Name, Addr: n.Addr(), Role: n.Role, Key: identity.ShortFP(n.FP), Web: n.Web})
	}
	return out, nil
}

// Unpair forgets a peer.
func (a *App) Unpair(name string) error { return a.wrap(a.api.Unpair(name)) }

// Attach attaches a remote device.
func (a *App) Attach(peer, device string) error { return a.wrap(a.api.Attach(peer, device)) }

// Detach detaches a remote device.
func (a *App) Detach(peer, device string) error { return a.wrap(a.api.Detach(peer, device)) }

func (a *App) wrap(err error) error {
	if err == nil {
		return nil
	}
	return errors.New(a.friendly(err))
}

// friendly turns "cannot reach the daemon" into advice for the user.
func (a *App) friendly(err error) string {
	if errors.Is(err, client.ErrNoDaemon) {
		return a.NoDaemon
	}
	return err.Error()
}
