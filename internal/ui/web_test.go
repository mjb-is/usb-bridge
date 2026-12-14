package ui

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"slices"
	"strings"
	"testing"
)

func newTestApp(t *testing.T) *App {
	a := New(filepath.Join(t.TempDir(), "no-daemon.sock"))
	a.NoDaemon = "not running"
	return a
}

func do(h http.Handler, method, path, remote, body string, hdr bool) *httptest.ResponseRecorder {
	r := httptest.NewRequest(method, path, strings.NewReader(body))
	r.RemoteAddr = remote
	if hdr {
		r.Header.Set("X-Requested-With", "usbbridge")
	}
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	return w
}

func TestWebPageHasShim(t *testing.T) {
	h := Handler(newTestApp(t), nil)
	w := do(h, "GET", "/", "127.0.0.1:5000", "", false)
	if w.Code != 200 || !strings.Contains(w.Body.String(), "window.go = window.go ||") || !strings.Contains(w.Body.String(), `<script src="app.js">`) {
		t.Fatalf("index: %d %q", w.Code, w.Body.String()[:min(200, w.Body.Len())])
	}
	if w := do(h, "GET", "/app.js", "127.0.0.1:5000", "", false); w.Code != 200 || !strings.Contains(w.Body.String(), "window.go.main.App") {
		t.Fatalf("app.js: %d", w.Code)
	}
}

func TestWebAllowList(t *testing.T) {
	h := Handler(newTestApp(t), []string{"172.30.32.2"})
	if w := do(h, "GET", "/", "192.0.2.50:5000", "", false); w.Code != http.StatusForbidden {
		t.Fatalf("LAN address allowed: %d", w.Code)
	}
	if w := do(h, "GET", "/", "172.30.32.2:5000", "", false); w.Code != 200 {
		t.Fatalf("allowed address refused: %d", w.Code)
	}
	if w := do(h, "GET", "/", "[::1]:5000", "", false); w.Code != 200 {
		t.Fatalf("loopback refused: %d", w.Code)
	}
}

func TestWebAllowRanges(t *testing.T) {
	h, err := NewHandler(newTestApp(t), Options{Allow: []string{"10.1.0.0/16", "192.0.2.7"}})
	if err != nil {
		t.Fatal(err)
	}
	for addr, want := range map[string]int{"10.1.200.3:1": 200, "10.2.0.1:1": 403, "192.0.2.7:1": 200, "192.0.2.8:1": 403} {
		if w := do(h, "GET", "/", addr, "", false); w.Code != want {
			t.Errorf("%s: %d, want %d", addr, w.Code, want)
		}
	}
	h, _ = NewHandler(newTestApp(t), Options{Allow: []string{"any"}, Login: true, Dir: t.TempDir()})
	if w := do(h, "GET", "/", "203.0.113.9:1", "", false); w.Code != 200 {
		t.Errorf("any: %d", w.Code)
	}
	if _, err := NewHandler(newTestApp(t), Options{Allow: []string{"not-an-ip"}}); err == nil {
		t.Error("bad allow entry accepted")
	}
}

func TestIngressOnly(t *testing.T) {
	for _, c := range []struct {
		allow []string
		want  bool
	}{
		{[]string{"172.30.32.2"}, true},
		{[]string{"172.30.32.2", ""}, true},
		{[]string{""}, false},
		{nil, false},
		{[]string{"172.30.32.2", "192.0.2.5"}, false},
		{[]string{"any"}, false},
		{[]string{"172.30.32.0/23"}, false},
	} {
		if got := IngressOnly(c.allow); got != c.want {
			t.Errorf("%v: %v", c.allow, got)
		}
	}
}

func TestPasswordHash(t *testing.T) {
	h, err := HashPassword("correct horse")
	if err != nil || !strings.HasPrefix(h, "pbkdf2-sha256$") {
		t.Fatal(h, err)
	}
	h2, _ := HashPassword("correct horse")
	if h == h2 {
		t.Error("not salted")
	}
	if !CheckPassword("correct horse", h) || CheckPassword("correct horsf", h) || CheckPassword("", h) || CheckPassword("x", "garbage") {
		t.Error("check")
	}
}

// login test helpers: a client that keeps the session cookie.
type browser struct {
	h      http.Handler
	cookie string
	remote string
	origin string
}

func (b *browser) req(method, path, body string) *httptest.ResponseRecorder {
	r := httptest.NewRequest(method, path, strings.NewReader(body))
	r.RemoteAddr = b.remote
	r.Header.Set("X-Requested-With", "usbbridge")
	if b.origin != "" {
		r.Header.Set("Origin", b.origin)
	}
	if b.cookie != "" {
		r.AddCookie(&http.Cookie{Name: cookieName, Value: b.cookie})
	}
	w := httptest.NewRecorder()
	b.h.ServeHTTP(w, r)
	for _, c := range w.Result().Cookies() {
		if c.Name == cookieName {
			b.cookie = c.Value
		}
	}
	return w
}

func TestWebLogin(t *testing.T) {
	dir := t.TempDir()
	h, err := NewHandler(newTestApp(t), Options{Allow: []string{"any"}, Login: true, Dir: dir, TLS: true})
	if err != nil {
		t.Fatal(err)
	}
	b := &browser{h: h, remote: "192.0.2.50:4000"}
	// The page and its files load without a login (the login form is on it).
	if w := b.req("GET", "/", ""); w.Code != 200 || !strings.Contains(w.Body.String(), `src="web.js"`) {
		t.Fatalf("page: %d", w.Code)
	}
	if w := b.req("GET", "/web.js", ""); w.Code != 200 {
		t.Fatalf("web.js: %d", w.Code)
	}
	if w := b.req("POST", "/api/GetOverview", "[]"); w.Code != 401 || !strings.Contains(w.Body.String(), `"login":true`) {
		t.Fatalf("API without login: %d %s", w.Code, w.Body.String())
	}
	if w := b.req("POST", "/auth/login", `{"password":"wrong"}`); w.Code != 401 {
		t.Fatalf("wrong password: %d", w.Code)
	}
	w := b.req("POST", "/auth/login", `{"password":"admin"}`)
	if w.Code != 200 || b.cookie == "" {
		t.Fatalf("login: %d %s", w.Code, w.Body.String())
	}
	c := w.Result().Cookies()[0]
	if !c.HttpOnly || !c.Secure || c.SameSite != http.SameSiteStrictMode {
		t.Errorf("cookie flags: %+v", c)
	}
	if w := b.req("GET", "/auth/state", ""); !strings.Contains(w.Body.String(), `"defaultPassword":true`) {
		t.Errorf("state: %s", w.Body.String())
	}
	if w := b.req("POST", "/api/GetOverview", "[]"); w.Code != 200 || !strings.Contains(w.Body.String(), `"result"`) {
		t.Fatalf("API after login: %d %s", w.Code, w.Body.String())
	}
	// Pairing and sharing are refused while the password is the default.
	for _, m := range []string{"PairCode", "Pair", "Share", "SetShareMode", "SetBothWays", "SetPairedOnly"} {
		body := map[string]string{"PairCode": "[]", "Pair": `["a","b",false]`, "Share": `["1-1","","",0]`, "SetShareMode": `["1-1","serial",0]`, "SetBothWays": `["p",true]`, "SetPairedOnly": `[false]`}[m]
		if w := b.req("POST", "/api/"+m, body); !strings.Contains(w.Body.String(), "change the web page password") {
			t.Errorf("%s with the default password: %s", m, w.Body.String())
		}
	}
	// A cross site request is refused even with the header.
	evil := &browser{h: h, remote: b.remote, cookie: b.cookie, origin: "https://evil.example"}
	if w := evil.req("POST", "/api/GetOverview", "[]"); w.Code != 403 {
		t.Errorf("cross site: %d", w.Code)
	}
	// Change the password: too short, wrong old, then right.
	if w := b.req("POST", "/auth/password", `{"old":"admin","new":"short"}`); !strings.Contains(w.Body.String(), "at least 8") {
		t.Errorf("short: %s", w.Body.String())
	}
	if w := b.req("POST", "/auth/password", `{"old":"nope","new":"a-longer-one"}`); !strings.Contains(w.Body.String(), "current password is wrong") {
		t.Errorf("wrong old: %s", w.Body.String())
	}
	other := &browser{h: h, remote: "192.0.2.51:4000"}
	other.req("POST", "/auth/login", `{"password":"admin"}`)
	old := b.cookie
	if w := b.req("POST", "/auth/password", `{"old":"admin","new":"a-longer-one"}`); !strings.Contains(w.Body.String(), `"result":null`) {
		t.Fatalf("change: %s", w.Body.String())
	}
	if b.cookie == old {
		t.Error("no new session after the change")
	}
	if w := other.req("POST", "/api/GetOverview", "[]"); w.Code != 401 {
		t.Errorf("other browser still logged in after a change: %d", w.Code)
	}
	if w := b.req("POST", "/api/PairCode", "[]"); strings.Contains(w.Body.String(), "change the web page password") {
		t.Errorf("pairing still refused: %s", w.Body.String())
	}
	// The CLI reset ends the session too (the password version changes).
	if err := ResetPassword(dir); err != nil {
		t.Fatal(err)
	}
	if w := b.req("POST", "/api/GetOverview", "[]"); w.Code != 401 {
		t.Errorf("session survived a reset: %d", w.Code)
	}
	if w := b.req("POST", "/auth/login", `{"password":"admin"}`); w.Code != 200 {
		t.Errorf("admin after reset: %d", w.Code)
	}
	// Logout.
	b.req("POST", "/auth/logout", "{}")
	if w := b.req("POST", "/api/GetOverview", "[]"); w.Code != 401 {
		t.Errorf("after logout: %d", w.Code)
	}
}

func TestWebLoginRateLimit(t *testing.T) {
	h, _ := NewHandler(newTestApp(t), Options{Allow: []string{"any"}, Login: true, Dir: t.TempDir()})
	b := &browser{h: h, remote: "192.0.2.60:4000"}
	for i := 0; i < failsPerIP; i++ {
		b.req("POST", "/auth/login", `{"password":"wrong"}`)
	}
	if w := b.req("POST", "/auth/login", `{"password":"admin"}`); w.Code != 429 {
		t.Fatalf("right password while locked: %d %s", w.Code, w.Body.String())
	}
	// Another address is not locked out.
	c := &browser{h: h, remote: "192.0.2.61:4000"}
	if w := c.req("POST", "/auth/login", `{"password":"admin"}`); w.Code != 200 {
		t.Fatalf("other address: %d", w.Code)
	}
}

func TestWebIngressNoLogin(t *testing.T) {
	// The Home Assistant app: allow list is the ingress proxy, no login.
	h, _ := NewHandler(newTestApp(t), Options{Allow: []string{"172.30.32.2"}})
	w := do(h, "GET", "/", "172.30.32.2:5000", "", false)
	if w.Code != 200 || strings.Contains(w.Body.String(), "web.js") {
		t.Fatalf("ingress page: %d", w.Code)
	}
	w = do(h, "POST", "/api/GetOverview", "172.30.32.2:5000", "[]", true)
	if w.Code != 200 || !strings.Contains(w.Body.String(), `"result"`) {
		t.Fatalf("ingress API: %d %s", w.Code, w.Body.String())
	}
}

func TestSelfSignedTLS(t *testing.T) {
	k, _ := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	conf, sum, err := SelfSignedTLS(k, "pi-loft")
	if err != nil || len(sum) != 64 || len(conf.Certificates) != 1 {
		t.Fatal(err, sum)
	}
	leaf, _ := x509.ParseCertificate(conf.Certificates[0].Certificate[0])
	if !slices.Contains(leaf.DNSNames, "pi-loft.local") || leaf.VerifyHostname("127.0.0.1") != nil {
		t.Errorf("names %v %v", leaf.DNSNames, leaf.IPAddresses)
	}
}

func TestWebAPI(t *testing.T) {
	h := Handler(newTestApp(t), nil)
	if w := do(h, "POST", "/api/GetOverview", "127.0.0.1:5000", "[]", false); w.Code != http.StatusForbidden {
		t.Fatalf("API without header: %d", w.Code)
	}
	w := do(h, "POST", "/api/GetOverview", "127.0.0.1:5000", "[]", true)
	var ov struct {
		Result Overview `json:"result"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &ov); err != nil || ov.Result.Reachable || ov.Result.Error != "not running" {
		t.Fatalf("overview: %v %s", err, w.Body.String())
	}
	w = do(h, "POST", "/api/Attach", "127.0.0.1:5000", `["peer","1-1"]`, true)
	if !strings.Contains(w.Body.String(), `"error":"not running"`) {
		t.Fatalf("attach: %s", w.Body.String())
	}
	for _, c := range []struct{ path, body, want string }{
		{"/api/Nope", "[]", "unknown method"},
		{"/api/Call", "[]", "unknown method"},
		{"/api/Attach", `["peer"]`, "takes 2 arguments"},
		{"/api/Pair", `["a","b","yes"]`, "argument 3"},
		{"/api/GetOverview", `{`, "bad request"},
	} {
		if w := do(h, "POST", c.path, "127.0.0.1:5000", c.body, true); !strings.Contains(w.Body.String(), c.want) {
			t.Errorf("%s %s: %s", c.path, c.body, w.Body.String())
		}
	}
}
