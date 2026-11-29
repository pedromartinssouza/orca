# ORCA e2e console

A Go program (`main` package) that drives ORCA's dApp lifecycle on a dedicated Kind cluster (`kind-orca-e2e`), simulates the per-node Gateway, and runs 8 scripted scenarios. It serves a local web page for interactive use and can also run the scenarios headless.

## Cluster

```bash
hack/console/cluster-up.sh     # idempotent: Kind (1 control-plane, 2 workers), FluxCD, local ORCA build, namespace e2e
hack/console/cluster-down.sh   # deletes the cluster
```

`cluster-up.sh` reuses the `testbed/` install scripts; their environment variables are documented in [`testbed/README.md`](../../testbed/README.md).

## Run

```bash
go run ./hack/console                  # page on http://127.0.0.1:8090 (-addr to change)
go run ./hack/console -run-scenarios   # headless, exits non-zero on any FAIL
```

`-run-scenarios` requires an empty cluster (it prechecks) and turns Gateway auto mode off during the run.

## Gateway simulation

The console plays the Gateway of each node. Its writes go through an impersonated `system:serviceaccount:orca-system:orca-gateway`, so the RBAC split between ORCA and the Gateway is tested too.

## Scenarios

1. create: a DappManifest gets an inventory entry with an ID in 1..100.
2. gateway confirms: Register and Advertise, `status.dappId` matches the inventory ID.
3. delete waits for withdraw: deletion is held until the Gateway withdraws.
4. two dApps on one node: distinct IDs.
5. update rotates token: an update bumps the generation and tokenHash, swaps the Secret, and keeps `status.dappId`.
6. two nodes: a dApp and a Gateway Deployment per worker node, each pod on its own node.
7. no ID reuse: a live ID is not reused; a freed ID is.
8. dead Gateway blocks delete: with no withdraw, deletion stays blocked. Reported as `BLOCKED` (expected), not `PASS`.
