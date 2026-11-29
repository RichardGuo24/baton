#!/usr/bin/env bash
# The chaos test without Kubernetes: the same images, agents and invariant check as
# scripts/k8s_chaos.sh, on a plain Docker network, with `docker kill` (SIGKILL) as the chaos.
#
#   scripts/docker_chaos.sh [AGENTS] [DURATION_S]     defaults: 12 agents, 60 s
#
# The server runs as container baton-0 on a named volume (its "PersistentVolume"): after each
# kill it is started again on the same log. Agents share a named volume for their ledgers, which
# on one Docker host is the equivalent of the kind node's hostPath.
set -euo pipefail
AGENTS=${1:-12}
DURATION=${2:-60}
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NET=baton-chaos
LEASE_MS=3000

cleanup() {
    docker rm -f baton-0 $(docker ps -aq --filter name=baton-agent-) >/dev/null 2>&1 || true
    docker volume rm -f baton-chaos-data baton-chaos-ledger >/dev/null 2>&1 || true
    docker network rm $NET >/dev/null 2>&1 || true
}
cleanup
trap cleanup EXIT

docker build -q -t baton-server:dev -f "$REPO/deploy/server.Dockerfile" "$REPO" >/dev/null
docker build -q -t baton-tools:dev -f "$REPO/deploy/tools.Dockerfile" "$REPO" >/dev/null
docker network create $NET >/dev/null

start_server() {
    docker start baton-0 >/dev/null 2>&1 || docker run -d --name baton-0 --network $NET \
        -v baton-chaos-data:/data baton-server:dev --lease-ms $LEASE_MS >/dev/null
}
start_agent() {  # restart policy: an agent that crashes on purpose comes back as a new agent id
    docker start "baton-agent-$1" >/dev/null 2>&1 || docker run -d --name "baton-agent-$1" \
        --network $NET --restart=on-failure -v baton-chaos-ledger:/ledger \
        -e BATON_HOST=baton-0 -e HEARTBEAT_S=1 -e LEDGER_DIR=/ledger baton-tools:dev >/dev/null
}

start_server
for i in $(seq 1 "$AGENTS"); do start_agent "$i"; done
echo "== chaos: $AGENTS agents, ${DURATION}s"
server_kills=0; agent_kills=0
end=$((SECONDS + DURATION))
while (( SECONDS < end )); do
    sleep "$(python3 -c 'import random; print(round(random.expovariate(1/2), 2))')"
    if (( RANDOM % 100 < 15 )); then
        docker kill baton-0 >/dev/null 2>&1 || true
        start_server
        server_kills=$((server_kills + 1))
    else
        i=$(( RANDOM % AGENTS + 1 ))
        docker kill "baton-agent-$i" >/dev/null 2>&1 || true
        start_agent "$i"
        agent_kills=$((agent_kills + 1))
    fi
done
echo "killed the server $server_kills times and agents $agent_kills times"

echo "== stop the agents"
start_server  # make sure it is up for the check
docker rm -f $(docker ps -aq --filter name=baton-agent-) >/dev/null
sleep 1

echo "== invariant check"
if ! docker run --rm --network $NET -v baton-chaos-ledger:/ledger:ro -e BATON_HOST=baton-0 \
    -e LEDGER_DIR=/ledger -e LEASE_MS=$LEASE_MS baton-tools:dev python3 invariant_check.py; then
    # Keep the evidence: the ledgers and the server's log, copied out before cleanup removes them.
    KEEP=$(mktemp -d "${TMPDIR:-/tmp}/baton-docker-chaos.XXXXXX")
    docker run --rm -v baton-chaos-ledger:/ledger:ro -v baton-chaos-data:/data:ro -v "$KEEP:/out" \
        ubuntu:24.04 sh -c 'cp -r /ledger /out/ledger && cp /data/baton.wal /out/'
    echo "ledgers and baton.wal kept in $KEEP"
    exit 1
fi
