//go:build !windows

package main

import (
	"context"
	"errors"
)

func runningAsService() bool { return false }

func runService(func(ctx context.Context) error) error {
	return errors.New("not a Windows service")
}

func serviceCommand([]string) error {
	return errors.New("on Linux use the systemd unit in packaging/linux/usb-bridge.service")
}
