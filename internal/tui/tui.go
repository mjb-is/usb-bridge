// Package tui is the full-screen terminal interface (usbbridge tui). It is a
// client of the daemon's control API, like the CLI and the GUI.
package tui

import (
	"fmt"
	"strings"
	"time"

	"github.com/charmbracelet/bubbles/textinput"
	tea "github.com/charmbracelet/bubbletea"
	"github.com/charmbracelet/lipgloss"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/identity"
	"github.com/mjb-is/usb-bridge/internal/view"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// API is the part of the control API client the TUI uses.
type API interface {
	Status() (daemon.StatusReply, error)
	Local() ([]daemon.LocalDevice, error)
	Remote(peer string) ([]wire.RemoteDevice, error)
	Share(device string, allow []string) (string, error)
	SetShareMode(device, mode string, baud int) (string, error)
	Unshare(device string) error
	PairCode() (daemon.PairCode, error)
	Pair(addr, code string, bothWays bool) (string, error)
	SetBothWays(peer string, on bool) error
	SetPairedOnly(on bool) error
	Unpair(name string) error
	Attach(peer, device string) error
	AttachMode(peer, device, listen, mode string) error
	Detach(peer, device string) error
}

const (
	tabOverview = iota
	tabLocal
	tabPeers
	tabAttach
	numTabs
)

var tabNames = []string{"Overview", "This machine", "Peers", "Attachments"}

type mode int

const (
	modeNormal mode = iota
	modePairForm
	modeConfirmUnpair
	modeShowCode
	modeHelp
)

// Model is the Bubble Tea model.
type Model struct {
	api     API
	tab     int
	cursor  [numTabs]int
	width   int
	height  int
	mode    mode
	status  daemon.StatusReply
	local   []daemon.LocalDevice
	remote  []wire.RemoteDevice
	remPeer string // peer whose devices are listed
	remSel  bool   // focus is on the remote device list
	remCur  int
	code    daemon.PairCode
	msg     string
	msgErr  bool
	err     error // daemon unreachable
	inputs  []textinput.Model
	focus   int  // pair form: 0 address, 1 code, 2 both ways
	both    bool // pair form: both ways
	busy    bool
}

// pairFields is the number of focusable items in the pair form.
const pairFields = 3

// New builds the model.
func New(api API) Model {
	addr := textinput.New()
	addr.Placeholder = "host or host:port"
	addr.CharLimit = 255
	code := textinput.New()
	code.Placeholder = "XXXX-XXXX-XXXX"
	code.CharLimit = 20
	return Model{api: api, inputs: []textinput.Model{addr, code}}
}

// Messages.
type (
	tickMsg    time.Time
	refreshMsg struct {
		status daemon.StatusReply
		local  []daemon.LocalDevice
		err    error
	}
	remoteMsg struct {
		peer string
		devs []wire.RemoteDevice
		err  error
	}
	doneMsg struct {
		text string
		err  error
	}
	codeMsg struct {
		code daemon.PairCode
		err  error
	}
)

func tick() tea.Cmd {
	return tea.Tick(2*time.Second, func(t time.Time) tea.Msg { return tickMsg(t) })
}

func (m Model) refresh() tea.Cmd {
	api := m.api
	return func() tea.Msg {
		s, err := api.Status()
		if err != nil {
			return refreshMsg{err: err}
		}
		var l []daemon.LocalDevice
		if s.CanShare {
			l, _ = api.Local()
		}
		return refreshMsg{status: s, local: l}
	}
}

func (m Model) loadRemote(peer string) tea.Cmd {
	api := m.api
	return func() tea.Msg {
		d, err := api.Remote(peer)
		return remoteMsg{peer: peer, devs: d, err: err}
	}
}

// action runs a control API call in the background and reports the result.
func action(text string, f func() error) tea.Cmd {
	return func() tea.Msg { return doneMsg{text: text, err: f()} }
}

// Init starts the refresh loop.
func (m Model) Init() tea.Cmd { return tea.Batch(m.refresh(), tick()) }

func (m *Model) setMsg(s string, isErr bool) { m.msg, m.msgErr = s, isErr }

func (m Model) count(tab int) int {
	switch tab {
	case tabLocal:
		return len(m.local)
	case tabPeers:
		return len(m.status.Peers)
	case tabAttach:
		return len(m.status.Attachments)
	}
	return 0
}

func clamp(v, n int) int {
	if v >= n {
		v = n - 1
	}
	if v < 0 {
		v = 0
	}
	return v
}

// Update handles events.
func (m Model) Update(msg tea.Msg) (tea.Model, tea.Cmd) {
	switch msg := msg.(type) {
	case tea.WindowSizeMsg:
		m.width, m.height = msg.Width, msg.Height
		return m, nil
	case tickMsg:
		return m, tea.Batch(m.refresh(), tick())
	case refreshMsg:
		m.err = msg.err
		if msg.err == nil {
			m.status, m.local = msg.status, msg.local
			for t := 0; t < numTabs; t++ {
				m.cursor[t] = clamp(m.cursor[t], m.count(t))
			}
		}
		return m, nil
	case remoteMsg:
		m.busy = false
		if msg.err != nil {
			m.setMsg("could not list "+msg.peer+": "+msg.err.Error(), true)
			return m, nil
		}
		m.remPeer, m.remote, m.remSel, m.remCur = msg.peer, msg.devs, true, 0
		if len(msg.devs) == 0 {
			m.setMsg(msg.peer+" shares nothing with this machine", false)
		} else {
			m.setMsg(fmt.Sprintf("%d device(s) shared by %s: a attaches, esc goes back", len(msg.devs), msg.peer), false)
		}
		return m, nil
	case doneMsg:
		m.busy = false
		if msg.err != nil {
			m.setMsg(msg.err.Error(), true)
		} else {
			m.setMsg(msg.text, false)
		}
		cmds := []tea.Cmd{m.refresh()}
		if m.remPeer != "" && m.tab == tabPeers {
			cmds = append(cmds, m.loadRemote(m.remPeer))
		}
		return m, tea.Batch(cmds...)
	case codeMsg:
		m.busy = false
		if msg.err != nil {
			m.setMsg(msg.err.Error(), true)
			m.mode = modeNormal
			return m, nil
		}
		m.code, m.mode = msg.code, modeShowCode
		return m, nil
	case tea.KeyMsg:
		// Keys typed quickly (or pasted) can arrive as one event with several
		// runes. Outside the text form, treat each as its own key press.
		if m.mode != modePairForm && msg.Type == tea.KeyRunes && len(msg.Runes) > 1 && !msg.Paste {
			var cmds []tea.Cmd
			var model tea.Model = m
			for _, r := range msg.Runes {
				var cmd tea.Cmd
				model, cmd = model.(Model).key(tea.KeyMsg{Type: tea.KeyRunes, Runes: []rune{r}, Alt: msg.Alt})
				cmds = append(cmds, cmd)
			}
			return model, tea.Batch(cmds...)
		}
		return m.key(msg)
	}
	return m, nil
}

func (m Model) key(k tea.KeyMsg) (tea.Model, tea.Cmd) {
	s := k.String()
	if s == "ctrl+c" {
		return m, tea.Quit
	}
	switch m.mode {
	case modePairForm:
		return m.pairFormKey(k)
	case modeConfirmUnpair:
		m.mode = modeNormal
		if s == "y" || s == "Y" {
			p := m.status.Peers[m.cursor[tabPeers]].Name
			m.busy = true
			if m.remPeer == p {
				m.remPeer, m.remote, m.remSel = "", nil, false
			}
			return m, action("unpaired "+p, func() error { return m.api.Unpair(p) })
		}
		m.setMsg("unpair cancelled", false)
		return m, nil
	case modeShowCode, modeHelp:
		m.mode = modeNormal
		return m, nil
	}

	switch s {
	case "q":
		return m, tea.Quit
	case "?":
		m.mode = modeHelp
		return m, nil
	case "tab", "right", "l":
		if !m.remSel {
			m.tab = (m.tab + 1) % numTabs
		}
		return m, nil
	case "shift+tab", "left", "h":
		if !m.remSel {
			m.tab = (m.tab + numTabs - 1) % numTabs
		}
		return m, nil
	case "1", "2", "3", "4":
		m.tab, m.remSel = int(s[0]-'1'), false
		return m, nil
	case "up", "k":
		if m.remSel {
			m.remCur = clamp(m.remCur-1, len(m.remote))
		} else {
			m.cursor[m.tab] = clamp(m.cursor[m.tab]-1, m.count(m.tab))
		}
		return m, nil
	case "down", "j":
		if m.remSel {
			m.remCur = clamp(m.remCur+1, len(m.remote))
		} else {
			m.cursor[m.tab] = clamp(m.cursor[m.tab]+1, m.count(m.tab))
		}
		return m, nil
	case "esc":
		m.remSel = false
		return m, nil
	case "r":
		m.setMsg("refreshed", false)
		return m, m.refresh()
	case "c":
		m.busy = true
		return m, func() tea.Msg { c, err := m.api.PairCode(); return codeMsg{c, err} }
	case "p":
		m.mode, m.focus, m.both = modePairForm, 0, false
		for i := range m.inputs {
			m.inputs[i].SetValue("")
			m.inputs[i].Blur()
		}
		m.inputs[0].Focus()
		return m, textinput.Blink
	}
	if m.busy {
		return m, nil
	}
	switch m.tab {
	case tabOverview:
		if s == "o" {
			on := !m.status.PairedOnly
			text := "any machine can connect now (unpaired ones are refused after connecting)"
			if on {
				text = "only paired machines can connect now (new ones while a pairing code is shown)"
			}
			m.busy = true
			return m, action(text, func() error { return m.api.SetPairedOnly(on) })
		}
	case tabLocal:
		if len(m.local) == 0 {
			return m, nil
		}
		d := m.local[m.cursor[tabLocal]]
		switch s {
		case "s", "enter", " ":
			if d.Shared {
				m.busy = true
				return m, action("stopped sharing "+d.Key, func() error { return m.api.Unshare(d.BusID) })
			}
			m.busy = true
			return m, action("shared "+d.Key, func() error { _, err := m.api.Share(d.BusID, nil); return err })
		case "m":
			// Serial port mode: share the adapter as a network serial port, or
			// switch a shared device between a serial port and USB/IP.
			if d.Mode != wire.ModeSerial && !d.CanSerial {
				m.setMsg("that device does not look like a serial adapter: it can only be shared over USB/IP", true)
				return m, nil
			}
			to, text := config.ModeSerial, "shared "+d.Key+" as a serial port"
			if d.Mode == wire.ModeSerial {
				to, text = config.ModeUSBIP, "shared "+d.Key+" over USB/IP"
			}
			m.busy = true
			return m, action(text, func() error { _, err := m.api.SetShareMode(d.BusID, to, 0); return err })
		}
	case tabPeers:
		if m.remSel && len(m.remote) > 0 {
			d := m.remote[m.remCur]
			if s == "a" || s == "enter" || s == "m" {
				spec := d.Key
				if !d.Present || spec == "" {
					m.setMsg("that device is not plugged in on "+m.remPeer, true)
					return m, nil
				}
				peer := m.remPeer
				if s == "m" {
					// The way it is not offered now.
					if len(d.Modes) < 2 {
						m.setMsg("there is only one way to attach that device: press a", true)
						return m, nil
					}
					to, how := config.ModeSerial, "a serial port"
					if d.CurrentMode() == wire.ModeSerial {
						to, how = config.ModeUSBIP, "a USB device"
					}
					m.busy = true
					return m, action("attaching "+spec+" from "+peer+" as "+how+" (see Attachments)", func() error { return m.api.AttachMode(peer, spec, "", to) })
				}
				m.busy = true
				return m, action("attaching "+spec+" from "+peer+" (see Attachments)", func() error { return m.api.Attach(peer, spec) })
			}
			return m, nil
		}
		if len(m.status.Peers) == 0 {
			return m, nil
		}
		p := m.status.Peers[m.cursor[tabPeers]]
		switch s {
		case "enter", "o":
			if p.Addr == "" && !m.connectsIn(p.Name) {
				m.setMsg(p.Name+" paired with this machine and has no address here; to use its devices, turn on both ways for this machine on "+p.Name, true)
				return m, nil
			}
			m.busy = true
			m.setMsg("asking "+p.Name+"...", false)
			return m, m.loadRemote(p.Name)
		case "v":
			if p.ShareOnly {
				m.setMsg(p.Name+" only shares its own devices; it cannot use devices from other machines", true)
				return m, nil
			}
			if p.Addr == "" {
				m.setMsg(p.Name+" paired with this machine: both ways is set on "+p.Name+" (to stop it using devices here, unpair it)", true)
				return m, nil
			}
			on := !p.Trusted
			text := p.Name + " can no longer use this machine's devices"
			if on {
				text = "both ways: " + p.Name + " can use this machine's shared devices"
			}
			m.busy = true
			return m, action(text, func() error { return m.api.SetBothWays(p.Name, on) })
		case "u", "delete":
			m.mode = modeConfirmUnpair
			return m, nil
		}
	case tabAttach:
		if len(m.status.Attachments) == 0 {
			return m, nil
		}
		a := m.status.Attachments[m.cursor[tabAttach]]
		if s == "d" || s == "delete" {
			m.busy = true
			return m, action("detached "+a.Device, func() error { return m.api.Detach(a.Peer, a.Device) })
		}
	}
	return m, nil
}

// connectsIn reports whether peer currently has reverse connections to us.
func (m Model) connectsIn(peer string) bool {
	for _, l := range m.status.Links {
		if l.Direction == "in" && strings.EqualFold(l.Peer, peer) && l.Waiting > 0 {
			return true
		}
	}
	return false
}

func (m Model) focusPair(f int) (Model, tea.Cmd) {
	if m.focus < len(m.inputs) {
		m.inputs[m.focus].Blur()
	}
	m.focus = (f + pairFields) % pairFields
	if m.focus < len(m.inputs) {
		m.inputs[m.focus].Focus()
		return m, textinput.Blink
	}
	return m, nil
}

func (m Model) pairFormKey(k tea.KeyMsg) (tea.Model, tea.Cmd) {
	switch k.String() {
	case "esc":
		m.mode = modeNormal
		return m, nil
	case "tab", "down":
		return m.focusPair(m.focus + 1)
	case "shift+tab", "up":
		return m.focusPair(m.focus - 1)
	case " ", "x":
		if m.focus == 2 {
			m.both = !m.both
			return m, nil
		}
	case "enter":
		if m.focus == 0 {
			return m.focusPair(1)
		}
		addr := strings.TrimSpace(m.inputs[0].Value())
		code := strings.TrimSpace(m.inputs[1].Value())
		if addr == "" || code == "" {
			m.setMsg("enter both the address and the code", true)
			return m, nil
		}
		m.mode, m.busy = modeNormal, true
		m.setMsg("pairing with "+addr+"...", false)
		api, both := m.api, m.both
		return m, func() tea.Msg {
			name, err := api.Pair(addr, code, both)
			text := "paired with " + name
			if both {
				text += ", both ways (one way if it only shares its own devices)"
			}
			return doneMsg{text: text, err: err}
		}
	}
	if m.focus >= len(m.inputs) {
		return m, nil
	}
	var cmd tea.Cmd
	m.inputs[m.focus], cmd = m.inputs[m.focus].Update(k)
	return m, cmd
}

// ---- rendering ----

var (
	titleStyle = lipgloss.NewStyle().Bold(true)
	tabOn      = lipgloss.NewStyle().Bold(true).Padding(0, 1).Reverse(true)
	tabOff     = lipgloss.NewStyle().Padding(0, 1).Faint(true)
	selStyle   = lipgloss.NewStyle().Reverse(true)
	dimStyle   = lipgloss.NewStyle().Faint(true)
	errStyle   = lipgloss.NewStyle().Foreground(lipgloss.Color("9"))
	okStyle    = lipgloss.NewStyle().Foreground(lipgloss.Color("10"))
	warnStyle  = lipgloss.NewStyle().Foreground(lipgloss.Color("11"))
	boxStyle   = lipgloss.NewStyle().Border(lipgloss.RoundedBorder()).Padding(1, 2)
)

func stateStyled(state string) string {
	switch state {
	case "attached":
		return okStyle.Render(state)
	case "waiting", "lost":
		return warnStyle.Render(state)
	}
	return state
}

func row(sel bool, s string) string {
	if sel {
		return selStyle.Render("> " + s)
	}
	return "  " + s
}

func trunc(s string, n int) string {
	if n <= 3 || len(s) <= n {
		return s
	}
	return s[:n-3] + "..."
}

// View renders the screen.
func (m Model) View() string {
	var b strings.Builder
	head := titleStyle.Render("usb-bridge")
	if m.err == nil && m.status.Name != "" {
		head += dimStyle.Render(fmt.Sprintf("  node %s  key %s  %s", m.status.Name, identity.ShortFP(m.status.Fingerprint), m.status.Version))
	}
	b.WriteString(head + "\n")
	var tabs []string
	for i, n := range tabNames {
		label := fmt.Sprintf("%d %s", i+1, n)
		if i == m.tab {
			tabs = append(tabs, tabOn.Render(label))
		} else {
			tabs = append(tabs, tabOff.Render(label))
		}
	}
	b.WriteString(strings.Join(tabs, " ") + "\n\n")

	if m.err != nil {
		b.WriteString(errStyle.Render("Cannot reach the usb-bridge daemon.") + "\n")
		b.WriteString(dimStyle.Render(m.err.Error()) + "\n\n")
		b.WriteString("Start it (systemctl start usb-bridge / usbbridge service start) and make sure\nyou are root/Administrator or in the usb-bridge group. Retrying every 2 s.\n")
	} else {
		switch m.mode {
		case modePairForm:
			b.WriteString(m.viewPairForm())
		case modeConfirmUnpair:
			p := m.status.Peers[m.cursor[tabPeers]].Name
			b.WriteString(boxStyle.Render(fmt.Sprintf("Unpair %s?\n\nIt will lose access to this machine's devices and\nits attachments here are removed.\n\ny = yes, any other key = no", p)))
		case modeShowCode:
			b.WriteString(boxStyle.Render(fmt.Sprintf("Pairing code\n\n    %s\n\nValid until %s, for one use.\nOn the other machine: usbbridge pair <this-host> %s\n(or press p in its TUI)\n\nany key to close",
				titleStyle.Render(m.code.Code), m.code.Expires.Local().Format("15:04:05"), m.code.Code)))
		case modeHelp:
			b.WriteString(boxStyle.Render(helpText))
		default:
			b.WriteString(m.viewTab())
		}
	}
	b.WriteString("\n")
	if m.msg != "" {
		if m.msgErr {
			b.WriteString(errStyle.Render(m.msg) + "\n")
		} else {
			b.WriteString(okStyle.Render(m.msg) + "\n")
		}
	}
	b.WriteString(dimStyle.Render(m.footer()))
	return b.String()
}

const helpText = `Keys

  1-4, tab, left/right   switch tab
  up/down (or k/j)       move
  r                      refresh now
  c                      show a pairing code for a new peer
  p                      pair with another machine (address + code)
  q, ctrl+c              quit

Overview:       o            paired only on/off (on: only paired
                             machines can connect, new ones while
                             a pairing code is shown)
This machine:   s / enter    share or stop sharing the selected device
                m            share a USB serial adapter as a network
                             serial port; on a shared device, switch
                             between serial port and USB/IP
Peers:          enter        list what the peer shares
                a            attach the selected remote device
                m            attach a serial adapter the other way:
                             as a serial port, or as a USB device
                u            unpair the selected peer
                v            both ways on/off (on: the peer can use
                             the devices shared here too)
                esc          back to the peer list
Attachments:    d            detach

any key to close`

func (m Model) footer() string {
	switch m.tab {
	case tabLocal:
		return "s share/unshare   m serial port/USB/IP   c pairing code   p pair   ? help   q quit"
	case tabPeers:
		if m.remSel {
			return "a attach   m attach the other way (serial port/USB)   esc back   ? help   q quit"
		}
		return "enter list devices   u unpair   v both ways on/off   p pair   c code   ? help   q quit"
	case tabAttach:
		return "d detach   ? help   q quit"
	}
	return "o paired only on/off   c pairing code   p pair   ? help   q quit"
}

func (m Model) viewPairForm() string {
	box := "[ ]"
	if m.both {
		box = "[x]"
	}
	rev := box + " Both ways: the other machine can also use the devices\n    shared here (without it, only this machine uses the other's)"
	if m.focus == 2 {
		rev = selStyle.Render(rev)
	}
	return boxStyle.Render("Pair with another machine\n\n" +
		"Address  " + m.inputs[0].View() + "\n" +
		"Code     " + m.inputs[1].View() + "\n\n" +
		rev + "\n\n" +
		dimStyle.Render("Get the code on the other machine with c (TUI) or usbbridge pair-code.\ntab moves, space ticks the box, enter on the code pairs, esc cancels"))
}

func (m Model) viewTab() string {
	var b strings.Builder
	s := m.status
	w := m.width
	if w <= 0 {
		w = 100
	}
	switch m.tab {
	case tabOverview:
		fmt.Fprintf(&b, "Listening on %s\n", s.Listen)
		fmt.Fprintf(&b, "Accepts %s\n", view.AcceptText(s.PairedOnly, s.PairingUntil))
		if s.Refused > 0 {
			fmt.Fprintf(&b, "Refused %d unpaired connection(s) since start, %d address(es) blocked now\n", s.Refused, s.Blocked)
		}
		fmt.Fprintf(&b, "Can share devices: %s    Can attach devices: %s\n", view.Yes(s.CanShare), view.Yes(s.CanAttach))
		for _, n := range []string{s.ShareNote, s.AttachNote} {
			if n != "" {
				b.WriteString(warnStyle.Width(w).Render(n) + "\n")
			}
		}
		b.WriteString("\n")
		fmt.Fprintf(&b, "%d peer(s), %d shared device(s), %d in use by peers, %d attachment(s)\n\n", len(s.Peers), len(s.Shares), len(s.Sessions), len(s.Attachments))
		if len(s.Sessions) > 0 {
			b.WriteString(titleStyle.Render("In use by peers") + "\n")
			for _, se := range s.Sessions {
				fmt.Fprintf(&b, "  %-10s %-16s since %s\n", se.BusID, se.Peer, se.Started.Local().Format("15:04:05"))
			}
			b.WriteString("\n")
		}
		if len(s.Attachments) > 0 {
			b.WriteString(titleStyle.Render("Attachments") + "\n")
			for _, a := range s.Attachments {
				fmt.Fprintf(&b, "  %-16s %-44s %s\n", a.Peer, trunc(a.Device, 44), stateStyled(a.State))
			}
		}
		if len(s.Peers) == 0 {
			b.WriteString(dimStyle.Render("No peers yet. Press c here to show a code, or p to pair with a code from another machine.") + "\n")
		}
	case tabLocal:
		if !s.CanShare {
			n := s.ShareNote
			if n == "" {
				n = "Sharing is not available on this machine (usbip-host / usbipd-win missing)."
			}
			b.WriteString(warnStyle.Width(w).Render(n) + "\n")
			break
		}
		b.WriteString(dimStyle.Render(fmt.Sprintf("  %-8s %-6s %-8s %-7s %-7s %-12s %s", "BUSID", "SPEED", "CLASS", "SHARED", "MODE", "IN USE", "DEVICE")) + "\n")
		for i := range m.local {
			d := &m.local[i]
			inUse := view.Yes(d.InUse)
			if d.InUseBy != "" {
				inUse = d.InUseBy
			}
			line := fmt.Sprintf("%-8s %-6s %-8s %-7s %-7s %-12s %s", d.BusID, view.Speed(d.Speed), view.Dash(d.Class), view.Yes(d.Shared), view.LocalModeText(*d), trunc(inUse, 12), trunc(view.Describe(&d.RemoteDevice)+"  "+d.Key, w-58))
			b.WriteString(row(i == m.cursor[tabLocal], line) + "\n")
		}
		if len(m.local) == 0 {
			b.WriteString(dimStyle.Render("  no USB devices found") + "\n")
		}
	case tabPeers:
		if len(s.Peers) == 0 {
			b.WriteString(dimStyle.Render("No peers. p pairs with another machine using its code; c shows a code for this one.") + "\n")
			break
		}
		for i, p := range s.Peers {
			kind := "we use its devices"
			switch {
			case p.ShareOnly:
			case p.Addr == "" && m.connectsIn(p.Name):
				kind = "both ways (it connects in)"
			case p.Addr == "":
				kind = "uses our devices"
			case p.Trusted:
				kind = "both ways"
			}
			line := fmt.Sprintf("%-18s %-24s %-19s %s", p.Name, view.Dash(p.Addr), identity.ShortFP(p.FP), kind)
			b.WriteString(row(i == m.cursor[tabPeers] && !m.remSel, line) + "\n")
			if lt := view.LinkText(p, s.Links); lt != "" {
				b.WriteString(dimStyle.Render("    "+trunc(lt, w-6)) + "\n")
			}
		}
		if m.remPeer != "" {
			b.WriteString("\n" + titleStyle.Render("Shared by "+m.remPeer) + "\n")
			for i := range m.remote {
				d := &m.remote[i]
				line := fmt.Sprintf("%-8s %-6s %-8s %-24s %s", view.Dash(d.BusID), view.Speed(d.Speed), view.Dash(d.Class), view.RemoteStateHere(d, m.remPeer, s.Attachments), trunc(view.Describe(d)+"  "+d.Key, w-56))
				b.WriteString(row(m.remSel && i == m.remCur, line) + "\n")
			}
		}
	case tabAttach:
		if len(s.Attachments) == 0 {
			b.WriteString(dimStyle.Render("Nothing attached. Go to Peers, choose a peer with enter and a device with a.") + "\n")
			break
		}
		for i, a := range s.Attachments {
			detail := a.Where
			if a.State != "attached" && a.LastErr != "" {
				detail = a.LastErr
			}
			line := fmt.Sprintf("%-16s %-40s %-10s %s", a.Peer, trunc(a.Device, 40), a.State, trunc(detail, w-74))
			if i == m.cursor[tabAttach] {
				b.WriteString(selStyle.Render("> "+line) + "\n")
			} else {
				b.WriteString("  " + strings.Replace(line, a.State, stateStyled(a.State), 1) + "\n")
			}
		}
	}
	return b.String()
}

// Run starts the TUI.
func Run(api API) error {
	_, err := tea.NewProgram(New(api), tea.WithAltScreen()).Run()
	return err
}
