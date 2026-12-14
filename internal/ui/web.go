package ui

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"log/slog"
	"net"
	"net/http"
	"net/url"
	"reflect"
	"strings"
	"time"
)

// shim stands in for the Wails bindings in a browser: window.go.main.App.X(...)
// becomes POST api/X with the arguments as a JSON array. The path is relative
// so the page also works below a prefix (Home Assistant ingress). The custom
// header makes a cross site request need a CORS preflight, which is refused.
// An answer saying a login is needed shows the login form (web.js, which
// is loaded before app.js, so it is there for app.js's first calls).
const shim = `<script>
window.go = window.go || { main: { App: new Proxy({}, { get: (_, m) => (...args) =>
  fetch("api/" + m, { method: "POST", headers: { "Content-Type": "application/json", "X-Requested-With": "usbbridge" }, body: JSON.stringify(args) })
    .then((r) => r.json())
    .then((j) => {
      // Logged out: show the login and leave the call waiting (the page reloads after the login).
      if (j.login && window.ubLogin) { window.ubLogin(); return new Promise(() => {}); }
      return "error" in j ? Promise.reject(j.error) : j.result; }) }) } };
</script>
`

// webExtras adds the login form, the password banner and the account
// buttons, only in the browser (the desktop app has none of these).
const webExtras = `<link rel="stylesheet" href="web.css">
<script src="web.js"></script>
`

// Options configure the web interface.
type Options struct {
	// Allow lists the client addresses (IPs or CIDR ranges) allowed besides
	// loopback; "any" allows every address.
	Allow []string
	// Login requires the web page password (sessions, rate limited logins).
	Login bool
	// Dir is the state directory holding the password file.
	Dir string
	// TLS: the server speaks HTTPS (cookies are then Secure).
	TLS bool
}

// IngressOnly reports whether allow names only Home Assistant's ingress
// proxy (the Supervisor network 172.30.32.0/23). Home Assistant logs users
// in itself and its ingress speaks plain HTTP to the app, so there the page
// runs without its own login or HTTPS.
func IngressOnly(allow []string) bool {
	_, ha, _ := net.ParseCIDR("172.30.32.0/23")
	n := 0
	for _, a := range allow {
		if a = strings.TrimSpace(a); a == "" {
			continue
		}
		ip := net.ParseIP(a)
		if ip == nil || !ha.Contains(ip) {
			return false
		}
		n++
	}
	return n > 0
}

type allowList struct {
	any  bool
	ips  map[string]bool
	nets []*net.IPNet
}

func parseAllow(allow []string) (allowList, error) {
	l := allowList{ips: map[string]bool{}}
	for _, a := range allow {
		a = strings.TrimSpace(a)
		switch {
		case a == "":
		case strings.EqualFold(a, "any"):
			l.any = true
		case strings.Contains(a, "/"):
			_, n, err := net.ParseCIDR(a)
			if err != nil {
				return l, fmt.Errorf("--web-allow: %q is not an address or range", a)
			}
			l.nets = append(l.nets, n)
		default:
			ip := net.ParseIP(a)
			if ip == nil {
				return l, fmt.Errorf("--web-allow: %q is not an address or range", a)
			}
			l.ips[ip.String()] = true
		}
	}
	return l, nil
}

func (l allowList) ok(ip net.IP) bool {
	if ip.IsLoopback() || l.any || l.ips[ip.String()] {
		return true
	}
	for _, n := range l.nets {
		if n.Contains(ip) {
			return true
		}
	}
	return false
}

// needsChangedPassword lists the methods refused while the default password
// is in use: they let other machines in (pairing) or give devices away.
var needsChangedPassword = map[string]bool{"PairCode": true, "Pair": true, "Share": true, "SetShareMode": true, "SetBothWays": true, "SetPairedOnly": true}

const changeFirst = "change the web page password from the default first (the banner at the top): pairing and sharing are off until then"

func clientIP(r *http.Request) net.IP {
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		return nil
	}
	return net.ParseIP(host)
}

// sameOrigin rejects a request whose Origin names another site. Browsers
// send Origin on POST; X-Requested-With and SameSite cookies already stop
// cross site use, this is one more lock.
func sameOrigin(r *http.Request) bool {
	o := r.Header.Get("Origin")
	if o == "" {
		return true
	}
	u, err := url.Parse(o)
	return err == nil && strings.EqualFold(u.Host, r.Host)
}

func writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(code)
	json.NewEncoder(w).Encode(v)
}

// Handler serves the interface and its API. Requests are accepted only from
// loopback and the addresses in allow. Without login (Home Assistant
// ingress) everything allowed may use it.
func Handler(app *App, allow []string) http.Handler {
	h, err := NewHandler(app, Options{Allow: allow})
	if err != nil {
		panic(err)
	}
	return h
}

// NewHandler is Handler with all options.
func NewHandler(app *App, o Options) (http.Handler, error) {
	allowed, err := parseAllow(o.Allow)
	if err != nil {
		return nil, err
	}
	front := Frontend()
	index, err := fs.ReadFile(front, "index.html")
	if err != nil {
		return nil, err
	}
	extra := shim
	if o.Login {
		extra += webExtras
	}
	page := bytes.Replace(index, []byte(`<script src="app.js">`), []byte(extra+`<script src="app.js">`), 1)
	files := http.FileServer(http.FS(front))
	var au *auth
	if o.Login {
		au = newAuth(o.Dir)
	}
	setCookie := func(w http.ResponseWriter, val string, maxAge int) {
		http.SetCookie(w, &http.Cookie{Name: cookieName, Value: val, Path: "/", HttpOnly: true, Secure: o.TLS,
			SameSite: http.SameSiteStrictMode, MaxAge: maxAge})
	}
	// post reads a JSON body after the checks every POST gets.
	post := func(w http.ResponseWriter, r *http.Request, into any) bool {
		if r.Header.Get("X-Requested-With") != "usbbridge" {
			http.Error(w, "missing X-Requested-With", http.StatusForbidden)
			return false
		}
		if o.Login && !sameOrigin(r) {
			http.Error(w, "cross site request refused", http.StatusForbidden)
			return false
		}
		body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, 64<<10))
		if err == nil && len(bytes.TrimSpace(body)) > 0 {
			err = json.Unmarshal(body, into)
		}
		if err != nil {
			writeJSON(w, http.StatusBadRequest, map[string]string{"error": "bad request: " + err.Error()})
			return false
		}
		return true
	}

	mux := http.NewServeMux()
	mux.HandleFunc("POST /api/{method}", func(w http.ResponseWriter, r *http.Request) {
		var args []json.RawMessage
		if !post(w, r, &args) {
			return
		}
		method := r.PathValue("method")
		if au != nil {
			if !au.valid(r) {
				writeJSON(w, http.StatusUnauthorized, map[string]any{"error": "log in first", "login": true})
				return
			}
			if needsChangedPassword[method] && au.isDefault() {
				writeJSON(w, http.StatusOK, map[string]string{"error": changeFirst})
				return
			}
		}
		res, err := app.Call(method, args)
		if err != nil {
			writeJSON(w, http.StatusOK, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(w, http.StatusOK, map[string]any{"result": res})
	})
	if au != nil {
		mux.HandleFunc("GET /auth/state", func(w http.ResponseWriter, r *http.Request) {
			in := au.valid(r)
			st := map[string]any{"login": true, "loggedIn": in, "https": o.TLS}
			if in {
				st["defaultPassword"] = au.isDefault()
			}
			writeJSON(w, http.StatusOK, st)
		})
		mux.HandleFunc("POST /auth/login", func(w http.ResponseWriter, r *http.Request) {
			var req struct {
				Password string `json:"password"`
			}
			if !post(w, r, &req) {
				return
			}
			ip := clientIP(r).String()
			if wait := au.allowedNow(ip); wait > 0 {
				writeJSON(w, http.StatusTooManyRequests, map[string]string{"error": fmt.Sprintf("too many wrong passwords: try again in %d seconds", int(wait.Seconds())+1)})
				return
			}
			if !au.check(req.Password) {
				au.failed(ip)
				slog.Warn("web interface: wrong password", "from", ip)
				writeJSON(w, http.StatusUnauthorized, map[string]string{"error": "wrong password"})
				return
			}
			au.succeeded(ip)
			tok, err := au.login()
			if err != nil {
				writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
				return
			}
			setCookie(w, tok, int(sessionMax.Seconds()))
			writeJSON(w, http.StatusOK, map[string]any{"result": map[string]bool{"defaultPassword": au.isDefault()}})
		})
		mux.HandleFunc("POST /auth/logout", func(w http.ResponseWriter, r *http.Request) {
			var req struct{}
			if !post(w, r, &req) {
				return
			}
			au.logout(r)
			setCookie(w, "", -1)
			writeJSON(w, http.StatusOK, map[string]any{"result": nil})
		})
		mux.HandleFunc("POST /auth/password", func(w http.ResponseWriter, r *http.Request) {
			var req struct {
				Old string `json:"old"`
				New string `json:"new"`
			}
			if !post(w, r, &req) {
				return
			}
			if !au.valid(r) {
				writeJSON(w, http.StatusUnauthorized, map[string]any{"error": "log in first", "login": true})
				return
			}
			ip := clientIP(r).String()
			if wait := au.allowedNow(ip); wait > 0 {
				writeJSON(w, http.StatusTooManyRequests, map[string]string{"error": fmt.Sprintf("too many wrong passwords: try again in %d seconds", int(wait.Seconds())+1)})
				return
			}
			if !au.check(req.Old) {
				au.failed(ip)
				writeJSON(w, http.StatusOK, map[string]string{"error": "the current password is wrong"})
				return
			}
			if req.New == DefaultPassword {
				writeJSON(w, http.StatusOK, map[string]string{"error": "choose a password other than the default"})
				return
			}
			if err := SetPassword(o.Dir, req.New); err != nil {
				writeJSON(w, http.StatusOK, map[string]string{"error": err.Error()})
				return
			}
			// Everyone else is logged out; this browser gets a new session.
			au.endAll()
			tok, err := au.login()
			if err == nil {
				setCookie(w, tok, int(sessionMax.Seconds()))
			}
			slog.Info("web interface: password changed", "from", ip)
			writeJSON(w, http.StatusOK, map[string]any{"result": nil})
		})
	}
	servePage := func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.Header().Set("Cache-Control", "no-store")
		w.Write(page)
	}
	mux.HandleFunc("GET /{$}", servePage)
	mux.HandleFunc("GET /index.html", servePage)
	mux.Handle("GET /", files)
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		ip := clientIP(r)
		if ip == nil || !allowed.ok(ip) {
			http.Error(w, "forbidden", http.StatusForbidden)
			return
		}
		w.Header().Set("X-Content-Type-Options", "nosniff")
		if o.Login {
			w.Header().Set("X-Frame-Options", "DENY")
			w.Header().Set("Referrer-Policy", "no-referrer")
		}
		if o.TLS {
			w.Header().Set("Strict-Transport-Security", "max-age=31536000")
		}
		mux.ServeHTTP(w, r)
	}), nil
}

// Call runs the exported method name with JSON encoded arguments and returns
// its first result. A trailing error result becomes the returned error.
func (a *App) Call(name string, raw []json.RawMessage) (any, error) {
	m := reflect.ValueOf(a).MethodByName(name)
	if !m.IsValid() || name == "Call" {
		return nil, fmt.Errorf("unknown method %q", name)
	}
	t := m.Type()
	if len(raw) != t.NumIn() {
		return nil, fmt.Errorf("%s takes %d arguments, got %d", name, t.NumIn(), len(raw))
	}
	in := make([]reflect.Value, len(raw))
	for i := range raw {
		v := reflect.New(t.In(i))
		if err := json.Unmarshal(raw[i], v.Interface()); err != nil {
			return nil, fmt.Errorf("%s argument %d: %w", name, i+1, err)
		}
		in[i] = v.Elem()
	}
	out := m.Call(in)
	errType := reflect.TypeOf((*error)(nil)).Elem()
	if n := len(out); n > 0 && t.Out(n-1) == errType {
		if e := out[n-1]; !e.IsNil() {
			return nil, e.Interface().(error)
		}
		out = out[:n-1]
	}
	if len(out) == 0 {
		return nil, nil
	}
	return out[0].Interface(), nil
}

// Serve runs the web interface on addr until ctx ends. A non nil tlsConf
// makes it HTTPS.
func Serve(ctx context.Context, addr string, o Options, tlsConf *tls.Config, app *App, log *slog.Logger) error {
	o.TLS = tlsConf != nil
	h, err := NewHandler(app, o)
	if err != nil {
		return err
	}
	ln, err := net.Listen("tcp", addr)
	if err != nil {
		return err
	}
	srv := &http.Server{Handler: h, ReadHeaderTimeout: 10 * time.Second, IdleTimeout: 2 * time.Minute,
		ErrorLog: slog.NewLogLogger(log.Handler(), slog.LevelDebug)}
	go func() {
		<-ctx.Done()
		sctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		srv.Shutdown(sctx)
	}()
	scheme := "http"
	if tlsConf != nil {
		scheme = "https"
		ln = tls.NewListener(ln, tlsConf)
	}
	log.Info("web interface", "url", scheme+"://"+ln.Addr().String()+"/", "allow", o.Allow, "login", o.Login)
	if err := srv.Serve(ln); err != nil && !errors.Is(err, http.ErrServerClosed) {
		return err
	}
	return nil
}
