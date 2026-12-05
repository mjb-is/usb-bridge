// Command usbbridge shares USB devices between machines over an encrypted,
// paired tunnel, using the operating system's own USB/IP drivers.
package main

import (
	"context"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log/slog"
	"net"
	"os"
	"os/signal"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/identity"
	"github.com/mjb-is/usb-bridge/internal/mdns"
	"github.com/mjb-is/usb-bridge/internal/paths"
	"github.com/mjb-is/usb-bridge/internal/ui"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

var version = "dev"

const usage = `usbbridge: share USB devices between machines over an encrypted tunnel

Usage: usbbridge [--dir DIR] <command> [arguments]

Run on every machine:
  daemon [--listen ADDR] [--name NAME] [--link-timeout SECONDS] [--debug]
         [--web ADDR [--web-allow IP,..]] [--no-mdns]
                               run the node (normally started as a service);
                               --web also serves the web interface
  status                       this node, its peers, shares and attachments
  discover [--seconds N]       usb-bridge nodes on the local network (mDNS),
                               including ESP32 boards
  tui                          full-screen terminal interface

On the machine with the USB device:
  local                        list local USB devices
  share DEVICE [--allow P,..]  share a device (busid like 3-1, or vid:pid[:serial])
  unshare DEVICE               stop sharing and give the device back
  pair-code                    show a one-time code for a new peer (10 minutes)

On the machine that wants to use it:
  pair HOST[:PORT] CODE        pair with another node using its code
  remote PEER                  list devices PEER shares with you
  attach PEER DEVICE           attach a remote device and keep it attached
         [--listen HOST:PORT]  a device in serial mode (ESP32) is offered as a
                               network serial port here instead (default
                               127.0.0.1, first free port from 7000)
  detach PEER DEVICE           detach it and stop reconnecting

When the machine with the device cannot accept connections (behind NAT,
on a mobile network), pair from it instead and add --reverse:
  pair HOST[:PORT] CODE --reverse
                               pair with HOST and keep a connection open to
                               it, so HOST can use the devices shared here
  reverse PEER on|off          turn that on or off for an existing peer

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
	case "discover":
		err = runDiscover(rest)
	case "tui":
		err = runTUI(p)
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
	web := fs.String("web", "", "also serve the web interface on this address (for example 127.0.0.1:8099)")
	webAllow := fs.String("web-allow", "", "comma separated addresses, besides loopback, allowed to use the web interface")
	noMDNS := fs.Bool("no-mdns", false, "do not announce this node on the local network (mDNS)")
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
	id, replaced, err := identity.LoadOrCreateReport(p.Dir, store.Get().Name)
	if err != nil {
		return err
	}
	if replaced {
		log.Warn("replaced this node's old Ed25519 key with an ECDSA P-256 key; peers must pair with it again (old key kept as node.key.old)",
			"fingerprint", identity.ShortFP(id.FP))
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
		if *web != "" {
			app := ui.New(p.Socket)
			app.NoDaemon = "The usb-bridge service is starting or has stopped. Check the log."
			go func() {
				if err := ui.Serve(ctx, *web, strings.Split(*webAllow, ","), app, log); err != nil {
					log.Error("web interface", "err", err)
				}
			}()
		}
		if !*noMDNS {
			if port := listenPort(store.Get().Listen); port > 0 {
				role := "both"
				switch {
				case d.Host == nil && d.Client != nil:
					role = "use"
				case d.Client == nil && d.Host != nil:
					role = "share"
				}
				ad := mdns.Advert{Name: store.Get().Name, Port: port, FP: id.FP, Role: role, Version: version}
				go func() {
					if err := mdns.Serve(ctx, ad, log); err != nil {
						log.Warn("mDNS: not announcing this node", "err", err)
					}
				}()
			}
		}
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

// listenPort is the port of a listen address such as ":3241", or 0.
func listenPort(addr string) int {
	if addr == "" {
		addr = ":3241"
	}
	_, p, err := net.SplitHostPort(addr)
	if err != nil {
		return 0
	}
	n, err := strconv.Atoi(p)
	if err != nil {
		return 0
	}
	return n
}

// runDiscover lists usb-bridge nodes on the local network (mDNS): other
// machines running the daemon and ESP32 boards.
func runDiscover(args []string) error {
	fs := flag.NewFlagSet("discover", flag.ContinueOnError)
	secs := fs.Int("seconds", 3, "how long to listen for answers")
	asJSON := fs.Bool("json", false, "print JSON")
	if err := fs.Parse(args); err != nil {
		return err
	}
	nodes, err := mdns.Browse(context.Background(), time.Duration(*secs)*time.Second)
	if err != nil {
		return err
	}
	if *asJSON {
		return json.NewEncoder(os.Stdout).Encode(nodes)
	}
	if len(nodes) == 0 {
		fmt.Println("No usb-bridge nodes answered. Nodes announce themselves with mDNS (UDP 5353) on the local network only.")
		return nil
	}
	fmt.Printf("%-20s %-22s %-6s %-20s %s\n", "NAME", "ADDRESS", "ROLE", "KEY", "WEB PAGE")
	for _, n := range nodes {
		web := "-"
		if n.Web != "" {
			host := strings.TrimSuffix(n.Host, ".")
			if len(n.Addrs) > 0 {
				host = n.Addrs[0]
			}
			web = n.Web + "://" + host + "/"
		}
		fmt.Printf("%-20s %-22s %-6s %-20s %s\n", n.Name, n.Addr(), n.Role, identity.ShortFP(n.FP), web)
	}
	fmt.Println("\nPair with one: usbbridge pair ADDRESS CODE (the code comes from that node).")
	return nil
}
