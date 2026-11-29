package main

import (
	"context"
	"errors"
	"fmt"
	"maps"
	"slices"
	"strconv"
	"sync"
	"time"

	corev1 "k8s.io/api/core/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/types"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/util/retry"
	"sigs.k8s.io/controller-runtime/pkg/client"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

const (
	dappNamespace = "e2e"
	dappTargetNS  = "e2e-dapps"
	autoInterval  = 500 * time.Millisecond
)

// errNoChange is returned by a gatewayPatch mutate func to skip the patch.
var errNoChange = errors.New("status unchanged")

// Console holds the clients and state shared by the HTTP handlers and scenarios.
type Console struct {
	Admin     client.Client
	Gateway   client.Client // impersonates system:serviceaccount:orca-system:orca-gateway
	Clientset kubernetes.Interface

	mu      sync.Mutex
	auto    map[string]bool
	autoErr map[string]string // last runAuto error per node, cleared on success

	Scenarios []Scenario // run by RunScenarios

	running bool
	results []CheckResult
	runErr  string
}

// GatewayAction is one simulated Gateway step on a dApp ID.
type GatewayAction string

// Simulated Gateway actions.
const (
	Register  GatewayAction = "register"
	Advertise GatewayAction = "advertise"
	Withdraw  GatewayAction = "withdraw"
)

// CreateDapp creates the DappManifest e2e/<name> pinned to node.
func (c *Console) CreateDapp(ctx context.Context, name, node string) error {
	return c.Admin.Create(ctx, &cachev1alpha1.DappManifest{
		ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: dappNamespace},
		Spec: cachev1alpha1.DappManifestSpec{
			DappName:  name,
			Namespace: dappTargetNS,
			NodeName:  node,
			Helm: cachev1alpha1.HelmSpec{
				ReleaseName: name,
				ChartName:   "dapp-sample-app",
				Version:     "0.1.0",
				RepoURL:     "oci://ghcr.io/pedromartinssouza/charts",
			},
		},
	})
}

// UpdateDapp appends a unique toleration, which bumps metadata.generation.
func (c *Console) UpdateDapp(ctx context.Context, name string) error {
	return retry.RetryOnConflict(retry.DefaultRetry, func() error {
		var m cachev1alpha1.DappManifest
		if err := c.Admin.Get(ctx, types.NamespacedName{Namespace: dappNamespace, Name: name}, &m); err != nil {
			return err
		}
		m.Spec.Tolerations = append(m.Spec.Tolerations, corev1.Toleration{
			Key:      "e2e/rev",
			Operator: corev1.TolerationOpEqual,
			Value:    strconv.FormatInt(time.Now().UnixNano(), 10),
			Effect:   corev1.TaintEffectNoSchedule,
		})
		return c.Admin.Update(ctx, &m)
	})
}

// DeleteDapp deletes the DappManifest e2e/<name>.
func (c *Console) DeleteDapp(ctx context.Context, name string) error {
	return c.Admin.Delete(ctx, &cachev1alpha1.DappManifest{
		ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: dappNamespace},
	})
}

// applyGatewayAction returns the new status after one Gateway action. Pure.
func applyGatewayAction(st []cachev1alpha1.DappInventoryEntryStatus, spec []cachev1alpha1.DappInventoryEntry,
	id int32, a GatewayAction) ([]cachev1alpha1.DappInventoryEntryStatus, error) {
	idx := slices.IndexFunc(st, func(e cachev1alpha1.DappInventoryEntryStatus) bool { return e.DappID == id })
	out := slices.Clone(st)
	switch a {
	case Register:
		si := slices.IndexFunc(spec, func(e cachev1alpha1.DappInventoryEntry) bool { return e.DappID == id })
		if si < 0 {
			return nil, fmt.Errorf("dapp ID %d has no spec entry", id)
		}
		if idx < 0 {
			return append(out, cachev1alpha1.DappInventoryEntryStatus{
				DappID: id, Generation: spec[si].Generation, Registered: true}), nil
		}
		out[idx].Generation, out[idx].Registered = spec[si].Generation, true
	case Advertise:
		if idx < 0 {
			return nil, fmt.Errorf("dapp ID %d has no status entry to advertise", id)
		}
		out[idx].Advertised = true
	case Withdraw:
		if idx >= 0 {
			out = slices.Delete(out, idx, idx+1)
		}
	default:
		return nil, fmt.Errorf("unknown gateway action %q", a)
	}
	return out, nil
}

// autoStatus reports every spec entry registered and advertised at its generation. Pure.
func autoStatus(spec []cachev1alpha1.DappInventoryEntry,
	_ []cachev1alpha1.DappInventoryEntryStatus) []cachev1alpha1.DappInventoryEntryStatus {
	out := make([]cachev1alpha1.DappInventoryEntryStatus, 0, len(spec))
	for _, e := range spec {
		out = append(out, cachev1alpha1.DappInventoryEntryStatus{
			DappID: e.DappID, Generation: e.Generation, Registered: true, Advertised: true})
	}
	return out
}

// GatewayDo performs one simulated Gateway action on node.
func (c *Console) GatewayDo(ctx context.Context, node string, id int32, a GatewayAction) error {
	return c.gatewayPatch(ctx, node, func(inv *cachev1alpha1.DappInventory) error {
		st, err := applyGatewayAction(inv.Status.Entries, inv.Spec.Entries, id, a)
		inv.Status.Entries = st
		return err
	})
}

// gatewayPatch reads the inventory with Admin (the Gateway role cannot list), mutates it and writes
// the status with an optimistic-lock merge patch as the Gateway identity.
func (c *Console) gatewayPatch(ctx context.Context, node string,
	mutate func(*cachev1alpha1.DappInventory) error) error {
	err := retry.RetryOnConflict(retry.DefaultRetry, func() error {
		var inv cachev1alpha1.DappInventory
		if err := c.Admin.Get(ctx, types.NamespacedName{Name: node}, &inv); err != nil {
			return err
		}
		old := inv.DeepCopy()
		if err := mutate(&inv); err != nil {
			return err
		}
		return c.Gateway.Status().Patch(ctx, &inv,
			client.MergeFromWithOptions(old, client.MergeFromWithOptimisticLock{}))
	})
	if errors.Is(err, errNoChange) {
		return nil
	}
	return err
}

// SetAuto turns the automatic Gateway on or off for node.
func (c *Console) SetAuto(node string, on bool) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.auto == nil {
		c.auto = map[string]bool{}
	}
	c.auto[node] = on
}

// runAuto drives the automatic Gateway until ctx is done.
func (c *Console) runAuto(ctx context.Context) {
	t := time.NewTicker(autoInterval)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-t.C:
			c.autoTick(ctx)
		}
	}
}

// autoTick runs one automatic Gateway pass; the last error per node is kept for the page.
func (c *Console) autoTick(ctx context.Context) {
	if c.isRunning() { // a scenario run owns the Gateway
		return
	}
	for n, on := range c.autoState() {
		if !on {
			continue
		}
		c.recordAuto(n, c.gatewayPatch(ctx, n, func(inv *cachev1alpha1.DappInventory) error {
			want := autoStatus(inv.Spec.Entries, inv.Status.Entries)
			if slices.Equal(want, inv.Status.Entries) {
				return errNoChange
			}
			inv.Status.Entries = want
			return nil
		}))
	}
}

// recordAuto stores err as the last auto error for node, or clears it when err is nil.
func (c *Console) recordAuto(node string, err error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if err == nil || apierrors.IsNotFound(err) { // no inventory yet is the normal idle state
		delete(c.autoErr, node)
		return
	}
	if c.autoErr == nil {
		c.autoErr = map[string]string{}
	}
	c.autoErr[node] = err.Error()
}

func (c *Console) autoErrors() map[string]string {
	c.mu.Lock()
	defer c.mu.Unlock()
	return maps.Clone(c.autoErr)
}

func (c *Console) autoState() map[string]bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	return maps.Clone(c.auto)
}
