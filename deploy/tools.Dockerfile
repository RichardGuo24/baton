# Image for the simulated agents, the chaos job and the invariant check: Python scripts only.
#
#   docker build -t baton-tools:dev -f deploy/tools.Dockerfile .
#
# Same base as everything else (ubuntu:24.04) plus python3. Standard library only, so no pip.

FROM ubuntu:24.04
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends python3 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /app
COPY scripts/agent_sim.py scripts/chaos.py scripts/invariant_check.py \
     scripts/crash_test.py scripts/test_server.py ./
ENV PYTHONUNBUFFERED=1
# Each Kubernetes object picks its script with `command`; the default is a simulated agent.
CMD ["python3", "agent_sim.py"]
