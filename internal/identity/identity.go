// Package identity holds a node's long term key pair and the self-signed
// certificate it presents in TLS. Peers are recognised by the SHA-256 of the
// SubjectPublicKeyInfo (the "fingerprint"), so a certificate can be reissued
// without breaking pairings.
package identity

import (
	"crypto"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/pem"
	"errors"
	"fmt"
	"math/big"
	"os"
	"path/filepath"
	"strings"
	"time"
)

// Identity is a node key and certificate.
type Identity struct {
	Cert tls.Certificate
	FP   string // fingerprint of our own public key
}

const (
	keyFile  = "node.key"
	certFile = "node.crt"
)

// Fingerprint returns "sha256:<hex>" of a certificate's public key.
func Fingerprint(cert *x509.Certificate) string {
	sum := sha256.Sum256(cert.RawSubjectPublicKeyInfo)
	return "sha256:" + hex.EncodeToString(sum[:])
}

// ShortFP is a short, readable form for display (first 16 hex digits in groups of 4).
func ShortFP(fp string) string {
	h := strings.TrimPrefix(fp, "sha256:")
	if len(h) > 16 {
		h = h[:16]
	}
	var parts []string
	for len(h) > 4 {
		parts = append(parts, h[:4])
		h = h[4:]
	}
	parts = append(parts, h)
	return strings.Join(parts, "-")
}

// LoadOrCreate loads the identity from dir, creating a new one on first run.
func LoadOrCreate(dir, name string) (*Identity, error) {
	kp := filepath.Join(dir, keyFile)
	cp := filepath.Join(dir, certFile)
	if _, err := os.Stat(kp); errors.Is(err, os.ErrNotExist) {
		if err := create(kp, cp, name); err != nil {
			return nil, err
		}
	}
	return load(kp, cp)
}

func create(kp, cp, name string) error {
	_, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		return err
	}
	der, err := selfSign(priv, name)
	if err != nil {
		return err
	}
	pk, err := x509.MarshalPKCS8PrivateKey(priv)
	if err != nil {
		return err
	}
	if err := writeFileAtomic(kp, pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: pk}), 0o600); err != nil {
		return err
	}
	return writeFileAtomic(cp, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}), 0o644)
}

func selfSign(priv crypto.Signer, name string) ([]byte, error) {
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 120))
	if err != nil {
		return nil, err
	}
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: name, Organization: []string{"usb-bridge node"}},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().AddDate(30, 0, 0),
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth, x509.ExtKeyUsageClientAuth},
		BasicConstraintsValid: true,
	}
	return x509.CreateCertificate(rand.Reader, tmpl, tmpl, priv.Public(), priv)
}

func load(kp, cp string) (*Identity, error) {
	cert, err := tls.LoadX509KeyPair(cp, kp)
	if err != nil {
		return nil, fmt.Errorf("load node identity: %w", err)
	}
	leaf, err := x509.ParseCertificate(cert.Certificate[0])
	if err != nil {
		return nil, err
	}
	cert.Leaf = leaf
	return &Identity{Cert: cert, FP: Fingerprint(leaf)}, nil
}

// writeFileAtomic writes via a temp file and rename so a crash never leaves a
// truncated key or config behind.
func writeFileAtomic(path string, data []byte, perm os.FileMode) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(filepath.Dir(path), "."+filepath.Base(path)+".tmp*")
	if err != nil {
		return err
	}
	name := tmp.Name()
	defer os.Remove(name)
	if err := tmp.Chmod(perm); err != nil && !isWindows() {
		tmp.Close()
		return err
	}
	if _, err := tmp.Write(data); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return os.Rename(name, path)
}

// WriteFileAtomic is exported for the config package.
func WriteFileAtomic(path string, data []byte, perm os.FileMode) error {
	return writeFileAtomic(path, data, perm)
}
