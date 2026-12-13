package main

import (
	"context"

	"github.com/mjb-is/usb-bridge/internal/ui"
)

// App is bound to the front end as window.go.main.App. Its methods come from
// ui.App, which the built in web page (Home Assistant app) uses too.
type App struct {
	*ui.App
	ctx context.Context
	// pairAddr is the address given with --pair (the tray's "Pair with ...")
	// for the front end to open the pairing dialog with, once.
	pairAddr string
}

func newApp(socket string) *App { return &App{App: ui.New(socket)} }

func (a *App) startup(ctx context.Context) { a.ctx = ctx }

// StartupPair returns the address to open the pairing dialog with, once
// ("" when the app was not started for pairing).
func (a *App) StartupPair() string {
	s := a.pairAddr
	a.pairAddr = ""
	return s
}
