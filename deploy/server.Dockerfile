# baton-server image for Kubernetes (and any other container runtime).
#
#   docker build -t baton-server:dev -f deploy/server.Dockerfile .
#
# Two stages: build with the full toolchain, then copy only the binary into a small runtime
# image. The runtime image needs nothing but libstdc++, which ubuntu:24.04 already has.

FROM ubuntu:24.04 AS build
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential cmake nlohmann-json3-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt .
COPY server server
COPY tests tests
# Release, no sanitizers, no tests: this is the binary that runs in the cluster.
RUN cmake -S . -B /build -DCMAKE_BUILD_TYPE=Release -DBATON_SANITIZE=OFF -DBATON_BUILD_TESTS=OFF \
    && cmake --build /build -j"$(nproc)"

FROM ubuntu:24.04
COPY --from=build /build/server/baton-server /usr/local/bin/baton-server
# Not root: the server needs nothing privileged. The log lives in /data, a PersistentVolume.
RUN useradd --system --uid 10001 baton && mkdir /data && chown baton /data
USER baton
EXPOSE 7000
ENTRYPOINT ["baton-server", "--host", "0.0.0.0", "--port", "7000", "--wal", "/data/baton.wal"]
