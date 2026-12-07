#!/bin/sh
# Build inside the vitasdk/vitasdk container (see build.cmd), or on any host
# with VITASDK set.  Output: build/ReiPanVita.vpk
set -e
cd "$(dirname "$0")/.."
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)" "$@"
