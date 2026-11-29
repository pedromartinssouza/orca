package main

import (
	"context"
	"testing"

	apierrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime/schema"
	"k8s.io/apimachinery/pkg/types"
	"sigs.k8s.io/controller-runtime/pkg/client"
	"sigs.k8s.io/controller-runtime/pkg/client/fake"
	"sigs.k8s.io/controller-runtime/pkg/client/interceptor"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

type (
	spec   = cachev1alpha1.DappInventoryEntry
	status = cachev1alpha1.DappInventoryEntryStatus
)

func TestRequireContext(t *testing.T) {
	if err := requireContext("kind-orca-e2e"); err != nil {
		t.Fatal(err)
	}
	for _, c := range []string{"kind-ocudu-sandbox", ""} {
		if requireContext(c) == nil {
			t.Fatalf("context %q accepted", c)
		}
	}
}

func TestApplyGatewayAction(t *testing.T) {
	sp := []spec{{DappID: 1, Generation: 2}}
	var st []status
	var err error
	step := func(id int32, a GatewayAction, want []status) {
		t.Helper()
		if st, err = applyGatewayAction(st, sp, id, a); err != nil {
			t.Fatal(err)
		}
		if len(st) != len(want) || (len(want) > 0 && st[0] != want[0]) {
			t.Fatalf("%s: got %v want %v", a, st, want)
		}
	}
	step(1, Register, []status{{DappID: 1, Generation: 2, Registered: true}})
	step(1, Advertise, []status{{DappID: 1, Generation: 2, Registered: true, Advertised: true}})
	step(1, Withdraw, nil)
	step(9, Withdraw, nil) // no status entry: no-op
	if _, err = applyGatewayAction(nil, sp, 5, Advertise); err == nil {
		t.Fatal("advertise without entry must fail")
	}
}

func TestAutoStatus(t *testing.T) {
	sp := []spec{{DappID: 1, Generation: 1}, {DappID: 2, Generation: 3}}
	st := []status{{DappID: 1, Generation: 1, Registered: true}, {DappID: 7, Registered: true, Advertised: true}}
	got := autoStatus(sp, st)
	want := []status{
		{DappID: 1, Generation: 1, Registered: true, Advertised: true},
		{DappID: 2, Generation: 3, Registered: true, Advertised: true},
	}
	if len(got) != 2 || got[0] != want[0] || got[1] != want[1] {
		t.Fatalf("got %v want %v", got, want)
	}
}

func TestGatewayPatchRetriesOnConflict(t *testing.T) {
	inv := &cachev1alpha1.DappInventory{ObjectMeta: metav1.ObjectMeta{Name: "node1"}}
	calls := 0
	base := fake.NewClientBuilder().WithScheme(newScheme()).WithObjects(inv).
		WithStatusSubresource(&cachev1alpha1.DappInventory{}).Build()
	gw := interceptor.NewClient(base, interceptor.Funcs{
		SubResourcePatch: func(ctx context.Context, c client.Client, sub string, obj client.Object,
			p client.Patch, opts ...client.SubResourcePatchOption) error {
			calls++
			if calls == 1 {
				return apierrors.NewConflict(schema.GroupResource{Resource: "dappinventories"}, "node1", nil)
			}
			return c.SubResource(sub).Patch(ctx, obj, p, opts...)
		},
	})
	c := &Console{Admin: base, Gateway: gw}
	err := c.gatewayPatch(context.Background(), "node1", func(i *cachev1alpha1.DappInventory) error {
		i.Status.Entries = []status{{DappID: 4, Registered: true}}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if calls != 2 {
		t.Fatalf("calls=%d", calls)
	}
	var got cachev1alpha1.DappInventory
	if err := base.Get(context.Background(), types.NamespacedName{Name: "node1"}, &got); err != nil {
		t.Fatal(err)
	}
	if len(got.Status.Entries) != 1 || got.Status.Entries[0].DappID != 4 {
		t.Fatalf("status %v", got.Status.Entries)
	}
}

func TestCreateDapp(t *testing.T) {
	c := &Console{Admin: fake.NewClientBuilder().WithScheme(newScheme()).Build()}
	if err := c.CreateDapp(context.Background(), "d1", "n1"); err != nil {
		t.Fatal(err)
	}
	var m cachev1alpha1.DappManifest
	if err := c.Admin.Get(context.Background(), types.NamespacedName{Namespace: "e2e", Name: "d1"}, &m); err != nil {
		t.Fatal(err)
	}
	h := m.Spec.Helm
	if m.Spec.NodeName != "n1" || m.Spec.Namespace != "e2e-dapps" || h.ReleaseName != "d1" ||
		h.ChartName != "dapp-sample-app" || h.Version != "0.1.0" ||
		h.RepoURL != "oci://ghcr.io/pedromartinssouza/charts" {
		t.Fatalf("spec %+v", m.Spec)
	}
}
