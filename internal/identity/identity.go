// Package identity holds a node's long term key pair and the self-signed
// certificate it presents in TLS. Peers are recognised by the SHA-256 of the
// SubjectPublicKeyInfo (the "fingerprint"), so a certificate can be reissued
// without breaking pairings.
//
// Every node uses an ECDSA P-256 key. That is the one key type every planned
// node can handle, including small devices such as the ESP32-S3, whose TLS
// library (mbedTLS) cannot verify Ed25519.
package identity

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/elliptic"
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

// ErrKeyType is returned for a peer whose key is not ECDSA P-256.
var ErrKeyType = errors.New("the other node uses an unsupported key type (only ECDSA P-256 is accepted; update usb-bridge there)")

// CheckKey reports whether a certificate carries an ECDSA P-256 public key.
func CheckKey(cert *x509.Certificate) error {
	k, ok := cert.PublicKey.(*ecdsa.PublicKey)
	if !ok || k.Curve != elliptic.P256() {
		return ErrKeyType
	}
	return nil
}

// LoadOrCreate loads the identity from dir, creating a new one on first run.
// A key of another type (the Ed25519 keys of early development builds) is
// set aside as node.key.old and replaced; peers then need to pair again.
// It reports whether the key was replaced.
func LoadOrCreate(dir, name string) (*Identity, error) {
	id, _, err := LoadOrCreateReport(dir, name)
	return id, err
}

// LoadOrCreateReport is LoadOrCreate that also says whether an old key was replaced.
func LoadOrCreateReport(dir, name string) (*Identity, bool, error) {
	kp := filepath.Join(dir, keyFile)
	cp := filepath.Join(dir, certFile)
	if _, err := os.Stat(kp); errors.Is(err, os.ErrNotExist) {
		if err := create(kp, cp, name); err != nil {
			return nil, false, err
		}
	}
	id, err := load(kp, cp)
	if err != nil {
		return nil, false, err
	}
	if CheckKey(id.Cert.Leaf) == nil {
		return id, false, nil
	}
	for _, f := range []string{kp, cp} {
		if err := os.Rename(f, f+".old"); err != nil {
			return nil, false, err
		}
	}
	if err := create(kp, cp, name); err != nil {
		return nil, false, err
	}
	id, err = load(kp, cp)
	return id, err == nil, err
}

func create(kp, cp, name string) error {
	priv, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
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
