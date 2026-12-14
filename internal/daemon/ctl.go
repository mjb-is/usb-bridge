package daemon

import (
	"context"
	"encoding/json"
	"errors"
	"net"
	"net/http"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// The control API is HTTP + JSON over a local socket that only root and the
// usb-bridge group (Administrators on Windows) can open. The CLI, TUI and GUI
// are its clients; docs/manual/api.md documents it.

// StatusReply is GET /status.
type StatusReply struct {
	Name        string             `json:"name"`
	Fingerprint string             `json:"fingerprint"`
	Listen      string             `json:"listen"`
	Version     string             `json:"version"`
	Shares      []config.Share     `json:"shares"`
	Peers       []config.Peer      `json:"peers"`
	Attachments []AttachmentStatus `json:"attachments"`
	Sessions    []SessionStatus    `json:"sessions"`
	Links       []LinkStatus       `json:"links"`
	CanShare    bool               `json:"can_share"`
	CanAttach   bool               `json:"can_attach"`
	// ShareNote and AttachNote say why sharing or using devices is not
	// possible right now and what to add (empty when it is possible).
	ShareNote  string `json:"share_note,omitempty"`
	AttachNote string `json:"attach_note,omitempty"`
	// PairedOnly: the listener finishes TLS handshakes only for paired keys,
	// and for new keys only while a pairing code is active.
	PairedOnly bool `json:"paired_only"`
	// PairingUntil is set while a pairing code is active (the pairing window).
	PairingUntil *time.Time `json:"pairing_until,omitempty"`
	// Refused counts connections refused because their key is not paired
	// (since the daemon started); Dropped counts those closed before TLS
	// because their address kept doing it; Blocked is how many addresses
	// are being dropped now.
	Refused uint64 `json:"refused"`
	Dropped uint64 `json:"dropped"`
	Blocked int    `json:"blocked"`
}

// SettingsReq is POST /settings. Unset fields are left as they are.
type SettingsReq struct {
	PairedOnly *bool `json:"paired_only,omitempty"`
}

// LocalDevice is GET /local.
type LocalDevice struct {
	wire.RemoteDevice
	Driver string `json:"driver,omitempty"`
	Shared bool   `json:"shared"`
	// CanSerial: this machine can share the device as a serial port, and it
	// looks like a serial adapter (or has a serial port now). SerialPort is
	// that port (/dev/ttyUSB0, COM3) while the operating system has one.
	CanSerial  bool   `json:"can_serial"`
	SerialPort string `json:"serial_port,omitempty"`
}

// Request bodies.
type (
	ShareReq struct {
		Device string   `json:"device"`
		Allow  []string `json:"allow,omitempty"`
		// Mode: "usbip", "serial", or empty to keep the mode of an existing
		// share (USB/IP for a new one). Baud is the rate plain socket clients
		// get in serial mode (0 keeps the stored one, default 115200).
		Mode string `json:"mode,omitempty"`
		Baud int    `json:"baud,omitempty"`
		// KeepAllow leaves the allow list of an existing share as it is.
		KeepAllow bool `json:"keep_allow,omitempty"`
	}
	DeviceReq struct {
		Device string `json:"device"`
	}
	PairReq struct {
		Addr    string `json:"addr"`
		Code    string `json:"code"`
		Reverse bool   `json:"reverse,omitempty"`
	}
	ReverseReq struct {
		Name string `json:"name"`
		On   bool   `json:"on"`
	}
	NameReq struct {
		Name string `json:"name"`
	}
	AttachReq struct {
		Peer   string `json:"peer"`
		Device string `json:"device"`
		// Listen: for a device in serial mode, the local address it is
		// offered on (optional).
		Listen string `json:"listen,omitempty"`
		// Mode: "usbip" or "serial", how this node wants the device (the peer
		// is asked to switch it), or empty to take it as offered.
		Mode string `json:"mode,omitempty"`
	}
	PairCode struct {
		Code    string    `json:"code"`
		Expires time.Time `json:"expires"`
	}
)

type apiError struct {
	Error string `json:"error"`
}

func writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(code)
	json.NewEncoder(w).Encode(v)
}

func decode(r *http.Request, v any) error {
	dec := json.NewDecoder(http.MaxBytesReader(nil, r.Body, 1<<20))
	dec.DisallowUnknownFields()
	return dec.Decode(v)
}

// Handler returns the control API handler.
func (d *Daemon) Handler() http.Handler {
	mux := http.NewServeMux()
	ok := func(w http.ResponseWriter, err error, v any) {
		if err != nil {
			writeJSON(w, http.StatusBadRequest, apiError{err.Error()})
			return
		}
		if v == nil {
			v = map[string]bool{"ok": true}
		}
		writeJSON(w, http.StatusOK, v)
	}
	mux.HandleFunc("GET /status", func(w http.ResponseWriter, r *http.Request) {
		cfg := d.Store.Get()
		st := StatusReply{
			Name: cfg.Name, Fingerprint: d.ID.FP, Listen: d.Addr(), Version: Version,
			Shares: cfg.Shares, Peers: cfg.Peers, Attachments: d.Attachments(), Sessions: d.Sessions(), Links: d.Links(),
			ShareNote: d.ShareMissing(), AttachNote: d.AttachMissing(), PairedOnly: cfg.PairedOnlyOn(),
		}
		st.CanShare, st.CanAttach = st.ShareNote == "", st.AttachNote == ""
		if open, until := d.PairingOpen(); open {
			st.PairingUntil = &until
		}
		st.Refused, st.Dropped, st.Blocked = d.ref.counts()
		ok(w, nil, st)
	})
	mux.HandleFunc("POST /settings", func(w http.ResponseWriter, r *http.Request) {
		var q SettingsReq
		if err := decode(r, &q); err != nil {
			ok(w, err, nil)
			return
		}
		if q.PairedOnly != nil {
			if err := d.SetPairedOnly(*q.PairedOnly); err != nil {
				ok(w, err, nil)
				return
			}
		}
		ok(w, nil, nil)
	})
	mux.HandleFunc("GET /local", func(w http.ResponseWriter, r *http.Request) {
		if m := d.ShareMissing(); m != "" {
			ok(w, errors.New(m), nil)
			return
		}
		devs, err := d.Host.Devices()
		if err != nil {
			ok(w, err, nil)
			return
		}
		cfg := d.Store.Get()
		out := make([]LocalDevice, 0, len(devs))
		for i := range devs {
			ld := LocalDevice{RemoteDevice: devs[i].RemoteDevice, Driver: devs[i].Driver}
			if p := d.SessionPeer(devs[i].BusID); p != "" {
				ld.InUse, ld.InUseBy = true, p
			}
			for _, sh := range cfg.Shares {
				if matchDevice(sh.Device, &devs[i].RemoteDevice) {
					ld.Shared = true
					if sh.Serial() {
						ld.Mode = wire.ModeSerial
					}
				}
			}
			ld.CanSerial, ld.SerialPort = d.serialChoice(devs[i], ld.Mode == wire.ModeSerial)
			out = append(out, ld)
		}
		ok(w, nil, out)
	})
	mux.HandleFunc("POST /share", func(w http.ResponseWriter, r *http.Request) {
		var q ShareReq
		if err := decode(r, &q); err != nil {
			ok(w, err, nil)
			return
		}
		for _, a := range q.Allow {
			if !config.ValidName(a) {
				ok(w, errors.New("invalid peer name in allow list: "+a), nil)
				return
			}
		}
		id, err := d.ShareWith(q.Device, ShareOpts{Allow: q.Allow, KeepAllow: q.KeepAllow, Mode: q.Mode, Baud: q.Baud})
		ok(w, err, DeviceReq{Device: id})
	})
	mux.HandleFunc("POST /unshare", func(w http.ResponseWriter, r *http.Request) {
		var q DeviceReq
		if err := decode(r, &q); err != nil {
			ok(w, err, nil)
			return
		}
		ok(w, d.Unshare(q.Device), nil)
	})
	mux.HandleFunc("POST /pair-code", func(w http.ResponseWriter, r *http.Request) {
		code, exp, err := d.IssuePairCode()
		ok(w, err, PairCode{Code: code, Expires: exp})
	})
	mux.HandleFunc("POST /pair", func(w http.ResponseWriter, r *http.Request) {
		var q PairReq
		if err := decode(r, &q); err != nil {
			ok(w, err, nil)
			return
		}
		ctx, cancel := context.WithTimeout(r.Context(), 45*time.Second)
		defer cancel()
		name, err := d.Pair(ctx, q.Addr, q.Code, q.Reverse)
		ok(w, err, NameReq{Name: name})
	})
	mux.HandleFunc("POST /unpair", func(w http.ResponseWriter, r *http.Request) {
		var q NameReq
		if err := decode(r, &q); err != nil {
			ok(w, err, nil)
			return
		}
		ok(w, d.Unpair(r.Context(), q.Name), nil)
	})
	mux.HandleFunc("POST /reverse", func(w http.ResponseWriter, r *http.Request) {
		var q ReverseReq
		if err := decode(r, &q); err != nil {
			ok(w, err, nil)
			return
		}
		ok(w, d.SetReverse(q.Name, q.On), nil)
	})
	mux.HandleFunc("POST /both-ways", func(w http.ResponseWriter, r *http.Request) {
		var q ReverseReq
		if err := decode(r, &q); err != nil {
			ok(w, err, nil)
			return
		}
		ok(w, d.SetBothWays(q.Name, q.On), nil)
	})
	mux.HandleFunc("GET /remote", func(w http.ResponseWriter, r *http.Request) {
		ctx, cancel := context.WithTimeout(r.Context(), 45*time.Second)
		defer cancel()
		devs, err := d.RemoteList(ctx, r.URL.Query().Get("peer"))
		if devs == nil {
			devs = []wire.RemoteDevice{}
		}
		ok(w, err, devs)
	})
	mux.HandleFunc("POST /attach", func(w http.ResponseWriter, r *http.Request) {
		var q AttachReq
		if err := decode(r, &q); err != nil {
			ok(w, err, nil)
			return
		}
		ok(w, d.AddAttachmentMode(q.Peer, q.Device, q.Listen, q.Mode), nil)
	})
	mux.HandleFunc("POST /detach", func(w http.ResponseWriter, r *http.Request) {
		var q AttachReq
		if err := decode(r, &q); err != nil {
			ok(w, err, nil)
			return
		}
		ok(w, d.RemoveAttachment(q.Peer, q.Device), nil)
	})
	return mux
}

// ServeControl serves the control API on ln until ctx ends.
func (d *Daemon) ServeControl(ctx context.Context, ln net.Listener) error {
	srv := &http.Server{Handler: d.Handler(), ReadHeaderTimeout: 10 * time.Second}
	go func() {
		<-ctx.Done()
		sctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		srv.Shutdown(sctx)
	}()
	err := srv.Serve(ln)
	if errors.Is(err, http.ErrServerClosed) {
		return nil
	}
	return err
}
