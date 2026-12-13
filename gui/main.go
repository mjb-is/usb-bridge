// Command usbbridge-gui is the desktop interface for usb-bridge on Windows and
// Linux. It is a client of the local usb-bridge service, like the CLI and TUI.
package main

import (
	"flag"
	"fmt"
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
