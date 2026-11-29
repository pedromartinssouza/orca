# ORCA e2e console: design

Status: agreed design (brainstorm of 2026-11-29).

## Intent

Helena needs confidence, now, that the ORCA side of the dApp lifecycle (PR #10, merged as a05e300) behaves as designed in `docs/design/dapp-lifecycle.md`, before the real Gateway RAN Function is built on top of it. This is a development tool, not dissertation evidence.

She wants a screen where she triggers the actions herself (create a dApp, simulate the Gateway confirming, delete) and watches every affected object change. She also wants an automatic mode that runs a fixed set of scenarios and shows pass/fail per check.

## Goals

- One local web page showing, live, everything the lifecycle touches: DappManifests (conditions, `dappId`, `nodeName`), DappInventories (spec and status), Gateway Deployments/pods, token Secrets, HelmReleases, dApp pods.
- Manual actions from the page: create a DappManifest on a chosen node, update it (triggers token rotation), delete it, and act as the Gateway on a node (mark Registered, mark Advertised, withdraw = remove the status entry).
- A "Gateway auto" toggle per node: when on, the simulated Gateway answers like a well-behaved Gateway (registers and advertises new entries, removes status entries whose spec entry is gone).
- A "Run scenarios" button that runs the 8 scenarios below in order against the live cluster and shows each check as pass/fail with the observed value on failure.
- The same scenarios runnable headless from the terminal, with a non-zero exit code on failure.

## Non-goals

- The real Gateway, E3, or the Near-RT RIC. The Gateway side is simulated by status writes.
- Shipping the console in the ORCA image or chart. It is a dev tool under `hack/`.
- Replacing the envtest suite (`make test`) or the kubebuilder `test/e2e` scaffold.
- Authentication on the console. It binds to 127.0.0.1 only.
- Fixing ORCA. If a scenario shows ORCA diverging from `docs/design/dapp-lifecycle.md`, the console reports it; each fix is decided afterwards as its own step, with its envtest and its own PR.

## Anti-goals

- A green screen that does not reflect the cluster. Every check reads the real API objects; the console never caches its own idea of the state.
- The simulated Gateway writing with admin rights. Its writes must go through the `orca-gateway` ServiceAccount, so a missing RBAC rule shows up as a failure instead of being hidden.
- Touching the ocudu-sandbox or other clusters. The console refuses to run unless the current context is the dedicated cluster.

## Constraints

- Host: 15 GB RAM. `multi-node-cluster` was stopped (containers stopped, not deleted) on 2026-11-29 with Helena's OK, leaving about 6 GB free next to the ocudu-sandbox.
- No new Go dependencies: `client-go` v0.33, `controller-runtime` v0.21 and the Flux APIs are already in `go.mod`.
- The Gateway image is a placeholder (`registry.k8s.io/pause:3.10`), as in the 2026-11-24 live test.
- The dApp chart is the sample chart of `validation/dapp-sample.yaml` (`oci://ghcr.io/pedromartinssouza/charts`, `dapp-sample-app` 0.1.0). It does not mount the token; the check is that the HelmRelease value `orca.e3TokenSecret` names the current Secret.
- Flux needs internet to pull the podinfo chart.

## Approaches

- **A (picked): small Go web console in the orca repo.** Reuses the ORCA API types and client libraries, one binary for UI and scenarios, simulated Gateway writes via impersonation of the `orca-gateway` ServiceAccount, which also tests the RBAC split.
- B: k9s/Headlamp to watch plus bash scripts for actions. Cheapest, but no buttons and no pass/fail panel.
- C: Python + Streamlit. New dependencies and a second language for no gain.

Cluster (Helena picked option 1): a dedicated Kind cluster, not the ocudu-sandbox, so tests are isolated and disposable. ORCA runs in-cluster from its Helm chart with a locally built image of `main`, so the chart and its RBAC are tested too.

## Delivery

The console is merged into `main` of `pedromartinssouza/orca`, so it can be reused against the real Gateway later (auto mode off, same scenarios). It must pass `golangci-lint` and CI like the rest of the module, and keep one small unit check for the scenario/check logic that runs without a cluster.

## Design

### Layout

```
hack/console/
  main.go          flags, HTTP server, -run-scenarios headless mode
  state.go         snapshot of all watched objects as JSON
  actions.go       create/update/delete DappManifest, simulated Gateway writes
  scenarios.go     the 8 scenarios as ordered steps with checks
  index.html       single page, embedded with go:embed, plain JS, no build step
  cluster-up.sh    create Kind cluster, install Flux, build+load ORCA, helm install
  cluster-down.sh  delete the Kind cluster
```

### Cluster

- Kind cluster `orca-e2e`: 1 control plane + 2 workers (scenario 6 needs two nodes).
- Flux: `flux install --components=source-controller,helm-controller` (same as the sandbox).
- ORCA: `docker build`, `kind load docker-image`, `helm install orca charts/orca -n orca-system` with the local image tag and `gateway.image=registry.k8s.io/pause:3.10`.
- `cluster-up.sh` is idempotent, `cluster-down.sh` deletes the cluster. `cluster-up.sh` creates its own 3-node Kind cluster (testbed's `01` builds a 4-node tainted topology) but reuses `testbed/03-install-fluxcd.sh` and `testbed/04-install-orca.sh` with `CLUSTER_NAME=orca-e2e`. `04` gains `ORCA_SOURCE=local` to install from the local tree instead of the published chart (Helena, 2026-11-29), so the ocudu-sandbox bootstrap can reuse it later.
- The Gateway Deployment has no readiness probe, so the `pause` image becomes Ready and `GatewayReady` can turn True.

### Server

- `go run ./hack/console` serves on `127.0.0.1:8090`. It refuses to start if the kube context is not `kind-orca-e2e`.
- `GET /api/state` returns a snapshot: DappManifests (all namespaces), DappInventories, Deployments and pods in `orca-system`, Secrets with the ORCA managed-by label, HelmReleases, pods in the dApp namespaces, and recent Events for these objects. The page polls it every second. Polling instead of watches: simpler, and 1 s is enough for a human.
- `POST /api/...` endpoints for each action. Errors from the API server are returned as-is and shown on the page.
- Simulated Gateway writes use a second client (the `orca-gateway` role only has get/patch on `dappinventories/status`, so every write, removals included, is a patch carrying the `resourceVersion`) built from the same kubeconfig with `Impersonate: system:serviceaccount:orca-system:orca-gateway`.
- Gateway auto mode runs a loop in the server, per node, using the same impersonated client.

### Page

One page, three columns: nodes (each with its Gateway pod, inventory spec and status side by side, and the Gateway buttons), dApps (each DappManifest with its conditions as colored badges, `dappId`, Secret name, HelmRelease and pod state), and an event log. A "Scenarios" panel lists the 8 scenarios with a Run button and a pass/fail line per check.

### Scenarios

Each scenario sets up its own DappManifests with unique names in namespace `e2e`, waits with a timeout per check (default 120 s, Flux install included), and cleans up at the end, including when a check fails. The simulated Gateway is driven explicitly by each scenario (auto mode off).

1. **Create.** Gateway Deployment on the node, `GatewayReady=True`, inventory entry with ID in 1..100, token Secret whose hash matches `tokenHash`, HelmRelease with `orca.e3TokenSecret` = that Secret, dApp pod Running on the node.
2. **Gateway confirms.** Status `registered` then `advertised`: `Registered=True`, then `Advertised=True`, then `Ready=True`.
3. **Delete waits for withdraw.** After delete: spec entry gone, `Ready=False/WaitingForWithdraw`, dApp pod still Running. After the Gateway removes its status entry: DappManifest, Secret, HelmRelease, inventory and Gateway Deployment gone.
4. **Two dApps on one node.** Distinct IDs, one Gateway Deployment. Deleting one leaves the other `Ready=True` and the Gateway running.
5. **Update rotates the token.** Change the DappManifest spec (add a toleration, which bumps `metadata.generation`; no second chart version is needed): entry `generation` +1, new `tokenHash`, new Secret name, old Secret pruned, HelmRelease points to the new Secret, `dappId` unchanged.
6. **Two nodes.** One inventory and one Gateway per node, each Gateway on its own node.
7. **No ID reuse.** dApp A (ID x) deleted but its status entry kept; a new dApp B on the same node does not get x. After the status entry is removed, the next new dApp gets x (`allocateDappID` always picks the lowest free ID).
8. **Dead Gateway blocks delete.** The Gateway never confirms withdrawal: after delete, the DappManifest stays with `WaitingForWithdraw` for the whole timeout window (known limitation, shown as "expected: blocked"). Cleanup then removes the status entry.

Plus one check across all scenarios: a write by the simulated Gateway to the inventory `spec` is rejected (403), confirming the RBAC split.

### Headless

`go run ./hack/console -run-scenarios` runs the same code, prints one line per check, and exits 1 on any failure.

## Left to the builder

- Exact JSON shape of `/api/state` and the page styling (keep it plain).
- Timeouts per check, as long as Flux install fits.
- Whether to also add a `make console` target.
