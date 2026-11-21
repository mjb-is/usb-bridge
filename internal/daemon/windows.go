//go:build windows

package daemon

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/mjb-is/usb-bridge/internal/pump"
	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// On Windows the kernel side is provided by two existing open source projects:
//   - usbipd-win (dorssel/usbipd-win) shares local devices on 127.0.0.1:3240;
//     we bind devices with its CLI and forward imports to it.
//   - usbip-win2 (vadimgrn/usbip-win2) is the virtual host controller; its
//     driver connects to a local port we listen on, and we pump that into the tunnel.

func findExe(name string, candidates ...string) (string, error) {
	if p, err := exec.LookPath(name); err == nil {
		return p, nil
	}
	for _, c := range candidates {
		if _, err := os.Stat(c); err == nil {
			return c, nil
		}
	}
	return "", fmt.Errorf("%s not found", name)
}

func runTool(ctx context.Context, exe string, args ...string) (string, error) {
	ctx, cancel := context.WithTimeout(ctx, 60*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, exe, args...)
	var out bytes.Buffer
	cmd.Stdout = &out
	cmd.Stderr = &out
	err := cmd.Run()
	s := strings.TrimSpace(out.String())
	if err != nil {
		return s, fmt.Errorf("%s %s: %w: %s", filepath.Base(exe), strings.Join(args, " "), err, s)
	}
	return s, nil
}

// ---- host: usbipd-win ----

type winHost struct{}

// NewHostBackend returns the usbipd-win backed host, or nil when usbipd-win is absent.
func NewHostBackend() HostBackend {
	if _, err := usbipdExe(); err != nil {
		return nil
	}
	return &winHost{}
}

func usbipdExe() (string, error) {
	pf := os.Getenv("ProgramFiles")
	return findExe("usbipd.exe", filepath.Join(pf, "usbipd-win", "usbipd.exe"))
}

type usbipdState struct {
	Devices []struct {
		BusID           *string `json:"BusId"`
		ClientIPAddress *string `json:"ClientIPAddress"`
		Description     string  `json:"Description"`
		InstanceID      string  `json:"InstanceId"`
		PersistedGUID   *string `json:"PersistedGuid"`
	} `json:"Devices"`
}

var instRe = regexp.MustCompile(`(?i)^USB\\VID_([0-9A-F]{4})&PID_([0-9A-F]{4})(?:&[^\\]*)?\\(.*)$`)

// ParseUsbipdState turns `usbipd state` JSON into host devices. Exported for tests.
func ParseUsbipdState(b []byte) ([]HostDevice, error) {
	var st usbipdState
	if err := json.Unmarshal(b, &st); err != nil {
		return nil, fmt.Errorf("usbipd state: %w", err)
	}
	var out []HostDevice
	for _, d := range st.Devices {
		if d.BusID == nil || *d.BusID == "" {
			continue // persisted but not plugged in
		}
		m := instRe.FindStringSubmatch(d.InstanceID)
		if m == nil {
			continue
		}
		serial := m[3]
		// Windows invents an instance path like "5&1a2b3c&0&2" when the device has no serial.
		if strings.Contains(serial, "&") {
			serial = ""
		}
		hd := HostDevice{RemoteDevice: wire.RemoteDevice{
			BusID: *d.BusID, VID: strings.ToLower(m[1]), PID: strings.ToLower(m[2]), Serial: serial,
			Product: d.Description, InUse: d.ClientIPAddress != nil, Present: true,
		}}
		hd.Key = hd.VID + ":" + hd.PID
		if serial != "" {
			hd.Key += ":" + serial
		}
		hd.Dev = usbip.Device{BusID: *d.BusID}
		if d.PersistedGUID != nil {
			hd.Driver = "shared"
		}
		out = append(out, hd)
	}
	return out, nil
}

func (h *winHost) Devices() ([]HostDevice, error) {
	exe, err := usbipdExe()
	if err != nil {
		return nil, err
	}
	out, err := runTool(context.Background(), exe, "state")
	if err != nil {
		return nil, err
	}
	return ParseUsbipdState([]byte(out))
}

func validWinBusID(b string) bool {
	return regexp.MustCompile(`^\d{1,3}-\d{1,3}$`).MatchString(b)
}

func (h *winHost) Prepare(busid string) error {
	if !validWinBusID(busid) {
		return fmt.Errorf("invalid busid %q", busid)
	}
	exe, err := usbipdExe()
	if err != nil {
		return err
	}
	_, err = runTool(context.Background(), exe, "bind", "--busid", busid)
	return err
}

func (h *winHost) Release(busid string) error {
	if !validWinBusID(busid) {
		return fmt.Errorf("invalid busid %q", busid)
	}
	exe, err := usbipdExe()
	if err != nil {
		return err
	}
	_, err = runTool(context.Background(), exe, "unbind", "--busid", busid)
	return err
}

func (h *winHost) Export(ctx context.Context, conn net.Conn, busid string) error {
	up, err := net.DialTimeout("tcp", "127.0.0.1:3240", 5*time.Second)
	if err != nil {
		usbip.WriteRepImport(conn, usbip.StError, nil)
		return fmt.Errorf("usbipd-win not reachable on 127.0.0.1:3240: %w", err)
	}
	if err := usbip.WriteReqImport(up, busid); err != nil {
		up.Close()
		usbip.WriteRepImport(conn, usbip.StError, nil)
		return err
	}
	stop := context.AfterFunc(ctx, func() { conn.Close(); up.Close() })
	defer stop()
	// usbipd-win's reply (header and device record) flows back through the pump untouched.
	return pump.Run(conn, up, nil)
}

// ---- client: usbip-win2 ----

type winClient struct {
	mu sync.Mutex
}

// NewClientBackend returns the usbip-win2 backed client, or nil when it is absent.
func NewClientBackend() ClientBackend {
	if _, err := usbipExe(); err != nil {
		return nil
	}
	return &winClient{}
}

func usbipExe() (string, error) {
	pf := os.Getenv("ProgramFiles")
	return findExe("usbip.exe", filepath.Join(pf, "USBip", "usbip.exe"))
}

var portRe = regexp.MustCompile(`(?i)port\s*[:#]?\s*(\d+)`)

type winAttached struct {
	port     int
	done     chan struct{}
	err      error
	once     sync.Once
	detached chan struct{}
	local    net.Conn
	conn     net.Conn
}

func (a *winAttached) Done() <-chan struct{} { return a.done }
func (a *winAttached) Err() error            { <-a.done; return a.err }
func (a *winAttached) Where() string         { return fmt.Sprintf("usbip-win2 port %d", a.port) }

func (a *winAttached) Detach() error {
	var err error
	a.once.Do(func() {
		close(a.detached)
		if exe, e := usbipExe(); e == nil {
			_, err = runTool(context.Background(), exe, "detach", "-p", strconv.Itoa(a.port))
		}
		a.local.Close()
		a.conn.Close()
	})
	<-a.done
	return err
}

func (c *winClient) Attach(ctx context.Context, conn net.Conn, busid string) (Attached, error) {
	exe, err := usbipExe()
	if err != nil {
		conn.Close()
		return nil, err
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	ln, err := net.ListenTCP("tcp", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		conn.Close()
		return nil, err
	}
	defer ln.Close()
	port := ln.Addr().(*net.TCPAddr).Port
	type acc struct {
		c   net.Conn
		err error
	}
	accepted := make(chan acc, 1)
	go func() {
		ln.SetDeadline(time.Now().Add(60 * time.Second))
		lc, err := ln.Accept()
		accepted <- acc{lc, err}
	}()
	type res struct {
		out string
		err error
	}
	ran := make(chan res, 1)
	go func() {
		out, err := runTool(ctx, exe, "--tcp-port", strconv.Itoa(port), "attach", "-r", "127.0.0.1", "-b", busid)
		ran <- res{out, err}
	}()
	// The driver connects first, then the tool returns once the import is done,
	// so the pump must already be running when we wait for the tool.
	var a acc
	select {
	case a = <-accepted:
	case r := <-ran:
		conn.Close()
		ln.Close()
		if r.err == nil {
			r.err = errors.New("usbip attach returned without connecting: " + r.out)
		}
		return nil, r.err
	}
	if a.err != nil {
		conn.Close()
		return nil, fmt.Errorf("usbip-win2 driver did not connect: %w", a.err)
	}
	at := &winAttached{done: make(chan struct{}), detached: make(chan struct{}), local: a.c, conn: conn}
	go func() {
		err := pump.Run(a.c, conn, nil)
		select {
		case <-at.detached:
			err = nil
		default:
			if err == nil {
				err = errors.New("connection closed")
			}
		}
		at.err = err
		close(at.done)
	}()
	r := <-ran
	if r.err != nil {
		a.c.Close()
		conn.Close()
		<-at.done
		return nil, r.err
	}
	if m := portRe.FindStringSubmatch(r.out); m != nil {
		at.port, _ = strconv.Atoi(m[1])
	}
	if at.port <= 0 {
		// Without a port number we could never detach it cleanly.
		a.c.Close()
		conn.Close()
		<-at.done
		return nil, fmt.Errorf("usbip attach: could not read the port number from %q", r.out)
	}
	go func() {
		select {
		case <-ctx.Done():
			at.Detach()
		case <-at.done:
		}
	}()
	return at, nil
}
