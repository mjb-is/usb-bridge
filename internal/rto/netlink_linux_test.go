//go:build linux

package rto

import (
	"errors"
	"net"
	"net/netip"
	"os"
	"os/exec"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

func TestAddRouteMessage(t *testing.T) {
	dst := netip.MustParseAddr("198.51.100.1")
	via := Route{Oif: 7, Gateway: netip.MustParseAddr("192.0.2.254")}
	b := addRouteMsg(9, dst, via, 20*time.Millisecond)
	if int(nativeEndian.Uint32(b[0:4])) != len(b) || len(b)%4 != 0 {
		t.Fatalf("bad length %d", len(b))
	}
	if nativeEndian.Uint16(b[4:6]) != unix.RTM_NEWROUTE {
		t.Fatal("not RTM_NEWROUTE")
	}
	if f := nativeEndian.Uint16(b[6:8]); f&unix.NLM_F_EXCL == 0 || f&unix.NLM_F_CREATE == 0 {
		t.Fatalf("flags %x: must create and not replace", f)
	}
	// Decode it as a route reply to check every field we wrote.
	rs, _, err := parseRoutes(b)
	if err != nil || len(rs) != 1 {
		t.Fatalf("parse: %v %v", rs, err)
	}
	r := rs[0]
	if r.Dst != dst || r.PrefixLen != 32 || r.Table != unix.RT_TABLE_MAIN || r.Proto != Protocol || r.Oif != 7 || r.Gateway != via.Gateway {
		t.Fatalf("route %+v", r)
	}
	if b[16+6] != unix.RT_SCOPE_UNIVERSE {
		t.Fatalf("scope %d with a gateway", b[16+6])
	}
	// The metric: RTA_METRICS holding RTAX_RTO_MIN = 20 (milliseconds).
	want := append(nativeEndian.AppendUint16(nil, 8), nativeEndian.AppendUint16(nil, unix.RTAX_RTO_MIN)...)
	want = nativeEndian.AppendUint32(want, 20)
	if !contains(b, want) {
		t.Fatalf("no rto_min 20 ms metric in %x", b)
	}
	// Locked, or TCP ignores it: RTAX_LOCK with the RTAX_RTO_MIN bit.
	lock := append(nativeEndian.AppendUint16(nil, 8), nativeEndian.AppendUint16(nil, unix.RTAX_LOCK)...)
	lock = nativeEndian.AppendUint32(lock, 1<<unix.RTAX_RTO_MIN)
	if !contains(b, lock) {
		t.Fatalf("rto_min not locked in %x", b)
	}
	// On link: scope link, no gateway.
	b = addRouteMsg(9, dst, Route{Oif: 7}, 20*time.Millisecond)
	if b[16+6] != unix.RT_SCOPE_LINK {
		t.Fatalf("scope %d on link", b[16+6])
	}
	rs, _, _ = parseRoutes(b)
	if rs[0].Gateway.IsValid() {
		t.Fatal("gateway on a link route")
	}
}

func contains(b, sub []byte) bool {
	for i := 0; i+len(sub) <= len(b); i++ {
		if string(b[i:i+len(sub)]) == string(sub) {
			return true
		}
	}
	return false
}

func TestDelRouteMessageMatchesOnlyOurProtocol(t *testing.T) {
	b := delRouteMsg(3, netip.MustParseAddr("198.51.100.1"))
	if nativeEndian.Uint16(b[4:6]) != unix.RTM_DELROUTE {
		t.Fatal("not RTM_DELROUTE")
	}
	if b[16+5] != Protocol || b[16+1] != 32 || b[16+4] != unix.RT_TABLE_MAIN {
		t.Fatalf("rtmsg %x", b[16:28])
	}
}

func TestParseAckAndError(t *testing.T) {
	ack := message(unix.NLMSG_ERROR, 0, 1, rtmsg{}, nil)
	// An ack carries an int32 error code (0) then the original header; the
	// rtmsg in message() is zero, which reads as 0.
	if _, done, err := parseRoutes(ack); err != nil || !done {
		t.Fatalf("ack: done %v err %v", done, err)
	}
	e := message(unix.NLMSG_ERROR, 0, 1, rtmsg{}, nil)
	perm := int32(unix.EPERM)
	nativeEndian.PutUint32(e[16:20], uint32(-perm))
	if _, _, err := parseRoutes(e); err != unix.EPERM {
		t.Fatalf("err %v", err)
	}
	if _, _, err := parseRoutes([]byte{1, 2, 3}); err != nil {
		t.Fatalf("short buffer: %v", err)
	}
	bad := message(unix.RTM_NEWROUTE, 0, 1, rtmsg{}, nil)
	nativeEndian.PutUint32(bad[0:4], 4000)
	if _, _, err := parseRoutes(bad); err == nil {
		t.Fatal("overlong length accepted")
	}
}

func TestDefaultRouteParse(t *testing.T) {
	b := message(unix.RTM_NEWROUTE, 0, 1, rtmsg{family: unix.AF_INET, table: 254, protocol: 3, typ: unix.RTN_UNICAST},
		attr(attr(nil, unix.RTA_GATEWAY, []byte{192, 168, 0, 1}), unix.RTA_OIF, u32(2)))
	rs, _, err := parseRoutes(b)
	if err != nil || len(rs) != 1 || rs[0].PrefixLen != 0 || rs[0].Dst != netip.IPv4Unspecified() || rs[0].Oif != 2 {
		t.Fatalf("%+v %v", rs, err)
	}
	// Non unicast routes (local, broadcast) are ignored.
	b = message(unix.RTM_NEWROUTE, 0, 1, rtmsg{family: unix.AF_INET, table: 255, typ: unix.RTN_LOCAL}, nil)
	if rs, _, _ := parseRoutes(b); len(rs) != 0 {
		t.Fatal("local route returned")
	}
}

// The real kernel: socket option on a loopback connection, and route add and
// delete on a documentation address. Run on a test machine as root with
// RTO_KERNEL_TEST=1; it never touches any other route.
func TestKernel(t *testing.T) {
	if os.Getenv("RTO_KERNEL_TEST") != "1" {
		t.Skip("set RTO_KERNEL_TEST=1 (and run as root) to test against the kernel")
	}
	k := NewKernel()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	go func() {
		c, err := ln.Accept()
		if err == nil {
			defer c.Close()
			buf := make([]byte, 1)
			c.Read(buf)
		}
	}()
	c, err := net.Dial("tcp", ln.Addr().String())
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	switch err := k.SetSocketMin(c, 20*time.Millisecond); {
	case err == nil:
		t.Log("TCP_RTO_MIN_US accepted: this kernel has the socket option")
	case errors.Is(err, ErrUnsupported):
		t.Log("TCP_RTO_MIN_US not in this kernel:", err)
	default:
		t.Fatalf("socket option: %v", err)
	}
	if !k.Root() {
		t.Skip("not root")
	}
	dst := netip.MustParseAddr("198.51.100.1")
	rs, err := k.Routes()
	if err != nil {
		t.Fatal(err)
	}
	for _, r := range rs {
		if r.Dst == dst && r.PrefixLen == 32 {
			t.Skip("a route to the test address exists already")
		}
	}
	via, err := k.Lookup(dst)
	if err != nil {
		t.Skipf("no route to the test address: %v", err)
	}
	t.Logf("lookup: %+v", via)
	if err := k.AddHostRoute(dst, via, 20*time.Millisecond); err != nil {
		t.Fatal(err)
	}
	defer k.DelHostRoute(dst)
	rs, _ = k.Routes()
	found := false
	for _, r := range rs {
		if r.Dst == dst && r.PrefixLen == 32 {
			found = true
			if r.Proto != Protocol || r.Oif != via.Oif || r.Gateway != via.Gateway {
				t.Fatalf("route %+v from %+v", r, via)
			}
		}
	}
	if !found {
		t.Fatal("route not listed after adding")
	}
	if out, err := exec.Command("ip", "route", "show", "198.51.100.1/32").CombinedOutput(); err == nil {
		t.Logf("ip route show: %s", out)
		if !strings.Contains(string(out), "rto_min") || !strings.Contains(string(out), "20ms") {
			t.Fatalf("rto_min 20ms missing from: %s", out)
		}
	}
	if err := k.DelHostRoute(dst); err != nil {
		t.Fatal(err)
	}
	if err := k.DelHostRoute(dst); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("second delete: %v", err)
	}
}
