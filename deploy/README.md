# deploy

Everything needed to run Baton in containers and prove it survives chaos at scale
(docs/design.md, "Deployment").

| Path | What |
| --- | --- |
| `dev.Dockerfile` | The Linux dev image (`scripts/dev.sh`), not for deployment |
| `server.Dockerfile` | `baton-server`, Release, as a non-root user, log in `/data` |
| `tools.Dockerfile` | Python scripts: simulated agents, the chaos job, the invariant check |
| `k8s/base/stack` | Namespace, server StatefulSet + PVC + headless Service, agent Deployment |
| `k8s/base/chaos` | Chaos Job, with a Role that may only list and delete pods |
| `k8s/base/check` | Invariant-check Job |
| `k8s/kind`, `k8s/gke` | Overlays: 20 agents locally, 120 on GKE with images from Artifact Registry |
| `terraform` | A one-off GKE cluster (one zonal cluster, one node) and an Artifact Registry repository |

## The test

1. Start the server (StatefulSet `baton`, pod `baton-0`, log on its PersistentVolume) and the
   agents (`scripts/agent_sim.py`, which claim, lock, note, heartbeat, complete, release and
   sometimes crash on purpose). Each agent writes what it sent and what was acknowledged to a
   ledger file on the node.
2. The chaos job (`scripts/chaos.py`) deletes random agent pods, and the server pod about 15% of
   the time, with no grace period (SIGKILL), for two minutes.
3. The agents are scaled to 0. The check job (`scripts/invariant_check.py`) replays every ledger
   and checks the server's state against the five invariants in docs/design.md, using the same
   checks as the local `kill -9` crash test.

## Running it

Without Kubernetes, same images and checks, `docker kill` as the chaos:

```bash
scripts/docker_chaos.sh 20 120        # 20 agents, 120 s
```

Locally on kind (`brew install kind`):

```bash
scripts/k8s_chaos.sh kind
kind delete cluster --name baton      # when done
```

Once on GKE. **This creates billable resources**; check current GKE and Compute Engine pricing
first, and destroy everything afterwards:

```bash
cd deploy/terraform
terraform init
terraform apply -var project=YOUR_PROJECT
$(terraform output -raw get_credentials)
gcloud auth configure-docker us-central1-docker.pkg.dev
cd ../.. && scripts/k8s_chaos.sh gke "$(terraform -chdir=deploy/terraform output -raw registry)"
terraform -chdir=deploy/terraform destroy -var project=YOUR_PROJECT
```

The GKE images are built for amd64 from an arm64 Mac, under emulation, so the first build is slow.
