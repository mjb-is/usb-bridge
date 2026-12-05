package ui

import (
	"crypto"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"errors"
	"fmt"
	"math/big"
	"net"
	"os"
	"strings"
	"sync"
	"time"
)

// SelfSignedTLS returns a TLS setup for the web page with a certificate made
// now from the node's own key (signer): no second key to keep. It names the
// host, NAME, NAME.local, localhost and the machine's current addresses.
// Browsers warn once (no authority signed it); the SHA-256 returned is what
// they show, so it can be compared (the daemon logs it).
func SelfSignedTLS(signer crypto.Signer, name string) (*tls.Config, string, error) {
	if signer == nil {
		return nil, "", errors.New("no node key")
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 120))
	if err != nil {
		return nil, "", err
	}
	dns := []string{"localhost"}
	add := func(s string) {
		s = strings.ToLower(strings.TrimSuffix(s, "."))
		if s == "" {
			return
		}
		for _, d := range dns {
			if d == s {
				return
			}
		}
		dns = append(dns, s)
	}
	add(name)
	add(name + ".local")
	if h, err := os.Hostname(); err == nil {
		add(h)
		if i := strings.IndexByte(h, '.'); i > 0 {
			add(h[:i])
			add(h[:i] + ".local")
		} else {
			add(h + ".local")
		}
	}
	ips := []net.IP{net.IPv4(127, 0, 0, 1), net.IPv6loopback}
	if addrs, err := net.InterfaceAddrs(); err == nil {
		for _, a := range addrs {
			if n, ok := a.(*net.IPNet); ok && !n.IP.IsLoopback() && !n.IP.IsLinkLocalUnicast() {
				ips = append(ips, n.IP)
			}
		}
	}
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: name, Organization: []string{"usb-bridge web page"}},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().AddDate(5, 0, 0),
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		BasicConstraintsValid: true,
		DNSNames:              dns,
		IPAddresses:           ips,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, signer.Public(), signer)
	if err != nil {
		return nil, "", err
	}
	sum := sha256.Sum256(der)
	cert := tls.Certificate{Certificate: [][]byte{der}, PrivateKey: signer}
	return &tls.Config{Certificates: []tls.Certificate{cert}, MinVersion: tls.VersionTLS12}, hex.EncodeToString(sum[:]), nil
}

// FileTLS returns a TLS setup with the certificate and key in PEM files (for
// example from Let's Encrypt). The files are read again when they change, so
// a renewed certificate is used without a restart.
func FileTLS(certFile, keyFile string) (*tls.Config, error) {
	r := &reloader{cert: certFile, key: keyFile}
	if _, err := r.get(nil); err != nil {
		return nil, err
	}
	return &tls.Config{GetCertificate: r.get, MinVersion: tls.VersionTLS12}, nil
}

type reloader struct {
	cert, key string
	mu        sync.Mutex
	mod       time.Time
	cur       *tls.Certificate
}

func (r *reloader) get(*tls.ClientHelloInfo) (*tls.Certificate, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	st, err := os.Stat(r.cert)
	if err == nil && r.cur != nil && st.ModTime().Equal(r.mod) {
		return r.cur, nil
	}
	c, err := tls.LoadX509KeyPair(r.cert, r.key)
	if err != nil {
		if r.cur != nil {
			return r.cur, nil // keep serving the last good one
		}
		return nil, fmt.Errorf("web certificate: %w", err)
	}
	r.cur = &c
	if st != nil {
		r.mod = st.ModTime()
	}
	return r.cur, nil
}
