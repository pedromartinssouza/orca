package controller

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"slices"

	appsv1 "k8s.io/api/apps/v1"
	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/utils/ptr"
	ctrl "sigs.k8s.io/controller-runtime"
	"sigs.k8s.io/controller-runtime/pkg/controller/controllerutil"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

const (
	// gatewayServiceAccount must match the ServiceAccount shipped in config/rbac and charts/orca.
	gatewayServiceAccount = "orca-gateway"
	// GatewayNameLabel marks the Gateway Deployments and pods; the manager caches only these Deployments.
	GatewayNameLabel, GatewayNameValue = "app.kubernetes.io/name", "orca-gateway"
	// nodeHashLabel keeps the Gateway selector stable across inventory recreations and within
	// the 63 character label value limit.
	nodeHashLabel    = "orca.cache.orca.com/node-hash"
	gatewayContainer = "gateway"
	e2SocketVolume   = "e2-socket"
	e3IPCVolume      = "e3-ipc"
	// e3IPCInit is the init container that makes the E3 directory writable for the Gateway.
	e3IPCInit = "prepare-e3-ipc"
	// gatewayUID is the UID and GID of the Gateway image's user; the DU accepts only this peer.
	gatewayUID int64 = 65532
)

// upsert replaces the element of s with the same name as v, or appends v.
func upsert[T any](s []T, v T, name func(T) string) []T {
	for i := range s {
		if name(s[i]) == name(v) {
			s[i] = v
			return s
		}
	}
	return append(s, v)
}

// containerNamed returns the container of list with the name, appending one if there is none.
func containerNamed(list *[]corev1.Container, name string) *corev1.Container {
	for i := range *list {
		if (*list)[i].Name == name {
			return &(*list)[i]
		}
	}
	*list = append(*list, corev1.Container{Name: name})
	return &(*list)[len(*list)-1]
}

func gatewayName(node string) string { return "orca-gateway-" + node }

func nodeHash(node string) string {
	h := sha256.Sum256([]byte(node))
	return hex.EncodeToString(h[:])[:16]
}

// ensureGateway creates or updates the per-node Gateway Deployment, owned by inv
// so that deleting the inventory garbage-collects it. ready is true once a replica is available.
// It sets only the fields ORCA owns, so an unchanged Deployment is not updated.
func (r *DappManifestReconciler) ensureGateway(ctx context.Context, inv *cachev1alpha1.DappInventory) (bool, error) {
	dep := &appsv1.Deployment{ObjectMeta: metav1.ObjectMeta{
		Name:      gatewayName(inv.Name),
		Namespace: r.GatewayNamespace,
	}}
	podLabels := map[string]string{GatewayNameLabel: GatewayNameValue, nodeHashLabel: nodeHash(inv.Name)}

	_, err := controllerutil.CreateOrUpdate(ctx, r.Client, dep, func() error {
		if dep.Labels == nil {
			dep.Labels = map[string]string{}
		}
		dep.Labels[GatewayNameLabel] = GatewayNameValue
		dep.Spec.Replicas = ptr.To(int32(1))
		// Recreate keeps the Gateway a singleton per node during image changes.
		dep.Spec.Strategy.Type = appsv1.RecreateDeploymentStrategyType
		if dep.CreationTimestamp.IsZero() {
			// The selector is immutable; it does not depend on the inventory, so it never needs to change.
			dep.Spec.Selector = &metav1.LabelSelector{MatchLabels: podLabels}
		}
		if dep.Spec.Template.Labels == nil {
			dep.Spec.Template.Labels = map[string]string{}
		}
		for k, v := range podLabels {
			dep.Spec.Template.Labels[k] = v
		}
		pod := &dep.Spec.Template.Spec
		pod.NodeName = inv.Name
		pod.ServiceAccountName = gatewayServiceAccount

		c := containerNamed(&pod.Containers, gatewayContainer)
		c.Image = r.GatewayImage
		envName := func(e corev1.EnvVar) string { return e.Name }
		c.Env = upsert(c.Env, corev1.EnvVar{
			Name:      "NODE_NAME",
			ValueFrom: &corev1.EnvVarSource{FieldRef: &corev1.ObjectFieldSelector{APIVersion: "v1", FieldPath: "spec.nodeName"}},
		}, envName)
		c.Env = upsert(c.Env, corev1.EnvVar{Name: "GATEWAY_E2_SOCKET", Value: r.GatewayE2SocketDir + "/du.sock"}, envName)
		e3Env := corev1.EnvVar{Name: "GATEWAY_E3_IPC_DIR", Value: r.GatewayE3IPCDir}
		c.Env = upsert(c.Env, e3Env, envName)
		c.Env = upsert(c.Env, corev1.EnvVar{Name: "GATEWAY_E3_LINK", Value: r.GatewayE3Link}, envName)
		mountHostDir := func(name, dir string) corev1.VolumeMount {
			pod.Volumes = upsert(pod.Volumes, corev1.Volume{Name: name, VolumeSource: corev1.VolumeSource{
				HostPath: &corev1.HostPathVolumeSource{Path: dir, Type: ptr.To(corev1.HostPathDirectoryOrCreate)},
			}}, func(v corev1.Volume) string { return v.Name })
			mount := corev1.VolumeMount{Name: name, MountPath: dir}
			c.VolumeMounts = upsert(c.VolumeMounts, mount, func(m corev1.VolumeMount) string { return m.Name })
			return mount
		}
		mountHostDir(e2SocketVolume, r.GatewayE2SocketDir)
		e3Mount := mountHostDir(e3IPCVolume, r.GatewayE3IPCDir)
		c.SecurityContext = &corev1.SecurityContext{
			RunAsUser: ptr.To(gatewayUID), RunAsGroup: ptr.To(gatewayUID), RunAsNonRoot: ptr.To(true),
		}
		// The kubelet creates the hostPath directory for root, and the Gateway must create its sockets there. A
		// placeholder image, for which the probe is off, has no /gateway to run.
		if r.GatewayReadinessProbe {
			init := containerNamed(&pod.InitContainers, e3IPCInit)
			init.Image = r.GatewayImage
			init.Command = []string{"/gateway", "--prepare-ipc-dir"}
			init.Env = []corev1.EnvVar{e3Env}
			init.VolumeMounts = []corev1.VolumeMount{e3Mount}
			init.SecurityContext = &corev1.SecurityContext{
				RunAsUser: ptr.To(int64(0)), RunAsGroup: ptr.To(int64(0)), AllowPrivilegeEscalation: ptr.To(false),
				Capabilities: &corev1.Capabilities{Drop: []corev1.Capability{"ALL"}, Add: []corev1.Capability{"CHOWN"}},
			}
		} else {
			pod.InitContainers = slices.DeleteFunc(pod.InitContainers,
				func(c corev1.Container) bool { return c.Name == e3IPCInit })
		}
		switch {
		case !r.GatewayReadinessProbe:
			c.ReadinessProbe = nil
		case c.ReadinessProbe == nil:
			c.ReadinessProbe = &corev1.Probe{}
			fallthrough
		default:
			// Only these fields are set, so the API server's defaults for the others stay untouched.
			c.ReadinessProbe.ProbeHandler = corev1.ProbeHandler{Exec: &corev1.ExecAction{Command: []string{"/gateway", "--check-ready"}}}
			c.ReadinessProbe.PeriodSeconds = 2
		}
		return ctrl.SetControllerReference(inv, dep, r.Scheme)
	})
	if err != nil {
		return false, err
	}
	return dep.Status.ObservedGeneration >= dep.Generation &&
		dep.Status.UpdatedReplicas >= 1 && dep.Status.AvailableReplicas >= 1, nil
}
