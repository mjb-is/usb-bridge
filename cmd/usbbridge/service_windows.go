//go:build windows

package main

import (
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"time"

	"golang.org/x/sys/windows/svc"
	"golang.org/x/sys/windows/svc/mgr"
)

const serviceName = "usb-bridge"

// runningAsService reports whether the SCM started us.
func runningAsService() bool {
	ok, err := svc.IsWindowsService()
	return err == nil && ok
}

type handler struct {
	run func(ctx context.Context) error
}

func (h *handler) Execute(_ []string, req <-chan svc.ChangeRequest, st chan<- svc.Status) (bool, uint32) {
	st <- svc.Status{State: svc.StartPending}
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- h.run(ctx) }()
	st <- svc.Status{State: svc.Running, Accepts: svc.AcceptStop | svc.AcceptShutdown}
	for {
		select {
		case err := <-done:
			cancel()
			if err != nil {
				return true, 1
			}
			return false, 0
		case c := <-req:
			switch c.Cmd {
			case svc.Interrogate:
				st <- c.CurrentStatus
			case svc.Stop, svc.Shutdown:
				// Stopping ends attachments and gives shared devices back,
				// which can take some seconds: tell the service manager.
				st <- svc.Status{State: svc.StopPending, WaitHint: 20000}
				cancel()
				select {
				case <-done:
				case <-time.After(20 * time.Second):
				}
				return false, 0
			}
		}
	}
}

// runService hands control to the SCM.
func runService(run func(ctx context.Context) error) error {
	return svc.Run(serviceName, &handler{run: run})
}

func serviceCommand(args []string) error {
	if len(args) == 0 {
		return errors.New("usage: usbbridge service install [daemon options] | uninstall | start | stop")
	}
	m, err := mgr.Connect()
	if err != nil {
		return fmt.Errorf("service manager (run as Administrator): %w", err)
	}
	defer m.Disconnect()
	switch args[0] {
	case "install":
		exe, err := os.Executable()
		if err != nil {
			return err
		}
		exe, _ = filepath.Abs(exe)
		s, err := m.CreateService(serviceName, exe, mgr.Config{
			DisplayName:  "usb-bridge",
			Description:  "Shares USB devices with paired machines over an encrypted tunnel.",
			StartType:    mgr.StartAutomatic,
			Dependencies: []string{"Tcpip"},
		}, append([]string{"daemon"}, args[1:]...)...)
		if err != nil {
			return err
		}
		defer s.Close()
		if err := s.SetRecoveryActions([]mgr.RecoveryAction{
			{Type: mgr.ServiceRestart, Delay: 5 * time.Second},
			{Type: mgr.ServiceRestart, Delay: 30 * time.Second},
			{Type: mgr.ServiceRestart, Delay: 60 * time.Second},
		}, 86400); err != nil {
			return fmt.Errorf("set recovery actions: %w", err)
		}
		// Also restart when the daemon exits with an error (for example the
		// port is still taken at boot), not only when it crashes.
		if err := s.SetRecoveryActionsOnNonCrashFailures(true); err != nil {
			return fmt.Errorf("set recovery on non-crash failures: %w", err)
		}
		fmt.Println("Installed service", serviceName, "for", exe)
		return s.Start()
	case "uninstall":
		s, err := m.OpenService(serviceName)
		if err != nil {
			return err
		}
		defer s.Close()
		s.Control(svc.Stop)
		// Wait for it to stop, so the program file is free to replace or
		// delete straight after.
		for deadline := time.Now().Add(30 * time.Second); time.Now().Before(deadline); time.Sleep(200 * time.Millisecond) {
			if st, err := s.Query(); err != nil || st.State == svc.Stopped {
				break
			}
		}
		return s.Delete()
	case "start":
		s, err := m.OpenService(serviceName)
		if err != nil {
			return err
		}
		defer s.Close()
		return s.Start()
	case "stop":
		s, err := m.OpenService(serviceName)
		if err != nil {
			return err
		}
		defer s.Close()
		_, err = s.Control(svc.Stop)
		return err
	}
	return fmt.Errorf("unknown service command %q", args[0])
}
