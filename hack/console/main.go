// Command console is a local dev tool that drives ORCA's dApp lifecycle on the Kind cluster
// kind-orca-e2e and simulates the per-node Gateway by writing DappInventory status.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"net/http"
	"os"
	"os/signal"
	"strings"
	"syscall"
	"time"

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
	e2eContext  = "kind-orca-e2e"
	gatewayUser = "system:serviceaccount:orca-system:orca-gateway"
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
	runScenarios := flag.Bool("run-scenarios", false, "run scenarios headless (all, or those in -scenario) and exit")
	only := flag.String("scenario", "", "with -run-scenarios: comma-separated names, run in order (default all)")
	list := flag.Bool("list-scenarios", false, "print the scenarios and exit")
	flag.Parse()

	scenarios := LifecycleScenarios()
	if *list {
		for _, s := range scenarios {
			fmt.Printf("%-3s %s\n", s.Name, s.Description)
		}
		return
	}
	names := splitNames(*only)
	if _, err := pickScenarios(scenarios, names); err != nil {
		usage(err)
	}
	if len(names) > 0 && !*runScenarios {
		usage(errors.New("-scenario needs -run-scenarios"))
	}
	if !loopbackHost(*addr) {
		usage(fmt.Errorf("-addr %q is not loopback: the console has no authentication", *addr))
	}

	if err := run(*addr, *runScenarios, names); err != nil {
		fmt.Fprintln(os.Stderr, "console:", err)
		os.Exit(1)
	}
}

func usage(err error) {
	fmt.Fprintln(os.Stderr, "console:", err)
	os.Exit(2)
}

// splitNames splits a comma-separated list, dropping blanks.
func splitNames(s string) []string {
	var out []string
	for _, n := range strings.Split(s, ",") {
		if n = strings.TrimSpace(n); n != "" {
			out = append(out, n)
		}
	}
	return out
}

func run(addr string, runScenarios bool, only []string) error {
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
	c := &Console{Admin: admin, Gateway: gw, Clientset: cs, Scenarios: LifecycleScenarios()}

	if runScenarios {
		return runHeadless(c, only)
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	go c.runAuto(ctx)
	srv := &http.Server{Addr: addr, Handler: c.Handler(), ReadHeaderTimeout: 5 * time.Second}
	go func() {
		<-ctx.Done()
		_ = srv.Close()
	}()
	fmt.Fprintln(os.Stderr, "console listening on http://"+addr)
	if err := srv.ListenAndServe(); !errors.Is(err, http.ErrServerClosed) {
		return err
	}
	return nil
}

var statusLabel = map[string]string{statusPass: "PASS", statusFail: "FAIL", statusBlocked: "BLOCKED"}

// runHeadless runs every scenario, prints one line per check and fails if any check failed.
func runHeadless(c *Console, only []string) error {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	context.AfterFunc(ctx, stop) // restore default handling, so a second Ctrl-C kills the process
	failed := 0
	err := c.RunScenarios(ctx, only, func(r CheckResult) {
		if r.Status == statusFail {
			failed++
		}
		fmt.Printf("%-7s %s / %s  (%s) %s\n", statusLabel[r.Status], r.Scenario, r.Check, r.Elapsed, r.Detail)
	})
	if err != nil {
		return err
	}
	if failed > 0 {
		return fmt.Errorf("%d checks failed", failed)
	}
	return nil
}
