package main

import (
	"github.com/mjb-is/usb-bridge/internal/client"
	"github.com/mjb-is/usb-bridge/internal/paths"
	"github.com/mjb-is/usb-bridge/internal/tui"
)

func runTUI(p paths.Paths) error {
	return tui.Run(client.New(p.Socket))
}
