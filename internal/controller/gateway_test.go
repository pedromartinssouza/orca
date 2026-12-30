package controller

import (
	"context"
	"strings"

	. "github.com/onsi/ginkgo/v2"
	. "github.com/onsi/gomega"

	appsv1 "k8s.io/api/apps/v1"
	corev1 "k8s.io/api/core/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/apis/meta/v1/unstructured"
	"k8s.io/apimachinery/pkg/types"
	"sigs.k8s.io/controller-runtime/pkg/client"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

var _ = Describe("ensureGateway", func() {
	var r *DappManifestReconciler

	BeforeEach(func() {
		ns := &corev1.Namespace{ObjectMeta: metav1.ObjectMeta{Name: "orca-system"}}
		if err := k8sClient.Create(ctx, ns); err != nil && !apierrors.IsAlreadyExists(err) {
			Fail(err.Error())
		}
		r = &DappManifestReconciler{Client: k8sClient, Scheme: k8sClient.Scheme(),
			GatewayImage: "example.com/gw:test", GatewayNamespace: "orca-system",
			GatewayE2SocketDir: "/var/run/orca/e2", GatewayE3IPCDir: "/var/run/orca/e3-ipc", GatewayE3Link: "zmq",
			GatewayReadinessProbe: true}
	})

	// newInventory creates the inventory and removes it and its Gateway afterwards (envtest has no GC).
	newInventory := func(name string) *cachev1alpha1.DappInventory {
		inv := &cachev1alpha1.DappInventory{ObjectMeta: metav1.ObjectMeta{Name: name}}
		Expect(k8sClient.Create(ctx, inv)).To(Succeed())
		DeferCleanup(func() {
			dep := &appsv1.Deployment{ObjectMeta: metav1.ObjectMeta{Name: gatewayName(name), Namespace: "orca-system"}}
			Expect(client.IgnoreNotFound(k8sClient.Delete(ctx, dep))).To(Succeed())
			Expect(client.IgnoreNotFound(k8sClient.Delete(ctx, inv))).To(Succeed())
		})
		return inv
	}

	It("creates a Gateway Deployment owned by the inventory and reports readiness", func() {
		inv := newInventory("node-a")

		ready, err := r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
		Expect(ready).To(BeFalse())

		dep := &appsv1.Deployment{}
		key := types.NamespacedName{Name: "orca-gateway-node-a", Namespace: "orca-system"}
		Expect(k8sClient.Get(ctx, key, dep)).To(Succeed())
		Expect(*dep.Spec.Replicas).To(Equal(int32(1)))
		Expect(dep.Spec.Strategy.Type).To(Equal(appsv1.RecreateDeploymentStrategyType))
		pod := dep.Spec.Template.Spec
		Expect(pod.NodeName).To(Equal("node-a"))
		Expect(pod.ServiceAccountName).To(Equal("orca-gateway"))
		Expect(pod.Containers[0].Image).To(Equal("example.com/gw:test"))
		Expect(pod.Containers[0].Env[0].Name).To(Equal("NODE_NAME"))
		Expect(pod.Containers[0].Env[0].ValueFrom.FieldRef.FieldPath).To(Equal("spec.nodeName"))
		Expect(dep.OwnerReferences).To(HaveLen(1))
		Expect(dep.OwnerReferences[0].Name).To(Equal("node-a"))
		Expect(*dep.OwnerReferences[0].Controller).To(BeTrue())

		// Available replicas but the controller has not observed the latest generation: not ready.
		setDeploymentAvailable(dep, dep.Generation-1)
		ready, err = r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
		Expect(ready).To(BeFalse())

		Expect(k8sClient.Get(ctx, key, dep)).To(Succeed())
		setDeploymentAvailable(dep, dep.Generation)
		ready, err = r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
		Expect(ready).To(BeTrue())
	})

	It("mounts the E2 socket and E3 IPC directories and probes readiness", func() {
		inv := newInventory("node-m")
		_, err := r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
		key := types.NamespacedName{Name: gatewayName("node-m"), Namespace: "orca-system"}
		dep := &appsv1.Deployment{}
		Expect(k8sClient.Get(ctx, key, dep)).To(Succeed())
		pod := dep.Spec.Template.Spec
		Expect(pod.Volumes).To(HaveLen(2))
		Expect(pod.Volumes[0].Name).To(Equal("e2-socket"))
		Expect(pod.Volumes[0].HostPath.Path).To(Equal("/var/run/orca/e2"))
		Expect(*pod.Volumes[0].HostPath.Type).To(Equal(corev1.HostPathDirectoryOrCreate))
		Expect(pod.Volumes[1].Name).To(Equal("e3-ipc"))
		Expect(pod.Volumes[1].HostPath.Path).To(Equal("/var/run/orca/e3-ipc"))
		Expect(*pod.Volumes[1].HostPath.Type).To(Equal(corev1.HostPathDirectoryOrCreate))
		c := pod.Containers[0]
		e3Mount := corev1.VolumeMount{Name: "e3-ipc", MountPath: "/var/run/orca/e3-ipc"}
		e3Env := corev1.EnvVar{Name: "GATEWAY_E3_IPC_DIR", Value: "/var/run/orca/e3-ipc"}
		Expect(c.VolumeMounts).To(ConsistOf(corev1.VolumeMount{Name: "e2-socket", MountPath: "/var/run/orca/e2"}, e3Mount))
		Expect(c.Env).To(ContainElement(e3Env))
		Expect(c.Env).To(ContainElement(corev1.EnvVar{Name: "GATEWAY_E2_SOCKET", Value: "/var/run/orca/e2/du.sock"}))
		Expect(*c.SecurityContext.RunAsUser).To(Equal(int64(65532)))
		Expect(*c.SecurityContext.RunAsGroup).To(Equal(int64(65532)))
		Expect(*c.SecurityContext.RunAsNonRoot).To(BeTrue())
		Expect(c.ReadinessProbe.Exec.Command).To(Equal([]string{"/gateway", "--check-ready"}))
		Expect(c.ReadinessProbe.PeriodSeconds).To(Equal(int32(2)))

		// The kubelet creates the E3 directory for root, so a root init container hands it to the Gateway.
		Expect(pod.InitContainers).To(HaveLen(1))
		init := pod.InitContainers[0]
		Expect(init.Image).To(Equal("example.com/gw:test"))
		Expect(init.Command).To(Equal([]string{"/gateway", "--prepare-ipc-dir"}))
		Expect(init.VolumeMounts).To(ConsistOf(e3Mount))
		Expect(init.Env).To(ConsistOf(e3Env))
		Expect(*init.SecurityContext.RunAsUser).To(BeZero())
		Expect(init.SecurityContext.Capabilities.Drop).To(ConsistOf(corev1.Capability("ALL")))
		Expect(init.SecurityContext.Capabilities.Add).To(ConsistOf(corev1.Capability("CHOWN")))

		// A second call changes nothing, even after API-server defaulting of the probe.
		counting := &updateCounter{Client: k8sClient}
		r.Client = counting
		_, err = r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
		Expect(counting.updates).To(BeZero())
		after := &appsv1.Deployment{}
		Expect(k8sClient.Get(ctx, key, after)).To(Succeed())
		Expect(after.Generation).To(Equal(dep.Generation))

		// Without the probe the image may be a placeholder without /gateway, so the init container goes too.
		r.Client = k8sClient
		r.GatewayReadinessProbe = false
		_, err = r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
		Expect(k8sClient.Get(ctx, key, after)).To(Succeed())
		Expect(after.Spec.Template.Spec.Containers[0].ReadinessProbe).To(BeNil())
		Expect(after.Spec.Template.Spec.InitContainers).To(BeEmpty())
	})

	It("passes the E3 link to the Gateway and changes it in an existing Deployment", func() {
		inv := newInventory("node-l")
		dep := &appsv1.Deployment{}
		for _, link := range []string{"zmq", "posix"} {
			r.GatewayE3Link = link
			_, err := r.ensureGateway(ctx, inv)
			Expect(err).NotTo(HaveOccurred())
			Expect(k8sClient.Get(ctx, types.NamespacedName{Name: gatewayName("node-l"), Namespace: "orca-system"}, dep)).To(Succeed())
			Expect(dep.Spec.Template.Spec.Containers[0].Env).To(ContainElement(corev1.EnvVar{Name: "GATEWAY_E3_LINK", Value: link}))
		}
	})

	It("keeps the E2 Node ID that the Gateway writes to the inventory status", func() {
		inv := newInventory("node-id")
		patch := []byte(`{"status":{"entries":[],"e2NodeId":"gnbd_001_001_00019b_0"}}`)
		Expect(k8sClient.Status().Patch(ctx, inv, client.RawPatch(types.MergePatchType, patch))).To(Succeed())

		stored := &unstructured.Unstructured{}
		stored.SetGroupVersionKind(cachev1alpha1.GroupVersion.WithKind("DappInventory"))
		Expect(k8sClient.Get(ctx, types.NamespacedName{Name: "node-id"}, stored)).To(Succeed())
		id, _, err := unstructured.NestedString(stored.Object, "status", "e2NodeId")
		Expect(err).NotTo(HaveOccurred())
		Expect(id).To(Equal("gnbd_001_001_00019b_0"))
	})

	It("accepts a node name longer than the 63 character label limit", func() {
		inv := newInventory(strings.Repeat("n", 70))
		_, err := r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
	})

	It("adopts the Gateway Deployment of a recreated inventory", func() {
		old := newInventory("node-x")
		_, err := r.ensureGateway(ctx, old)
		Expect(err).NotTo(HaveOccurred())

		// envtest has no GC, so the Deployment outlives the deleted inventory.
		Expect(k8sClient.Delete(ctx, old)).To(Succeed())
		inv := newInventory("node-x")
		Expect(inv.UID).NotTo(Equal(old.UID))

		_, err = r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
		dep := &appsv1.Deployment{}
		Expect(k8sClient.Get(ctx, types.NamespacedName{Name: gatewayName("node-x"), Namespace: "orca-system"}, dep)).To(Succeed())
		Expect(metav1.GetControllerOf(dep).UID).To(Equal(inv.UID))
	})

	It("does not update an unchanged Gateway Deployment", func() {
		inv := newInventory("node-y")
		_, err := r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
		key := types.NamespacedName{Name: gatewayName("node-y"), Namespace: "orca-system"}
		before := &appsv1.Deployment{}
		Expect(k8sClient.Get(ctx, key, before)).To(Succeed())

		// The API server drops a no-op Update, so also count the Updates sent.
		counting := &updateCounter{Client: k8sClient}
		r.Client = counting
		_, err = r.ensureGateway(ctx, inv)
		Expect(err).NotTo(HaveOccurred())
		Expect(counting.updates).To(BeZero())
		after := &appsv1.Deployment{}
		Expect(k8sClient.Get(ctx, key, after)).To(Succeed())
		Expect(after.ResourceVersion).To(Equal(before.ResourceVersion))
	})
})

type updateCounter struct {
	client.Client
	updates int
}

func (c *updateCounter) Update(ctx context.Context, obj client.Object, opts ...client.UpdateOption) error {
	c.updates++
	return c.Client.Update(ctx, obj, opts...)
}

// setDeploymentAvailable writes a status with one available replica that envtest accepts.
func setDeploymentAvailable(dep *appsv1.Deployment, observedGeneration int64) {
	dep.Status.Replicas, dep.Status.UpdatedReplicas = 1, 1
	dep.Status.ReadyReplicas, dep.Status.AvailableReplicas = 1, 1
	dep.Status.ObservedGeneration = observedGeneration
	Expect(k8sClient.Status().Update(ctx, dep)).To(Succeed())
}
