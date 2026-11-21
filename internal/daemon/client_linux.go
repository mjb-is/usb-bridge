//go:build linux

package daemon

import (
	"context"
	"errors"
	"fmt"
	"net"
	"sync"
	"time"

	"github.com/mjb-is/usb-bridge/internal/linuxusb"
	"github.com/mjb-is/usb-bridge/internal/pump"
	"github.com/mjb-is/usb-bridge/internal/sockpair"
	"github.com/mjb-is/usb-bridge/internal/usbip"
)

type linuxClient struct {
	sys   *linuxusb.Sysfs
	mu    sync.Mutex             // serialises port choice, attach and cleanup
	owned map[int]*linuxAttached // vhci ports held by live attachments
}

// NewClientBackend returns the platform client backend.
func NewClientBackend() ClientBackend {
	return &linuxClient{sys: linuxusb.Default, owned: map[int]*linuxAttached{}}
}

type linuxAttached struct {
	sys      *linuxusb.Sysfs
	cl       *linuxClient
	port     int
	devid    uint32
	done     chan struct{}
	err      error
	detached chan struct{}
	once     sync.Once
	user     net.Conn
	conn     net.Conn
}

func (a *linuxAttached) Done() <-chan struct{} { return a.done }
func (a *linuxAttached) Err() error            { <-a.done; return a.err }

func (a *linuxAttached) Where() string {
	if p, err := a.sys.Port(a.port); err == nil && p.LocalBusID != "0-0" {
		return fmt.Sprintf("vhci port %d (local busid %s)", a.port, p.LocalBusID)
	}
	return fmt.Sprintf("vhci port %d", a.port)
}

func (a *linuxAttached) Detach() error {
	var err error
	a.once.Do(func() {
		close(a.detached)
		// Only unplug the port while it is still ours: after a lost link the
		// pump may already have freed it and another attachment taken it.
		a.cl.mu.Lock()
		if a.cl.owned[a.port] == a {
			if p, perr := a.sys.Port(a.port); perr == nil && p.DevID == a.devid {
				err = a.sys.Detach(a.port)
			}
		}
		a.cl.mu.Unlock()
		a.user.Close()
		a.conn.Close()
	})
	<-a.done
	return err
}

func (c *linuxClient) Attach(ctx context.Context, conn net.Conn, busid string) (Attached, error) {
	if !c.sys.VhciLoaded() {
		conn.Close()
		return nil, errors.New("vhci-hcd not loaded (modprobe vhci-hcd)")
	}
	conn.SetDeadline(time.Now().Add(30 * time.Second))
	dev, err := usbip.Import(conn, busid)
	conn.SetDeadline(time.Time{})
	if err != nil {
		conn.Close()
		return nil, err
	}
	c.mu.Lock()
	port, err := c.sys.FreePortExcept(dev.Speed, func(p int) bool { return c.owned[p] != nil })
	if err != nil {
		c.mu.Unlock()
		conn.Close()
		return nil, err
	}
	kernelEnd, userEnd, err := sockpair.Pair()
	if err != nil {
		c.mu.Unlock()
		conn.Close()
		return nil, err
	}
	err = c.sys.Attach(port, kernelEnd.Fd(), dev.DevID(), dev.Speed)
	kernelEnd.Close()
	if err != nil {
		c.mu.Unlock()
		userEnd.Close()
		conn.Close()
		return nil, fmt.Errorf("vhci attach port %d: %w", port, err)
	}
	a := &linuxAttached{sys: c.sys, cl: c, port: port, devid: dev.DevID(), done: make(chan struct{}),
		detached: make(chan struct{}), user: userEnd, conn: conn}
	c.owned[port] = a
	c.mu.Unlock()
	go func() {
		err := pump.Run(conn, userEnd, nil)
		select {
		case <-a.detached:
			err = nil
		default:
			if err == nil {
				err = errors.New("connection closed")
			}
		}
		// Free the port even if the kernel left it in an error state. Under
		// c.mu and only while we still own it, so a new attachment that the
		// kernel already put on this port is never touched.
		c.mu.Lock()
		if c.owned[port] == a {
			if p, perr := c.sys.Port(port); perr == nil && p.Status != linuxusb.VdevNull && p.DevID == a.devid {
				c.sys.Detach(port)
			}
			delete(c.owned, port)
		}
		c.mu.Unlock()
		a.err = err
		close(a.done)
	}()
	go func() {
		select {
		case <-ctx.Done():
			a.Detach()
		case <-a.done:
		}
	}()
	return a, nil
}
