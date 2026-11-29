package main

import (
	"context"
	"errors"
	"fmt"
	"slices"
	"time"

	apierrors "k8s.io/apimachinery/pkg/api/errors"
	"sigs.k8s.io/controller-runtime/pkg/client"

	cachev1alpha1 "github.com/pedromartinssouza/orca/api/v1alpha1"
)

const (
	pollInterval   = 500 * time.Millisecond
	checkTimeout   = 120 * time.Second // Flux pulls the chart from ghcr.io
	cleanupTimeout = 120 * time.Second
	actTimeout     = 30 * time.Second
)

// Check statuses.
const (
	statusPass    = "pass"
	statusFail    = "fail"
	statusBlocked = "expected-blocked"
)

// errBusy is returned when a scenario run is already in progress.
var errBusy = errors.New("a scenario run is already in progress")

// CheckResult is the outcome of one check of one scenario.
type CheckResult struct {
	Scenario, Check string
	Status          string // statusPass, statusFail or statusBlocked
	Detail          string
	Elapsed         time.Duration
}

// Scenario is one independent lifecycle scenario.
type Scenario struct {
	Name        string // s1, s2, ...
	Description string // one line
	Run         func(ctx context.Context, t *T)
}

// abort unwinds a scenario after a failed check.
type abort struct{}

// T is the handle a scenario uses to check state and register cleanups.
type T struct {
	c        *Console
	ctx      context.Context
	scenario string
	report   func(CheckResult)
	cleanups []func(ctx context.Context)
	nodes    map[string]bool
	dirty    bool // a cleanup step failed
}

func (t *T) record(check, status, detail string, since time.Time) {
	t.report(CheckResult{Scenario: t.scenario, Check: check, Status: status, Detail: detail,
		Elapsed: time.Since(since).Round(time.Millisecond)})
}

// poll runs cond every pollInterval until it is ok, or timeout or ctx ends. A cond error counts as
// "not yet" and is shown as the detail. It returns the last observed detail.
func poll(ctx context.Context, timeout time.Duration,
	cond func(ctx context.Context) (bool, string, error)) (bool, string) {
	ctx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()
	detail := ""
	for {
		ok, d, err := cond(ctx)
		if err != nil {
			d = "error: " + err.Error()
		}
		if d != "" || err != nil {
			detail = d
		}
		if err == nil && ok {
			return true, d
		}
		select {
		case <-ctx.Done():
			return false, detail
		case <-time.After(pollInterval):
		}
	}
}

// Check polls cond until it holds or timeout. It records one result. On failure it stops the scenario.
//
//nolint:unparam // the bool is part of the specified API
func (t *T) Check(name string, timeout time.Duration, cond func(ctx context.Context) (bool, string, error)) bool {
	start := time.Now()
	ok, detail := poll(t.ctx, timeout, cond)
	if !ok {
		t.record(name, statusFail, detail, start)
		panic(abort{})
	}
	t.record(name, statusPass, detail, start)
	return true
}

// Hold requires cond to stay true for d; it fails at the first observation where it is false.
// passStatus is recorded when it held.
func (t *T) Hold(name string, d time.Duration, passStatus string,
	cond func(ctx context.Context) (bool, string, error)) {
	start := time.Now()
	detail := ""
	for time.Since(start) < d {
		ok, det, err := cond(t.ctx)
		if err != nil {
			det = "error: " + err.Error()
		}
		detail = det
		if err != nil || !ok {
			t.record(name, statusFail, det, start)
			panic(abort{})
		}
		select {
		case <-t.ctx.Done():
			t.record(name, statusFail, "context done", start)
			panic(abort{})
		case <-time.After(pollInterval):
		}
	}
	t.record(name, passStatus, detail, start)
}

// Act runs fn until it succeeds (30 s at most) as one check.
func (t *T) Act(name string, fn func(ctx context.Context) error) {
	t.Check(name, actTimeout, func(ctx context.Context) (bool, string, error) { return true, "", fn(ctx) })
}

// Cleanup registers f to run after the scenario, last registered first, also after a failure.
func (t *T) Cleanup(f func(ctx context.Context)) { t.cleanups = append(t.cleanups, f) }

func (t *T) runCleanups() {
	// The run context may be canceled; cleanup still has to leave the cluster clean.
	ctx := context.WithoutCancel(t.ctx)
	for _, f := range slices.Backward(t.cleanups) {
		f(ctx)
	}
	t.cleanups = nil
}

// cleanupFail records a failed cleanup step (not a check, so it never aborts).
func (t *T) cleanupFail(what, detail string) {
	t.dirty = true
	t.record("cleanup "+what, statusFail, detail, time.Now())
}

func (t *T) runScenario(s Scenario) {
	defer t.runCleanups()
	defer func() {
		if r := recover(); r != nil {
			if _, ok := r.(abort); !ok {
				t.record("panic", statusFail, fmt.Sprint(r), time.Now())
			}
		}
	}()
	s.Run(t.ctx, t)
}

func (c *Console) acquire() error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.running {
		return errBusy
	}
	c.running, c.results, c.runErr = true, nil, ""
	return nil
}

func (c *Console) release() {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.running = false
}

func (c *Console) addResult(r CheckResult) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.results = append(c.results, r)
}

// precheck refuses to run on a cluster that already holds dApps or inventories.
func (c *Console) precheck(ctx context.Context) error {
	var dapps cachev1alpha1.DappManifestList
	var invs cachev1alpha1.DappInventoryList
	if err := c.Admin.List(ctx, &dapps, client.InNamespace(dappNamespace)); err != nil {
		return err
	}
	if err := c.Admin.List(ctx, &invs); err != nil {
		return err
	}
	if len(dapps.Items) > 0 || len(invs.Items) > 0 {
		return fmt.Errorf("cluster not empty: %d DappManifests in %s, %d DappInventories; delete them first",
			len(dapps.Items), dappNamespace, len(invs.Items))
	}
	return nil
}

// pickScenarios returns all when only is empty, else the named scenarios in the given order.
// An unknown name is a badInput error.
func pickScenarios(all []Scenario, only []string) ([]Scenario, error) {
	if len(only) == 0 {
		return all, nil
	}
	out := make([]Scenario, 0, len(only))
	for _, n := range only {
		i := slices.IndexFunc(all, func(s Scenario) bool { return s.Name == n })
		if i < 0 {
			return nil, badInput("unknown scenario " + n)
		}
		out = append(out, all[i])
	}
	return out, nil
}

func (c *Console) isRunning() bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.running
}

// run executes the selected scenarios sequentially. The caller holds the run lock.
func (c *Console) run(ctx context.Context, only []string, report func(CheckResult)) error {
	selected, err := pickScenarios(c.Scenarios, only)
	if err != nil {
		return err
	}
	if err := c.precheck(ctx); err != nil {
		return err
	}
	prev := c.autoState()
	for n := range prev {
		c.SetAuto(n, false)
	}
	defer func() {
		for n, on := range prev {
			c.SetAuto(n, on)
		}
	}()
	rep := func(r CheckResult) {
		c.addResult(r)
		if report != nil {
			report(r)
		}
	}
	for _, s := range selected {
		if ctx.Err() != nil {
			break
		}
		t := &T{c: c, ctx: ctx, scenario: s.Name, report: rep, nodes: map[string]bool{}}
		t.runScenario(s)
		if t.dirty {
			if err := c.precheck(context.WithoutCancel(ctx)); err != nil {
				t.record("run aborted", statusFail,
					"cluster not clean after "+s.Name+" cleanup: "+err.Error(), time.Now())
				break
			}
		}
	}
	return nil
}

// RunScenarios runs c.Scenarios (all, or those named in only) one after the other.
func (c *Console) RunScenarios(ctx context.Context, only []string, report func(CheckResult)) error {
	if err := c.acquire(); err != nil {
		return err
	}
	defer c.release()
	return c.run(ctx, only, report)
}

// startRun begins a background run for the page.
func (c *Console) startRun(only []string) error {
	if _, err := pickScenarios(c.Scenarios, only); err != nil {
		return err
	}
	if err := c.acquire(); err != nil {
		return err
	}
	go func() {
		defer c.release()
		if err := c.run(context.Background(), only, nil); err != nil {
			c.mu.Lock()
			c.runErr = err.Error()
			c.mu.Unlock()
		}
	}()
	return nil
}

// scenarioState is the GET /api/scenarios body.
type scenarioState struct {
	Scenarios []scenarioInfo
	Results   []CheckResult
	Running   bool
	Error     string
}

type scenarioInfo struct{ Name, Description string }

func (c *Console) scenarioState() scenarioState {
	c.mu.Lock()
	defer c.mu.Unlock()
	list := make([]scenarioInfo, 0, len(c.Scenarios))
	for _, s := range c.Scenarios {
		list = append(list, scenarioInfo{s.Name, s.Description})
	}
	return scenarioState{Scenarios: list, Results: slices.Clone(c.results), Running: c.running, Error: c.runErr}
}

// ignoreNotFound turns a NotFound error into nil.
func ignoreNotFound(err error) error {
	if apierrors.IsNotFound(err) {
		return nil
	}
	return err
}
