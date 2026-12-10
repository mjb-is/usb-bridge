//go:build linux

package rto

import (
	"errors"
	"fmt"
	"net"
	"net/netip"
	"os"
	"time"

	"golang.org/x/sys/unix"
)

// NewKernel returns the Linux implementation: the TCP_RTO_MIN_US socket
// option and rtnetlink.
func NewKernel() Kernel { return linuxKernel{} }

type linuxKernel struct{}

func (linuxKernel) Root() bool { return os.Geteuid() == 0 }

// SetSocketMin sets TCP_RTO_MIN_US (Linux 6.15 and later) on the TCP socket
// under c. Kernels without it answer ENOPROTOOPT (or EINVAL), reported as
// ErrUnsupported.
func (linuxKernel) SetSocketMin(c net.Conn, min time.Duration) error {
	for {
		u, ok := c.(interface{ NetConn() net.Conn })
		if !ok {
			break
		}
		c = u.NetConn()
	}
	tc, ok := c.(*net.TCPConn)
	if !ok {
		return errors.New("not a TCP connection")
	}
	sc, err := tc.SyscallConn()
	if err != nil {
		return err
	}
	var serr error
	if err := sc.Control(func(fd uintptr) {
		serr = unix.SetsockoptInt(int(fd), unix.IPPROTO_TCP, unix.TCP_RTO_MIN_US, int(min.Microseconds()))
	}); err != nil {
		return err
	}
	if errors.Is(serr, unix.ENOPROTOOPT) || errors.Is(serr, unix.EINVAL) {
		return fmt.Errorf("TCP_RTO_MIN_US: %w", ErrUnsupported)
	}
	return serr
}

func (linuxKernel) Routes() ([]Route, error) {
	n, err := openNetlink()
	if err != nil {
		return nil, err
	}
	defer n.close()
	all, err := n.do(dumpRoutesMsg, false)
	if err != nil {
		return nil, err
	}
	out := all[:0]
	for _, r := range all {
		if r.Table == tableMain {
			out = append(out, r)
		}
	}
	return out, nil
}

func (linuxKernel) Lookup(dst netip.Addr) (Route, error) {
	n, err := openNetlink()
	if err != nil {
		return Route{}, err
	}
	defer n.close()
	rs, err := n.do(func(seq uint32) []byte { return getRouteMsg(seq, dst) }, true)
	if err != nil {
		return Route{}, err
	}
	if len(rs) == 0 {
		return Route{}, errors.New("no route")
	}
	return rs[0], nil
}

func (linuxKernel) AddHostRoute(dst netip.Addr, via Route, min time.Duration) error {
	n, err := openNetlink()
	if err != nil {
		return err
	}
	defer n.close()
	_, err = n.do(func(seq uint32) []byte { return addRouteMsg(seq, dst, via, min) }, false)
	if errors.Is(err, unix.EOPNOTSUPP) {
		return fmt.Errorf("%w: %v", ErrUnsupported, err)
	}
	return err
}

func (linuxKernel) DelHostRoute(dst netip.Addr) error {
	n, err := openNetlink()
	if err != nil {
		return err
	}
	defer n.close()
	_, err = n.do(func(seq uint32) []byte { return delRouteMsg(seq, dst) }, false)
	return errNoEnt(err)
}
