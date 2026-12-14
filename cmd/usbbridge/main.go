// Command usbbridge shares USB devices between machines over an encrypted,
// paired tunnel, using the operating system's own USB/IP drivers.
package main

import (
	"context"
	"crypto"
	"crypto/tls"
	"encoding/json"
	"errors"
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
	"github.com/mjb-is/usb-bridge/internal/rto"
	"github.com/mjb-is/usb-bridge/internal/ui"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

var version = "dev"

const usage = `usbbridge: share USB devices between machines over an encrypted tunnel

Usage: usbbridge [--dir DIR] <command> [arguments]

Run on every machine:
  daemon [--listen ADDR] [--name NAME] [--link-timeout SECONDS] [--debug]
         [--paired-only on|off] [--no-mdns] [--rto-min MS|off|default]
         [--web ADDR [--web-allow IP,CIDR,..|any] [--web-login on|off|auto]
          [--web-tls on|off|auto] [--web-cert FILE --web-key FILE]]
                               run the node (normally started as a service);
                               --web also serves the web interface (HTTPS
                               and a password by default)
  status                       this node, its peers, shares and attachments
  discover [--seconds N]       usb-bridge nodes on the local network (mDNS),
                               including ESP32 boards
  tui                          full-screen terminal interface

On the machine with the USB device:
  local                        list local USB devices
  share DEVICE [--allow P,..] [--serial [--baud N] | --usbip]
                               share a device (busid like 3-1, or vid:pid[:serial]);
                               --serial shares a USB serial adapter as a network
                               serial port, --usbip (the default) over USB/IP
  unshare DEVICE               stop sharing and give the device back
  pair-code                    show a one-time code for a new peer (10 minutes)

On the machine that wants to use it:
  pair HOST[:PORT] CODE [--both-ways]
                               pair with another node using its code, to use
                               its devices; --both-ways lets it use the
                               devices shared here in return
  both-ways PEER on|off        turn that on or off for an existing peer
  remote PEER                  list devices PEER shares with you
  attach PEER DEVICE [--usbip | --serial [--listen HOST:PORT]]
                               attach a remote device and keep it attached.
                               A USB serial adapter can be plugged in here
                               (--usbip) or be a network serial port (--serial,
                               default 127.0.0.1, first free port from 7000);
                               without either, as the other node offers it
  detach PEER DEVICE           detach it and stop reconnecting

When the machine with the device cannot accept connections (behind NAT,
on a mobile network), pair from it instead with --both-ways (or --reverse, the
same thing): it keeps a connection open to HOST, so HOST can use its devices.
  reverse PEER on|off          stop or start those connections; unlike
                               both-ways off, PEER stays trusted

Other:
  unpair PEER                  forget a peer
  paired-only on|off           on (default): only paired machines can connect,
                               new ones only while a pairing code is shown
  rto-cleanup                  Linux: remove host routes an earlier run added to
                               shorten TCP's retransmit timeout (run as root,
                               with the daemon stopped; packages do it on removal)
  web reset-password           web page password back to the default (admin)
  web set-password             set it from standard input (8 characters or more)
  service install [DAEMON OPTIONS] | uninstall | start | stop
                               Windows: run the daemon as a service, for
                               example: service install --web :8443 --web-allow any
                               (Linux: packaging/linux/install.sh)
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
	case "web":
		err = webCommand(p, rest)
	case "rto-cleanup":
		// Used by the package removal scripts: remove the host routes this
		// node's earlier runs added (Linux), then exit.
		rto.New(rto.NewKernel(), rto.Options{Min: rto.DefaultMin, StatePath: filepath.Join(p.Dir, rto.StateName), Log: slog.Default()}).Cleanup()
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
	web := fs.String("web", "", "also serve the web interface on this address (for example :8443)")
	webAllow := fs.String("web-allow", "", "comma separated addresses or ranges (CIDR), besides loopback, allowed to use the web interface; any for all")
	webLogin := fs.String("web-login", "auto", "web page password: on, off, or auto (off only behind Home Assistant ingress)")
	webTLS := fs.String("web-tls", "auto", "HTTPS for the web page: on, off, or auto (off only behind Home Assistant ingress)")
	webCert := fs.String("web-cert", "", "certificate file (PEM) for the web page instead of the self-signed one")
	webKey := fs.String("web-key", "", "key file (PEM) for --web-cert")
	noShare := fs.Bool("no-share", false, "do not share this computer's devices (set by the Windows setup program when sharing is not chosen); devices shared before are given back")
	pairedOnly := fs.String("paired-only", "", "on: only paired keys finish the connection, new keys only while a pairing code is active (default); off: any key (saved)")
	noMDNS := fs.Bool("no-mdns", false, "do not announce this node on the local network (mDNS)")
	rtoMin := fs.String("rto-min", "", "minimum TCP retransmit timeout in milliseconds for connections used to attach a peer's device (Linux), off, or default (60) (saved)")
	if err := fs.Parse(args); err != nil {
		return err
	}
	var rtoMinVal **int // nil: leave the saved setting; else the value to save
	if *rtoMin != "" {
		var v *int
		switch *rtoMin {
		case "default":
		case "off", "no", "false":
			z := 0
			v = &z
		default:
			n, err := strconv.Atoi(*rtoMin)
			if err != nil || n < 1 || n > config.MaxRTOMinMs {
				return fmt.Errorf("--rto-min must be off, default, or 1 to %d (milliseconds)", config.MaxRTOMinMs)
			}
			v = &n
		}
		rtoMinVal = &v
	}
	var pairedOnlyVal *bool
	switch *pairedOnly {
	case "":
	case "on", "true", "yes":
		v := true
		pairedOnlyVal = &v
	case "off", "false", "no":
		v := false
		pairedOnlyVal = &v
	default:
		return errors.New("--paired-only must be on or off")
	}
	allowList := strings.Split(*webAllow, ",")
	ingress := ui.IngressOnly(allowList)
	onOff := func(flag, v string) (bool, error) {
		switch v {
		case "on", "true", "yes":
			return true, nil
		case "off", "false", "no":
			return false, nil
		case "auto", "":
			return !ingress, nil
		}
		return false, fmt.Errorf("--%s must be on, off or auto", flag)
	}
	useLogin, err := onOff("web-login", *webLogin)
	if err != nil {
		return err
	}
	useTLS, err := onOff("web-tls", *webTLS)
	if err != nil {
		return err
	}
	if (*webCert == "") != (*webKey == "") {
		return errors.New("--web-cert and --web-key go together")
	}
	if *webCert != "" {
		useTLS = true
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
	if pairedOnlyVal != nil {
		if err := store.Update(func(c *config.Config) error { c.PairedOnly = pairedOnlyVal; return nil }); err != nil {
			return err
		}
	}
	if rtoMinVal != nil {
		if err := store.Update(func(c *config.Config) error { c.RTOMinMs = *rtoMinVal; return nil }); err != nil {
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
	host := daemon.NewHostBackend()
	if *noShare {
		host = daemon.SharingOff(host)
	}
	d := daemon.New(store, id, host, daemon.NewClientBackend(), log)
	d.RTO = rto.New(rto.NewKernel(), rto.Options{
		Min:       time.Duration(store.Get().RTOMin()) * time.Millisecond,
		StatePath: filepath.Join(p.Dir, rto.StateName),
		Log:       log,
	})
	d.RTO.Cleanup() // routes an earlier run left behind
	defer d.RTO.Close()
	if m := d.ShareMissing(); m != "" {
		log.Warn("sharing local devices is not available now", "why", m)
	}
	if m := d.AttachMissing(); m != "" {
		log.Warn("attaching remote devices is not available now", "why", m)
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
			var tlsConf *tls.Config
			switch {
			case *webCert != "":
				if tlsConf, err = ui.FileTLS(*webCert, *webKey); err != nil {
					return err
				}
			case useTLS:
				signer, _ := id.Cert.PrivateKey.(crypto.Signer)
				var sum string
				if tlsConf, sum, err = ui.SelfSignedTLS(signer, store.Get().Name); err != nil {
					return fmt.Errorf("web interface certificate: %w", err)
				}
				log.Info("web interface certificate (self-signed, from the node key)", "sha256", sum)
			}
			if !useLogin {
				if ingress {
					log.Info("web interface without its own login: only Home Assistant ingress may reach it")
				} else {
					log.Warn("web interface WITHOUT a login: everyone allowed by --web-allow controls this node")
				}
			}
			opts := ui.Options{Allow: allowList, Login: useLogin, Dir: p.Dir}
			go func() {
				if err := ui.Serve(ctx, *web, opts, tlsConf, app, log); err != nil {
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

// webCommand manages the web page password from the machine itself (the
// way back in when it is forgotten). It needs access to the state directory
// (root on Linux, Administrator on Windows); a running daemon notices the
// change and ends every web login.
func webCommand(p paths.Paths, args []string) error {
	if len(args) != 1 {
		return errors.New("usage: usbbridge web reset-password | set-password (reads standard input)")
	}
	if _, err := os.Stat(p.Dir); err != nil {
		return fmt.Errorf("state directory %s: %w (run as root or Administrator)", p.Dir, err)
	}
	switch args[0] {
	case "reset-password":
		if err := ui.ResetPassword(p.Dir); err != nil {
			return err
		}
		fmt.Println("The web page password is the default again:", ui.DefaultPassword)
		fmt.Println("Pairing and sharing from the web page stay off until it is changed.")
		return nil
	case "set-password":
		b, err := io.ReadAll(io.LimitReader(os.Stdin, 1024))
		if err != nil {
			return err
		}
		pw := strings.TrimRight(string(b), "\r\n")
		if pw == ui.DefaultPassword {
			return errors.New("that is the default password: use reset-password for it")
		}
		if err := ui.SetPassword(p.Dir, pw); err != nil {
			return err
		}
		fmt.Println("Web page password set.")
		return nil
	}
	return fmt.Errorf("unknown web command %q", args[0])
}
