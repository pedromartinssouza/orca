package main

import (
	_ "embed"
	"encoding/json"
	"net/http"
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
	if _, ok := err.(badInput); ok {
		code = http.StatusBadRequest
	}
	writeJSON(w, code, map[string]string{"error": err.Error()})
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
		if b.Name == "" || b.Node == "" {
			writeErr(w, badInput("name and node are required"))
			return
		}
		reply(w, http.StatusCreated, c.CreateDapp(r.Context(), b.Name, b.Node))
	})
	mux.HandleFunc("POST /api/dapps/{name}/update", func(w http.ResponseWriter, r *http.Request) {
		reply(w, http.StatusOK, c.UpdateDapp(r.Context(), r.PathValue("name")))
	})
	mux.HandleFunc("DELETE /api/dapps/{name}", func(w http.ResponseWriter, r *http.Request) {
		reply(w, http.StatusOK, c.DeleteDapp(r.Context(), r.PathValue("name")))
	})
	mux.HandleFunc("POST /api/gateway/{node}/auto", func(w http.ResponseWriter, r *http.Request) {
		var b struct{ On bool }
		if err := decode(r, &b); err != nil {
			writeErr(w, err)
			return
		}
		c.SetAuto(r.PathValue("node"), b.On)
		reply(w, http.StatusOK, nil)
	})
	mux.HandleFunc("POST /api/gateway/{node}/{action}", func(w http.ResponseWriter, r *http.Request) {
		a := GatewayAction(r.PathValue("action"))
		if a != Register && a != Advertise && a != Withdraw {
			writeErr(w, badInput("unknown action "+r.PathValue("action")))
			return
		}
		var b struct{ DappID int32 }
		if err := decode(r, &b); err != nil {
			writeErr(w, err)
			return
		}
		reply(w, http.StatusOK, c.GatewayDo(r.Context(), r.PathValue("node"), b.DappID, a))
	})
	return mux
}
