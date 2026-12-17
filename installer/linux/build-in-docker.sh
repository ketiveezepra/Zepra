#!/bin/bash
# Builds the Linux packages in an Ubuntu 24.04 container, so that they also run on
# systems older than this one. Same steps as .github/workflows/release.yml.
# Copyright (c) 2025-2026 KetiveeAI. All rights reserved.
#
# Usage: installer/linux/build-in-docker.sh        (packages go to dist/)
#   JOBS=10      parallel compile jobs (default: half the CPU cores)
#   MEMORY=10g   memory limit of the container
#
# The build folder, build_package/, is kept, so a second run only compiles changes.

set -euo pipefail
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
JOBS="${JOBS:-$(( ($(nproc) + 1) / 2 ))}"
IMAGE=zepra-linux-build:24.04

[ -f "$ROOT_DIR/source/NXNet/CMakeLists.txt" ] || {
    echo "error: source/NXNet is empty. Run: git submodule update --init --recursive" >&2; exit 1; }

docker build --tag "$IMAGE" --file - "$ROOT_DIR/installer/linux" <<'EOF'
FROM ubuntu:24.04
COPY build-deps.txt /tmp/
RUN apt-get update \
 && grep -v '^#' /tmp/build-deps.txt | DEBIAN_FRONTEND=noninteractive xargs apt-get install -y --no-install-recommends \
 && rm -rf /var/lib/apt/lists/*
EOF

docker run --rm --init --memory "${MEMORY:-10g}" --user "$(id -u):$(id -g)" --env HOME=/tmp \
    --volume "$ROOT_DIR:/src" --workdir /src "$IMAGE" bash -euc '
        cmake -G Ninja -S . -B build_package -DCMAKE_BUILD_TYPE=Release -DUSE_NXRENDER=ON
        cmake --build build_package --parallel "$1" --target zepra_browser
        installer/linux/build-deb.sh build_package
        installer/linux/build-appimage.sh build_package
    ' build "$JOBS"
