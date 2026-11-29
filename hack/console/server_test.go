package main

import (
	"crypto/sha256"
	"encoding/hex"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/types"
	"sigs.k8s.io/controller-runtime/pkg/client/fake"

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
	h.ServeHTTP(rr, httptest.NewRequest(method, path, strings.NewReader(body)))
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
	c := newTestConsole(t)
	c.SetAuto("missing", true)
	c.autoTick(t.Context())
	if c.autoErrors()["missing"] == "" {
		t.Fatal("auto error not recorded for missing inventory")
	}
}
