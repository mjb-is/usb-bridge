package mdns

import (
	"context"
	"errors"
	"log/slog"
	"math/rand/v2"
	"net"
	"sort"
	"strings"
	"time"
)

var group = &net.UDPAddr{IP: net.IPv4(224, 0, 0, 251), Port: 5353}

// Node is a usb-bridge node found on the network.
type Node struct {
	Name     string            `json:"name"`     // node name (TXT name, else the instance)
	Host     string            `json:"host"`     // SRV target, such as usb-bridge-8966bd.local.
	Port     int               `json:"port"`     // its listener
	Addrs    []string          `json:"addrs"`    // its IPv4 and IPv6 addresses
	FP       string            `json:"fp"`       // key fingerprint (sha256:...)
	Role     string            `json:"role"`     // share, use or both
	Version  string            `json:"version"`  // software version
	Web      string            `json:"web"`      // "https" when it has a web page
	Instance string            `json:"instance"` // the DNS-SD instance name
	TXT      map[string]string `json:"-"`
}

// Addr is HOST:PORT for "usbbridge pair": the first IPv4 address, else the
// host name.
func (n Node) Addr() string {
	for _, a := range n.Addrs {
		if ip := net.ParseIP(a); ip != nil && ip.To4() != nil {
			return net.JoinHostPort(a, itoa(n.Port))
		}
	}
	if len(n.Addrs) > 0 {
		return net.JoinHostPort(n.Addrs[0], itoa(n.Port))
	}
	return net.JoinHostPort(strings.TrimSuffix(n.Host, "."), itoa(n.Port))
}

func itoa(i int) string {
	if i == 0 {
		return "0"
	}
	var b [12]byte
	p := len(b)
	for i > 0 {
		p--
		b[p] = byte('0' + i%10)
		i /= 10
	}
	return string(b[p:])
}

// Browse asks the network for usb-bridge nodes for the given time and
// returns those that answered, sorted by name. It sends the question three
// times (as mDNS asks) from an ordinary port, so answers come back by
// unicast and no multicast listener is needed.
func Browse(ctx context.Context, wait time.Duration) ([]Node, error) {
	conn, err := net.ListenUDP("udp4", &net.UDPAddr{})
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	q := (&message{id: uint16(rand.IntN(65536)), questions: []question{{name: ServiceType, qtype: typePTR}}}).pack()
	deadline := time.Now().Add(wait)
	if d, ok := ctx.Deadline(); ok && d.Before(deadline) {
		deadline = d
	}
	var sent int
	send := func() error {
		sent++
		_, err := conn.WriteToUDP(q, group)
		return err
	}
	if err := send(); err != nil {
		return nil, err
	}
	var all []record
	buf := make([]byte, maxMessage)
	next := time.Now().Add(400 * time.Millisecond)
	for {
		now := time.Now()
		if now.After(deadline) || ctx.Err() != nil {
			break
		}
		until := deadline
		if sent < 3 && next.Before(until) {
			until = next
		}
		conn.SetReadDeadline(until)
		n, _, err := conn.ReadFromUDP(buf)
		if err != nil {
			var ne net.Error
			if errors.As(err, &ne) && ne.Timeout() {
				if sent < 3 && time.Now().After(next) {
					send()
					next = time.Now().Add(time.Duration(400*sent) * time.Millisecond)
				}
				continue
			}
			return nil, err
		}
		m, err := parse(buf[:n])
		if err != nil || m.flags&0x8000 == 0 {
			continue
		}
		all = append(all, m.answers...)
	}
	return collect(all), nil
}

// collect turns the records gathered into nodes.
func collect(rs []record) []Node {
	instances := map[string]bool{}
	for _, r := range rs {
		if r.rtype == typePTR && r.name == strings.ToLower(ServiceType) {
			instances[strings.ToLower(r.target)] = true
		}
	}
	addrs := map[string][]string{}
	for _, r := range rs {
		if (r.rtype == typeA || r.rtype == typeAAAA) && r.ip != nil && !r.ip.IsLinkLocalUnicast() {
			s := r.ip.String()
			if !contains(addrs[r.name], s) {
				addrs[r.name] = append(addrs[r.name], s)
			}
		}
	}
	var out []Node
	for inst := range instances {
		n := Node{Instance: strings.TrimSuffix(strings.TrimSuffix(inst, "."+strings.ToLower(ServiceType)), "."), TXT: map[string]string{}}
		for _, r := range rs {
			if r.name != inst {
				continue
			}
			switch r.rtype {
			case typeSRV:
				n.Host, n.Port = r.srv.target, int(r.srv.port)
			case typeTXT:
				for _, t := range r.txt {
					k, v, _ := strings.Cut(t, "=")
					n.TXT[strings.ToLower(k)] = v
				}
			}
		}
		n.Name = n.TXT["name"]
		if n.Name == "" {
			n.Name = n.Instance
		}
		n.FP, n.Role, n.Version, n.Web = n.TXT["fp"], n.TXT["role"], n.TXT["ver"], n.TXT["web"]
		n.Addrs = addrs[strings.ToLower(n.Host)]
		sort.Slice(n.Addrs, func(i, j int) bool {
			return len(n.Addrs[i]) < len(n.Addrs[j]) || (len(n.Addrs[i]) == len(n.Addrs[j]) && n.Addrs[i] < n.Addrs[j])
		})
		if n.Port != 0 {
			out = append(out, n)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	return out
}

func contains(l []string, s string) bool {
	for _, x := range l {
		if x == s {
			return true
		}
	}
	return false
}

// Advert is what a node says about itself.
type Advert struct {
	Name    string // node name, also the instance name
	Port    int    // listener port
	FP      string
	Role    string
	Version string
	Web     string // "https" when it serves a web page, else empty
}

func (a Advert) records(host string, ips []net.IP) []record {
	inst := escapeInstance(a.Name) + "." + ServiceType
	txt := []string{"name=" + a.Name, "fp=" + a.FP, "role=" + a.Role, "ver=" + a.Version}
	if a.Web != "" {
		txt = append(txt, "web="+a.Web)
	}
	rs := []record{
		{name: ServiceType, rtype: typePTR, class: classIN, ttl: defaultTTL, target: inst},
		{name: inst, rtype: typeTXT, class: classIN | cacheFlush, ttl: defaultTTL, txt: txt},
	}
	srv := record{name: inst, rtype: typeSRV, class: classIN | cacheFlush, ttl: hostTTL}
	srv.srv.port = uint16(a.Port)
	srv.srv.target = host
	rs = append(rs, srv)
	for _, ip := range ips {
		t := uint16(typeAAAA)
		if ip.To4() != nil {
			t = typeA
		}
		rs = append(rs, record{name: host, rtype: t, class: classIN | cacheFlush, ttl: hostTTL, ip: ip})
	}
	return rs
}

// localIPs are the addresses to announce: up, not loopback, not link local.
func localIPs() []net.IP {
	var out []net.IP
	ifs, _ := net.Interfaces()
	for _, i := range ifs {
		if i.Flags&net.FlagUp == 0 || i.Flags&net.FlagLoopback != 0 {
			continue
		}
		as, _ := i.Addrs()
		for _, a := range as {
			if n, ok := a.(*net.IPNet); ok && !n.IP.IsLinkLocalUnicast() && !n.IP.IsLoopback() {
				out = append(out, n.IP)
			}
		}
	}
	return out
}

// HostName is the .local name a node announces for itself.
func HostName(nodeName string) string {
	return "usb-bridge-" + strings.ToLower(escapeInstance(nodeName)) + ".local."
}

// answer builds the reply to m, or nil when m asks nothing about this node.
func (a Advert) answer(m *message, host string, ips []net.IP) *message {
	inst := strings.ToLower(escapeInstance(a.Name) + "." + ServiceType)
	all := a.records(host, ips)
	var out []record
	for _, q := range m.questions {
		switch {
		case q.name == strings.ToLower(ServiceType) && (q.qtype == typePTR || q.qtype == typeANY):
			out = all // PTR plus SRV, TXT and addresses as extras
		case q.name == strings.ToLower(servicesListed) && q.qtype == typePTR:
			out = append(out, record{name: servicesListed, rtype: typePTR, class: classIN, ttl: defaultTTL, target: ServiceType})
		case q.name == inst:
			out = all[1:]
		case q.name == strings.ToLower(host) && (q.qtype == typeA || q.qtype == typeAAAA || q.qtype == typeANY):
			for _, r := range all {
				if r.name == host && (q.qtype == typeANY || q.qtype == r.rtype) {
					out = append(out, r)
				}
			}
		}
	}
	if len(out) == 0 {
		return nil
	}
	return &message{flags: flagResponse, answers: out}
}

// Serve answers mDNS questions about this node until ctx ends. Other mDNS
// software on the machine (Avahi, Bonjour, Windows) keeps working: the port
// is shared. Errors opening the port are returned; later ones are logged.
func Serve(ctx context.Context, a Advert, log *slog.Logger) error {
	conn, err := net.ListenMulticastUDP("udp4", nil, group)
	if err != nil {
		return err
	}
	go func() { <-ctx.Done(); conn.Close() }()
	host := HostName(a.Name)
	ips := localIPs()
	refreshed := time.Now()
	// Replies go out from port 5353 too: resolvers ignore multicast answers
	// from other ports.
	out := conn
	// Announce once at start (and again a second later), as RFC 6762 asks.
	announce := func() {
		m := &message{flags: flagResponse, answers: a.records(host, ips)}
		out.WriteToUDP(m.pack(), group)
	}
	announce()
	time.AfterFunc(time.Second, announce)
	log.Info("mDNS: announcing", "host", strings.TrimSuffix(host, "."), "service", ServiceType, "port", a.Port)
	buf := make([]byte, maxMessage)
	for {
		n, from, err := conn.ReadFromUDP(buf)
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return err
		}
		m, err := parse(buf[:n])
		if err != nil || m.flags&0x8000 != 0 || len(m.questions) == 0 {
			continue
		}
		if time.Since(refreshed) > time.Minute {
			ips, refreshed = localIPs(), time.Now() // addresses change (DHCP, Wi-Fi)
		}
		r := a.answer(m, host, ips)
		if r == nil {
			continue
		}
		if from.Port != 5353 {
			// A one shot question (like Browse): answer it directly, with
			// its ID and question, as RFC 6762 section 6.7 says.
			r.id = m.id
			r.questions = m.questions
			for i := range r.answers {
				r.answers[i].class &^= cacheFlush
				if r.answers[i].ttl > 10 {
					r.answers[i].ttl = 10
				}
			}
			out.WriteToUDP(r.pack(), from)
			continue
		}
		out.WriteToUDP(r.pack(), group)
	}
}
