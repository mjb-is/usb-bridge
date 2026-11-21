//go:build !linux

package main

import "log/slog"

func loadModules(*slog.Logger) {}
