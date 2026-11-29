package main

import (
	_ "embed"
	"encoding/json"
	"errors"
	"io"
	"net"
	"net/http"
	"strings"

	"k8s.io/apimachinery/pkg/util/validation"
)

//go:embed index.html
var indexHTML []byte

type badInput string

func (b badInput) Error() string { return string(b) }

func writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(v)
}

func writeErr(w http.ResponseWriter, err error) {
	code := http.StatusInternalServerError
	var bi badInput
	if errors.As(err, &bi) {
		code = http.StatusBadRequest
	}
	writeJSON(w, code, map[string]string{"error": err.Error()})
}

func validName(kind, v string) error {
	if errs := validation.IsDNS1123Label(v); len(errs) > 0 {
		return badInput("invalid " + kind + " " + v + ": " + strings.Join(errs, "; "))
	}
	return nil
}

func decode(r *http.Request, v any) error {
	if err := json.NewDecoder(r.Body).Decode(v); err != nil {
		return badInput("bad JSON body: " + err.Error())
	}
	return nil
}

// Handler returns the console's HTTP routes.
func (c *Console) Handler() http.Handler {
	mux := http.NewServeMux()
	// reply writes {} on success or the error.
	reply := func(w http.ResponseWriter, code int, err error) {
		if err != nil {
			writeErr(w, err)
			return
		}
		writeJSON(w, code, map[string]string{})
	}
	mux.HandleFunc("GET /{$}", func(w http.ResponseWriter, _ *http.Request) {
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		_, _ = w.Write(indexHTML)
	})
	mux.HandleFunc("GET /api/state", func(w http.ResponseWriter, r *http.Request) {
		s, err := c.Snapshot(r.Context())
		if err != nil {
			writeErr(w, err)
			return
		}
		writeJSON(w, http.StatusOK, s)
	})
	mux.HandleFunc("POST /api/dapps", func(w http.ResponseWriter, r *http.Request) {
		var b struct{ Name, Node string }
		if err := decode(r, &b); err != nil {
			writeErr(w, err)
			return
		}
		if err := errors.Join(validName("name", b.Name), validName("node", b.Node)); err != nil {
			writeErr(w, badInput(err.Error()))
			return
		}
		reply(w, http.StatusCreated, c.CreateDapp(r.Context(), b.Name, b.Node))
	})
	mux.HandleFunc("POST /api/dapps/{name}/update", func(w http.ResponseWriter, r *http.Request) {
		if err := validName("name", r.PathValue("name")); err != nil {
			writeErr(w, err)
			return
		}
		reply(w, http.StatusOK, c.UpdateDapp(r.Context(), r.PathValue("name")))
	})
	mux.HandleFunc("DELETE /api/dapps/{name}", func(w http.ResponseWriter, r *http.Request) {
		if err := validName("name", r.PathValue("name")); err != nil {
			writeErr(w, err)
			return
		}
		reply(w, http.StatusOK, c.DeleteDapp(r.Context(), r.PathValue("name")))
	})
	mux.HandleFunc("POST /api/gateway/{node}/auto", func(w http.ResponseWriter, r *http.Request) {
		if c.refuseWhileRunning(w) {
			return
		}
		var b struct{ On bool }
		if err := validName("node", r.PathValue("node")); err != nil {
			writeErr(w, err)
			return
		}
		if err := decode(r, &b); err != nil {
			writeErr(w, err)
			return
		}
		c.SetAuto(r.PathValue("node"), b.On)
		reply(w, http.StatusOK, nil)
	})
	mux.HandleFunc("POST /api/gateway/{node}/{action}", func(w http.ResponseWriter, r *http.Request) {
		if c.refuseWhileRunning(w) {
			return
		}
		a := GatewayAction(r.PathValue("action"))
		if a != Register && a != Advertise && a != Withdraw {
			writeErr(w, badInput("unknown action "+r.PathValue("action")))
			return
		}
		var b struct{ DappID int32 }
		if err := validName("node", r.PathValue("node")); err != nil {
			writeErr(w, err)
			return
		}
		if err := decode(r, &b); err != nil {
			writeErr(w, err)
			return
		}
		if b.DappID <= 0 {
			writeErr(w, badInput("dappId must be positive"))
			return
		}
		reply(w, http.StatusOK, c.GatewayDo(r.Context(), r.PathValue("node"), b.DappID, a))
	})
	mux.HandleFunc("POST /api/scenarios/run", func(w http.ResponseWriter, r *http.Request) {
		var b struct{ Only []string }
		if err := json.NewDecoder(r.Body).Decode(&b); err != nil && !errors.Is(err, io.EOF) {
			writeErr(w, badInput("bad JSON body: "+err.Error()))
			return
		}
		if err := c.startRun(b.Only); err != nil {
			var bi badInput
			if errors.As(err, &bi) {
				writeErr(w, err)
				return
			}
			writeJSON(w, http.StatusConflict, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(w, http.StatusAccepted, map[string]string{})
	})
	mux.HandleFunc("GET /api/scenarios", func(w http.ResponseWriter, _ *http.Request) {
		writeJSON(w, http.StatusOK, c.scenarioState())
	})
	return guard(mux)
}

// refuseWhileRunning answers 409 and reports true while a scenario run owns the Gateway.
func (c *Console) refuseWhileRunning(w http.ResponseWriter) bool {
	if !c.isRunning() {
		return false
	}
	writeJSON(w, http.StatusConflict, map[string]string{"error": "a run is in progress: Gateway controls are locked"})
	return true
}

// loopbackHost reports whether h (host or host:port) names this machine's loopback.
func loopbackHost(h string) bool {
	if host, _, err := net.SplitHostPort(h); err == nil {
		h = host
	}
	h = strings.Trim(h, "[]")
	return h == "127.0.0.1" || h == "localhost" || h == "::1"
}

// guard blocks DNS rebinding (Host must be loopback) and cross-site writes (Sec-Fetch-Site must be
// same-origin when the browser sends it).
func guard(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if !loopbackHost(r.Host) {
			writeJSON(w, http.StatusForbidden, map[string]string{"error": "forbidden host " + r.Host})
			return
		}
		if site := r.Header.Get("Sec-Fetch-Site"); r.Method != http.MethodGet && site != "" && site != "same-origin" {
			writeJSON(w, http.StatusForbidden, map[string]string{"error": "cross-site request refused"})
			return
		}
		next.ServeHTTP(w, r)
	})
}
