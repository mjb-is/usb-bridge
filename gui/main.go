// Command usbbridge-gui is the desktop interface for usb-bridge on Windows and
// Linux. It is a client of the local usb-bridge service, like the CLI and TUI.
package main

import (
	"crypto/sha256"
	"encoding/hex"
	"flag"
	"fmt"
	"io"
	"os"

	"github.com/wailsapp/wails/v2"
	"github.com/wailsapp/wails/v2/pkg/options"
	"github.com/wailsapp/wails/v2/pkg/options/assetserver"

	"github.com/mjb-is/usb-bridge/internal/paths"
	"github.com/mjb-is/usb-bridge/internal/ui"
)

var version = "dev"

func main() {
	dir := flag.String("dir", "", "state directory of the node to control (testing)")
	pair := flag.String("pair", "", "open the pairing dialog for this address (the tray uses it)")
	flag.Parse()
	p := paths.Default()
	if *dir != "" {
		p = paths.For(*dir)
	}
	app := newApp(p.Socket)
	app.pairAddr = *pair
	err := wails.Run(&options.App{
		// One window per node: starting the app again (the tray's "Open" or
		// "Pair with ...") brings the open window forward instead.
		SingleInstanceLock: &options.SingleInstanceLock{
			UniqueId:               instanceID(*dir),
			OnSecondInstanceLaunch: app.secondInstance,
		},
		Title:            "usb-bridge",
		Width:            1100,
		Height:           720,
		MinWidth:         820,
		MinHeight:        520,
		AssetServer:      &assetserver.Options{Assets: ui.Frontend()},
		BackgroundColour: &options.RGBA{R: 246, G: 247, B: 249, A: 255},
		OnStartup:        app.startup,
		Bind:             []interface{}{app},
	})
	if err != nil {
		fmt.Fprintln(os.Stderr, "usbbridge-gui:", err)
		os.Exit(1)
	}
}

// instanceID names the single instance lock. It becomes part of a D-Bus name
// on Linux, so it holds only letters, digits and underscores. A test copy
// with its own --dir gets its own lock.
func instanceID(dir string) string {
	id := "usb_bridge_gui"
	if dir != "" {
		sum := sha256.Sum256([]byte(dir))
		id += "_" + hex.EncodeToString(sum[:6])
	}
	return id
}

// pairArg returns the --pair address in a second launch's arguments.
func pairArg(args []string) string {
	fs := flag.NewFlagSet("usbbridge-gui", flag.ContinueOnError)
	fs.SetOutput(io.Discard)
	fs.String("dir", "", "")
	pair := fs.String("pair", "", "")
	if fs.Parse(args) != nil {
		return ""
	}
	return *pair
}
