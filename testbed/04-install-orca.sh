#!/usr/bin/env bash
# Installs ORCA from its published OCI Helm chart (ORCA_SOURCE=chart, default)
# or from this checkout (ORCA_SOURCE=local).
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
source ./lib.sh
require_context

if [ "$ORCA_SOURCE" = local ]; then
  cd ..
  log "Installing orca from the local tree into $ORCA_NAMESPACE ..."
  # Helm never upgrades charts/orca/crds, so apply the CRDs directly.
  kubectl --context "$KIND_CONTEXT" apply --server-side --force-conflicts -k config/crd
  docker build -t orca:e2e .
  kind load docker-image orca:e2e --name "$CLUSTER_NAME"
  helm upgrade --install orca charts/orca --kube-context "$KIND_CONTEXT" \
    -n "$ORCA_NAMESPACE" --create-namespace \
    --set image.repository=orca --set image.tag=e2e --set image.pullPolicy=Never \
    --set gateway.image="${ORCA_GATEWAY_IMAGE:-registry.k8s.io/pause:3.10}" \
    --set gateway.readinessProbe="$([ -n "${ORCA_GATEWAY_IMAGE:-}" ] && echo true || echo false)"  # the pause image has no /gateway
  # Same tag on rebuild: restart so the new image is picked up.
  kubectl --context "$KIND_CONTEXT" -n "$ORCA_NAMESPACE" rollout restart deployment/orca
  kubectl --context "$KIND_CONTEXT" -n "$ORCA_NAMESPACE" rollout status deployment/orca --timeout=180s
elif helm --kube-context "$KIND_CONTEXT" status orca -n "$ORCA_NAMESPACE" &>/dev/null; then
  log "orca release already present in $ORCA_NAMESPACE, skipping install."
else
  log "Installing orca $ORCA_CHART_VERSION into $ORCA_NAMESPACE ..."
  helm --kube-context "$KIND_CONTEXT" install orca \
    "oci://ghcr.io/pedromartinssouza/charts/orca" \
    --version "$ORCA_CHART_VERSION" \
    --namespace "$ORCA_NAMESPACE" \
    --create-namespace
fi

kubectl --context "$KIND_CONTEXT" wait --for=condition=Available deployment/orca -n "$ORCA_NAMESPACE" --timeout=180s
kubectl --context "$KIND_CONTEXT" get pods -n "$ORCA_NAMESPACE"
