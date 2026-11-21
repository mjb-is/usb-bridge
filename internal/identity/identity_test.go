package identity

import (
	"crypto/ed25519"
	"crypto/rand"
	"crypto/x509"
	"encoding/pem"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestCreatesP256AndReloads(t *testing.T) {
	dir := t.TempDir()
	id, err := LoadOrCreate(dir, "node-a")
	if err != nil {
		t.Fatal(err)
	}
	if err := CheckKey(id.Cert.Leaf); err != nil {
		t.Fatalf("new key is not P-256: %v", err)
	}
	if id.Cert.Leaf.SignatureAlgorithm != x509.ECDSAWithSHA256 {
		t.Fatalf("certificate signed with %v", id.Cert.Leaf.SignatureAlgorithm)
	}
	again, err := LoadOrCreate(dir, "node-a")
	if err != nil || again.FP != id.FP {
		t.Fatalf("reload changed the identity: %v", err)
	}
	if !strings.HasPrefix(id.FP, "sha256:") || len(id.FP) != 7+64 {
		t.Fatalf("fingerprint %q", id.FP)
	}
	fi, err := os.Stat(filepath.Join(dir, keyFile))
	if err != nil {
		t.Fatal(err)
	}
	if !isWindows() && fi.Mode().Perm()&0o077 != 0 {
		t.Fatalf("key file is readable by others: %v", fi.Mode())
	}
}

// An Ed25519 key from an early build is set aside and replaced.
func TestReplacesEd25519(t *testing.T) {
	dir := t.TempDir()
	_, priv, _ := ed25519.GenerateKey(rand.Reader)
	der, err := selfSign(priv, "old")
	if err != nil {
		t.Fatal(err)
	}
	pk, _ := x509.MarshalPKCS8PrivateKey(priv)
	os.WriteFile(filepath.Join(dir, keyFile), pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: pk}), 0o600)
	os.WriteFile(filepath.Join(dir, certFile), pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}), 0o644)
	oldCert, _ := x509.ParseCertificate(der)
	if CheckKey(oldCert) == nil {
		t.Fatal("Ed25519 must be rejected")
	}
	id, replaced, err := LoadOrCreateReport(dir, "old")
	if err != nil || !replaced {
		t.Fatalf("replaced=%v err=%v", replaced, err)
	}
	if CheckKey(id.Cert.Leaf) != nil || id.FP == Fingerprint(oldCert) {
		t.Fatal("old key still in use")
	}
	if _, err := os.Stat(filepath.Join(dir, keyFile+".old")); err != nil {
		t.Fatal("old key not kept aside")
	}
}
