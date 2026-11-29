package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"sort"
	"time"

	appsv1 "k8s.io/api/apps/v1"
	corev1 "k8s.io/api/core/v1"
	"sigs.k8s.io/controller-runtime/pkg/client"

	helmv2 "github.com/fluxcd/helm-controller/api/v2"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

const (
	gatewayNS    = "orca-system"
	maxEvents    = 50
	controlPlane = "node-role.kubernetes.io/control-plane"
)

// SecretInfo identifies a managed Secret by name and the SHA-256 hex of data.token (never the token).
type SecretInfo struct {
	Namespace, Name, TokenHash string
}

// Snapshot is everything the page renders, read from the cluster in one pass.
type Snapshot struct {
	Dapps        []cachev1alpha1.DappManifest
	Inventories  []cachev1alpha1.DappInventory
	Gateways     []appsv1.Deployment
	Pods         []corev1.Pod
	Secrets      []SecretInfo
	HelmReleases []helmv2.HelmRelease
	Events       []corev1.Event
	Auto         map[string]bool
	AutoErrors   map[string]string
	Nodes        []string
}

func eventTime(e *corev1.Event) time.Time {
	if !e.LastTimestamp.IsZero() {
		return e.LastTimestamp.Time
	}
	if !e.EventTime.IsZero() {
		return e.EventTime.Time
	}
	return e.CreationTimestamp.Time
}

// Snapshot reads the current cluster state.
func (c *Console) Snapshot(ctx context.Context) (*Snapshot, error) {
	s := &Snapshot{Auto: c.autoState(), AutoErrors: c.autoErrors()}
	var (
		dapps cachev1alpha1.DappManifestList
		invs  cachev1alpha1.DappInventoryList
		gws   appsv1.DeploymentList
		gwPod corev1.PodList
		secs  corev1.SecretList
		hrs   helmv2.HelmReleaseList
		pods  corev1.PodList
		nodes corev1.NodeList
	)
	gwSel := client.MatchingLabels{"app.kubernetes.io/name": "orca-gateway"}
	for _, q := range []struct {
		list client.ObjectList
		opts []client.ListOption
	}{
		{&dapps, []client.ListOption{client.InNamespace(dappNamespace)}},
		{&invs, nil},
		{&gws, []client.ListOption{client.InNamespace(gatewayNS), gwSel}},
		{&gwPod, []client.ListOption{client.InNamespace(gatewayNS), gwSel}},
		{&secs, []client.ListOption{client.InNamespace(dappTargetNS),
			client.MatchingLabels{"app.kubernetes.io/managed-by": "orca"}}},
		{&hrs, []client.ListOption{client.InNamespace(dappNamespace)}},
		{&pods, []client.ListOption{client.InNamespace(dappTargetNS)}},
		{&nodes, nil},
	} {
		if err := c.Admin.List(ctx, q.list, q.opts...); err != nil {
			return nil, err
		}
	}
	s.Dapps, s.Inventories, s.Gateways, s.HelmReleases = dapps.Items, invs.Items, gws.Items, hrs.Items
	s.Pods = append(gwPod.Items, pods.Items...)
	for _, sec := range secs.Items {
		h := sha256.Sum256(sec.Data["token"])
		s.Secrets = append(s.Secrets, SecretInfo{sec.Namespace, sec.Name, hex.EncodeToString(h[:])})
	}
	for _, n := range nodes.Items {
		if _, cp := n.Labels[controlPlane]; !cp {
			s.Nodes = append(s.Nodes, n.Name)
		}
	}
	for _, ns := range []string{dappNamespace, dappTargetNS, gatewayNS} {
		var evs corev1.EventList
		if err := c.Admin.List(ctx, &evs, client.InNamespace(ns)); err != nil {
			return nil, err
		}
		s.Events = append(s.Events, evs.Items...)
	}
	sort.Slice(s.Events, func(i, j int) bool { return eventTime(&s.Events[i]).Before(eventTime(&s.Events[j])) })
	if len(s.Events) > maxEvents {
		s.Events = s.Events[len(s.Events)-maxEvents:]
	}
	return s, nil
}
