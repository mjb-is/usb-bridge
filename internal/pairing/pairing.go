// Package pairing implements one-time pairing codes.
//
// The server shows a short code. The client connects over TLS (both sides
// present self-signed certificates) and proves knowledge of the code with an
// HMAC bound to both certificate fingerprints as each side sees them. A man in
// the middle terminates two TLS sessions with different fingerprints, so the
// proof it relays fails. The server proves the code back the same way.
//
// The code carries 60 bits so that a MITM who captures one proof cannot brute
// force the code offline within its 10 minute life, and the server allows only
// a handful of wrong guesses before the code is burned.
package pairing

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"strings"
	"sync"
	"time"
)

// Crockford base32: no I, L, O or U, so codes read aloud cleanly.
const alphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"

const (
	codeChars = 12 // 12 x 5 bits = 60 bits
	// Lifetime of a code.
	Lifetime = 10 * time.Minute
	// MaxFailuresPerSource is how many wrong proofs one remote address may send.
	MaxFailuresPerSource = 3
	// MaxFailures in total before the code is burned.
	MaxFailures = 10
)

// NewCode returns a random code formatted as XXXX-XXXX-XXXX.
func NewCode() (string, error) {
	b := make([]byte, codeChars)
	if _, err := rand.Read(b); err != nil {
		return "", err
	}
	var sb strings.Builder
	for i, v := range b {
		if i > 0 && i%4 == 0 {
			sb.WriteByte('-')
		}
		sb.WriteByte(alphabet[v&31]) // 256 is a multiple of 32: no bias
	}
	return sb.String(), nil
}

// Normalize accepts what a person might type (any case, spaces or dashes,
// I/L for 1, O for 0) and returns the canonical code without separators.
// It returns "" when the input cannot be a code.
func Normalize(s string) string {
	var sb strings.Builder
	for _, r := range strings.ToUpper(s) {
		switch r {
		case '-', ' ', '\t':
			continue
		case 'I', 'L':
			r = '1'
		case 'O':
			r = '0'
		}
		if !strings.ContainsRune(alphabet, r) {
			return ""
		}
		sb.WriteRune(r)
	}
	if sb.Len() != codeChars {
		return ""
	}
	return sb.String()
}

func proof(code, role, serverFP, clientFP string) string {
	m := hmac.New(sha256.New, []byte(Normalize(code)))
	m.Write([]byte("usb-bridge-pair-v1|" + role + "|" + serverFP + "|" + clientFP))
	return hex.EncodeToString(m.Sum(nil))
}

// ClientProof is sent by the client.
func ClientProof(code, serverFP, clientFP string) string {
	return proof(code, "client", serverFP, clientFP)
}

// ServerProof is returned by the server after a good client proof.
func ServerProof(code, serverFP, clientFP string) string {
	return proof(code, "server", serverFP, clientFP)
}

// Equal compares two proofs in constant time.
func Equal(a, b string) bool { return hmac.Equal([]byte(a), []byte(b)) }

// ErrNoCode means no valid code is active.
var ErrNoCode = errors.New("no active pairing code (run 'usbbridge pair-code' on the server)")

// ErrBadProof means the client did not know the code.
var ErrBadProof = errors.New("pairing code does not match")

// ErrTooMany means this source has used up its attempts.
var ErrTooMany = errors.New("too many wrong pairing attempts from this address")

// Codes holds the server's active pairing code.
type Codes struct {
	mu       sync.Mutex
	code     string
	expires  time.Time
	failures int
	bySource map[string]int
	now      func() time.Time
}

// NewCodes returns an empty holder.
func NewCodes() *Codes { return &Codes{now: time.Now, bySource: map[string]int{}} }

// Issue creates a fresh code, replacing any earlier one.
func (c *Codes) Issue() (string, time.Time, error) {
	code, err := NewCode()
	if err != nil {
		return "", time.Time{}, err
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	c.code, c.expires, c.failures = code, c.now().Add(Lifetime), 0
	c.bySource = map[string]int{}
	return code, c.expires, nil
}

// Active reports whether a code is waiting to be used, and until when. The
// pairing window is open exactly while this is true: it closes when the code
// is used, expires, is burned by wrong guesses or is replaced.
func (c *Codes) Active() (bool, time.Time) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.code == "" || c.now().After(c.expires) {
		return false, time.Time{}
	}
	return true, c.expires
}

// Check verifies a client proof from source (the remote IP). On success the
// code is consumed and returned so the caller can compute the server proof.
// Each source gets a few attempts, so a stray client cannot burn the code
// for everyone; many sources together still burn it.
func (c *Codes) Check(source, clientProof, serverFP, clientFP string) (string, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.code == "" || c.now().After(c.expires) {
		c.code = ""
		return "", ErrNoCode
	}
	if c.bySource[source] >= MaxFailuresPerSource {
		return "", ErrTooMany
	}
	if !Equal(ClientProof(c.code, serverFP, clientFP), clientProof) {
		c.failures++
		c.bySource[source]++
		if c.failures >= MaxFailures {
			c.code = ""
		}
		return "", ErrBadProof
	}
	code := c.code
	c.code = ""
	return code, nil
}
