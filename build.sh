#!/bin/bash
set -eu
if [ "$#" -ne 1 ]; then
    echo "Usage: $0 EMBEDDER_HEADER_DIR" >&2
    exit 2
fi
include=$(realpath "$1")
cd "$(dirname "$0")"
cmake -B build \
    -DFLUTTER_EMBEDDER_INCLUDE_DIR="$include" \
    -DFLUTTER_WAYLAND_BUILD_HOST=OFF \
    -DFLUTTER_WAYLAND_BUILD_TESTS=ON
cmake --build build --target flutter_wayland_input clock-test input-test
ctest --test-dir build --output-on-failure
