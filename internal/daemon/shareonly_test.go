package daemon

import (
	"context"
	"strings"
	"testing"

	"github.com/mjb-is/usb-bridge/internal/pairing"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// A board that pairs with a code from here says it only shares: it gets no
// access to this node's devices, and both ways is refused for it.
func TestShareOnlyPeerPairsIn(t *testing.T) {
	home := startNode(t, "home", "", "127.0.0.1:0", newFakeHost(), &fakeClient{})
	board := startNode(t, "board", "", "127.0.0.1:0", newFakeHost(), nil) // its key only
	if _, err := home.d.Share("46f4:0001:BBB", nil); err != nil {
		t.Fatal(err)
	}
	code, _, err := home.d.IssuePairCode()
	if err != nil {
		t.Fatal(err)
	}
	c, err := wire.Dial(context.Background(), home.d.Addr(), wire.ClientTLS(board.d.ID, ""))
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	proof := pairing.ClientProof(code, home.d.ID.FP, board.d.ID.FP)
	if _, err := wire.Request(c, wire.Hello{Op: wire.OpPair, Name: "board", Proof: proof, Role: wire.RoleShares}); err != nil {
		t.Fatal(err)
	}
	p, ok := home.d.Store.Get().PeerByName("board")
	if !ok || !p.ShareOnly || p.Trusted || p.Reverse {
		t.Fatalf("board's record: %+v", p)
	}
	if devs, err := home.d.sharedFor(p); err != nil || len(devs) != 0 {
		t.Fatalf("the board is offered %+v, %v", devs, err)
	}
	if err := home.d.SetBothWays("board", true); err == nil || !strings.Contains(err.Error(), "only shares its own devices") {
		t.Fatalf("both ways with a board: %v", err)
	}
}

// A board paired before it could say it only shares: the first answer that
// says so takes back what it was given. Other answers change nothing.
func TestShareOnlyPeerLearnt(t *testing.T) {
	a := startNode(t, "a", "", "127.0.0.1:0", newFakeHost(), &fakeClient{})
	b := startNode(t, "b", "", "127.0.0.1:0", newFakeHost(), &fakeClient{})
	reversePair(t, a, b)
	waitFor(t, "b offers connections", func() bool { return links(b.d, "out") > 0 })
	get := func() (trusted, reverse, only bool) {
		p, _ := b.d.Store.Get().PeerByName("a")
		return p.Trusted, p.Reverse, p.ShareOnly
	}
	p, _ := b.d.Store.Get().PeerByName("a")
	for _, role := range []string{"", wire.RoleUses} {
		b.d.noteRole(p, role)
		if tr, rev, only := get(); !tr || !rev || only {
			t.Fatalf("role %q changed the peer: %v %v %v", role, tr, rev, only)
		}
	}
	b.d.noteRole(p, wire.RoleShares)
	if tr, rev, only := get(); tr || rev || !only {
		t.Fatalf("after %q: %v %v %v", wire.RoleShares, tr, rev, only)
	}
	waitFor(t, "b stops offering connections", func() bool { return links(b.d, "out") == 0 })
}
