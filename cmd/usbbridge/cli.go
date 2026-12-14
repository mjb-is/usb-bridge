package main

import (
	"errors"
	"flag"
	"fmt"
	"net"
	"os"
	"strings"
	"text/tabwriter"
	"time"

	"github.com/mjb-is/usb-bridge/internal/client"
	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/identity"
	"github.com/mjb-is/usb-bridge/internal/paths"
	"github.com/mjb-is/usb-bridge/internal/view"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

func need(args []string, n int, what string) error {
	if len(args) < n {
		return fmt.Errorf("missing argument: %s", what)
	}
	return nil
}

func runClient(p paths.Paths, cmd string, args []string) error {
	c := client.New(p.Socket)
	tw := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	defer tw.Flush()
	switch cmd {
	case "status":
		s, err := c.Status()
		if err != nil {
			return err
		}
		fmt.Fprintf(tw, "Node:\t%s (version %s)\n", s.Name, s.Version)
		fmt.Fprintf(tw, "Key:\t%s\n", identity.ShortFP(s.Fingerprint))
		fmt.Fprintf(tw, "Listening:\t%s\n", s.Listen)
		fmt.Fprintf(tw, "Accepts:\t%s\n", view.AcceptText(s.PairedOnly, s.PairingUntil))
		if s.Refused > 0 || s.Blocked > 0 {
			fmt.Fprintf(tw, "Refused:\t%d unpaired connection(s), %d dropped early, %d address(es) blocked now\n", s.Refused, s.Dropped, s.Blocked)
		}
		fmt.Fprintf(tw, "Can share:\t%v\tCan attach:\t%v\n", s.CanShare, s.CanAttach)
		for _, n := range []string{s.ShareNote, s.AttachNote} {
			if n != "" {
				fmt.Fprintf(tw, "Note: %s\n", n)
			}
		}
		fmt.Fprintf(tw, "\nPeers (%d):\n", len(s.Peers))
		for _, pr := range s.Peers {
			addr := pr.Addr
			if addr == "" {
				addr = "(connects to us)"
			}
			fmt.Fprintf(tw, "  %s\t%s\t%s\t%s\n", pr.Name, addr, identity.ShortFP(pr.FP), view.LinkText(pr, s.Links))
		}
		fmt.Fprintf(tw, "\nShared devices (%d):\n", len(s.Shares))
		for _, sh := range s.Shares {
			fmt.Fprintf(tw, "  %s\t%s\t%s\n", sh.Device, view.ShareModeText(sh), view.AllowText(sh.Allow))
		}
		fmt.Fprintf(tw, "\nIn use by peers (%d):\n", len(s.Sessions))
		for _, se := range s.Sessions {
			kind := ""
			if se.Serial {
				kind = " (serial port)"
			}
			fmt.Fprintf(tw, "  %s\t%s\tsince %s%s\n", se.BusID, se.Peer, se.Started.Format(time.DateTime), kind)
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
		devs, err := c.Local()
		if err != nil {
			return err
		}
		fmt.Fprintln(tw, "BUSID\tKEY\tCLASS\tSPEED\tSHARED\tMODE\tIN USE\tDESCRIPTION")
		for _, d := range devs {
			inUse := view.Yes(d.InUse)
			if d.InUseBy != "" {
				inUse = d.InUseBy
			}
			desc := view.Describe(&d.RemoteDevice)
			if d.SerialPort != "" {
				desc += " (serial port " + d.SerialPort + ")"
			}
			fmt.Fprintf(tw, "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", d.BusID, d.Key, view.Dash(d.Class), view.Speed(d.Speed), view.Yes(d.Shared), view.LocalModeText(d), inUse, desc)
		}
	case "share":
		if err := need(args, 1, "DEVICE"); err != nil {
			return err
		}
		fs := flag.NewFlagSet("share", flag.ContinueOnError)
		allow := fs.String("allow", "", "comma separated peer names (default all trusted peers)")
		serial := fs.Bool("serial", false, "share the adapter as a network serial port instead of over USB/IP")
		usbipMode := fs.Bool("usbip", false, "share the device over USB/IP (the default for a new share)")
		baud := fs.Int("baud", 0, "with --serial: the baud rate plain socket clients get (default 115200)")
		if err := fs.Parse(args[1:]); err != nil {
			return err
		}
		if *serial && *usbipMode {
			return errors.New("choose --serial or --usbip, not both")
		}
		if *baud != 0 && *usbipMode {
			return errors.New("--baud only applies to --serial")
		}
		mode := ""
		switch {
		case *serial:
			mode = config.ModeSerial
		case *usbipMode:
			mode = config.ModeUSBIP
		}
		list := view.SplitNames(*allow)
		allowGiven := false
		fs.Visit(func(f *flag.Flag) { allowGiven = allowGiven || f.Name == "allow" })
		var id string
		var err error
		if mode != "" && !allowGiven {
			// Choosing the mode alone keeps who may use an existing share.
			id, err = c.SetShareMode(args[0], mode, *baud)
		} else {
			id, err = c.ShareMode(args[0], list, mode, *baud)
		}
		if err != nil {
			return err
		}
		fmt.Printf("Shared %s as %s", args[0], id)
		if !strings.Contains(id, ":") {
			fmt.Print(" (the device has no serial number, so the share is tied to this USB port)")
		}
		fmt.Println()
		if mode == config.ModeSerial {
			fmt.Println("Shared as a serial port: other machines attach it as a local TCP port (tcp://, socket:// or rfc2217://).")
		}
		if len(list) == 0 {
			fmt.Println("Usable by every node that paired with this one using a code from 'usbbridge pair-code'.")
		}
	case "unshare":
		if err := need(args, 1, "DEVICE"); err != nil {
			return err
		}
		if err := c.Unshare(args[0]); err != nil {
			return err
		}
		fmt.Println("Stopped sharing", args[0])
	case "pair-code":
		pc, err := c.PairCode()
		if err != nil {
			return err
		}
		s, _ := c.Status()
		fmt.Printf("Pairing code: %s\n", pc.Code)
		fmt.Printf("Valid until %s, for one use.\n", pc.Expires.Local().Format("15:04:05"))
		fmt.Printf("On the other machine run:  usbbridge pair <this-host>%s %s\n", portSuffix(s.Listen), pc.Code)
	case "pair":
		reverse := false
		var rest []string
		for _, a := range args {
			// The same setting by two names: --reverse says why a machine
			// that cannot be reached needs it.
			if a == "--both-ways" || a == "-both-ways" || a == "--reverse" || a == "-reverse" {
				reverse = true
				continue
			}
			rest = append(rest, a)
		}
		if err := need(rest, 2, "HOST[:PORT] CODE"); err != nil {
			return err
		}
		name, err := c.Pair(rest[0], strings.Join(rest[1:], ""), reverse)
		if err != nil {
			return err
		}
		fmt.Printf("Paired with %s. See what it shares: usbbridge remote %s\n", name, name)
		if reverse {
			if s, err := c.Status(); err == nil {
				for _, p := range s.Peers {
					if p.Name == name && p.ShareOnly {
						fmt.Printf("Paired one way: %s only shares its own devices and cannot use this node's.\n", name)
						return nil
					}
				}
			}
			fmt.Printf("Both ways: %s can use this node's shared devices too, through a connection this\n", name)
			fmt.Println("node keeps open to it (reverse connect). See 'usbbridge status'.")
		}
	case "both-ways":
		if err := need(args, 2, "PEER on|off"); err != nil {
			return err
		}
		var on bool
		switch strings.ToLower(args[1]) {
		case "on":
			on = true
		case "off":
		default:
			return fmt.Errorf("expected on or off, not %q", args[1])
		}
		if err := c.SetBothWays(args[0], on); err != nil {
			return err
		}
		if on {
			fmt.Printf("%s can use this node's shared devices, and this node can use what %s shares.\n", args[0], args[0])
		} else {
			fmt.Printf("%s can no longer use this node's shared devices. This node can still use what %s shares.\n", args[0], args[0])
		}
	case "reverse":
		if err := need(args, 2, "PEER on|off"); err != nil {
			return err
		}
		var on bool
		switch strings.ToLower(args[1]) {
		case "on":
			on = true
		case "off":
		default:
			return fmt.Errorf("expected on or off, not %q", args[1])
		}
		if err := c.SetReverse(args[0], on); err != nil {
			return err
		}
		if on {
			fmt.Printf("Reverse connect to %s is on: %s can use this node's shared devices.\n", args[0], args[0])
		} else {
			fmt.Printf("Reverse connect to %s is off.\n", args[0])
		}
	case "paired-only":
		if err := need(args, 1, "on|off"); err != nil {
			return err
		}
		var on bool
		switch strings.ToLower(args[0]) {
		case "on":
			on = true
		case "off":
		default:
			return fmt.Errorf("expected on or off, not %q", args[0])
		}
		if err := c.SetPairedOnly(on); err != nil {
			return err
		}
		if on {
			fmt.Println("Paired only is on: only paired machines can connect; new machines can pair while a pairing code is shown.")
		} else {
			fmt.Println("Paired only is off: any machine can connect; unpaired ones are refused after the encrypted connection is set up.")
		}
	case "unpair":
		if err := need(args, 1, "PEER"); err != nil {
			return err
		}
		if err := c.Unpair(args[0]); err != nil {
			return err
		}
		fmt.Println("Unpaired", args[0])
	case "remote":
		if err := need(args, 1, "PEER"); err != nil {
			return err
		}
		devs, err := c.Remote(args[0])
		if err != nil {
			return err
		}
		var atts []daemon.AttachmentStatus
		if s, err := c.Status(); err == nil {
			atts = s.Attachments
		}
		fmt.Fprintln(tw, "BUSID\tKEY\tCLASS\tSPEED\tSTATE\tMODE\tDESCRIPTION")
		for i := range devs {
			d := &devs[i]
			mode := "USB/IP"
			if d.Mode == wire.ModeSerial {
				mode = "serial"
			}
			fmt.Fprintf(tw, "%s\t%s\t%s\t%s\t%s\t%s\t%s\n", view.Dash(d.BusID), d.Key, view.Dash(d.Class), view.Speed(d.Speed), view.RemoteStateHere(d, args[0], atts), mode, view.Describe(d))
		}
	case "attach":
		if err := need(args, 2, "PEER DEVICE [--usbip | --serial [--listen HOST:PORT]]"); err != nil {
			return err
		}
		fs := flag.NewFlagSet("attach", flag.ContinueOnError)
		listen := fs.String("listen", "", "for a device in serial mode: the local address it is offered on (default 127.0.0.1, first free port from 7000)")
		serial := fs.Bool("serial", false, "use a USB serial adapter as a network serial port here")
		usbipMode := fs.Bool("usbip", false, "plug the device into this computer over USB/IP")
		if err := fs.Parse(args[2:]); err != nil {
			return err
		}
		if *serial && *usbipMode {
			return errors.New("choose --serial or --usbip, not both")
		}
		mode := ""
		switch {
		case *serial:
			mode = config.ModeSerial
		case *usbipMode:
			mode = config.ModeUSBIP
		}
		if err := c.AttachMode(args[0], args[1], *listen, mode); err != nil {
			return err
		}
		fmt.Printf("Attaching %s from %s (kept attached; see 'usbbridge status')\n", args[1], args[0])
	case "detach":
		if err := need(args, 2, "PEER DEVICE"); err != nil {
			return err
		}
		if err := c.Detach(args[0], args[1]); err != nil {
			return err
		}
		fmt.Printf("Detached %s from %s\n", args[1], args[0])
	default:
		return fmt.Errorf("unknown command %q (try 'usbbridge help')", cmd)
	}
	return nil
}

func portSuffix(listen string) string {
	_, port, err := net.SplitHostPort(listen)
	if err != nil || port == fmt.Sprint(config.DefaultPort) {
		return ""
	}
	return ":" + port
}
