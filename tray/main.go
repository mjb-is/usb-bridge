// Command usbbridge-tray is the usb-bridge tray icon: every paired node's
// devices, each available, attached here, or in use by another machine, with
// attach and detach a click away; nodes on the network not paired yet; and the
// way into the full app. Like the CLI and the desktop app it is a client of
// the local usb-bridge service.
package main

import (
	"context"
	_ "embed"
	"errors"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sync"
	"time"

	"fyne.io/systray"

	"github.com/mjb-is/usb-bridge/internal/paths"
	"github.com/mjb-is/usb-bridge/internal/ui"
	"github.com/mjb-is/usb-bridge/internal/view"
)

var version = "dev"

//go:embed icon.png
var iconPNG []byte

//go:embed icon.ico
var iconICO []byte

func main() {
	dir := flag.String("dir", "", "state directory of the node to control (testing)")
	print := flag.Bool("print", false, "print the menu once as text and exit")
	atLogin := flag.String("start-at-login", "", "on or off: start the tray icon at login, then exit (the Windows installer also uses default and remove)")
	now := flag.Bool("start-now", false, "start the tray icon for the users logged in now, then exit (the Windows installer uses it)")
	flag.Parse()
	if *atLogin != "" || *now {
		var err error
		if *atLogin != "" {
			err = loginCommand(*atLogin)
		}
		if *now && err == nil {
			err = startNow()
		}
		if err != nil {
			fmt.Fprintln(os.Stderr, "usbbridge-tray:", err)
			os.Exit(1)
		}
		return
	}
	p := paths.Default()
	if *dir != "" {
		p = paths.For(*dir)
	}
	t := &tray{app: ui.New(p.Socket), dir: *dir, atLogin: startAtLogin()}
	if *print {
		t.refreshUnpaired()
		fmt.Print(menuText(buildMenu(t.snapshot())))
		return
	}
	if *dir == "" && !onlyOne() {
		return // one icon is enough
	}
	if runtime.GOOS == "linux" {
		// Linux desktops leave a left click to the program (Cinnamon shows no
		// menu for it), so it opens the app; the menu is on the right click.
		// Windows shows the menu on either click by itself.
		systray.SetOnTapped(func() { t.run(item{Action: actOpen}) })
	}
	systray.Run(t.ready, func() {})
}

type tray struct {
	app *ui.App
	dir string

	mu       sync.Mutex
	unpaired []ui.Found
	atLogin  bool               // starts at login
	drawn    string             // the menu last drawn, as text
	gen      context.CancelFunc // stops the click handlers of the last drawing
	kick     chan struct{}      // refresh now (after a click)
}

func (t *tray) snapshot() snapshot {
	t.mu.Lock()
	un, login := t.unpaired, t.atLogin
	t.mu.Unlock()
	o := t.app.GetOverview()
	if !o.Reachable {
		return snapshot{Err: o.Error, AtLogin: login}
	}
	nodes, err := t.app.GetDevices()
	if err != nil {
		return snapshot{Err: err.Error(), AtLogin: login}
	}
	return snapshot{Overview: o, Nodes: nodes, Unpaired: stillUnpaired(un, o), AtLogin: login}
}

// stillUnpaired drops the machines paired since the network was last looked
// at (every 30 s), so one paired in the app leaves the list at once.
func stillUnpaired(found []ui.Found, o ui.Overview) []ui.Found {
	paired := map[string]bool{o.Key: true}
	for _, p := range o.Peers {
		paired[p.Key] = true
	}
	var out []ui.Found
	for _, f := range found {
		if f.Key == "" || !paired[f.Key] {
			out = append(out, f)
		}
	}
	return out
}

func (t *tray) refreshUnpaired() {
	f, err := t.app.GetUnpaired()
	if err != nil {
		return
	}
	t.mu.Lock()
	t.unpaired = f
	t.mu.Unlock()
}

func (t *tray) ready() {
	if runtime.GOOS == "windows" {
		systray.SetIcon(iconICO)
	} else {
		systray.SetIcon(iconPNG)
	}
	systray.SetTooltip("usb-bridge")
	t.kick = make(chan struct{}, 1)
	go func() { // nodes on the network: mDNS takes 2 s, so not every refresh
		for {
			t.refreshUnpaired()
			t.poke()
			time.Sleep(30 * time.Second)
		}
	}()
	go func() {
		for {
			t.redraw()
			select {
			case <-t.kick:
			case <-time.After(3 * time.Second):
			}
		}
	}()
}

func (t *tray) poke() {
	select {
	case t.kick <- struct{}{}:
	default:
	}
}

// redraw rebuilds the menu, but only when it changed (a menu that redraws
// while open closes under the user's pointer on some desktops).
func (t *tray) redraw() {
	s := t.snapshot()
	m := buildMenu(s)
	text := menuText(m)
	systray.SetTooltip(tooltip(s))
	t.mu.Lock()
	same := text == t.drawn
	t.mu.Unlock()
	if same {
		return
	}
	t.mu.Lock()
	if t.gen != nil {
		t.gen()
	}
	ctx, cancel := context.WithCancel(context.Background())
	t.gen, t.drawn = cancel, text
	t.mu.Unlock()
	systray.ResetMenu()
	for _, it := range m {
		t.add(ctx, nil, it)
	}
}

func (t *tray) add(ctx context.Context, parent *systray.MenuItem, it item) {
	if it.Sep {
		if parent == nil {
			systray.AddSeparator()
		} else {
			parent.AddSeparator()
		}
		return
	}
	var mi *systray.MenuItem
	switch {
	case parent == nil && (it.Checked || it.Toggle):
		mi = systray.AddMenuItemCheckbox(it.Title, it.Tip, it.Checked)
	case parent == nil:
		mi = systray.AddMenuItem(it.Title, it.Tip)
	case it.Checked || it.Toggle:
		mi = parent.AddSubMenuItemCheckbox(it.Title, it.Tip, it.Checked)
	default:
		mi = parent.AddSubMenuItem(it.Title, it.Tip)
	}
	if it.Disabled {
		mi.Disable()
	}
	for _, sub := range it.Sub {
		t.add(ctx, mi, sub)
	}
	if it.Action == "" {
		return
	}
	go func() {
		for {
			select {
			case <-ctx.Done():
				return
			case <-mi.ClickedCh:
				t.run(it)
			}
		}
	}()
}

// run carries out a click, and says so when it did not work.
func (t *tray) run(it item) {
	var err error
	switch it.Action {
	case actAttach:
		err = t.app.AttachMode(it.Peer, it.Device, it.Mode)
	case actDetach:
		err = t.app.Detach(it.Peer, it.Device)
	case actDetachAll:
		err = t.detachAll()
	case actOpen:
		err = t.openApp()
	case actPair:
		err = t.openApp("--pair", it.Addr)
	case actLogin:
		err = setStartAtLogin(!it.Checked)
		on := startAtLogin()
		t.mu.Lock()
		t.atLogin = on
		t.mu.Unlock()
	case actQuit:
		systray.Quit()
		return
	}
	if err != nil {
		tell(err.Error())
	}
	t.poke()
}

func (t *tray) detachAll() error {
	o := t.app.GetOverview()
	var errs []error
	for _, a := range o.Attachments {
		if err := t.app.Detach(a.Peer, a.Device); err != nil {
			errs = append(errs, err)
		}
	}
	return errors.Join(errs...)
}

// openApp starts the desktop app, which is installed next to the tray.
func (t *tray) openApp(args ...string) error {
	exe, err := os.Executable()
	if err != nil {
		return err
	}
	name := "usbbridge-gui"
	if runtime.GOOS == "windows" {
		name += ".exe"
	}
	gui := filepath.Join(filepath.Dir(exe), name)
	if _, err := os.Stat(gui); err != nil {
		if gui, err = exec.LookPath(name); err != nil {
			return fmt.Errorf("Could not find the usb-bridge app (%s). Put it in the same folder as the tray icon.", name)
		}
	}
	if t.dir != "" {
		args = append([]string{"--dir", t.dir}, args...)
	}
	cmd := exec.Command(gui, args...)
	if err := cmd.Start(); err != nil {
		return err
	}
	go cmd.Wait()
	return nil
}

// tooltip sums up the state for the icon's hover text.
func tooltip(s snapshot) string {
	if s.Err != "" {
		return "usb-bridge: service not reachable"
	}
	here, waiting, down := 0, 0, 0
	for _, n := range s.Nodes {
		if n.Error != "" {
			down++
		}
		for _, d := range n.Devices {
			if d.Avail == view.AttachedHere {
				here++
				if d.Attachment != "" && d.Attachment != "attached" {
					waiting++
				}
			}
		}
	}
	tip := fmt.Sprintf("usb-bridge: %d attached here", here)
	if waiting > 0 {
		tip += fmt.Sprintf(", %d reconnecting", waiting)
	}
	if down > 0 {
		tip += fmt.Sprintf(", %d node(s) not reachable", down)
	}
	return tip
}
