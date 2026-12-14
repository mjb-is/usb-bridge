package ui

import (
	"encoding/json"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/view"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// fakeNode serves the control API calls GetDevices uses: /status and /remote.
func fakeNode(t *testing.T, st daemon.StatusReply, remote map[string][]wire.RemoteDevice, slow string) string {
	t.Helper()
	dir, err := os.MkdirTemp("", "ubui")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(dir) })
	sock := filepath.Join(dir, "s")
	ln, err := net.Listen("unix", sock)
	if err != nil {
		t.Skip("no unix sockets here:", err)
	}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /status", func(w http.ResponseWriter, r *http.Request) { json.NewEncoder(w).Encode(st) })
	mux.HandleFunc("GET /remote", func(w http.ResponseWriter, r *http.Request) {
		p := r.URL.Query().Get("peer")
		if p == slow {
			<-r.Context().Done()
			return
		}
		d, ok := remote[p]
		if !ok {
			w.WriteHeader(http.StatusBadGateway)
			json.NewEncoder(w).Encode(map[string]string{"Error": "cannot reach " + p})
			return
		}
		json.NewEncoder(w).Encode(d)
	})
	srv := &http.Server{Handler: mux}
	go srv.Serve(ln)
	t.Cleanup(func() { srv.Close() })
	return sock
}

func TestFlowDirections(t *testing.T) {
	cases := []struct {
		p        config.Peer
		in, uses bool
		us, them bool
	}{
		{config.Peer{Addr: "a:1"}, false, false, true, false},               // paired outwards: we use theirs
		{config.Peer{Addr: "a:1", Trusted: true}, false, false, true, true}, // paired both ways
		{config.Peer{Trusted: true}, false, false, false, true},             // it paired with our code
		{config.Peer{Trusted: true}, true, false, true, false},              // it connects in to offer its devices (a board)
		{config.Peer{Trusted: true}, true, true, true, true},                // it paired both ways with our code
		{config.Peer{ShareOnly: true}, false, false, true, false},           // a board that paired here, offline now
		{config.Peer{Addr: "a:1", ShareOnly: true}, false, false, true, false},
	}
	for _, c := range cases {
		us, them := c.p.Addr != "" || c.in || c.p.ShareOnly, theyUseOurs(c.p, c.in, c.uses)
		if us != c.us || them != c.them {
			t.Errorf("%+v in=%v uses=%v: us=%v them=%v, want %v %v", c.p, c.in, c.uses, us, them, c.us, c.them)
		}
	}
}

func TestGetDevicesStates(t *testing.T) {
	old := remoteWait
	remoteWait = 300 * time.Millisecond
	defer func() { remoteWait = old }()
	st := daemon.StatusReply{
		Name: "pc",
		Peers: []config.Peer{
			{Name: "board", Addr: "10.0.0.2:3241", FP: "aa"},
			{Name: "slowpoke", Addr: "10.0.0.3:3241", FP: "bb"},
			{Name: "user-only", FP: "cc"}, // uses this computer's devices only
		},
		Attachments: []daemon.AttachmentStatus{
			{Peer: "board", Device: "10c4:ea60:S1", State: "attached", Where: "/dev/ttyUSB0"},
			{Peer: "slowpoke", Device: "1234:5678", State: "waiting"},
		},
	}
	remote := map[string][]wire.RemoteDevice{
		"board": {
			{BusID: "1-1.1", Key: "10c4:ea60:S1", Product: "Sonoff", Present: true, InUse: true, InUseBy: "you"},
			{BusID: "1-1.2", Key: "0a12:0001", Product: "BT", Present: true},
			{BusID: "1-1.3", Key: "047f:ab0a:X", Product: "Savi", Present: true, InUse: true, InUseBy: "another node"},
			{BusID: "", Key: "0781:558a:Y", Product: "SanDisk", Present: false},
		},
	}
	a := New(fakeNode(t, st, remote, "slowpoke"))
	start := time.Now()
	nodes, err := a.GetDevices()
	if err != nil {
		t.Fatal(err)
	}
	if time.Since(start) > 2*time.Second {
		t.Fatalf("a node that does not answer held the list up for %v", time.Since(start))
	}
	if len(nodes) != 2 || nodes[0].Peer != "board" || nodes[1].Peer != "slowpoke" {
		t.Fatalf("nodes: %+v", nodes)
	}
	want := map[string]string{"Sonoff": view.AttachedHere, "BT": view.Available, "Savi": view.InUseElsewhere, "SanDisk": view.Unplugged}
	for _, d := range nodes[0].Devices {
		if want[d.Description] != d.Avail {
			t.Errorf("%s: %q, want %q", d.Description, d.Avail, want[d.Description])
		}
	}
	if s := nodes[0].Devices[0]; s.AttachID != "10c4:ea60:S1" || s.Attachment != "attached" || s.Where != "/dev/ttyUSB0" {
		t.Errorf("attached row: %+v", s)
	}
	// The node that did not answer: an error, and its attachment is still
	// listed so it can be detached.
	sl := nodes[1]
	if sl.Error == "" || len(sl.Devices) != 1 || sl.Devices[0].Avail != view.AttachedHere || sl.Devices[0].AttachID != "1234:5678" {
		t.Errorf("slow node: %+v", sl)
	}
}
