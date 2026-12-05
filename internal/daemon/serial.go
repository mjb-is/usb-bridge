package daemon

import (
	"context"
	"errors"
	"fmt"
	"io"
	"net"
	"strings"
	"sync"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// A device the peer offers in serial mode (an ESP32 driving a USB serial
// adapter itself) is not plugged into the virtual host controller. It is
// offered on a local TCP port instead, which Zigbee2MQTT (tcp://HOST:PORT),
// ZHA and zigpy (socket://HOST:PORT) and pyserial (rfc2217://HOST:PORT)
// open directly. Each program that connects gets its own tunnel to the
// peer; the peer serves one at a time per device.
//
// A client that starts with a Telnet command (0xFF, as RFC 2217 clients
// do at once) gets RFC 2217, so it sets the baud rate and the DTR and RTS
// lines itself; any other client gets the plain byte stream at the line
// settings chosen on the ESP's page.

// serialFirstPort is where automatic local ports start.
const serialFirstPort = 7000

// serialSniff is how long a new client has to show it speaks RFC 2217.
var serialSniff = 300 * time.Millisecond

type serialAttached struct {
	d                 *Daemon
	peer, spec, busid string
	ln                net.Listener
	where             string
	ctx               context.Context
	cancel            context.CancelFunc
	done              chan struct{}
	once              sync.Once
	errMu             sync.Mutex
	err               error
	connMu            sync.Mutex
	client, tun       net.Conn
	wg                sync.WaitGroup
}

// serialListen finds the attachment's local address: the one in the
// config, else 127.0.0.1 and the first free port from serialFirstPort,
// which is then stored so it stays the same across restarts.
func (d *Daemon) serialListen(peer, spec string) (net.Listener, error) {
	cfg := d.Store.Get()
	want := ""
	for _, a := range cfg.Attach {
		if strings.EqualFold(a.Peer, peer) && a.Device == spec {
			want = a.Listen
		}
	}
	if want != "" {
		return net.Listen("tcp", want)
	}
	used := map[string]bool{}
	for _, a := range cfg.Attach {
		if a.Listen != "" {
			used[a.Listen] = true
		}
	}
	for p := serialFirstPort; p < serialFirstPort+100; p++ {
		addr := fmt.Sprintf("127.0.0.1:%d", p)
		if used[addr] {
			continue
		}
		ln, err := net.Listen("tcp", addr)
		if err != nil {
			continue
		}
		err = d.Store.Update(func(c *config.Config) error {
			for i := range c.Attach {
				if strings.EqualFold(c.Attach[i].Peer, peer) && c.Attach[i].Device == spec {
					c.Attach[i].Listen = addr
				}
			}
			return nil
		})
		if err != nil {
			d.Log.Warn("cannot store the serial port address", "err", err)
		}
		return ln, nil
	}
	return nil, fmt.Errorf("no free local port from %d to %d", serialFirstPort, serialFirstPort+99)
}

// serialAttach offers busid on peer, which is in serial mode, on a local
// port until the attachment is stopped.
func (d *Daemon) serialAttach(ctx context.Context, peer, spec, busid string) (Attached, error) {
	ln, err := d.serialListen(peer, spec)
	if err != nil {
		return nil, err
	}
	sctx, cancel := context.WithCancel(d.baseCtx())
	s := &serialAttached{d: d, peer: peer, spec: spec, busid: busid, ln: ln, ctx: sctx, cancel: cancel}
	s.done = make(chan struct{})
	s.where = fmt.Sprintf("serial port tcp://%s (also rfc2217://)", ln.Addr().String())
	stop := context.AfterFunc(ctx, func() { s.finish(nil) })
	go func() {
		<-s.done
		stop()
	}()
	s.wg.Add(2)
	go s.acceptLoop()
	go s.watch()
	return s, nil
}

// serialRecheck is how often an idle serial attachment asks the peer
// whether the device is still in serial mode at the same busid.
var serialRecheck = 60 * time.Second

// watch ends the attachment when the device was switched back to USB/IP or
// came back at another busid, so the attachment loop starts again in the
// right way even while no program has the port open.
func (s *serialAttached) watch() {
	defer s.wg.Done()
	t := time.NewTicker(serialRecheck)
	defer t.Stop()
	for {
		select {
		case <-s.ctx.Done():
			return
		case <-t.C:
		}
		s.connMu.Lock()
		busy := s.tun != nil
		s.connMu.Unlock()
		if busy {
			continue // a session is the best check there is
		}
		devs, err := s.d.RemoteList(s.ctx, s.peer)
		if err != nil {
			continue
		}
		for i := range devs {
			d := &devs[i]
			if !d.Present || !matchDevice(s.spec, d) {
				continue
			}
			if d.Mode != wire.ModeSerial {
				s.finish(errors.New("the device is shared over USB/IP now"))
				return
			}
			if d.BusID != s.busid {
				s.finish(fmt.Errorf("the device moved to %s", d.BusID))
				return
			}
		}
	}
}

func (s *serialAttached) Done() <-chan struct{} { return s.done }
func (s *serialAttached) Where() string         { return s.where }

func (s *serialAttached) Err() error {
	s.errMu.Lock()
	defer s.errMu.Unlock()
	return s.err
}

func (s *serialAttached) Detach() error {
	s.finish(nil)
	s.wg.Wait()
	return nil
}

// finish ends the attachment: no more clients, current ones closed.
func (s *serialAttached) finish(err error) {
	s.once.Do(func() {
		s.errMu.Lock()
		s.err = err
		s.errMu.Unlock()
		s.cancel()
		s.ln.Close()
		s.connMu.Lock()
		if s.client != nil {
			s.client.Close()
		}
		if s.tun != nil {
			hardClose(s.tun)
		}
		s.connMu.Unlock()
		close(s.done)
	})
}

func (s *serialAttached) acceptLoop() {
	defer s.wg.Done()
	for {
		c, err := s.ln.Accept()
		if err != nil {
			if s.ctx.Err() != nil || errors.Is(err, net.ErrClosed) {
				return
			}
			s.d.Log.Warn("serial port accept", "err", err)
			time.Sleep(100 * time.Millisecond)
			continue
		}
		s.wg.Add(1)
		go func() {
			defer s.wg.Done()
			s.serve(c)
		}()
	}
}

// serve carries one local client to the peer. A newer client takes over
// from an older one (a program that restarted reconnects at once).
func (s *serialAttached) serve(c net.Conn) {
	defer c.Close()
	s.connMu.Lock()
	if s.client != nil {
		s.client.Close()
	}
	if s.tun != nil {
		hardClose(s.tun)
	}
	s.client, s.tun = c, nil
	s.connMu.Unlock()
	defer func() {
		s.connMu.Lock()
		if s.client == c {
			s.client, s.tun = nil, nil
		}
		s.connMu.Unlock()
	}()

	mode, first, err := sniffSerial(c)
	if err != nil {
		return // connected and went at once (a port check): leave the device alone
	}
	tun, _, err := s.d.dialPeer(s.ctx, s.peer)
	if err != nil {
		s.d.Log.Warn("serial port: cannot reach the peer", "peer", s.peer, "device", s.spec, "err", err)
		return
	}
	defer hardClose(tun)
	if _, err := wire.RequestContext(s.ctx, tun, wire.Hello{Op: wire.OpSerial, Device: s.busid, Mode: mode}); err != nil {
		s.d.Log.Warn("serial port: refused", "peer", s.peer, "device", s.spec, "err", err)
		var re *wire.RemoteError
		if errors.As(err, &re) && (strings.Contains(re.Msg, "USB/IP") || strings.Contains(re.Msg, "no such device")) {
			// Switched back to USB/IP, or gone: the attachment starts again
			// and finds out what to do.
			s.finish(err)
		}
		return
	}
	s.connMu.Lock()
	if s.client != c {
		s.connMu.Unlock()
		return // a newer client took over meanwhile
	}
	s.tun = tun
	s.connMu.Unlock()
	s.d.Log.Info("serial port in use", "peer", s.peer, "device", s.spec, "client", c.RemoteAddr().String(), "mode", mode)
	if len(first) > 0 {
		if _, err := tun.Write(first); err != nil {
			return
		}
	}
	done := make(chan struct{}, 2)
	go func() {
		io.Copy(tun, c)
		done <- struct{}{}
	}()
	go func() {
		io.Copy(c, tun)
		done <- struct{}{}
	}()
	<-done // either side ended: end both
	c.Close()
	hardClose(tun)
	<-done
	s.d.Log.Info("serial port closed", "peer", s.peer, "device", s.spec, "client", c.RemoteAddr().String())
}

// sniffSerial waits briefly for the client's first byte: 0xFF (a Telnet
// command) means RFC 2217. The bytes read are returned to be passed on. A
// client that closed (or failed) before anything arrived gives an error.
func sniffSerial(c net.Conn) (string, []byte, error) {
	c.SetReadDeadline(time.Now().Add(serialSniff))
	defer c.SetReadDeadline(time.Time{})
	var b [1]byte
	n, err := c.Read(b[:])
	if n == 1 && b[0] == 0xff {
		return wire.SerialRFC2217, b[:1], nil
	}
	if n == 0 && err != nil {
		var ne net.Error
		if !errors.As(err, &ne) || !ne.Timeout() {
			return "", nil, err
		}
	}
	return wire.SerialRaw, b[:n], nil
}
