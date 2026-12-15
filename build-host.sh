#!/bin/bash
set -eu
if [ "$#" -ne 2 ]; then
    echo "Usage: $0 EMBEDDER_HEADER_DIR /path/to/libflutter_engine.so" >&2
    exit 2
fi
include=$(realpath "$1")
engine=$(realpath "$2")
cd "$(dirname "$0")"
cmake -B build \
    -DFLUTTER_EMBEDDER_INCLUDE_DIR="$include" \
    -DFLUTTER_ENGINE_LIBRARY="$engine" \
    -DFLUTTER_WAYLAND_BUILD_HOST=ON \
    -DFLUTTER_WAYLAND_BUILD_LAUNCHER=ON \
    -DFLUTTER_WAYLAND_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
