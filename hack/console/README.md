# ORCA e2e console

A Go program (`main` package) that drives ORCA's dApp lifecycle on a dedicated Kind cluster (`kind-orca-e2e`), simulates the per-node Gateway, and runs 8 scripted scenarios. It serves a local web page for interactive use and can also run the scenarios headless.

## Quick start

1. Install the prerequisites: docker, kind, kubectl, helm, flux, go.
2. Create the cluster (idempotent: Kind with 1 control-plane and 2 workers, FluxCD, a local ORCA build, namespace `e2e`):
   ```bash
   hack/console/cluster-up.sh
   ```
   It reuses the `testbed/` install scripts; their environment variables are documented in [`testbed/README.md`](../../testbed/README.md).
3. Start the console and open http://127.0.0.1:8090 (`-addr` changes the port, loopback only):
   ```bash
   go run ./hack/console
   ```
4. In the page, use "Run all" in the Scenarios section, or the "Run" button of a single scenario. Create dApps and play the Gateway by hand in the Nodes and dApps sections.
5. Headless, all scenarios (exit code 1 on any FAIL):
   ```bash
   go run ./hack/console -run-scenarios
   ```
6. Headless, one or more scenarios, in the order given (unknown name: exit code 2):
   ```bash
   go run ./hack/console -run-scenarios -scenario s3
   go run ./hack/console -run-scenarios -scenario s1,s3
   ```
7. List the scenarios:
   ```bash
   go run ./hack/console -list-scenarios
   ```
8. When done, delete the cluster: `hack/console/cluster-down.sh`.

Before a headless run, stop the page console or turn every Auto switch off: a separate process cannot see the page console's auto mode. During a run the console turns Auto off and locks the Gateway controls in the page.

### Reading the results

- PASS: the check held.
- FAIL: the check did not hold within its timeout. The scenario stops, its cleanup runs, and the next scenario starts.
- BLOCKED: expected behavior, not a failure (s8: deletion must stay blocked without a withdraw).

### Resetting a dirty cluster

A run refuses to start unless the cluster is empty. After an interrupted run, delete the DappManifests, then clear each inventory's status so the Gateway "withdraws" and ORCA can finish the deletion:

```bash
kubectl --context kind-orca-e2e -n e2e delete dappmanifests --all --wait=false
for inv in $(kubectl --context kind-orca-e2e get dappinventories -o name); do
  kubectl --context kind-orca-e2e patch "$inv" --subresource=status --type=merge -p '{"status":{"entries":[]}}'
done
```

## Gateway simulation

The console plays the Gateway of each node. Its writes go through an impersonated `system:serviceaccount:orca-system:orca-gateway`, so the RBAC split between ORCA and the Gateway is tested too. The server accepts only loopback Host headers and refuses cross-site writes.

## Scenarios

| Name | What it checks | Expected |
|---|---|---|
| s1 | create: a DappManifest gets an inventory entry with an ID in 1..100 | PASS |
| s2 | gateway confirms: Register and Advertise, `status.dappId` matches the inventory ID | PASS |
| s3 | delete waits for withdraw: deletion is held until the Gateway withdraws | PASS |
| s4 | two dApps on one node: distinct IDs | PASS |
| s5 | update rotates token: an update bumps the generation and tokenHash, swaps the Secret, keeps `status.dappId` | PASS |
| s6 | two nodes: a dApp and a Gateway Deployment per worker node, each pod on its own node | PASS |
| s7 | no ID reuse: a live ID is not reused, a freed ID is | PASS |
| s8 | dead Gateway blocks delete: with no withdraw, deletion stays blocked | BLOCKED |
