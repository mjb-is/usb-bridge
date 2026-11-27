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
}

func newApp(socket string) *App { return &App{App: ui.New(socket)} }

func (a *App) startup(ctx context.Context) { a.ctx = ctx }
