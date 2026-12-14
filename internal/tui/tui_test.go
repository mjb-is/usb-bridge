package tui

import (
	"errors"
	"fmt"
	"strings"
	"sync"
	"testing"
	"time"

	tea "github.com/charmbracelet/bubbletea"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

type fakeAPI struct {
	mu       sync.Mutex
	calls    []string
	down     bool
	shared   bool
	serial   bool // the shared device is in serial mode
	noSerial bool // the device is not a serial adapter
	pairErr  error
}

func (f *fakeAPI) rec(s string) {
	f.mu.Lock()
	f.calls = append(f.calls, s)
	f.mu.Unlock()
}

func (f *fakeAPI) has(s string) bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	for _, c := range f.calls {
		if c == s {
			return true
		}
	}
	return false
}

func (f *fakeAPI) last() string {
	f.mu.Lock()
	defer f.mu.Unlock()
	if len(f.calls) == 0 {
		return ""
	}
	return f.calls[len(f.calls)-1]
}

func (f *fakeAPI) Status() (daemon.StatusReply, error) {
	if f.down {
		return daemon.StatusReply{}, errors.New("dial unix: no such file")
	}
	return daemon.StatusReply{
		Name: "loft-pi", Fingerprint: "sha256:a63d6d336ab61837", Listen: "[::]:3241", Version: "test",
		CanShare: true, CanAttach: true,
		Peers: []config.Peer{
			{Name: "homeserver", FP: "sha256:1111", Trusted: true},
			{Name: "office", FP: "sha256:2222", Addr: "10.0.0.5:3241"},
		},
		Attachments: []daemon.AttachmentStatus{{Peer: "office", Device: "046d:c52b", State: "attached", Where: "vhci port 2", Since: time.Now()}},
	}, nil
}

func (f *fakeAPI) Local() ([]daemon.LocalDevice, error) {
	d := daemon.LocalDevice{RemoteDevice: wire.RemoteDevice{BusID: "1-1.3", Key: "10c4:ea60:AAA", Product: "Sonoff", Present: true, Speed: 2},
		Shared: f.shared, CanSerial: !f.noSerial}
	if f.serial {
		d.Mode = wire.ModeSerial
	}
	return []daemon.LocalDevice{d}, nil
}

func (f *fakeAPI) SetShareMode(d, mode string, baud int) (string, error) {
	f.rec("mode " + d + " " + mode)
	return d, nil
}

func (f *fakeAPI) Remote(peer string) ([]wire.RemoteDevice, error) {
	f.rec("remote " + peer)
	return []wire.RemoteDevice{{BusID: "2-1", Key: "046d:c52b", Present: true}, {Key: "0403:6001:X", Present: false},
		{BusID: "2-2", Key: "10c4:ea60:S", Present: true, Modes: []string{"usbip", "serial"}}}, nil
}
func (f *fakeAPI) Share(d string, a []string) (string, error) { f.rec("share " + d); return d, nil }
func (f *fakeAPI) Unshare(d string) error                     { f.rec("unshare " + d); return nil }
func (f *fakeAPI) PairCode() (daemon.PairCode, error) {
	return daemon.PairCode{Code: "7KQD-9MXA-3TRW", Expires: time.Now().Add(10 * time.Minute)}, nil
}
func (f *fakeAPI) Pair(addr, code string, reverse bool) (string, error) {
	s := "pair " + addr + " " + code
	if reverse {
		s += " both"
	}
	f.rec(s)
	return "office", f.pairErr
}
func (f *fakeAPI) SetBothWays(p string, on bool) error {
	f.rec(fmt.Sprintf("both %s %v", p, on))
	return nil
}
func (f *fakeAPI) AttachMode(p, d, listen, mode string) error {
	f.rec("attach " + p + " " + d + " " + mode)
	return nil
}

func (f *fakeAPI) SetPairedOnly(on bool) error {
	f.rec(fmt.Sprintf("paired-only %v", on))
	return nil
}
func (f *fakeAPI) Unpair(n string) error    { f.rec("unpair " + n); return nil }
func (f *fakeAPI) Attach(p, d string) error { f.rec("attach " + p + " " + d); return nil }
func (f *fakeAPI) Detach(p, d string) error { f.rec("detach " + p + " " + d); return nil }

// run executes a command, giving up after a short wait: timers (the refresh
// tick, the cursor blink) are not worth waiting for in tests.
func run(c tea.Cmd) tea.Msg {
	if c == nil {
		return nil
	}
	ch := make(chan tea.Msg, 1)
	go func() { ch <- c() }()
	select {
	case m := <-ch:
		return m
	case <-time.After(200 * time.Millisecond):
		return nil
	}
}

// drive applies a message and then the messages its commands produce, up to
// a few rounds, the way the Bubble Tea runtime would.
func drive(t *testing.T, m Model, msg tea.Msg) Model {
	t.Helper()
	queue := []tea.Msg{msg}
	for round := 0; len(queue) > 0 && round < 8; round++ {
		next := queue[0]
		queue = queue[1:]
		if _, isTick := next.(tickMsg); isTick {
			continue
		}
		nm, cmd := m.Update(next)
		m = nm.(Model)
		out := run(cmd)
		if b, ok := out.(tea.BatchMsg); ok {
			for _, c := range b {
				if r := run(c); r != nil {
					queue = append(queue, r)
				}
			}
		} else if out != nil {
			queue = append(queue, out)
		}
	}
	return m
}

func keys(s string) tea.KeyMsg { return tea.KeyMsg{Type: tea.KeyRunes, Runes: []rune(s)} }

func start(t *testing.T, f *fakeAPI) Model {
	m := New(f)
	m = drive(t, m, tea.WindowSizeMsg{Width: 120, Height: 40})
	return drive(t, m, m.refresh()())
}

func TestTabsAndOverview(t *testing.T) {
	f := &fakeAPI{}
	m := start(t, f)
	if !strings.Contains(m.View(), "node loft-pi") || !strings.Contains(m.View(), "2 peer(s)") {
		t.Fatalf("overview:\n%s", m.View())
	}
	m = drive(t, m, keys("2"))
	if m.tab != tabLocal || !strings.Contains(m.View(), "Sonoff") {
		t.Fatalf("local tab:\n%s", m.View())
	}
	m = drive(t, m, tea.KeyMsg{Type: tea.KeyTab})
	if m.tab != tabPeers {
		t.Fatalf("tab key: %d", m.tab)
	}
}

// Fast typing arrives as one key event with several runes.
func TestBundledKeys(t *testing.T) {
	f := &fakeAPI{}
	m := start(t, f)
	m = drive(t, m, keys("2s"))
	if m.tab != tabLocal || !f.has("share 1-1.3") {
		t.Fatalf("bundled keys ignored: tab %d calls %v", m.tab, f.calls)
	}
}

func TestShareToggle(t *testing.T) {
	f := &fakeAPI{}
	m := start(t, f)
	m = drive(t, m, keys("2"))
	m = drive(t, m, keys("s"))
	if f.last() != "share 1-1.3" {
		t.Fatalf("calls %v", f.calls)
	}
	f.shared = true
	m = drive(t, m, m.refresh()())
	m = drive(t, m, keys("s"))
	if f.last() != "unshare 1-1.3" {
		t.Fatalf("calls %v", f.calls)
	}
}

func TestSerialModeKey(t *testing.T) {
	f := &fakeAPI{}
	m := start(t, f)
	m = drive(t, m, keys("2"))
	// Not shared yet: m shares the adapter as a serial port.
	m = drive(t, m, keys("m"))
	if f.last() != "mode 1-1.3 serial" {
		t.Fatalf("calls %v", f.calls)
	}
	// Shared as a serial port: m goes back to USB/IP.
	f.shared, f.serial = true, true
	m = drive(t, m, m.refresh()())
	if !strings.Contains(m.View(), "serial") {
		t.Fatalf("the list should show the serial mode:\n%s", m.View())
	}
	m = drive(t, m, keys("m"))
	if f.last() != "mode 1-1.3 usbip" {
		t.Fatalf("calls %v", f.calls)
	}
	// A device that is not a serial adapter is refused, nothing is sent.
	f2 := &fakeAPI{noSerial: true}
	m2 := start(t, f2)
	m2 = drive(t, m2, keys("2"))
	m2 = drive(t, m2, keys("m"))
	if f2.last() != "" || !strings.Contains(m2.msg, "serial adapter") {
		t.Fatalf("calls %v msg %q", f2.calls, m2.msg)
	}
}

func TestPeerRemoteAttach(t *testing.T) {
	f := &fakeAPI{}
	m := start(t, f)
	m = drive(t, m, keys("3"))
	// First peer paired with us (no address): cannot list.
	m = drive(t, m, tea.KeyMsg{Type: tea.KeyEnter})
	if !m.msgErr {
		t.Fatal("listing a peer without an address should explain why not")
	}
	m = drive(t, m, keys("j"))
	m = drive(t, m, tea.KeyMsg{Type: tea.KeyEnter})
	if !m.remSel || len(m.remote) != 3 {
		t.Fatalf("remote list not shown: %+v", m.remote)
	}
	m = drive(t, m, keys("m")) // no choice for this one
	if !m.msgErr || strings.HasPrefix(f.last(), "attach") {
		t.Fatalf("m on a device with one mode: %q %v", m.msg, f.calls)
	}
	m = drive(t, m, keys("a"))
	if !f.has("attach office 046d:c52b") {
		t.Fatalf("calls %v", f.calls)
	}
	m = drive(t, m, keys("j"))
	m = drive(t, m, keys("a"))
	if !m.msgErr || !strings.Contains(m.msg, "not plugged in") {
		t.Fatalf("attaching an unplugged device: %q", m.msg)
	}
	m = drive(t, m, keys("j"))
	m = drive(t, m, keys("m"))
	if !f.has("attach office 10c4:ea60:S serial") {
		t.Fatalf("m should attach as a serial port: %v", f.calls)
	}
}

func TestPairForm(t *testing.T) {
	f := &fakeAPI{}
	m := start(t, f)
	m = drive(t, m, keys("p"))
	if m.mode != modePairForm {
		t.Fatal("p should open the pair form")
	}
	for _, r := range "10.0.0.5" {
		m = drive(t, m, keys(string(r)))
	}
	m = drive(t, m, tea.KeyMsg{Type: tea.KeyEnter})
	for _, r := range "7kqd9mxa3trw" {
		m = drive(t, m, keys(string(r)))
	}
	m = drive(t, m, tea.KeyMsg{Type: tea.KeyEnter})
	if f.last() != "pair 10.0.0.5 7kqd9mxa3trw" || m.msg != "paired with office" {
		t.Fatalf("calls %v msg %q", f.calls, m.msg)
	}
}

func TestBothWaysPairAndToggle(t *testing.T) {
	f := &fakeAPI{}
	m := start(t, f)
	m = drive(t, m, keys("p"))
	for _, r := range "10.0.0.5" {
		m = drive(t, m, keys(string(r)))
	}
	m = drive(t, m, tea.KeyMsg{Type: tea.KeyEnter})
	for _, r := range "7kqd9mxa3trw" {
		m = drive(t, m, keys(string(r)))
	}
	m = drive(t, m, tea.KeyMsg{Type: tea.KeyTab})
	m = drive(t, m, keys(" "))
	if !m.both || !strings.Contains(m.View(), "[x] Both ways") {
		t.Fatalf("both ways box not ticked:\n%s", m.View())
	}
	m = drive(t, m, tea.KeyMsg{Type: tea.KeyShiftTab})
	m = drive(t, m, tea.KeyMsg{Type: tea.KeyEnter})
	if f.last() != "pair 10.0.0.5 7kqd9mxa3trw both" {
		t.Fatalf("calls %v", f.calls)
	}
	m = drive(t, m, keys("3"))
	m = drive(t, m, keys("v")) // homeserver has no address: refused with a reason
	if !m.msgErr || strings.HasPrefix(f.last(), "both") {
		t.Fatalf("both ways on a peer without address: %q %v", m.msg, f.calls)
	}
	m = drive(t, m, keys("j"))
	m = drive(t, m, keys("v"))
	if f.last() != "both office true" {
		t.Fatalf("calls %v", f.calls)
	}
}

func TestDetachAndUnpairConfirm(t *testing.T) {
	f := &fakeAPI{}
	m := start(t, f)
	m = drive(t, m, keys("4"))
	m = drive(t, m, keys("d"))
	if f.last() != "detach office 046d:c52b" {
		t.Fatalf("calls %v", f.calls)
	}
	m = drive(t, m, keys("3"))
	m = drive(t, m, keys("u"))
	m = drive(t, m, keys("n"))
	if strings.HasPrefix(f.last(), "unpair") {
		t.Fatal("unpair without confirmation")
	}
	m = drive(t, m, keys("u"))
	m = drive(t, m, keys("y"))
	if f.last() != "unpair homeserver" {
		t.Fatalf("calls %v", f.calls)
	}
}

func TestDaemonDown(t *testing.T) {
	f := &fakeAPI{down: true}
	m := start(t, f)
	if !strings.Contains(m.View(), "Cannot reach the usb-bridge daemon") {
		t.Fatalf("view:\n%s", m.View())
	}
}

func TestPairCodeShown(t *testing.T) {
	f := &fakeAPI{}
	m := start(t, f)
	m = drive(t, m, keys("c"))
	if m.mode != modeShowCode || !strings.Contains(m.View(), "7KQD-9MXA-3TRW") {
		t.Fatalf("code not shown:\n%s", m.View())
	}
	m = drive(t, m, keys("x"))
	if m.mode != modeNormal {
		t.Fatal("any key should close the code box")
	}
}
