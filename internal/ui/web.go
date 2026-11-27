package ui

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"log/slog"
	"net"
	"net/http"
	"reflect"
	"strings"
	"time"
)

// shim stands in for the Wails bindings in a browser: window.go.main.App.X(...)
// becomes POST api/X with the arguments as a JSON array. The path is relative
// so the page also works below a prefix (Home Assistant ingress). The custom
// header makes a cross site request need a CORS preflight, which is refused.
const shim = `<script>
window.go = window.go || { main: { App: new Proxy({}, { get: (_, m) => (...args) =>
  fetch("api/" + m, { method: "POST", headers: { "Content-Type": "application/json", "X-Requested-With": "usbbridge" }, body: JSON.stringify(args) })
    .then((r) => r.json())
    .then((j) => ("error" in j ? Promise.reject(j.error) : j.result)) }) } };
</script>
`

// Handler serves the interface and its API. Requests are accepted only from
// loopback and the addresses in allow.
func Handler(app *App, allow []string) http.Handler {
	front := Frontend()
	index, err := fs.ReadFile(front, "index.html")
	if err != nil {
		panic(err)
	}
	page := bytes.Replace(index, []byte(`<script src="app.js">`), []byte(shim+`<script src="app.js">`), 1)
	files := http.FileServer(http.FS(front))
	allowed := map[string]bool{}
	for _, a := range allow {
		if a = strings.TrimSpace(a); a != "" {
			allowed[a] = true
		}
	}
	mux := http.NewServeMux()
	mux.HandleFunc("POST /api/{method}", func(w http.ResponseWriter, r *http.Request) {
		if r.Header.Get("X-Requested-With") != "usbbridge" {
			http.Error(w, "missing X-Requested-With", http.StatusForbidden)
			return
		}
		var args []json.RawMessage
		body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, 64<<10))
		if err == nil && len(bytes.TrimSpace(body)) > 0 {
			err = json.Unmarshal(body, &args)
		}
		w.Header().Set("Content-Type", "application/json")
		w.Header().Set("Cache-Control", "no-store")
		if err != nil {
			json.NewEncoder(w).Encode(map[string]string{"error": "bad request: " + err.Error()})
			return
		}
		res, err := app.Call(r.PathValue("method"), args)
		if err != nil {
			json.NewEncoder(w).Encode(map[string]string{"error": err.Error()})
			return
		}
		json.NewEncoder(w).Encode(map[string]any{"result": res})
	})
	mux.HandleFunc("GET /{$}", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.Header().Set("Cache-Control", "no-store")
		w.Write(page)
	})
	mux.HandleFunc("GET /index.html", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.Write(page)
	})
	mux.Handle("GET /", files)
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		host, _, err := net.SplitHostPort(r.RemoteAddr)
		ip := net.ParseIP(host)
		if err != nil || ip == nil || !(ip.IsLoopback() || allowed[ip.String()]) {
			http.Error(w, "forbidden", http.StatusForbidden)
			return
		}
		w.Header().Set("X-Content-Type-Options", "nosniff")
		mux.ServeHTTP(w, r)
	})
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

// Serve runs the web interface on addr until ctx ends.
func Serve(ctx context.Context, addr string, allow []string, app *App, log *slog.Logger) error {
	ln, err := net.Listen("tcp", addr)
	if err != nil {
		return err
	}
	srv := &http.Server{Handler: Handler(app, allow), ReadHeaderTimeout: 10 * time.Second}
	go func() {
		<-ctx.Done()
		sctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		srv.Shutdown(sctx)
	}()
	log.Info("web interface", "addr", ln.Addr().String(), "allow", allow)
	if err := srv.Serve(ln); err != nil && !errors.Is(err, http.ErrServerClosed) {
		return err
	}
	return nil
}
