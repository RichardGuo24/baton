#!/usr/bin/env bash
# The Kubernetes chaos test, end to end (docs/design.md, "Deployment").
#
#   scripts/k8s_chaos.sh kind              local kind cluster (needs kind, kubectl, docker)
#   scripts/k8s_chaos.sh gke REGISTRY      an existing GKE cluster from deploy/terraform, with
#                                          kubectl already pointed at it; REGISTRY is the
#                                          terraform output "registry"
#
# Steps:
#   1. (kind) create the cluster if needed; build both images; load or push them
#   2. start from a clean slate: delete the namespace (and with it the PVC) and the agents' ledger
#   3. apply the stack (server StatefulSet + PVC + headless Service, agent Deployment); wait
#   4. run the chaos job to completion (kills agents and the server for DURATION_S)
#   5. wait for the server to be ready, then scale the agents to 0 and wait until they are gone
#   6. run the invariant check job; print its log; exit with its result
#
# Nothing is deleted at the end, so you can look around. Clean up with:
#   kind delete cluster --name baton            (kind)
#   kubectl delete namespace baton              (gke; then terraform destroy)
set -euo pipefail
ENV=${1:-kind}
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
K8S="$REPO/deploy/k8s/$ENV"
CLUSTER=baton
NS=baton

render() {  # kustomize one part of this environment; for gke, fill in the registry
    if [[ "$ENV" == gke ]]; then
        kubectl kustomize "$K8S/$1" | sed "s|REGISTRY/|$REGISTRY/|g"
    else
        kubectl kustomize "$K8S/$1"
    fi
}

case "$ENV" in
    kind)
        command -v kind >/dev/null || { echo "kind is not installed (brew install kind)" >&2; exit 1; }
        if ! kind get clusters 2>/dev/null | grep -qx "$CLUSTER"; then
            kind create cluster --name "$CLUSTER" --config "$K8S/kind-config.yaml"
        fi
        kubectl config use-context "kind-$CLUSTER" >/dev/null
        docker build -q -t baton-server:dev -f "$REPO/deploy/server.Dockerfile" "$REPO"
        docker build -q -t baton-tools:dev -f "$REPO/deploy/tools.Dockerfile" "$REPO"
        kind load docker-image --name "$CLUSTER" baton-server:dev baton-tools:dev
        clear_ledger() { docker exec "$CLUSTER-control-plane" rm -rf /var/baton-ledger; }
        ;;
    gke)
        REGISTRY=${2:?usage: scripts/k8s_chaos.sh gke REGISTRY}
        # GKE nodes are amd64; build for that even from an arm64 Mac.
        for img in server tools; do
            docker build --platform linux/amd64 -t "$REGISTRY/baton-$img:dev" \
                -f "$REPO/deploy/$img.Dockerfile" "$REPO"
            docker push "$REGISTRY/baton-$img:dev"
        done
        # The ledger lives on the node's disk; clear it with a throwaway privileged pod.
        clear_ledger() {
            kubectl run baton-clear --rm -i --restart=Never --image=ubuntu:24.04 \
                --overrides='{"spec":{"containers":[{"name":"c","image":"ubuntu:24.04","command":["rm","-rf","/l/baton-ledger"],"volumeMounts":[{"name":"v","mountPath":"/l"}]}],"volumes":[{"name":"v","hostPath":{"path":"/var"}}]}}' \
                >/dev/null
        }
        ;;
    *) echo "usage: scripts/k8s_chaos.sh kind | gke REGISTRY" >&2; exit 2 ;;
esac

echo "== clean slate"
kubectl delete namespace "$NS" --ignore-not-found --wait=true
clear_ledger

echo "== stack"
render stack | kubectl apply -f -
kubectl -n "$NS" rollout status statefulset/baton --timeout=180s
kubectl -n "$NS" rollout status deployment/baton-agent --timeout=300s

echo "== chaos"
render chaos | kubectl apply -f -
kubectl -n "$NS" wait --for=condition=complete job/baton-chaos --timeout=600s
kubectl -n "$NS" logs job/baton-chaos | tail -3

echo "== stop the agents"
kubectl -n "$NS" rollout status statefulset/baton --timeout=180s
kubectl -n "$NS" scale deployment/baton-agent --replicas=0
kubectl -n "$NS" wait --for=delete pod -l app=baton-agent --timeout=120s

echo "== invariant check"
render check | kubectl apply -f -
# Wait for either outcome; `kubectl wait` can only wait for one condition, so poll.
for _ in $(seq 1 300); do
    s=$(kubectl -n "$NS" get job baton-check -o jsonpath='{.status.succeeded}{.status.failed}')
    [[ -n "$s" ]] && break
    sleep 1
done
kubectl -n "$NS" logs job/baton-check
[[ "$(kubectl -n "$NS" get job baton-check -o jsonpath='{.status.succeeded}')" == 1 ]]
