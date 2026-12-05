package mdns

import (
	"net"
	"strings"
	"testing"
)

func TestAnswerAndCollect(t *testing.T) {
	a := Advert{Name: "loft-pi", Port: 3241, FP: "sha256:abcd", Role: "share", Version: "0.1.0", Web: "https"}
	host := HostName(a.Name)
	ips := []net.IP{net.ParseIP("192.168.1.20"), net.ParseIP("fd00::20")}
	q := &message{id: 7, questions: []question{{name: ServiceType, qtype: typePTR}}}
	parsed, err := parse(q.pack())
	if err != nil || len(parsed.questions) != 1 || parsed.questions[0].name != ServiceType {
		t.Fatalf("question round trip: %v %+v", err, parsed)
	}
	r := a.answer(parsed, host, ips)
	if r == nil {
		t.Fatal("no answer to a PTR question")
	}
	m, err := parse(r.pack())
	if err != nil || m.flags&0x8000 == 0 {
		t.Fatalf("answer: %v", err)
	}
	nodes := collect(m.answers)
	if len(nodes) != 1 {
		t.Fatalf("nodes: %+v", nodes)
	}
	n := nodes[0]
	if n.Name != "loft-pi" || n.Port != 3241 || n.FP != "sha256:abcd" || n.Role != "share" || n.Web != "https" ||
		n.Host != host || len(n.Addrs) != 2 || n.Addr() != "192.168.1.20:3241" {
		t.Errorf("node %+v (addr %s)", n, n.Addr())
	}
	// Questions about other things get no answer.
	other := &message{questions: []question{{name: "_http._tcp.local.", qtype: typePTR}}}
	if a.answer(other, host, ips) != nil {
		t.Error("answered a question about another service")
	}
	// The host name alone.
	hq := &message{questions: []question{{name: strings.ToLower(host), qtype: typeA}}}
	if r := a.answer(hq, host, ips); r == nil || len(r.answers) != 1 || r.answers[0].rtype != typeA {
		t.Errorf("A question: %+v", r)
	}
}

func TestCompressedNames(t *testing.T) {
	// A response as the ESP32 (lwIP mDNS) sends it: names compressed.
	b := []byte{0, 0, 0x84, 0, 0, 0, 0, 1, 0, 0, 0, 0}
	b = appendName(b, ServiceType)
	off := 12
	b = append(b, 0, typePTR, 0, 1, 0, 0, 0, 120)
	rd := []byte{3, 'e', 's', 'p', 0xc0, byte(off)} // "esp" + pointer to the service name
	b = append(b, 0, byte(len(rd)))
	b = append(b, rd...)
	m, err := parse(b)
	if err != nil || len(m.answers) != 1 || m.answers[0].target != "esp."+ServiceType {
		t.Fatalf("%v %+v", err, m)
	}
	// A pointer loop does not hang.
	loop := []byte{0, 0, 0x84, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xc0, 12, 0, 1, 0, 1}
	if _, err := parse(loop); err == nil {
		t.Error("loop accepted")
	}
	// Garbage does not panic.
	for i := 0; i < len(b); i++ {
		parse(b[:i])
	}
}
