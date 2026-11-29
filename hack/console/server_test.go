package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	corev1 "k8s.io/api/core/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime/schema"
	"k8s.io/apimachinery/pkg/types"
	"sigs.k8s.io/controller-runtime/pkg/client"
	"sigs.k8s.io/controller-runtime/pkg/client/fake"
	"sigs.k8s.io/controller-runtime/pkg/client/interceptor"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

func newTestConsole(t *testing.T, objs ...*corev1.Secret) *Console {
	t.Helper()
	b := fake.NewClientBuilder().WithScheme(newScheme())
	for _, o := range objs {
		b = b.WithObjects(o)
	}
	cl := b.Build()
	return &Console{Admin: cl, Gateway: cl}
}

func do(h http.Handler, method, path, body string) *httptest.ResponseRecorder {
	rr := httptest.NewRecorder()
	req := httptest.NewRequest(method, path, strings.NewReader(body))
	req.Host = "127.0.0.1:8090"
	h.ServeHTTP(rr, req)
	return rr
}

func TestStateHidesToken(t *testing.T) {
	c := newTestConsole(t, &corev1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: "s", Namespace: dappTargetNS,
			Labels: map[string]string{"app.kubernetes.io/managed-by": "orca"}},
		Data: map[string][]byte{"token": []byte("abc")},
	})
	rr := do(c.Handler(), http.MethodGet, "/api/state", "")
	if rr.Code != http.StatusOK {
		t.Fatalf("code %d: %s", rr.Code, rr.Body)
	}
	sum := sha256.Sum256([]byte("abc"))
	body := rr.Body.String()
	if strings.Contains(body, `"abc"`) || strings.Contains(body, "YWJj") {
		t.Fatal("token leaked")
	}
	if !strings.Contains(body, hex.EncodeToString(sum[:])) {
		t.Fatal("token hash missing")
	}
}

func TestCreateDappEndpoint(t *testing.T) {
	c := newTestConsole(t)
	rr := do(c.Handler(), http.MethodPost, "/api/dapps", `{"name":"d1","node":"orca-e2e-worker"}`)
	if rr.Code != http.StatusCreated {
		t.Fatalf("code %d: %s", rr.Code, rr.Body)
	}
	var m cachev1alpha1.DappManifest
	if err := c.Admin.Get(t.Context(), types.NamespacedName{Namespace: dappNamespace, Name: "d1"}, &m); err != nil {
		t.Fatal(err)
	}
	if rr = do(c.Handler(), http.MethodPost, "/api/dapps", `{"name":""}`); rr.Code != http.StatusBadRequest {
		t.Fatalf("empty name: code %d", rr.Code)
	}
}

func TestGatewayEndpointRejectsUnknownAction(t *testing.T) {
	rr := do(newTestConsole(t).Handler(), http.MethodPost, "/api/gateway/n/foo", `{"dappId":1}`)
	if rr.Code != http.StatusBadRequest {
		t.Fatalf("code %d", rr.Code)
	}
}

func TestAutoErrorRecorded(t *testing.T) {
	c := newTestConsole(t)
	c.recordAuto("n", errNoChange)
	if got := c.autoErrors()["n"]; got == "" {
		t.Fatal("error not recorded")
	}
	c.recordAuto("n", nil)
	if _, ok := c.autoErrors()["n"]; ok {
		t.Fatal("error not cleared")
	}
}

func TestInputValidation(t *testing.T) {
	h := newTestConsole(t).Handler()
	for _, tc := range []struct{ m, p, b string }{
		{"POST", "/api/dapps", `{"name":"Bad_Name","node":"n"}`},
		{"POST", "/api/dapps/Bad_Name/update", ``},
		{"DELETE", "/api/dapps/Bad_Name", ``},
		{"POST", "/api/gateway/n/register", `{}`},
		{"POST", "/api/gateway/n/register", `{"dappId":0}`},
		{"POST", "/api/gateway/Bad_Node/auto", `{"on":true}`},
	} {
		if rr := do(h, tc.m, tc.p, tc.b); rr.Code != http.StatusBadRequest {
			t.Errorf("%s %s %s: code %d", tc.m, tc.p, tc.b, rr.Code)
		}
	}
}

func TestAutoTickRecordsError(t *testing.T) {
	cl := interceptor.NewClient(fake.NewClientBuilder().WithScheme(newScheme()).Build(), interceptor.Funcs{
		Get: func(_ context.Context, _ client.WithWatch, key client.ObjectKey, _ client.Object, _ ...client.GetOption) error {
			return apierrors.NewForbidden(schema.GroupResource{Resource: "dappinventories"}, key.Name, errors.New("no"))
		},
	})
	c := &Console{Admin: cl, Gateway: cl}
	c.SetAuto("n", true)
	c.autoTick(t.Context())
	if c.autoErrors()["n"] == "" {
		t.Fatal("auto error not recorded")
	}
}

func TestAutoTickIgnoresMissingInventory(t *testing.T) {
	c := newTestConsole(t)
	c.SetAuto("missing", true)
	c.autoTick(t.Context())
	if len(c.autoErrors()) != 0 {
		t.Fatalf("NotFound recorded: %v", c.autoErrors())
	}
}

func TestGuardRefusesCrossSiteAndBadHost(t *testing.T) {
	h := newTestConsole(t).Handler()
	post := func(host, site string) int {
		req := httptest.NewRequest(http.MethodPost, "/api/dapps", strings.NewReader(`{"name":"g1","node":"n"}`))
		req.Host = host
		if site != "" {
			req.Header.Set("Sec-Fetch-Site", site)
		}
		rr := httptest.NewRecorder()
		h.ServeHTTP(rr, req)
		return rr.Code
	}
	if c := post("127.0.0.1:8090", "cross-site"); c != http.StatusForbidden {
		t.Errorf("cross-site POST: %d", c)
	}
	if c := post("evil.example:8090", ""); c != http.StatusForbidden {
		t.Errorf("bad Host: %d", c)
	}
	if c := post("127.0.0.1:8090", "same-origin"); c != http.StatusCreated {
		t.Errorf("same-origin POST: %d", c)
	}
	for _, host := range []string{"localhost", "[::1]:8090", "localhost:1"} {
		if !loopbackHost(host) {
			t.Errorf("%s should be loopback", host)
		}
	}
	if loopbackHost("0.0.0.0:8090") || loopbackHost(":8090") {
		t.Error("non-loopback accepted")
	}
	req := httptest.NewRequest(http.MethodGet, "/api/state", nil)
	req.Host = "rebind.example"
	rr := httptest.NewRecorder()
	h.ServeHTTP(rr, req)
	if rr.Code != http.StatusForbidden {
		t.Errorf("rebinding GET: %d", rr.Code)
	}
}

func TestGatewayControlsLockedWhileRunning(t *testing.T) {
	c := newTestConsole(t)
	c.running = true
	h := c.Handler()
	if rr := do(h, http.MethodPost, "/api/gateway/n/auto", `{"on":true}`); rr.Code != http.StatusConflict {
		t.Errorf("auto: %d", rr.Code)
	}
	if rr := do(h, http.MethodPost, "/api/gateway/n/register", `{"dappId":1}`); rr.Code != http.StatusConflict {
		t.Errorf("register: %d", rr.Code)
	}
	c.SetAuto("n", true)
	c.autoTick(t.Context()) // must not touch the cluster or record an error while running
	if len(c.autoErrors()) != 0 {
		t.Error("autoTick ran during a run")
	}
}

func TestRunEndpointOnlyValidatesNames(t *testing.T) {
	c := newTestConsole(t)
	c.Scenarios = []Scenario{{Name: "s1", Description: "d1", Run: func(context.Context, *T) {}}}
	h := c.Handler()
	if rr := do(h, http.MethodPost, "/api/scenarios/run", `{"only":["nope"]}`); rr.Code != http.StatusBadRequest {
		t.Fatalf("unknown name: %d", rr.Code)
	}
	if rr := do(h, http.MethodGet, "/api/scenarios", ""); !strings.Contains(rr.Body.String(), `"Description":"d1"`) {
		t.Fatalf("list missing: %s", rr.Body)
	}
	if rr := do(h, http.MethodPost, "/api/scenarios/run", `{"only":["s1"]}`); rr.Code != http.StatusAccepted {
		t.Fatalf("known name: %d", rr.Code)
	}
}
