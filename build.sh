#!/bin/bash
set -eu
if [ "$#" -ne 1 ]; then
    echo "Usage: $0 EMBEDDER_HEADER_DIR" >&2
    exit 2
fi
include=$(realpath "$1")
cd "$(dirname "$0")"
mkdir -p build
if [ -f "$include/embedder.h" ]; then
    rm -f build/embedder.h
elif [ -f "$include/flutter_embedder.h" ]; then
    printf '%s\n' '#include "flutter_embedder.h"' > build/embedder.h
else
    echo "No embedder.h or flutter_embedder.h in $include" >&2
    exit 2
fi
protocol_dir=$(pkg-config --variable=pkgdatadir wayland-protocols)
xml="$protocol_dir/stable/tablet/tablet-v2.xml"
if [ ! -f "$xml" ]; then xml="$protocol_dir/unstable/tablet/tablet-unstable-v2.xml"; fi
wayland-scanner client-header "$xml" build/tablet-v2.h
wayland-scanner private-code "$xml" build/tablet-v2.c
cc -fPIC -O2 -Wall -Wextra $(pkg-config --cflags wayland-client glib-2.0) -I"$include" -Ibuild -c wayland_flutter_input.c -o build/input.o
cc -fPIC -O2 -Wall -Wextra $(pkg-config --cflags wayland-client) -c build/tablet-v2.c -o build/tablet.o
cc -fPIC -O2 -Wall -Wextra -c wayland_flutter_clock.c -o build/clock.o
ar rcs build/libwayland_flutter_input.a build/input.o build/tablet.o build/clock.o
cc -O2 -Wall -Wextra clock-test.c build/clock.o -o build/clock-test
build/clock-test
echo "clock-test: 120 Hz cadence, lead, duplicate target and clock-domain checks passed"
cc -O2 -Wall -Wextra $(pkg-config --cflags wayland-client glib-2.0) -I"$include" -Ibuild input-test.c build/tablet.o $(pkg-config --libs wayland-client glib-2.0) -o build/input-test
build/input-test
echo "input-test: stylus, multi-button mouse, scroll, multitouch and multi-view input routing passed"
