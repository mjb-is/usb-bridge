// Command usbbridge-gui is the desktop interface for usb-bridge on Windows and
// Linux. It is a client of the local usb-bridge service, like the CLI and TUI.
package main

import (
	"embed"
	"flag"
	"fmt"
	"os"

	"github.com/wailsapp/wails/v2"
	"github.com/wailsapp/wails/v2/pkg/options"
	"github.com/wailsapp/wails/v2/pkg/options/assetserver"

	"github.com/mjb-is/usb-bridge/internal/paths"
)

//go:embed all:frontend
var assets embed.FS

var version = "dev"

func main() {
	dir := flag.String("dir", "", "state directory of the node to control (testing)")
	flag.Parse()
	p := paths.Default()
	if *dir != "" {
		p = paths.For(*dir)
	}
	app := newApp(p.Socket)
	err := wails.Run(&options.App{
		Title:            "usb-bridge",
		Width:            1100,
		Height:           720,
		MinWidth:         820,
		MinHeight:        520,
		AssetServer:      &assetserver.Options{Assets: assets},
		BackgroundColour: &options.RGBA{R: 246, G: 247, B: 249, A: 255},
		OnStartup:        app.startup,
		Bind:             []interface{}{app},
	})
	if err != nil {
		fmt.Fprintln(os.Stderr, "usbbridge-gui:", err)
		os.Exit(1)
	}
}
