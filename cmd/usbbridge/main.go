// Command usbbridge shares USB devices between machines over an encrypted,
// paired tunnel, using the operating system's own USB/IP drivers.
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"log/slog"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"syscall"
	"text/tabwriter"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/identity"
	"github.com/mjb-is/usb-bridge/internal/paths"
	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

var version = "dev"

const usage = `usbbridge: share USB devices between machines over an encrypted tunnel

Usage: usbbridge [--dir DIR] <command> [arguments]

Run on every machine:
  daemon [--listen ADDR] [--name NAME] [--link-timeout SECONDS] [--debug]
                               run the node (normally started as a service)
  status                       this node, its peers, shares and attachments

On the machine with the USB device:
  local                        list local USB devices
  share DEVICE [--allow P,..]  share a device (busid like 3-1, or vid:pid[:serial])
  unshare DEVICE               stop sharing and give the device back
  pair-code                    show a one-time code for a new peer (10 minutes)

On the machine that wants to use it:
  pair HOST[:PORT] CODE        pair with another node using its code
  remote PEER                  list devices PEER shares with you
  attach PEER DEVICE           attach a remote device and keep it attached
  detach PEER DEVICE           detach it and stop reconnecting

Other:
  unpair PEER                  forget a peer
  service install|uninstall|start|stop
                               Windows: run the daemon as a service
                               (Linux: packaging/linux/usb-bridge.service)
  version                      print the version

--dir DIR uses DIR for state and the control socket instead of the system
location, so several nodes can run on one machine for testing.
`

func main() {
	daemon.Version = version
	fs := flag.NewFlagSet("usbbridge", flag.ContinueOnError)
	dir := fs.String("dir", "", "state directory")
	fs.Usage = func() { fmt.Fprint(os.Stderr, usage) }
	if err := fs.Parse(os.Args[1:]); err != nil {
		os.Exit(2)
	}
	p := paths.Default()
	if *dir != "" {
		p = paths.For(*dir)
	}
	args := fs.Args()
	if len(args) == 0 {
		fs.Usage()
		os.Exit(2)
	}
	cmd, rest := args[0], args[1:]
	var err error
	switch cmd {
	case "daemon":
		err = runDaemon(p, rest)
	case "service":
		err = serviceCommand(rest)
	case "version", "--version", "-v":
		fmt.Println("usbbridge", version)
	case "help", "-h", "--help":
		fmt.Print(usage)
	default:
		err = runClient(p, cmd, rest)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, "usbbridge:", err)
		os.Exit(1)
	}
}

func defaultName() string {
	h, err := os.Hostname()
	if err != nil || !config.ValidName(h) {
		return "node"
	}
	if i := strings.IndexByte(h, '.'); i > 0 {
		h = h[:i]
	}
	return strings.ToLower(h)
}

func runDaemon(p paths.Paths, args []string) error {
	fs := flag.NewFlagSet("daemon", flag.ContinueOnError)
	listen := fs.String("listen", "", "listen address (default from config, :3241)")
	name := fs.String("name", "", "node name on first run (default: host name)")
	debug := fs.Bool("debug", false, "debug logging")
	linkTimeout := fs.Int("link-timeout", 0, "seconds a stalled link is kept before reconnecting (default 120; saved)")
	if err := fs.Parse(args); err != nil {
		return err
	}
	level := slog.LevelInfo
	if *debug {
		level = slog.LevelDebug
	}
	if err := paths.EnsureStateDir(p); err != nil {
		return err
	}
	var logOut io.Writer = os.Stderr
	asService := runningAsService()
	if asService {
		// A Windows service has no console: log to a file in the state dir.
		f, err := os.OpenFile(filepath.Join(p.Dir, "usbbridge.log"), os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o600)
		if err != nil {
			return err
		}
		defer f.Close()
		logOut = f
	}
	log := slog.New(slog.NewTextHandler(logOut, &slog.HandlerOptions{Level: level}))
	n := defaultName()
	if *name != "" {
		if !config.ValidName(*name) {
			return fmt.Errorf("invalid node name %q", *name)
		}
		n = *name
	}
	store, err := config.Open(p.Config(), n)
	if err != nil {
		return err
	}
	if *listen != "" {
		if err := store.Update(func(c *config.Config) error { c.Listen = *listen; return nil }); err != nil {
			return err
		}
	}
	if *linkTimeout != 0 {
		if *linkTimeout < 20 || *linkTimeout > 900 {
			return fmt.Errorf("--link-timeout %d out of range 20 to 900 seconds", *linkTimeout)
		}
		if err := store.Update(func(c *config.Config) error { c.LinkTimeout = *linkTimeout; return nil }); err != nil {
			return err
		}
	}
	wire.SetLinkTimeout(time.Duration(store.Get().LinkTimeoutSeconds()) * time.Second)
	id, err := identity.LoadOrCreate(p.Dir, store.Get().Name)
	if err != nil {
		return err
	}
	loadModules(log)
	d := daemon.New(store, id, daemon.NewHostBackend(), daemon.NewClientBackend(), log)
	if d.Host == nil {
		log.Warn("sharing local devices is not available on this machine (see README for the driver it needs)")
	}
	if d.Client == nil {
		log.Warn("attaching remote devices is not available on this machine (see README for the driver it needs)")
	}
	run := func(ctx context.Context) error {
		ctl, err := paths.ListenControl(p)
		if err != nil {
			return fmt.Errorf("control socket: %w", err)
		}
		defer os.Remove(p.Socket)
		go func() {
			if err := d.ServeControl(ctx, ctl); err != nil {
				log.Error("control API", "err", err)
			}
		}()
		err = d.Run(ctx)
		if err != nil {
			log.Error("daemon stopped", "err", err)
		}
		return err
	}
	if asService {
		return runService(run)
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	return run(ctx)
}

// ---- client side of the control API ----

type api struct {
	hc *http.Client
}

func newAPI(p paths.Paths) *api {
	return &api{hc: &http.Client{
		Timeout: 90 * time.Second,
		Transport: &http.Transport{DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) {
			var d net.Dialer
			return d.DialContext(ctx, "unix", p.Socket)
		}},
	}}
}

func (a *api) do(method, path string, in, out any) error {
	var body io.Reader
	if in != nil {
		b, err := json.Marshal(in)
		if err != nil {
			return err
		}
		body = bytes.NewReader(b)
	}
	req, err := http.NewRequest(method, "http://usbbridge"+path, body)
	if err != nil {
		return err
	}
	resp, err := a.hc.Do(req)
	if err != nil {
		var ne *net.OpError
		if errors.As(err, &ne) {
			return fmt.Errorf("cannot reach the usbbridge daemon (is it running? are you root/Administrator or in the usb-bridge group?): %w", err)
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

func need(args []string, n int, what string) error {
	if len(args) < n {
		return fmt.Errorf("missing argument: %s", what)
	}
	return nil
}

func runClient(p paths.Paths, cmd string, args []string) error {
	a := newAPI(p)
	tw := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	defer tw.Flush()
	switch cmd {
	case "status":
		var s daemon.StatusReply
		if err := a.do("GET", "/status", nil, &s); err != nil {
			return err
		}
		fmt.Fprintf(tw, "Node:\t%s (version %s)\n", s.Name, s.Version)
		fmt.Fprintf(tw, "Key:\t%s\n", identity.ShortFP(s.Fingerprint))
		fmt.Fprintf(tw, "Listening:\t%s\n", s.Listen)
		fmt.Fprintf(tw, "Can share:\t%v\tCan attach:\t%v\n", s.CanShare, s.CanAttach)
		fmt.Fprintf(tw, "\nPeers (%d):\n", len(s.Peers))
		for _, pr := range s.Peers {
			addr := pr.Addr
			if addr == "" {
				addr = "(connects to us)"
			}
			fmt.Fprintf(tw, "  %s\t%s\t%s\n", pr.Name, addr, identity.ShortFP(pr.FP))
		}
		fmt.Fprintf(tw, "\nShared devices (%d):\n", len(s.Shares))
		for _, sh := range s.Shares {
			allow := "all peers"
			if len(sh.Allow) > 0 {
				allow = strings.Join(sh.Allow, ", ")
			}
			fmt.Fprintf(tw, "  %s\t%s\n", sh.Device, allow)
		}
		fmt.Fprintf(tw, "\nIn use by peers (%d):\n", len(s.Sessions))
		for _, se := range s.Sessions {
			fmt.Fprintf(tw, "  %s\t%s\tsince %s\n", se.BusID, se.Peer, se.Started.Format(time.DateTime))
		}
		fmt.Fprintf(tw, "\nAttachments (%d):\n", len(s.Attachments))
		for _, at := range s.Attachments {
			line := fmt.Sprintf("  %s\t%s\t%s", at.Peer, at.Device, at.State)
			if at.Where != "" {
				line += "\t" + at.Where
			}
			if at.State != "attached" && at.LastErr != "" {
				line += "\t" + at.LastErr
			}
			fmt.Fprintln(tw, line)
		}
	case "local":
		var devs []daemon.LocalDevice
		if err := a.do("GET", "/local", nil, &devs); err != nil {
			return err
		}
		fmt.Fprintln(tw, "BUSID\tKEY\tCLASS\tSPEED\tSHARED\tIN USE\tDESCRIPTION")
		for _, d := range devs {
			inUse := yes(d.InUse)
			if d.InUseBy != "" {
				inUse = d.InUseBy
			}
			fmt.Fprintf(tw, "%s\t%s\t%s\t%s\t%s\t%s\t%s\n", d.BusID, d.Key, d.Class, speedShort(d.Speed), yes(d.Shared), inUse, describe(&d.RemoteDevice))
		}
	case "share":
		if err := need(args, 1, "DEVICE"); err != nil {
			return err
		}
		fs := flag.NewFlagSet("share", flag.ContinueOnError)
		allow := fs.String("allow", "", "comma separated peer names (default all)")
		if err := fs.Parse(args[1:]); err != nil {
			return err
		}
		var list []string
		for _, s := range strings.Split(*allow, ",") {
			if s = strings.TrimSpace(s); s != "" {
				list = append(list, s)
			}
		}
		var r daemon.DeviceReq
		if err := a.do("POST", "/share", daemon.ShareReq{Device: args[0], Allow: list}, &r); err != nil {
			return err
		}
		fmt.Printf("Shared %s as %s", args[0], r.Device)
		if !strings.Contains(r.Device, ":") {
			fmt.Print(" (the device has no serial number, so the share is tied to this USB port)")
		}
		fmt.Println()
		if len(list) == 0 {
			fmt.Println("Usable by every node that paired with this one using a code from 'usbbridge pair-code'.")
		}
	case "unshare":
		if err := need(args, 1, "DEVICE"); err != nil {
			return err
		}
		if err := a.do("POST", "/unshare", daemon.DeviceReq{Device: args[0]}, nil); err != nil {
			return err
		}
		fmt.Println("Stopped sharing", args[0])
	case "pair-code":
		var pc daemon.PairCode
		if err := a.do("POST", "/pair-code", nil, &pc); err != nil {
			return err
		}
		var s daemon.StatusReply
		a.do("GET", "/status", nil, &s)
		fmt.Printf("Pairing code: %s\n", pc.Code)
		fmt.Printf("Valid until %s, for one use.\n", pc.Expires.Local().Format("15:04:05"))
		fmt.Printf("On the other machine run:  usbbridge pair <this-host>%s %s\n", portSuffix(s.Listen), pc.Code)
	case "pair":
		if err := need(args, 2, "HOST[:PORT] CODE"); err != nil {
			return err
		}
		var r daemon.NameReq
		if err := a.do("POST", "/pair", daemon.PairReq{Addr: args[0], Code: strings.Join(args[1:], "")}, &r); err != nil {
			return err
		}
		fmt.Printf("Paired with %s. See what it shares: usbbridge remote %s\n", r.Name, r.Name)
	case "unpair":
		if err := need(args, 1, "PEER"); err != nil {
			return err
		}
		if err := a.do("POST", "/unpair", daemon.NameReq{Name: args[0]}, nil); err != nil {
			return err
		}
		fmt.Println("Unpaired", args[0])
	case "remote":
		if err := need(args, 1, "PEER"); err != nil {
			return err
		}
		var devs []wire.RemoteDevice
		if err := a.do("GET", "/remote?peer="+url.QueryEscape(args[0]), nil, &devs); err != nil {
			return err
		}
		fmt.Fprintln(tw, "BUSID\tKEY\tCLASS\tSPEED\tSTATE\tDESCRIPTION")
		for _, d := range devs {
			state := "free"
			switch {
			case !d.Present:
				state = "unplugged"
			case d.InUse && d.InUseBy != "":
				state = "in use (by " + d.InUseBy + ")"
			case d.InUse:
				state = "in use"
			}
			fmt.Fprintf(tw, "%s\t%s\t%s\t%s\t%s\t%s\n", dash(d.BusID), d.Key, d.Class, speedShort(d.Speed), state, describe(&d))
		}
	case "attach", "detach":
		if err := need(args, 2, "PEER DEVICE"); err != nil {
			return err
		}
		if err := a.do("POST", "/"+cmd, daemon.AttachReq{Peer: args[0], Device: args[1]}, nil); err != nil {
			return err
		}
		if cmd == "attach" {
			fmt.Printf("Attaching %s from %s (kept attached; see 'usbbridge status')\n", args[1], args[0])
		} else {
			fmt.Printf("Detached %s from %s\n", args[1], args[0])
		}
	default:
		return fmt.Errorf("unknown command %q (try 'usbbridge help')", cmd)
	}
	return nil
}

func yes(b bool) string {
	if b {
		return "yes"
	}
	return "-"
}

func dash(s string) string {
	if s == "" {
		return "-"
	}
	return s
}

func describe(d *wire.RemoteDevice) string {
	s := strings.TrimSpace(d.Manufacturer + " " + d.Product)
	if s == "" {
		return "-"
	}
	return s
}

func speedShort(s uint32) string {
	switch s {
	case usbip.SpeedLow:
		return "1.5M"
	case usbip.SpeedFull:
		return "12M"
	case usbip.SpeedHigh:
		return "480M"
	case usbip.SpeedSuper:
		return "5G"
	case usbip.SpeedSuperPlus:
		return "10G+"
	}
	return "-"
}

func portSuffix(listen string) string {
	_, port, err := net.SplitHostPort(listen)
	if err != nil || port == fmt.Sprint(config.DefaultPort) {
		return ""
	}
	return ":" + port
}
