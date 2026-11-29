# Linux development image for Baton.
#
# The server uses epoll, which exists only on Linux, so on macOS we build and test inside this
# container. Docker Desktop runs a real Linux kernel in a lightweight VM it manages itself; every
# container shares that kernel, so epoll, fsync, ftruncate and kill -9 behave exactly as on a Linux
# box.
#
# Same distro as CI (ubuntu-24.04) so "passes in the container" predicts "passes in CI".
# The source is NOT copied in: scripts/dev.sh bind-mounts the repo at /baton, so edits on the Mac
# are visible immediately, and keeps the build directory in a Docker volume at /build.
#
# Build and use it through scripts/dev.sh rather than by hand.

FROM ubuntu:24.04

# System packages instead of FetchContent downloads: CMakeLists.txt prefers these when present,
# so a fresh build does not need network access.
#   build-essential  gcc/g++ 13 and make
#   cmake            3.28 (we need 3.20+)
#   nlohmann-json3-dev, libgtest-dev  the two C++ dependencies
#   python3          smoke test, end-to-end tests, and later the crash test and load generator
#   gdb, strace      for when something goes wrong at the syscall level
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential cmake nlohmann-json3-dev libgtest-dev python3 gdb strace \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /baton
