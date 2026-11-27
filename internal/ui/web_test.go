package ui

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"path/filepath"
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
