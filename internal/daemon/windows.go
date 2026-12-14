//go:build windows

package daemon

import (
	"bytes"
	"context"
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

	"golang.org/x/sys/windows"

	"github.com/mjb-is/usb-bridge/internal/pump"
	"github.com/mjb-is/usb-bridge/internal/usbip"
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

type winHost struct {
	mu    sync.Mutex
	guids map[string]string // busid -> usbipd-win persisted GUID, recorded at bind time
	svc   svcCheck
}

// NewHostBackend returns the usbipd-win backed host. usbipd-win is a separate
// install that may come later: Missing reports whether it is there now, so
// sharing starts working without restarting usb-bridge.
func NewHostBackend() HostBackend {
	return &winHost{guids: map[string]string{}, svc: svcCheck{name: "usbipd"}}
}

// UsbipdMissingNote and UsbipWin2MissingNote are shown by the status page,
// the desktop app and the command line when the driver is not installed.
const (
	UsbipdMissingNote = "Sharing needs usbipd-win, which is not installed. " +
		"Install it from https://github.com/dorssel/usbipd-win/releases, " +
		"or open Settings, Apps, usb-bridge, Modify, tick \"Share this computer's USB devices\" and choose Change. " +
		"usb-bridge finds it without a restart."
	usbipdStoppedNote = "usbipd-win is installed but its service (USBIP Device Host) is not running. " +
		"Restart Windows to finish its installation, or start the service."
	UsbipWin2MissingNote = "Plugging in USB devices from other machines needs usbip-win2, which is not installed (a serial port does not need it). " +
		"Install it from https://github.com/vadimgrn/usbip-win2/releases, or open Settings, Apps, usb-bridge, Modify and choose Change. " +
		"usb-bridge finds it without a restart."
)

// Missing reports whether usbipd-win is installed and its service is running.
func (h *winHost) Missing() string {
	if _, err := usbipdExe(); err != nil {
		return UsbipdMissingNote
	}
	if !h.svc.running() {
		return usbipdStoppedNote
	}
	return ""
}

// ReleaseOnStop: usbipd-win keeps serving a bound device on its own port 3240
// after usb-bridge has stopped (or been removed), so unbind at stop.
func (h *winHost) ReleaseOnStop() bool { return true }

// svcCheck reports whether a Windows service is running, asking the service
// manager at most every few seconds (status is polled by the apps).
type svcCheck struct {
	name string
	mu   sync.Mutex
	at   time.Time
	ok   bool
}

func (s *svcCheck) running() bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	if time.Since(s.at) < 5*time.Second {
		return s.ok
	}
	s.ok, s.at = serviceRunning(s.name), time.Now()
	return s.ok
}

func serviceRunning(name string) bool {
	m, err := windows.OpenSCManager(nil, nil, windows.SC_MANAGER_CONNECT)
	if err != nil {
		return false
	}
	defer windows.CloseServiceHandle(m)
	n, err := windows.UTF16PtrFromString(name)
	if err != nil {
		return false
	}
	s, err := windows.OpenService(m, n, windows.SERVICE_QUERY_STATUS)
	if err != nil {
		return false
	}
	defer windows.CloseServiceHandle(s)
	var st windows.SERVICE_STATUS
	if err := windows.QueryServiceStatus(s, &st); err != nil {
		return false
	}
	return st.CurrentState == windows.SERVICE_RUNNING
}

func (h *winHost) state() ([]byte, error) {
	exe, err := usbipdExe()
	if err != nil {
		return nil, err
	}
	out, err := runTool(context.Background(), exe, "state")
	return []byte(out), err
}

// recordGUIDs remembers the GUID of every bound, plugged-in device, so that
// it can still be unbound after it is unplugged (usbipd-win binds by device).
func (h *winHost) recordGUIDs(state []byte) {
	m, err := ParseUsbipdGUIDs(state)
	if err != nil {
		return
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	for b, g := range m {
		h.guids[b] = g
	}
}

func usbipdExe() (string, error) {
	pf := os.Getenv("ProgramFiles")
	return findExe("usbipd.exe", filepath.Join(pf, "usbipd-win", "usbipd.exe"))
}

func (h *winHost) Devices() ([]HostDevice, error) {
	out, err := h.state()
	if err != nil {
		return nil, err
	}
	h.recordGUIDs(out)
	devs, err := ParseUsbipdState(out)
	MarkTwins(devs)
	return devs, err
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
	if _, err = runTool(context.Background(), exe, "bind", "--busid", busid); err != nil {
		return err
	}
	if st, err := h.state(); err == nil {
		h.recordGUIDs(st)
	}
	return nil
}

func (h *winHost) Release(busid string) error {
	if !validWinBusID(busid) {
		return fmt.Errorf("invalid busid %q", busid)
	}
	exe, err := usbipdExe()
	if err != nil {
		return err
	}
	devs, _ := h.Devices()
	present := false
	for i := range devs {
		if devs[i].BusID == busid {
			present = true
		}
	}
	h.mu.Lock()
	guid := h.guids[busid]
	h.mu.Unlock()
	if present {
		_, err = runTool(context.Background(), exe, "unbind", "--busid", busid)
	} else if guid != "" && ValidGUID(guid) {
		// Unplugged: usbipd-win still has it bound by GUID.
		_, err = runTool(context.Background(), exe, "unbind", "--guid", guid)
	} else {
		return nil // nothing known to release
	}
	if err == nil {
		h.mu.Lock()
		delete(h.guids, busid)
		h.mu.Unlock()
	}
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
	stop := context.AfterFunc(ctx, func() { up.Close(); hardClose(conn) })
	defer stop()
	// usbipd-win's reply (header and device record) flows back through the pump untouched.
	return pump.Run(conn, up, nil)
}

// ---- client: usbip-win2 ----

type winClient struct {
	mu sync.Mutex
}

// NewClientBackend returns the usbip-win2 backed client. Like usbipd-win,
// usbip-win2 may be installed later: Missing reports whether it is there now.
func NewClientBackend() ClientBackend {
	return &winClient{}
}

// Missing reports whether usbip-win2 is installed.
func (c *winClient) Missing() string {
	if _, err := usbipExe(); err != nil {
		return UsbipWin2MissingNote
	}
	return ""
}

func usbipExe() (string, error) {
	pf := os.Getenv("ProgramFiles")
	return findExe("usbip.exe", filepath.Join(pf, "USBip", "usbip.exe"))
}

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
		// --once: usb-bridge owns reconnection; the driver must not retry on
		// its own against our one-shot local listener. --terse prints the port.
		out, err := runTool(ctx, exe, "--tcp-port", strconv.Itoa(port), "attach", "-r", "127.0.0.1", "-b", busid, "--once", "--terse")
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
	at.port = ParseAttachPort(r.out)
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
