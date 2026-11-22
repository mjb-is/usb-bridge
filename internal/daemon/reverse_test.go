package daemon

import (
	"context"
	"strings"
	"testing"
	"time"
)

func links(d *Daemon, dir string) int {
	n := 0
	for _, l := range d.Links() {
		if l.Direction == dir {
			n += l.Waiting
		}
	}
	return n
}

// reversePair has the device node pair outwards with --reverse, the way a
// machine behind NAT would: home listens, field connects to it.
func reversePair(t *testing.T, home, field *node) {
	t.Helper()
	code, _, err := home.d.IssuePairCode()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := field.d.Pair(context.Background(), home.d.Addr(), code, true); err != nil {
		t.Fatalf("pair --reverse: %v", err)
	}
}

func TestReverseConnect(t *testing.T) {
	host := newFakeHost()
	fc := &fakeClient{}
	home := startNode(t, "home", "", "127.0.0.1:0", nil, fc)
	field := startNode(t, "field", "", "127.0.0.1:0", host, nil)
	reversePair(t, home, field)

	p, _ := field.d.Store.Get().PeerByName("home")
	if !p.Reverse || !p.Trusted || p.Addr == "" {
		t.Fatalf("field's record of home: %+v", p)
	}
	if hp, _ := home.d.Store.Get().PeerByName("field"); hp.Addr != "" {
		t.Fatalf("home should have no address for field: %+v", hp)
	}
	if _, err := field.d.Share("46f4:0001:BBB", nil); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "standby connections at home", func() bool { return links(home.d, "in") == standbySlots })
	waitFor(t, "field reports its links", func() bool { return links(field.d, "out") == standbySlots })

	// home has no address for field but can list and attach through the
	// connections field opened.
	devs, err := home.d.RemoteList(context.Background(), "field")
	if err != nil {
		t.Fatalf("list over reverse connection: %v", err)
	}
	if len(devs) != 1 || devs[0].Key != "46f4:0001:BBB" {
		t.Fatalf("remote list %+v", devs)
	}
	if err := home.d.AddAttachment("field", "46f4:0001:BBB"); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "attached over reverse connection", func() bool {
		a := home.d.Attachments()
		return len(a) == 1 && a[0].State == "attached"
	})
	if n := len(field.d.Sessions()); n != 1 {
		t.Fatalf("field sessions %d", n)
	}
	// Used connections are replaced.
	waitFor(t, "standby refilled", func() bool { return links(home.d, "in") == standbySlots })

	// Turning reverse off stops new connections but keeps the device in use.
	if err := field.d.SetReverse("home", false); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "standby gone", func() bool { return links(home.d, "in") == 0 && links(field.d, "out") == 0 })
	if a := home.d.Attachments(); len(a) != 1 || a[0].State != "attached" {
		t.Fatalf("attachment after reverse off: %+v", a)
	}
	if _, err := home.d.RemoteList(context.Background(), "field"); err == nil || !strings.Contains(err.Error(), "not connected") {
		t.Fatalf("list with reverse off: %v", err)
	}
	// And back on.
	if err := field.d.SetReverse("home", true); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "standby back", func() bool { return links(home.d, "in") == standbySlots })
}

// The node with the device reconnects by itself when the other side restarts.
func TestReverseSurvivesRestart(t *testing.T) {
	homeDir := t.TempDir()
	home := startNode(t, "home", homeDir, "127.0.0.1:0", nil, &fakeClient{})
	field := startNode(t, "field", "", "127.0.0.1:0", newFakeHost(), nil)
	reversePair(t, home, field)
	waitFor(t, "standby", func() bool { return links(home.d, "in") == standbySlots })
	addr := home.d.Addr()
	home.stop()
	waitFor(t, "field notices", func() bool { return links(field.d, "out") == 0 })
	home2 := startNode(t, "home", homeDir, addr, nil, &fakeClient{})
	waitFor(t, "standby after restart", func() bool { return links(home2.d, "in") == standbySlots })
}

// Unpairing on either side ends reverse connections.
func TestReverseUnpair(t *testing.T) {
	home := startNode(t, "home", "", "127.0.0.1:0", nil, &fakeClient{})
	field := startNode(t, "field", "", "127.0.0.1:0", newFakeHost(), nil)
	reversePair(t, home, field)
	waitFor(t, "standby", func() bool { return links(home.d, "in") == standbySlots })
	if err := home.d.Unpair(context.Background(), "field"); err != nil {
		t.Fatal(err)
	}
	if n := links(home.d, "in"); n != 0 {
		t.Fatalf("%d standby connections kept after unpair", n)
	}
	// field keeps trying, home refuses it as unpaired: nothing is held.
	time.Sleep(300 * time.Millisecond)
	if n := links(home.d, "in"); n != 0 {
		t.Fatalf("unpaired node got %d standby connections", n)
	}
	if err := field.d.Unpair(context.Background(), "home"); err != nil {
		t.Fatal(err)
	}
	if l := field.d.Links(); len(l) != 0 {
		t.Fatalf("field still connecting after unpair: %+v", l)
	}
}

// Reverse needs an address: a peer that paired with us cannot be set to reverse.
func TestReverseNeedsAddress(t *testing.T) {
	srv := startNode(t, "srv", "", "127.0.0.1:0", newFakeHost(), nil)
	cli := startNode(t, "cli", "", "127.0.0.1:0", nil, nil)
	pairNodes(t, srv, cli)
	if err := srv.d.SetReverse("cli", true); err == nil {
		t.Fatal("reverse on a peer without an address")
	}
	if err := srv.d.SetReverse("nobody", true); err == nil {
		t.Fatal("reverse on an unknown peer")
	}
}

// A peer must not fill the receiving node with idle connections: past the
// limit the oldest is replaced.
func TestStandbyLimitPerPeer(t *testing.T) {
	home := startNode(t, "home", "", "127.0.0.1:0", nil, &fakeClient{})
	field := startNode(t, "field", "", "127.0.0.1:0", newFakeHost(), nil)
	reversePair(t, home, field)
	waitFor(t, "standby", func() bool { return links(home.d, "in") == standbySlots })
	// Open extra offer connections by hand.
	o := &offerLoop{peer: "home", fp: home.d.ID.FP, addr: home.d.Addr()}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	for i := 0; i < maxStandbyPerPeer+3; i++ {
		o.wg.Add(1)
		go func() { defer o.wg.Done(); field.d.offerOnce(ctx, o) }()
	}
	time.Sleep(500 * time.Millisecond)
	if n := links(home.d, "in"); n > maxStandbyPerPeer {
		t.Fatalf("%d idle connections held for one peer (limit %d)", n, maxStandbyPerPeer)
	}
	cancel()
	o.wg.Wait()
}
