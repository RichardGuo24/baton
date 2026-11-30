#!/usr/bin/env bash
# Build, test and run Baton inside a Linux container (see deploy/dev.Dockerfile).
#
#   scripts/dev.sh build            configure + build (Debug, ASan + UBSan, like CI)
#   scripts/dev.sh test             build, then unit, end-to-end, smoke and a short crash test
#   scripts/dev.sh crash [ARGS]     build, then the kill -9 crash test (default 100 kills)
#   scripts/dev.sh bench [ARGS]     Release build (no sanitizers), then scripts/bench.py
#   scripts/dev.sh perf [--wal]     Release build, then a perf CPU profile (scripts/profile.sh)
#   scripts/dev.sh demo [ARGS]      Release build, then the live dashboard on http://localhost:8080
#   scripts/dev.sh server [ARGS]    run baton-server on port 7000, reachable from the Mac
#   scripts/dev.sh shell            interactive shell in the container
#   scripts/dev.sh clean            delete the build volume (next build starts from scratch)
#
# Layout inside the container:
#   /baton   the repo, bind-mounted from the Mac (edits show up immediately)
#   /build   the build directory (Debug + sanitizers), in a named Docker volume
#   /build-release   a separate Release build for benchmarks, in its own volume
#
# Why the build directory is a volume and not ./build in the repo: the Mac has its own ./build
# (library + unit tests only), and mixing Linux and macOS object files in one directory breaks both.
# A volume also lives on the Linux VM's own disk, which is much faster than the shared folder and
# cannot leave a half-written binary behind if the share hiccups (that happened with Multipass).

set -euo pipefail

IMAGE=baton-dev
VOLUME=baton-build
RELEASE_VOLUME=baton-build-release
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if ! docker info >/dev/null 2>&1; then
    echo "Docker is not running. Start Docker Desktop (open -a Docker) and try again." >&2
    exit 1
fi

# Build the image only if it is missing. After editing deploy/dev.Dockerfile, run
# `docker rmi baton-dev` (or `scripts/dev.sh clean`) to force a rebuild.
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    docker build -t "$IMAGE" -f "$REPO/deploy/dev.Dockerfile" "$REPO/deploy"
fi

# Run a command in a fresh container. --rm: nothing to clean up afterwards. -t only when we have a
# terminal, so the script also works when its output is piped.
run() {
    local tty=()
    [[ -t 0 && -t 1 ]] && tty=(-it)
    # The ${a[@]+"${a[@]}"} form expands an empty array to nothing; plain "${a[@]}" is an
    # "unbound variable" error under set -u in bash 3.2, which is what macOS ships.
    docker run --rm ${tty[@]+"${tty[@]}"} \
        -v "$REPO:/baton" -v "$VOLUME:/build" -v "$RELEASE_VOLUME:/build-release" \
        -w /baton ${DOCKER_ARGS[@]+"${DOCKER_ARGS[@]}"} "$IMAGE" "$@"
}
DOCKER_ARGS=()

BUILD='cmake -S /baton -B /build -DCMAKE_BUILD_TYPE=Debug -DBATON_SANITIZE=ON >/dev/null \
    && cmake --build /build -j"$(nproc)"'

# Same steps as .github/workflows/ci.yml, in the same order.
TEST="$BUILD"' \
    && ctest --test-dir /build --output-on-failure \
    && BATON_SERVER=/build/server/baton-server python3 scripts/test_server.py -v \
    && { /build/server/baton-server --host 127.0.0.1 --port 7000 --no-wal & pid=$!; \
         sleep 1; python3 scripts/smoke.py; status=$?; kill -TERM $pid; wait $pid; \
         [ $status -eq 0 ] || exit $status; } \
    && BATON_SERVER=/build/server/baton-server python3 scripts/crash_test.py --kills 10'

cmd="${1:-test}"
shift || true
case "$cmd" in
    build) run bash -c "$BUILD" ;;
    test) run bash -c "$TEST" ;;
    bench)
        # Release: optimized, no sanitizers, so the numbers measure Baton and not ASan.
        run bash -c "cmake -S /baton -B /build-release -DCMAKE_BUILD_TYPE=Release \
            -DBATON_SANITIZE=OFF -DBATON_BUILD_TESTS=OFF >/dev/null \
            && cmake --build /build-release -j\"\$(nproc)\" \
            && BATON_SERVER=/build-release/server/baton-server python3 scripts/bench.py $*"
        ;;
    demo)
        # Live dashboard (scripts/demo.py): a server, simulated agents and a web page.
        DOCKER_ARGS=(-p 8080:8080)
        run bash -c "cmake -S /baton -B /build-release -DCMAKE_BUILD_TYPE=Release \
            -DBATON_SANITIZE=OFF -DBATON_BUILD_TESTS=OFF >/dev/null \
            && cmake --build /build-release -j\"\$(nproc)\" >/dev/null \
            && exec python3 scripts/demo.py --host 0.0.0.0 \
               --server /build-release/server/baton-server $*"
        ;;
    perf)
        DOCKER_ARGS=(--privileged)  # perf_event_open needs it in Docker Desktop
        run bash -c "cmake -S /baton -B /build-release -DCMAKE_BUILD_TYPE=Release \
            -DBATON_SANITIZE=OFF -DBATON_BUILD_TESTS=OFF >/dev/null \
            && cmake --build /build-release -j\"\$(nproc)\" >/dev/null && scripts/profile.sh $*"
        ;;
    crash) run bash -c "$BUILD && BATON_SERVER=/build/server/baton-server python3 scripts/crash_test.py $*" ;;
    server)
        # Listen on 0.0.0.0 inside the container and publish port 7000, so the shim or
        # scripts/smoke.py on the Mac can connect to 127.0.0.1:7000. Defaults to --no-wal until
        # the WAL exists; pass your own flags to override.
        DOCKER_ARGS=(-p 7000:7000)
        [[ $# -eq 0 ]] && set -- --no-wal
        run bash -c "$BUILD && exec /build/server/baton-server --host 0.0.0.0 --port 7000 $*"
        ;;
    shell) run bash ;;
    clean)
        docker volume rm -f "$VOLUME" "$RELEASE_VOLUME" >/dev/null
        docker rmi -f "$IMAGE" >/dev/null 2>&1 || true
        echo "Removed the build volume and the dev image."
        ;;
    *)
        echo "usage: scripts/dev.sh [build|test|crash [ARGS]|bench [ARGS]|perf [--wal]|demo [ARGS]|server [ARGS]|shell|clean]" >&2
        exit 2
        ;;
esac
