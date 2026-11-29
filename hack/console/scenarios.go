package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"strings"
	"time"

	appsv1 "k8s.io/api/apps/v1"
	corev1 "k8s.io/api/core/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	apimeta "k8s.io/apimachinery/pkg/api/meta"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/types"
	"sigs.k8s.io/controller-runtime/pkg/client"

	helmv2 "github.com/fluxcd/helm-controller/api/v2"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

const (
	w1 = "orca-e2e-worker"
	w2 = "orca-e2e-worker2"

	holdDelete = 10 * time.Second
	holdDead   = 30 * time.Second
)

type condFn = func(ctx context.Context) (bool, string, error)

// LifecycleScenarios are the 8 scenarios of docs/design/dapp-lifecycle.md.
func LifecycleScenarios() []Scenario {
	return []Scenario{
		{"s1", "create: a DappManifest gets an inventory entry with an ID in 1..100", scenarioCreate},
		{"s2", "gateway confirms: Register and Advertise, status.dappId matches the inventory ID", scenarioConfirm},
		{"s3", "delete waits for withdraw: deletion is held until the Gateway withdraws", scenarioDelete},
		{"s4", "two dApps on one node: distinct IDs", scenarioTwoDapps},
		{"s5", "update rotates token: new generation and tokenHash, Secret swapped, dappId kept", scenarioRotate},
		{"s6", "two nodes: a dApp and a Gateway Deployment per worker, each pod on its own node", scenarioTwoNodes},
		{"s7", "no ID reuse: a live ID is not reused, a freed ID is", scenarioIDReuse},
		{"s8", "dead Gateway blocks delete: no withdraw, deletion stays blocked (expected BLOCKED)", scenarioDeadGateway},
	}
}

// ---- reading helpers ----

func (t *T) dapp(ctx context.Context, name string) (*cachev1alpha1.DappManifest, error) {
	var dm cachev1alpha1.DappManifest
	err := t.c.Admin.Get(ctx, types.NamespacedName{Namespace: dappNamespace, Name: name}, &dm)
	return &dm, err
}

func (t *T) inventory(ctx context.Context, node string) (*cachev1alpha1.DappInventory, error) {
	var inv cachev1alpha1.DappInventory
	err := t.c.Admin.Get(ctx, types.NamespacedName{Name: node}, &inv)
	return &inv, err
}

func (t *T) entry(ctx context.Context, name, node string) (cachev1alpha1.DappInventoryEntry, error) {
	inv, err := t.inventory(ctx, node)
	if err != nil {
		return cachev1alpha1.DappInventoryEntry{}, err
	}
	for _, e := range inv.Spec.Entries {
		if e.Dapp.Namespace == dappNamespace && e.Dapp.Name == name {
			return e, nil
		}
	}
	return cachev1alpha1.DappInventoryEntry{}, fmt.Errorf("inventory %s has no entry for %s/%s", node, dappNamespace, name)
}

func (t *T) secrets(ctx context.Context, name string) ([]corev1.Secret, error) {
	var l corev1.SecretList
	err := t.c.Admin.List(ctx, &l, client.InNamespace(dappTargetNS),
		client.MatchingLabels{"app.kubernetes.io/managed-by": "orca"})
	var out []corev1.Secret
	for _, s := range l.Items {
		if strings.HasPrefix(s.Name, dappNamespace+"-"+name+"-e3-") {
			out = append(out, s)
		}
	}
	return out, err
}

func (t *T) helmRelease(ctx context.Context, name string) (*helmv2.HelmRelease, error) {
	var hr helmv2.HelmRelease
	err := t.c.Admin.Get(ctx, types.NamespacedName{Namespace: dappNamespace, Name: name}, &hr)
	return &hr, err
}

// hrSecret is the orca.e3TokenSecret value of the dApp's HelmRelease.
func (t *T) hrSecret(ctx context.Context, name string) (string, error) {
	hr, err := t.helmRelease(ctx, name)
	if err != nil {
		return "", err
	}
	if hr.Spec.Values == nil {
		return "", fmt.Errorf("HelmRelease %s has no values", name)
	}
	var v struct {
		Orca struct {
			E3TokenSecret string `json:"e3TokenSecret"`
		} `json:"orca"`
	}
	if err := json.Unmarshal(hr.Spec.Values.Raw, &v); err != nil {
		return "", err
	}
	return v.Orca.E3TokenSecret, nil
}

func (t *T) podsOn(ctx context.Context, ns string, match func(*corev1.Pod) bool) ([]string, error) {
	var l corev1.PodList
	if err := t.c.Admin.List(ctx, &l, client.InNamespace(ns)); err != nil {
		return nil, err
	}
	var out []string
	for i := range l.Items {
		if match(&l.Items[i]) {
			out = append(out, l.Items[i].Name)
		}
	}
	return out, nil
}

// ---- condition builders ----

// podRunning holds when a Running pod of the dApp is on node.
func (t *T) podRunning(name, node string) condFn {
	return func(ctx context.Context) (bool, string, error) {
		pods, err := t.podsOn(ctx, dappTargetNS, func(p *corev1.Pod) bool {
			return strings.HasPrefix(p.Name, name+"-") && p.Spec.NodeName == node && p.Status.Phase == corev1.PodRunning
		})
		return len(pods) > 0, fmt.Sprintf("running pods of %s on %s: %v", name, node, pods), err
	}
}

// podNamed holds when the pod with exactly that name is Running on node.
func (t *T) podNamed(name, node string) condFn {
	return func(ctx context.Context) (bool, string, error) {
		var p corev1.Pod
		err := t.c.Admin.Get(ctx, types.NamespacedName{Namespace: dappTargetNS, Name: name}, &p)
		return err == nil && p.Spec.NodeName == node && p.Status.Phase == corev1.PodRunning &&
			p.DeletionTimestamp == nil, fmt.Sprintf("pod %s phase %s", name, p.Status.Phase), err
	}
}

// gatewayUp holds when the Gateway Deployment for node is available and its pod runs on node.
func (t *T) gatewayUp(node string) condFn {
	return func(ctx context.Context) (bool, string, error) {
		var d appsv1.Deployment
		key := types.NamespacedName{Namespace: gatewayNS, Name: "orca-gateway-" + node}
		if err := t.c.Admin.Get(ctx, key, &d); err != nil {
			return false, "", err
		}
		pods, err := t.podsOn(ctx, gatewayNS, func(p *corev1.Pod) bool {
			return p.Labels["app.kubernetes.io/name"] == "orca-gateway" && p.Spec.NodeName == node &&
				strings.HasPrefix(p.Name, "orca-gateway-"+node+"-")
		})
		detail := fmt.Sprintf("available=%d pods on %s: %v", d.Status.AvailableReplicas, node, pods)
		return d.Status.AvailableReplicas >= 1 && len(pods) > 0, detail, err
	}
}

// gatewayGone holds when the Gateway Deployment for node does not exist.
func (t *T) gatewayGone(node string) condFn {
	return func(ctx context.Context) (bool, string, error) {
		var d appsv1.Deployment
		err := t.c.Admin.Get(ctx, types.NamespacedName{Namespace: gatewayNS, Name: "orca-gateway-" + node}, &d)
		return apierrors.IsNotFound(err), "Deployment orca-gateway-" + node, ignoreNotFound(err)
	}
}

// condIs holds when the dApp's condition typ has the status and, if given, the reason.
func (t *T) condIs(name, typ string, st metav1.ConditionStatus, reason string) condFn {
	return func(ctx context.Context) (bool, string, error) {
		dm, err := t.dapp(ctx, name)
		if err != nil {
			return false, "", err
		}
		c := apimeta.FindStatusCondition(dm.Status.Conditions, typ)
		if c == nil {
			return false, typ + " not set", nil
		}
		return c.Status == st && (reason == "" || c.Reason == reason), fmt.Sprintf("%s=%s (%s)", typ, c.Status, c.Reason), nil
	}
}

// gone holds when get returns NotFound.
func gone(what string, get func(context.Context) error) condFn {
	return func(ctx context.Context) (bool, string, error) {
		err := get(ctx)
		return apierrors.IsNotFound(err), what, ignoreNotFound(err)
	}
}

func (t *T) dappGone(name string) condFn {
	return gone("DappManifest "+name, func(ctx context.Context) error { _, err := t.dapp(ctx, name); return err })
}

func (t *T) inventoryGone(node string) condFn {
	return gone("DappInventory "+node, func(ctx context.Context) error { _, err := t.inventory(ctx, node); return err })
}

// entryIs holds when the dApp's spec entry on node satisfies f.
func (t *T) entryIs(name, node string, f func(cachev1alpha1.DappInventoryEntry) (bool, string)) condFn {
	return func(ctx context.Context) (bool, string, error) {
		e, err := t.entry(ctx, name, node)
		if err != nil {
			return false, "", err
		}
		ok, d := f(e)
		return ok, d, nil
	}
}

// ---- action helpers ----

func (t *T) Dapp(name, node string) {
	if !t.nodes[node] {
		t.nodes[node] = true
		t.Cleanup(func(ctx context.Context) {
			if ok, d := poll(ctx, cleanupTimeout, t.inventoryGone(node)); !ok {
				t.cleanupFail("inventory "+node, d)
			}
		})
	}
	t.Cleanup(func(ctx context.Context) { t.cleanupDapp(ctx, name) })
	t.Act("create "+name+" on "+node, func(ctx context.Context) error { return t.c.CreateDapp(ctx, name, node) })
}

// cleanupDapp deletes the dApp and plays the Gateway's withdrawal until it is gone.
func (t *T) cleanupDapp(ctx context.Context, name string) {
	if err := ignoreNotFound(t.c.DeleteDapp(ctx, name)); err != nil {
		t.cleanupFail(name, err.Error())
		return
	}
	ok, d := poll(ctx, cleanupTimeout, func(ctx context.Context) (bool, string, error) {
		dm, err := t.dapp(ctx, name)
		if apierrors.IsNotFound(err) {
			return true, "gone", nil
		}
		if err != nil {
			return false, "", err
		}
		if id := dm.Status.DappID; id > 0 {
			if err := ignoreNotFound(t.c.GatewayDo(ctx, dm.Spec.NodeName, id, Withdraw)); err != nil {
				return false, "", err
			}
		}
		return false, name + " still present", nil
	})
	if !ok {
		t.cleanupFail(name, d)
	}
}

func (t *T) delete(name string) {
	t.Act("delete "+name, func(ctx context.Context) error { return t.c.DeleteDapp(ctx, name) })
}

// entryID waits for the dApp's inventory entry and returns its ID, which must be in 1..100.
func (t *T) entryID(name, node string) (id int32) {
	t.Check("inventory "+node+" has an entry for "+name+" with ID in 1..100", checkTimeout,
		t.entryIs(name, node, func(e cachev1alpha1.DappInventoryEntry) (bool, string) {
			id = e.DappID
			return e.DappID >= 1 && e.DappID <= 100, fmt.Sprintf("ID %d, generation %d", e.DappID, e.Generation)
		}))
	return id
}

func (t *T) gwID(name, node string, id int32, a GatewayAction) {
	t.Act(fmt.Sprintf("Gateway %s ID %d (%s)", a, id, name), func(ctx context.Context) error {
		return t.c.GatewayDo(ctx, node, id, a)
	})
}

// gw performs a Gateway action on the dApp's current ID.
func (t *T) gw(name, node string, a GatewayAction) {
	t.gwID(name, node, t.entryID(name, node), a)
}

// makeReady registers and advertises the dApp and waits for Ready=True.
func (t *T) makeReady(name string) {
	const node = w1
	t.gw(name, node, Register)
	t.gw(name, node, Advertise)
	t.Check(name+" Ready=True", checkTimeout, t.condIs(name, "Ready", metav1.ConditionTrue, ""))
}

// ---- scenarios ----

func scenarioCreate(_ context.Context, t *T) {
	t.Dapp("s1-a", w1)
	t.Check("Gateway Deployment available, pod on "+w1, checkTimeout, t.gatewayUp(w1))
	t.Check("GatewayReady=True", checkTimeout, t.condIs("s1-a", "GatewayReady", metav1.ConditionTrue, ""))
	var hash, matched string
	t.Check("inventory entry has ID in 1..100", checkTimeout,
		t.entryIs("s1-a", w1, func(e cachev1alpha1.DappInventoryEntry) (bool, string) {
			hash = e.TokenHash
			return e.DappID >= 1 && e.DappID <= 100, fmt.Sprintf("ID %d", e.DappID)
		}))
	t.rbacChecks()
	t.Check("Secret hash equals entry tokenHash", checkTimeout, func(ctx context.Context) (bool, string, error) {
		secs, err := t.secrets(ctx, "s1-a")
		for _, s := range secs {
			h := sha256.Sum256(s.Data["token"])
			if hex.EncodeToString(h[:]) == hash {
				matched = s.Name
				return true, "Secret " + s.Name, err
			}
		}
		return false, fmt.Sprintf("%d Secrets, none with hash %.8s", len(secs), hash), err
	})
	t.Check("HelmRelease orca.e3TokenSecret names that Secret", checkTimeout,
		func(ctx context.Context) (bool, string, error) {
			name, err := t.hrSecret(ctx, "s1-a")
			return name != "" && name == matched, fmt.Sprintf("value %s, Secret %s", name, matched), err
		})
	t.Check("HelmRelease Ready", checkTimeout, func(ctx context.Context) (bool, string, error) {
		hr, err := t.helmRelease(ctx, "s1-a")
		c := apimeta.FindStatusCondition(hr.Status.Conditions, "Ready")
		if c == nil {
			return false, "Ready not set", err
		}
		return c.Status == metav1.ConditionTrue, c.Reason + ": " + c.Message, err
	})
	t.Check("dApp pod Running on "+w1, checkTimeout, t.podRunning("s1-a", w1))
}

// rbacChecks: the Gateway identity may patch inventory status but not spec.
func (t *T) rbacChecks() {
	t.Check("Gateway identity is forbidden to patch the inventory spec", actTimeout,
		func(ctx context.Context) (bool, string, error) {
			inv := &cachev1alpha1.DappInventory{ObjectMeta: metav1.ObjectMeta{Name: w1}}
			err := t.c.Gateway.Patch(ctx, inv, client.RawPatch(types.MergePatchType, []byte(`{"spec":{}}`)))
			return apierrors.IsForbidden(err), fmt.Sprint(err), nil
		})
	t.Check("Gateway identity may patch the inventory status", actTimeout,
		func(ctx context.Context) (bool, string, error) {
			inv := &cachev1alpha1.DappInventory{ObjectMeta: metav1.ObjectMeta{Name: w1}}
			err := t.c.Gateway.Status().Patch(ctx, inv, client.RawPatch(types.MergePatchType, []byte(`{"status":{}}`)))
			return err == nil, fmt.Sprint(err), nil
		})
}

func scenarioConfirm(_ context.Context, t *T) {
	t.Dapp("s2-a", w1)
	t.Check("Installed=True", checkTimeout, t.condIs("s2-a", "Installed", metav1.ConditionTrue, ""))
	id := t.entryID("s2-a", w1)
	t.Check("before the Gateway acts: Registered=False", checkTimeout,
		t.condIs("s2-a", "Registered", metav1.ConditionFalse, ""))
	t.Check("before the Gateway acts: Ready=False", checkTimeout, t.condIs("s2-a", "Ready", metav1.ConditionFalse, ""))
	t.gwID("s2-a", w1, id, Register)
	t.Check("after Register: Registered=True", checkTimeout, t.condIs("s2-a", "Registered", metav1.ConditionTrue, ""))
	t.Check("after Register: Advertised=False", checkTimeout, t.condIs("s2-a", "Advertised", metav1.ConditionFalse, ""))
	t.gwID("s2-a", w1, id, Advertise)
	t.Check("after Advertise: Advertised=True", checkTimeout, t.condIs("s2-a", "Advertised", metav1.ConditionTrue, ""))
	t.Check("after Advertise: Ready=True", checkTimeout, t.condIs("s2-a", "Ready", metav1.ConditionTrue, ""))
	t.Check("status.dappId equals the inventory ID", checkTimeout, func(ctx context.Context) (bool, string, error) {
		dm, err := t.dapp(ctx, "s2-a")
		return dm.Status.DappID == id, fmt.Sprintf("status.dappId %d, inventory ID %d", dm.Status.DappID, id), err
	})
}

func scenarioDelete(_ context.Context, t *T) {
	t.Dapp("s3-a", w1)
	id := t.entryID("s3-a", w1)
	t.makeReady("s3-a")
	var pod string
	t.Check("record dApp pod", checkTimeout, func(ctx context.Context) (bool, string, error) {
		pods, err := t.podsOn(ctx, dappTargetNS, func(p *corev1.Pod) bool {
			return strings.HasPrefix(p.Name, "s3-a-") && p.Status.Phase == corev1.PodRunning
		})
		if len(pods) > 0 {
			pod = pods[0]
		}
		return pod != "", "pod " + pod, err
	})
	t.delete("s3-a")
	t.Check("spec entry gone", checkTimeout, func(ctx context.Context) (bool, string, error) {
		_, err := t.entry(ctx, "s3-a", w1)
		return err != nil, fmt.Sprint(err), nil
	})
	t.Check("Ready=False, reason WaitingForWithdraw", checkTimeout,
		t.condIs("s3-a", "Ready", metav1.ConditionFalse, "WaitingForWithdraw"))
	t.Hold("dApp pod still Running for 10 s", holdDelete, statusPass, t.podNamed(pod, w1))
	t.gwID("s3-a", w1, id, Withdraw)
	t.Check("DappManifest gone", checkTimeout, t.dappGone("s3-a"))
	t.Check("no token Secret left", checkTimeout, func(ctx context.Context) (bool, string, error) {
		secs, err := t.secrets(ctx, "s3-a")
		return len(secs) == 0, fmt.Sprintf("%d Secrets", len(secs)), err
	})
	t.Check("HelmRelease gone", checkTimeout, gone("HelmRelease s3-a", func(ctx context.Context) error {
		_, err := t.helmRelease(ctx, "s3-a")
		return err
	}))
	t.Check("inventory "+w1+" gone", checkTimeout, t.inventoryGone(w1))
	t.Check("Gateway Deployment gone", checkTimeout, t.gatewayGone(w1))
}

func scenarioTwoDapps(_ context.Context, t *T) {
	t.Dapp("s4-a", w1)
	t.Dapp("s4-b", w1)
	ida, idb := t.entryID("s4-a", w1), t.entryID("s4-b", w1)
	t.Check("IDs differ", actTimeout, func(context.Context) (bool, string, error) {
		return ida != idb, fmt.Sprintf("s4-a %d, s4-b %d", ida, idb), nil
	})
	t.makeReady("s4-a")
	t.makeReady("s4-b")
	t.Check("exactly one Gateway Deployment for "+w1, actTimeout, func(ctx context.Context) (bool, string, error) {
		var l appsv1.DeploymentList
		err := t.c.Admin.List(ctx, &l, client.InNamespace(gatewayNS),
			client.MatchingLabels{"app.kubernetes.io/name": "orca-gateway"})
		n := 0
		for _, d := range l.Items {
			if d.Spec.Template.Spec.NodeName == w1 {
				n++
			}
		}
		return n == 1, fmt.Sprintf("%d Deployments", n), err
	})
	t.delete("s4-a")
	t.gwID("s4-a", w1, ida, Withdraw)
	t.Check("s4-a gone", checkTimeout, t.dappGone("s4-a"))
	t.Hold("s4-b still Ready=True for 10 s", holdDelete, statusPass, t.condIs("s4-b", "Ready", metav1.ConditionTrue, ""))
	t.Hold("Gateway Deployment still present for 10 s", holdDelete, statusPass,
		func(ctx context.Context) (bool, string, error) {
			ok, d, err := t.gatewayGone(w1)(ctx)
			return !ok, d, err
		})
}

func scenarioRotate(_ context.Context, t *T) {
	t.Dapp("s5-a", w1)
	var gen int64
	var hash string
	id := t.entryID("s5-a", w1)
	t.makeReady("s5-a")
	t.Check("record generation and tokenHash", actTimeout,
		t.entryIs("s5-a", w1, func(e cachev1alpha1.DappInventoryEntry) (bool, string) {
			gen, hash = e.Generation, e.TokenHash
			return true, fmt.Sprintf("generation %d, tokenHash %.8s", gen, hash)
		}))
	var oldSecret string
	t.Check("record current Secret name", checkTimeout, func(ctx context.Context) (bool, string, error) {
		var err error
		oldSecret, err = t.hrSecret(ctx, "s5-a")
		return oldSecret != "", oldSecret, err
	})
	t.Act("update s5-a", func(ctx context.Context) error { return t.c.UpdateDapp(ctx, "s5-a") })
	t.Check("entry generation is old + 1", checkTimeout,
		t.entryIs("s5-a", w1, func(e cachev1alpha1.DappInventoryEntry) (bool, string) {
			return e.Generation == gen+1, fmt.Sprintf("generation %d, was %d", e.Generation, gen)
		}))
	t.Check("tokenHash differs", checkTimeout,
		t.entryIs("s5-a", w1, func(e cachev1alpha1.DappInventoryEntry) (bool, string) {
			return e.TokenHash != hash, fmt.Sprintf("%.8s, was %.8s", e.TokenHash, hash)
		}))
	t.Check("HelmRelease points to a new Secret", checkTimeout, func(ctx context.Context) (bool, string, error) {
		n, err := t.hrSecret(ctx, "s5-a")
		return n != "" && n != oldSecret, fmt.Sprintf("%s, was %s", n, oldSecret), err
	})
	t.Check("old Secret gone", checkTimeout, func(ctx context.Context) (bool, string, error) {
		secs, err := t.secrets(ctx, "s5-a")
		for _, s := range secs {
			if s.Name == oldSecret {
				return false, "still there: " + oldSecret, err
			}
		}
		return true, fmt.Sprintf("%d Secrets left", len(secs)), err
	})
	t.Check("status.dappId unchanged", checkTimeout, func(ctx context.Context) (bool, string, error) {
		dm, err := t.dapp(ctx, "s5-a")
		return dm.Status.DappID == id, fmt.Sprintf("status.dappId %d, was %d", dm.Status.DappID, id), err
	})
}

func scenarioTwoNodes(_ context.Context, t *T) {
	t.Dapp("s6-a", w1)
	t.Dapp("s6-b", w2)
	for _, p := range []struct{ dapp, node string }{{"s6-a", w1}, {"s6-b", w2}} {
		t.Check("inventory "+p.node+" exists", checkTimeout, func(ctx context.Context) (bool, string, error) {
			_, err := t.inventory(ctx, p.node)
			return err == nil, "DappInventory " + p.node, err
		})
		t.Check("Gateway Deployment for "+p.node+", pod on that node", checkTimeout, t.gatewayUp(p.node))
		t.Check(p.dapp+" pod Running on "+p.node, checkTimeout, t.podRunning(p.dapp, p.node))
	}
}

func scenarioIDReuse(_ context.Context, t *T) {
	t.Dapp("s7-a", w1)
	x := t.entryID("s7-a", w1)
	t.makeReady("s7-a")
	t.delete("s7-a")
	t.Dapp("s7-b", w1)
	y := t.entryID("s7-b", w1)
	t.Check("s7-b ID differs from s7-a's ID while s7-a is not withdrawn", actTimeout,
		func(context.Context) (bool, string, error) { return y != x, fmt.Sprintf("s7-a %d, s7-b %d", x, y), nil })
	t.gwID("s7-a", w1, x, Withdraw)
	t.Check("s7-a gone", checkTimeout, t.dappGone("s7-a"))
	t.Dapp("s7-c", w1)
	z := t.entryID("s7-c", w1)
	t.Check("s7-c reuses the freed ID", actTimeout,
		func(context.Context) (bool, string, error) {
			return z == x, fmt.Sprintf("s7-c %d, freed %d", z, x), nil
		})
}

func scenarioDeadGateway(_ context.Context, t *T) {
	t.Dapp("s8-a", w1)
	t.makeReady("s8-a")
	t.delete("s8-a")
	t.Check("Ready=False, reason WaitingForWithdraw", checkTimeout,
		t.condIs("s8-a", "Ready", metav1.ConditionFalse, "WaitingForWithdraw"))
	t.Hold("deletion stays blocked for 30 s (Gateway never withdraws)", holdDead, statusBlocked,
		t.condIs("s8-a", "Ready", metav1.ConditionFalse, "WaitingForWithdraw"))
}
