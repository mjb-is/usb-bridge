// Package mdns finds usb-bridge nodes on the local network and lets a node
// be found (multicast DNS, RFC 6762, with DNS-SD records, RFC 6763).
//
// Nodes advertise the service type _usb-bridge._tcp: an instance per node
// (its name), a SRV record with host and port, a TXT record (name, fp the
// key fingerprint, role, ver) and the host's addresses. The ESP32 firmware
// advertises the same records. Only what this needs is implemented: a
// small DNS message codec, a one shot browser and a responder that answers
// questions about this node.
package mdns

import (
	"encoding/binary"
	"errors"
	"net"
	"strings"
)

// DNS record types and classes used here.
const (
	typeA    = 1
	typePTR  = 12
	typeTXT  = 16
	typeAAAA = 28
	typeSRV  = 33
	typeANY  = 255

	classIN        = 1
	classMask      = 0x7fff // top bit: cache flush (answers) or unicast reply wanted (questions)
	cacheFlush     = 0x8000
	flagResponse   = 0x8400 // QR and AA
	maxMessage     = 9000
	defaultTTL     = 120
	hostTTL        = 120
	ServiceType    = "_usb-bridge._tcp.local."
	servicesListed = "_services._dns-sd._udp.local."
)

type question struct {
	name  string
	qtype uint16
}

type record struct {
	name  string
	rtype uint16
	class uint16
	ttl   uint32
	// One of these, by type.
	target string // PTR
	srv    struct {
		priority, weight, port uint16
		target                 string
	}
	txt []string
	ip  net.IP
}

type message struct {
	id        uint16
	flags     uint16
	questions []question
	answers   []record // answers, authority and additional together
}

var errShort = errors.New("mdns: short message")

// readName decodes a possibly compressed name at off. It returns the name
// with a trailing dot and the offset after it in the message.
func readName(b []byte, off int) (string, int, error) {
	var parts []string
	end := -1
	for jumps := 0; jumps < 32; {
		if off >= len(b) {
			return "", 0, errShort
		}
		l := int(b[off])
		switch {
		case l == 0:
			if end < 0 {
				end = off + 1
			}
			return strings.Join(parts, ".") + ".", end, nil
		case l&0xc0 == 0xc0:
			if off+1 >= len(b) {
				return "", 0, errShort
			}
			if end < 0 {
				end = off + 2
			}
			off = int(binary.BigEndian.Uint16(b[off:]) & 0x3fff)
			jumps++
		case l&0xc0 != 0:
			return "", 0, errors.New("mdns: bad label")
		default:
			if off+1+l > len(b) {
				return "", 0, errShort
			}
			parts = append(parts, string(b[off+1:off+1+l]))
			off += 1 + l
		}
	}
	return "", 0, errors.New("mdns: name loop")
}

func appendName(b []byte, name string) []byte {
	name = strings.TrimSuffix(name, ".")
	if name != "" {
		for _, p := range strings.Split(name, ".") {
			if len(p) > 63 {
				p = p[:63]
			}
			b = append(b, byte(len(p)))
			b = append(b, p...)
		}
	}
	return append(b, 0)
}

func parse(b []byte) (*message, error) {
	if len(b) < 12 {
		return nil, errShort
	}
	m := &message{id: binary.BigEndian.Uint16(b), flags: binary.BigEndian.Uint16(b[2:])}
	qd := int(binary.BigEndian.Uint16(b[4:]))
	rr := int(binary.BigEndian.Uint16(b[6:])) + int(binary.BigEndian.Uint16(b[8:])) + int(binary.BigEndian.Uint16(b[10:]))
	off := 12
	for i := 0; i < qd; i++ {
		name, o, err := readName(b, off)
		if err != nil || o+4 > len(b) {
			return nil, errShort
		}
		m.questions = append(m.questions, question{name: strings.ToLower(name), qtype: binary.BigEndian.Uint16(b[o:])})
		off = o + 4
	}
	for i := 0; i < rr; i++ {
		name, o, err := readName(b, off)
		if err != nil || o+10 > len(b) {
			return m, nil // keep what was readable
		}
		r := record{name: strings.ToLower(name), rtype: binary.BigEndian.Uint16(b[o:]),
			class: binary.BigEndian.Uint16(b[o+2:]), ttl: binary.BigEndian.Uint32(b[o+4:])}
		rdl := int(binary.BigEndian.Uint16(b[o+8:]))
		rd := o + 10
		if rd+rdl > len(b) {
			return m, nil
		}
		data := b[rd : rd+rdl]
		switch r.rtype {
		case typePTR:
			r.target, _, err = readName(b, rd)
		case typeSRV:
			if rdl >= 7 {
				r.srv.priority = binary.BigEndian.Uint16(data)
				r.srv.weight = binary.BigEndian.Uint16(data[2:])
				r.srv.port = binary.BigEndian.Uint16(data[4:])
				r.srv.target, _, err = readName(b, rd+6)
			}
		case typeTXT:
			for j := 0; j < len(data); {
				l := int(data[j])
				if j+1+l > len(data) {
					break
				}
				if l > 0 {
					r.txt = append(r.txt, string(data[j+1:j+1+l]))
				}
				j += 1 + l
			}
		case typeA:
			if rdl == 4 {
				r.ip = net.IP(append([]byte(nil), data...))
			}
		case typeAAAA:
			if rdl == 16 {
				r.ip = net.IP(append([]byte(nil), data...))
			}
		}
		if err == nil {
			m.answers = append(m.answers, r)
		}
		off = rd + rdl
	}
	return m, nil
}

// pack encodes a message without name compression (messages here are small).
func (m *message) pack() []byte {
	b := make([]byte, 12, 512)
	binary.BigEndian.PutUint16(b, m.id)
	binary.BigEndian.PutUint16(b[2:], m.flags)
	binary.BigEndian.PutUint16(b[4:], uint16(len(m.questions)))
	binary.BigEndian.PutUint16(b[6:], uint16(len(m.answers)))
	for _, q := range m.questions {
		b = appendName(b, q.name)
		b = binary.BigEndian.AppendUint16(b, q.qtype)
		b = binary.BigEndian.AppendUint16(b, classIN)
	}
	for _, r := range m.answers {
		b = appendName(b, r.name)
		b = binary.BigEndian.AppendUint16(b, r.rtype)
		b = binary.BigEndian.AppendUint16(b, r.class)
		b = binary.BigEndian.AppendUint32(b, r.ttl)
		lenAt := len(b)
		b = append(b, 0, 0)
		switch r.rtype {
		case typePTR:
			b = appendName(b, r.target)
		case typeSRV:
			b = binary.BigEndian.AppendUint16(b, r.srv.priority)
			b = binary.BigEndian.AppendUint16(b, r.srv.weight)
			b = binary.BigEndian.AppendUint16(b, r.srv.port)
			b = appendName(b, r.srv.target)
		case typeTXT:
			if len(r.txt) == 0 {
				b = append(b, 0)
			}
			for _, t := range r.txt {
				if len(t) > 255 {
					t = t[:255]
				}
				b = append(b, byte(len(t)))
				b = append(b, t...)
			}
		case typeA:
			b = append(b, r.ip.To4()...)
		case typeAAAA:
			b = append(b, r.ip.To16()...)
		}
		binary.BigEndian.PutUint16(b[lenAt:], uint16(len(b)-lenAt-2))
	}
	return b
}

// escapeInstance makes an instance label (a node name has no dots, but be safe).
func escapeInstance(s string) string { return strings.ReplaceAll(s, ".", "-") }
