#!/usr/bin/env bash
# Idempotent: bring up (or refresh) the dedicated Kind cluster for the e2e console.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."

if ! kind get clusters | grep -qx orca-e2e; then
  kind create cluster --name orca-e2e --config - <<CFG
kind: Cluster
apiVersion: kind.x-k8s.io/v1alpha4
nodes:
  - role: control-plane
  - role: worker
  - role: worker
CFG
fi

CLUSTER_NAME=orca-e2e FLUX_COMPONENTS=source-controller,helm-controller testbed/03-install-fluxcd.sh
CLUSTER_NAME=orca-e2e ORCA_SOURCE=local testbed/04-install-orca.sh

kubectl --context kind-orca-e2e create namespace e2e --dry-run=client -o yaml | kubectl --context kind-orca-e2e apply -f -
