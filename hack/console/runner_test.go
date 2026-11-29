package main

import (
	"context"
	"net/http"
	"reflect"
	"strings"
	"testing"
	"time"

	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

func TestRunCleansUpAfterFailure(t *testing.T) {
	c := newTestConsole(t)
	var order []string
	c.Scenarios = []Scenario{{Name: "x", Run: func(_ context.Context, st *T) {
		st.Cleanup(func(context.Context) { order = append(order, "first") })
		st.Cleanup(func(context.Context) { order = append(order, "second") })
		st.Check("never", time.Second, func(context.Context) (bool, string, error) { return false, "last detail", nil })
		st.Check("unreached", time.Second, func(context.Context) (bool, string, error) { return true, "", nil })
	}}}
	var got []CheckResult
	if err := c.RunScenarios(context.Background(), nil, func(r CheckResult) { got = append(got, r) }); err != nil {
		t.Fatal(err)
	}
	if len(got) != 1 || got[0].Status != statusFail || got[0].Check != "never" || got[0].Detail != "last detail" {
		t.Fatalf("results: %+v", got)
	}
	if !reflect.DeepEqual(order, []string{"second", "first"}) {
		t.Fatalf("cleanup order: %v", order)
	}
}

func TestRunScenariosRejectsConcurrentRun(t *testing.T) {
	c := newTestConsole(t)
	started, release := make(chan struct{}), make(chan struct{})
	c.Scenarios = []Scenario{{Name: "block", Run: func(context.Context, *T) {
		close(started)
		<-release
	}}}
	done := make(chan error)
	go func() { done <- c.RunScenarios(context.Background(), nil, nil) }()
	<-started
	if err := c.RunScenarios(context.Background(), nil, nil); err != errBusy {
		t.Fatalf("want errBusy, got %v", err)
	}
	if rr := do(c.Handler(), http.MethodPost, "/api/scenarios/run", ""); rr.Code != http.StatusConflict {
		t.Fatalf("code %d", rr.Code)
	}
	close(release)
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}

func TestRunAbortsWhenCleanupLeavesDirtyCluster(t *testing.T) {
	c := newTestConsole(t)
	ran2 := false
	c.Scenarios = []Scenario{
		{Name: "one", Run: func(_ context.Context, st *T) {
			st.Cleanup(func(ctx context.Context) {
				inv := &cachev1alpha1.DappInventory{ObjectMeta: metav1.ObjectMeta{Name: "leftover"}}
				if err := c.Admin.Create(ctx, inv); err != nil {
					t.Error(err)
				}
				st.cleanupFail("leftover", "stuck")
			})
		}},
		{Name: "two", Run: func(context.Context, *T) { ran2 = true }},
	}
	var got []CheckResult
	if err := c.RunScenarios(context.Background(), nil, func(r CheckResult) { got = append(got, r) }); err != nil {
		t.Fatal(err)
	}
	if ran2 {
		t.Fatal("second scenario ran on a dirty cluster")
	}
	last := got[len(got)-1]
	if last.Check != "run aborted" || last.Status != statusFail || !strings.Contains(last.Detail, "not clean after one") {
		t.Fatalf("results: %+v", got)
	}
}
