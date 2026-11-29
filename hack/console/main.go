// Command console is a local dev tool that drives ORCA's dApp lifecycle on the Kind cluster
// kind-orca-e2e and simulates the per-node Gateway by writing DappInventory status.
package main

import (
	"flag"
	"fmt"
	"os"

	"k8s.io/apimachinery/pkg/runtime"
	utilruntime "k8s.io/apimachinery/pkg/util/runtime"
	"k8s.io/client-go/kubernetes"
	clientgoscheme "k8s.io/client-go/kubernetes/scheme"
	"k8s.io/client-go/tools/clientcmd"
	"sigs.k8s.io/controller-runtime/pkg/client"

	helmv2 "github.com/fluxcd/helm-controller/api/v2"
	sourcev1 "github.com/fluxcd/source-controller/api/v1"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

const (
	e2eContext     = "kind-orca-e2e"
	gatewayUser    = "system:serviceaccount:orca-system:orca-gateway"
	exitUsageError = 2
)

func requireContext(current string) error {
	if current != e2eContext {
		return fmt.Errorf("current kube context is %q, refusing to run: switch to %q", current, e2eContext)
	}
	return nil
}

func newScheme() *runtime.Scheme {
	s := runtime.NewScheme()
	utilruntime.Must(clientgoscheme.AddToScheme(s))
	utilruntime.Must(cachev1alpha1.AddToScheme(s))
	utilruntime.Must(helmv2.AddToScheme(s))
	utilruntime.Must(sourcev1.AddToScheme(s))
	return s
}

func main() {
	addr := flag.String("addr", "127.0.0.1:8090", "HTTP listen address")
	runScenarios := flag.Bool("run-scenarios", false, "run all scenarios headless and exit")
	flag.Parse()

	if err := run(*addr, *runScenarios); err != nil {
		fmt.Fprintln(os.Stderr, "console:", err)
		os.Exit(1)
	}
}

func run(_ string, runScenarios bool) error {
	cfg := clientcmd.NewNonInteractiveDeferredLoadingClientConfig(
		clientcmd.NewDefaultClientConfigLoadingRules(), &clientcmd.ConfigOverrides{})
	raw, err := cfg.RawConfig()
	if err != nil {
		return err
	}
	if err := requireContext(raw.CurrentContext); err != nil {
		return err
	}
	rc, err := cfg.ClientConfig()
	if err != nil {
		return err
	}
	gwCfg := *rc
	gwCfg.Impersonate.UserName = gatewayUser

	admin, err := client.New(rc, client.Options{Scheme: newScheme()})
	if err != nil {
		return err
	}
	gw, err := client.New(&gwCfg, client.Options{Scheme: newScheme()})
	if err != nil {
		return err
	}
	cs, err := kubernetes.NewForConfig(rc)
	if err != nil {
		return err
	}
	_ = &Console{Admin: admin, Gateway: gw, Clientset: cs} // HTTP wiring comes in Task 3

	if runScenarios {
		fmt.Fprintln(os.Stderr, "not implemented yet")
		os.Exit(exitUsageError)
	}
	return nil
}
