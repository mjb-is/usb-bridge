package ui

import (
	"crypto/pbkdf2"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"fmt"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

// DefaultPassword is the web page password until it is changed. While it is
// in use the page shows a banner and refuses to pair or share.
const DefaultPassword = "admin"

// MinPassword is the shortest password the page accepts.
const MinPassword = 8

// PasswordFile is the file in the state directory holding the hashed web
// page password. No file means the default password.
const PasswordFile = "web-password"

const (
	pbkdf2Iter    = 120000
	sessionIdle   = 24 * time.Hour
	sessionMax    = 7 * 24 * time.Hour
	maxSessions   = 64
	cookieName    = "ubsession"
	failWindow    = 15 * time.Minute
	failsPerIP    = 5
	failsGlobal   = 30 // per minute, from all addresses together
	lockFirst     = time.Minute
	lockLongest   = 15 * time.Minute
	tokenBytes    = 32
	saltBytes     = 16
	derivedLength = 32
)

// HashPassword returns "pbkdf2-sha256$ITER$SALT$HASH" (base64 salt and hash).
func HashPassword(pw string) (string, error) {
	salt := make([]byte, saltBytes)
	if _, err := rand.Read(salt); err != nil {
		return "", err
	}
	dk, err := pbkdf2.Key(sha256.New, pw, salt, pbkdf2Iter, derivedLength)
	if err != nil {
		return "", err
	}
	b := base64.RawStdEncoding
	return fmt.Sprintf("pbkdf2-sha256$%d$%s$%s", pbkdf2Iter, b.EncodeToString(salt), b.EncodeToString(dk)), nil
}

// CheckPassword reports whether pw matches a hash from HashPassword.
func CheckPassword(pw, hash string) bool {
	f := strings.Split(strings.TrimSpace(hash), "$")
	if len(f) != 4 || f[0] != "pbkdf2-sha256" {
		return false
	}
	iter, err := strconv.Atoi(f[1])
	if err != nil || iter < 1000 || iter > 10000000 {
		return false
	}
	b := base64.RawStdEncoding
	salt, err1 := b.DecodeString(f[2])
	want, err2 := b.DecodeString(f[3])
	if err1 != nil || err2 != nil || len(want) == 0 {
		return false
	}
	dk, err := pbkdf2.Key(sha256.New, pw, salt, iter, len(want))
	return err == nil && subtle.ConstantTimeCompare(dk, want) == 1
}

// SetPassword stores a new web page password in dir (DefaultPassword removes
// the file, which means the default again). The file is readable by its
// owner only.
func SetPassword(dir, pw string) error {
	p := filepath.Join(dir, PasswordFile)
	if pw == DefaultPassword {
		if err := os.Remove(p); err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
		return nil
	}
	if len(pw) < MinPassword {
		return fmt.Errorf("the password needs at least %d characters", MinPassword)
	}
	h, err := HashPassword(pw)
	if err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, "."+PasswordFile+".tmp*")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	if err := tmp.Chmod(0o600); err != nil && os.PathSeparator == '/' {
		tmp.Close()
		return err
	}
	if _, err := tmp.WriteString(h + "\n"); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return os.Rename(tmp.Name(), p)
}

// ResetPassword puts the web page password back to the default and ends
// every login (the daemon notices the change).
func ResetPassword(dir string) error { return SetPassword(dir, DefaultPassword) }

type session struct {
	created, last time.Time
	version       string // password version at login
}

type failures struct {
	times []time.Time
	until time.Time
	locks int
}

// auth holds the login state of the web page.
type auth struct {
	dir string

	mu       sync.Mutex
	sessions map[string]*session
	fails    map[string]*failures
	global   []time.Time
	now      func() time.Time
}

func newAuth(dir string) *auth {
	return &auth{dir: dir, sessions: map[string]*session{}, fails: map[string]*failures{}, now: time.Now}
}

// stored returns the stored hash ("" for the default password) and a version
// string that changes whenever the password does.
func (a *auth) stored() (hash, version string) {
	p := filepath.Join(a.dir, PasswordFile)
	b, err := os.ReadFile(p)
	if err != nil {
		return "", "default"
	}
	st, err := os.Stat(p)
	if err != nil {
		return strings.TrimSpace(string(b)), "unknown"
	}
	sum := sha256.Sum256(b)
	return strings.TrimSpace(string(b)), st.ModTime().UTC().Format(time.RFC3339Nano) + hex.EncodeToString(sum[:4])
}

// isDefault reports whether the default password is in use.
func (a *auth) isDefault() bool {
	h, _ := a.stored()
	return h == ""
}

func (a *auth) check(pw string) bool {
	h, _ := a.stored()
	if h == "" {
		return subtle.ConstantTimeCompare([]byte(pw), []byte(DefaultPassword)) == 1
	}
	return CheckPassword(pw, h)
}

// allowedNow returns how long ip must wait before trying again (0: may try).
func (a *auth) allowedNow(ip string) time.Duration {
	a.mu.Lock()
	defer a.mu.Unlock()
	now := a.now()
	if f := a.fails[ip]; f != nil && now.Before(f.until) {
		return f.until.Sub(now)
	}
	recent := 0
	for _, t := range a.global {
		if now.Sub(t) < time.Minute {
			recent++
		}
	}
	if recent >= failsGlobal {
		return time.Minute
	}
	return 0
}

func (a *auth) failed(ip string) {
	a.mu.Lock()
	defer a.mu.Unlock()
	now := a.now()
	f := a.fails[ip]
	if f == nil {
		if len(a.fails) > 4096 {
			a.fails = map[string]*failures{} // do not grow without bound
		}
		f = &failures{}
		a.fails[ip] = f
	}
	keep := f.times[:0]
	for _, t := range f.times {
		if now.Sub(t) < failWindow {
			keep = append(keep, t)
		}
	}
	f.times = append(keep, now)
	if len(f.times) >= failsPerIP {
		d := lockFirst << f.locks
		if d > lockLongest || d <= 0 {
			d = lockLongest
		}
		f.until = now.Add(d)
		f.locks++
		f.times = f.times[:0]
	}
	g := a.global[:0]
	for _, t := range a.global {
		if now.Sub(t) < time.Minute {
			g = append(g, t)
		}
	}
	a.global = append(g, now)
}

func (a *auth) succeeded(ip string) {
	a.mu.Lock()
	delete(a.fails, ip)
	a.mu.Unlock()
}

// login starts a session and returns its token.
func (a *auth) login() (string, error) {
	b := make([]byte, tokenBytes)
	if _, err := rand.Read(b); err != nil {
		return "", err
	}
	tok := base64.RawURLEncoding.EncodeToString(b)
	_, ver := a.stored()
	a.mu.Lock()
	defer a.mu.Unlock()
	now := a.now()
	a.expireLocked(now)
	if len(a.sessions) >= maxSessions {
		// Drop the least recently used.
		var oldest string
		for k, s := range a.sessions {
			if oldest == "" || s.last.Before(a.sessions[oldest].last) {
				oldest = k
			}
		}
		delete(a.sessions, oldest)
	}
	a.sessions[sessionKey(tok)] = &session{created: now, last: now, version: ver}
	return tok, nil
}

// sessionKey stores sessions by a hash of the token, so the map holds
// nothing a memory dump could replay directly.
func sessionKey(tok string) string {
	s := sha256.Sum256([]byte(tok))
	return hex.EncodeToString(s[:])
}

func (a *auth) expireLocked(now time.Time) {
	for k, s := range a.sessions {
		if now.Sub(s.last) > sessionIdle || now.Sub(s.created) > sessionMax {
			delete(a.sessions, k)
		}
	}
}

// valid reports whether the request carries a live session, and refreshes it.
func (a *auth) valid(r *http.Request) bool {
	c, err := r.Cookie(cookieName)
	if err != nil || c.Value == "" {
		return false
	}
	_, ver := a.stored()
	a.mu.Lock()
	defer a.mu.Unlock()
	now := a.now()
	k := sessionKey(c.Value)
	s := a.sessions[k]
	if s == nil {
		return false
	}
	if now.Sub(s.last) > sessionIdle || now.Sub(s.created) > sessionMax || s.version != ver {
		// Expired, or the password changed since (also by the CLI).
		delete(a.sessions, k)
		return false
	}
	s.last = now
	return true
}

func (a *auth) logout(r *http.Request) {
	if c, err := r.Cookie(cookieName); err == nil {
		a.mu.Lock()
		delete(a.sessions, sessionKey(c.Value))
		a.mu.Unlock()
	}
}

// endAll ends every session (after a password change).
func (a *auth) endAll() {
	a.mu.Lock()
	a.sessions = map[string]*session{}
	a.mu.Unlock()
}
