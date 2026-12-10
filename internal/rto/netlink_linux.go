//go:build linux

package rto

import (
	"encoding/binary"
	"errors"
	"fmt"
	"net/netip"
	"os"
	"time"

	"golang.org/x/sys/unix"
)

// A small rtnetlink client: just enough to list IPv4 routes, ask which route
// reaches an address, and add or delete one /32 route. Pure Go, no cgo and no
// iproute2, so the static Linux build keeps working.

var nativeEndian = binary.NativeEndian

func align4(n int) int { return (n + 3) &^ 3 }

// attr appends one route attribute (rtattr) to b.
func attr(b []byte, typ uint16, data []byte) []byte {
	l := 4 + len(data)
	b = nativeEndian.AppendUint16(b, uint16(l))
	b = nativeEndian.AppendUint16(b, typ)
	b = append(b, data...)
	for len(b)%4 != 0 {
		b = append(b, 0)
	}
	return b
}

func u32(v uint32) []byte { return nativeEndian.AppendUint32(nil, v) }

// message builds a netlink message: header, rtmsg, then attributes.
func message(typ, flags uint16, seq uint32, rt rtmsg, attrs []byte) []byte {
	b := make([]byte, 0, 16+12+len(attrs))
	b = nativeEndian.AppendUint32(b, 0) // length, filled in below
	b = nativeEndian.AppendUint16(b, typ)
	b = nativeEndian.AppendUint16(b, flags)
	b = nativeEndian.AppendUint32(b, seq)
	b = nativeEndian.AppendUint32(b, 0) // port id: kernel
	b = append(b, rt.family, rt.dstLen, rt.srcLen, rt.tos, rt.table, rt.protocol, rt.scope, rt.typ)
	b = nativeEndian.AppendUint32(b, rt.flags)
	b = append(b, attrs...)
	nativeEndian.PutUint32(b[0:4], uint32(len(b)))
	return b
}

type rtmsg struct {
	family, dstLen, srcLen, tos, table, protocol, scope, typ uint8
	flags                                                    uint32
}

// addRouteMsg is RTM_NEWROUTE for dst/32 via via's interface and gateway,
// with Protocol and the rto_min metric in milliseconds.
func addRouteMsg(seq uint32, dst netip.Addr, via Route, min time.Duration) []byte {
	rt := rtmsg{family: unix.AF_INET, dstLen: 32, table: unix.RT_TABLE_MAIN,
		protocol: Protocol, scope: unix.RT_SCOPE_LINK, typ: unix.RTN_UNICAST}
	d := dst.As4()
	at := attr(nil, unix.RTA_DST, d[:])
	at = attr(at, unix.RTA_OIF, u32(uint32(via.Oif)))
	if via.Gateway.IsValid() {
		g := via.Gateway.As4()
		at = attr(at, unix.RTA_GATEWAY, g[:])
		rt.scope = unix.RT_SCOPE_UNIVERSE
	}
	if via.Prefsrc.Is4() {
		// The same source address as before: nothing else changes.
		s := via.Prefsrc.As4()
		at = attr(at, unix.RTA_PREFSRC, s[:])
	}
	ms := min.Milliseconds()
	if ms < 1 {
		ms = 1
	}
	// TCP uses a route's rto_min only when the metric is locked
	// (tcp_rto_min: dst_metric_locked), as `ip route ... rto_min` does.
	metrics := attr(nil, unix.RTAX_LOCK, u32(1<<unix.RTAX_RTO_MIN))
	metrics = attr(metrics, unix.RTAX_RTO_MIN, u32(uint32(ms)))
	at = attr(at, unix.RTA_METRICS, metrics)
	return message(unix.RTM_NEWROUTE, unix.NLM_F_REQUEST|unix.NLM_F_ACK|unix.NLM_F_CREATE|unix.NLM_F_EXCL, seq, rt, at)
}

// delRouteMsg is RTM_DELROUTE for dst/32 carrying Protocol. The kernel
// compares the protocol, so a route of any other origin is never matched.
func delRouteMsg(seq uint32, dst netip.Addr) []byte {
	rt := rtmsg{family: unix.AF_INET, dstLen: 32, table: unix.RT_TABLE_MAIN,
		protocol: Protocol, scope: unix.RT_SCOPE_NOWHERE}
	d := dst.As4()
	return message(unix.RTM_DELROUTE, unix.NLM_F_REQUEST|unix.NLM_F_ACK, seq, rt, attr(nil, unix.RTA_DST, d[:]))
}

func getRouteMsg(seq uint32, dst netip.Addr) []byte {
	rt := rtmsg{family: unix.AF_INET, dstLen: 32}
	d := dst.As4()
	return message(unix.RTM_GETROUTE, unix.NLM_F_REQUEST, seq, rt, attr(nil, unix.RTA_DST, d[:]))
}

func dumpRoutesMsg(seq uint32) []byte {
	return message(unix.RTM_GETROUTE, unix.NLM_F_REQUEST|unix.NLM_F_DUMP, seq, rtmsg{family: unix.AF_INET}, nil)
}

// parseRoutes reads the RTM_NEWROUTE messages in one received buffer. done
// reports that NLMSG_DONE was seen; a netlink error is returned as an error.
func parseRoutes(buf []byte) (routes []Route, done bool, err error) {
	for len(buf) >= 16 {
		l := int(nativeEndian.Uint32(buf[0:4]))
		typ := nativeEndian.Uint16(buf[4:6])
		if l < 16 || l > len(buf) {
			return routes, done, errors.New("rtnetlink: short message")
		}
		body := buf[16:l]
		switch typ {
		case unix.NLMSG_DONE:
			return routes, true, nil
		case unix.NLMSG_ERROR:
			if len(body) < 4 {
				return routes, done, errors.New("rtnetlink: short error")
			}
			if e := int32(nativeEndian.Uint32(body[0:4])); e != 0 {
				return routes, done, unix.Errno(-e)
			}
			// An acknowledgement: success.
			done = true
		case unix.RTM_NEWROUTE:
			if r, ok := parseRoute(body); ok {
				routes = append(routes, r)
			}
		}
		buf = buf[min(align4(l), len(buf)):]
	}
	return routes, done, nil
}

// parseRoute decodes an rtmsg and its attributes. Only IPv4 unicast routes
// are returned.
func parseRoute(body []byte) (Route, bool) {
	if len(body) < 12 || body[0] != unix.AF_INET {
		return Route{}, false
	}
	r := Route{PrefixLen: int(body[1]), Table: int(body[4]), Proto: int(body[5])}
	if body[7] != unix.RTN_UNICAST {
		return Route{}, false
	}
	at := body[12:]
	for len(at) >= 4 {
		l := int(nativeEndian.Uint16(at[0:2]))
		typ := nativeEndian.Uint16(at[2:4])
		if l < 4 || l > len(at) {
			break
		}
		data := at[4:l]
		switch typ {
		case unix.RTA_DST:
			if a, ok := netip.AddrFromSlice(data); ok {
				r.Dst = a
			}
		case unix.RTA_GATEWAY:
			if a, ok := netip.AddrFromSlice(data); ok {
				r.Gateway = a
			}
		case unix.RTA_PREFSRC:
			if a, ok := netip.AddrFromSlice(data); ok {
				r.Prefsrc = a
			}
		case unix.RTA_OIF:
			if len(data) >= 4 {
				r.Oif = int(nativeEndian.Uint32(data))
			}
		case unix.RTA_TABLE:
			if len(data) >= 4 {
				r.Table = int(nativeEndian.Uint32(data))
			}
		}
		at = at[min(align4(l), len(at)):]
	}
	if !r.Dst.IsValid() && r.PrefixLen == 0 {
		r.Dst = netip.IPv4Unspecified() // the default route has no RTA_DST
	}
	return r, true
}

// nlConn is one rtnetlink socket.
type nlConn struct {
	fd  int
	seq uint32
}

func openNetlink() (*nlConn, error) {
	fd, err := unix.Socket(unix.AF_NETLINK, unix.SOCK_RAW|unix.SOCK_CLOEXEC, unix.NETLINK_ROUTE)
	if err != nil {
		return nil, err
	}
	if err := unix.Bind(fd, &unix.SockaddrNetlink{Family: unix.AF_NETLINK}); err != nil {
		unix.Close(fd)
		return nil, err
	}
	tv := unix.NsecToTimeval(int64(5 * time.Second))
	unix.SetsockoptTimeval(fd, unix.SOL_SOCKET, unix.SO_RCVTIMEO, &tv)
	return &nlConn{fd: fd, seq: uint32(time.Now().Unix())}, nil
}

func (n *nlConn) close() { unix.Close(n.fd) }

// do sends one request built by build (given a fresh sequence number) and
// returns the routes in the answer. It reads until the acknowledgement or
// NLMSG_DONE.
func (n *nlConn) do(build func(seq uint32) []byte, wantAnswer bool) ([]Route, error) {
	n.seq++
	if err := unix.Sendto(n.fd, build(n.seq), 0, &unix.SockaddrNetlink{Family: unix.AF_NETLINK}); err != nil {
		return nil, err
	}
	var out []Route
	buf := make([]byte, 1<<16)
	for {
		m, _, err := unix.Recvfrom(n.fd, buf, 0)
		if err != nil {
			if err == unix.EINTR {
				continue
			}
			return out, err
		}
		rs, done, err := parseRoutes(buf[:m])
		out = append(out, rs...)
		if err != nil {
			return out, err
		}
		if done || (wantAnswer && len(rs) > 0 && !isDump(buf[:m])) {
			return out, nil
		}
	}
}

// isDump is true when the buffer belongs to a dump (multi part) answer.
func isDump(b []byte) bool {
	return len(b) >= 16 && nativeEndian.Uint16(b[6:8])&unix.NLM_F_MULTI != 0
}

func errNoEnt(err error) error {
	if errors.Is(err, unix.ESRCH) || errors.Is(err, unix.ENOENT) {
		return fmt.Errorf("%w: %v", os.ErrNotExist, err)
	}
	return err
}
