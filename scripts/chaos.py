#!/usr/bin/env python3
"""Chaos for the Kubernetes test: keep deleting agent pods, and sometimes the server pod.

Runs as a Job inside the cluster (deploy/k8s/base/jobs/chaos.yaml). It talks to the Kubernetes API
directly with the pod's service-account token: standard library only, no kubectl or client
library in the image. Its Role allows exactly two things in its own namespace: list pods, delete
pods.

Pods are deleted with gracePeriodSeconds=0, so the container gets SIGKILL straight away, which is
Kubernetes' version of kill -9. The server never gets to shut down cleanly; the StatefulSet starts a
new baton-0 on the same PersistentVolume, which replays the log. Killed agents are replaced by
their Deployment with fresh agent ids.

  DURATION_S       how long to keep going (default 120)
  INTERVAL_S       mean time between kills (default 2)
  SERVER_KILL_RATE fraction of kills that hit the server (default 0.15)
"""

from __future__ import annotations

import json
import os
import random
import ssl
import sys
import time
import urllib.request

SA = "/var/run/secrets/kubernetes.io/serviceaccount"
API = "https://kubernetes.default.svc"
DURATION_S = float(os.environ.get("DURATION_S", "120"))
INTERVAL_S = float(os.environ.get("INTERVAL_S", "2"))
SERVER_KILL_RATE = float(os.environ.get("SERVER_KILL_RATE", "0.15"))


def api(method: str, path: str) -> dict:
    with open(f"{SA}/token") as f:
        token = f.read().strip()  # re-read: projected tokens rotate
    ctx = ssl.create_default_context(cafile=f"{SA}/ca.crt")
    req = urllib.request.Request(API + path, method=method,
                                 headers={"Authorization": f"Bearer {token}"})
    with urllib.request.urlopen(req, context=ctx, timeout=10) as resp:
        return json.loads(resp.read() or b"{}")


def running_pods(ns: str, selector: str) -> list[str]:
    items = api("GET", f"/api/v1/namespaces/{ns}/pods?labelSelector={selector}")["items"]
    return [p["metadata"]["name"] for p in items
            if p["status"].get("phase") == "Running" and not p["metadata"].get("deletionTimestamp")]


def kill(ns: str, name: str) -> None:
    api("DELETE", f"/api/v1/namespaces/{ns}/pods/{name}?gracePeriodSeconds=0")


def main() -> int:
    with open(f"{SA}/namespace") as f:
        ns = f.read().strip()
    rng = random.Random()
    end = time.monotonic() + DURATION_S
    killed = {"server": 0, "agent": 0}
    print(f"chaos: {DURATION_S:.0f} s, a kill every ~{INTERVAL_S} s, "
          f"{SERVER_KILL_RATE:.0%} of them the server", flush=True)
    while time.monotonic() < end:
        time.sleep(rng.expovariate(1 / INTERVAL_S))
        try:
            if rng.random() < SERVER_KILL_RATE and running_pods(ns, "app=baton-server"):
                kill(ns, "baton-0")
                killed["server"] += 1
                print(f"{time.strftime('%H:%M:%S')} killed baton-0", flush=True)
            else:
                agents = running_pods(ns, "app=baton-agent")
                if agents:
                    victim = rng.choice(agents)
                    kill(ns, victim)
                    killed["agent"] += 1
                    print(f"{time.strftime('%H:%M:%S')} killed {victim}", flush=True)
        except Exception as e:  # keep going: a pod may vanish between list and delete
            print(f"chaos: {e!r}", flush=True)
    print(f"chaos done: killed the server {killed['server']} times and agents "
          f"{killed['agent']} times", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
