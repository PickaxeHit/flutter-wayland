#!/bin/bash
set -eu
if [ "$#" -ne 2 ]; then
    echo "Usage: $0 EMBEDDER_HEADER_DIR /path/to/libflutter_engine.so" >&2
    exit 2
fi
include=$(realpath "$1")
engine=$(realpath "$2")
cd "$(dirname "$0")"
bash build.sh "$include"
protocols=$(pkg-config --variable=pkgdatadir wayland-protocols)
generate() {
    wayland-scanner client-header "$2" "build/$1.h"
    wayland-scanner private-code "$2" "build/$1.c"
}
generate xdg-shell "$protocols/stable/xdg-shell/xdg-shell.xml"
generate xdg-decoration "$protocols/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml"
generate presentation-time "$protocols/stable/presentation-time/presentation-time.xml"
generate viewporter "$protocols/stable/viewporter/viewporter.xml"
generate fractional-scale-v1 "$protocols/staging/fractional-scale/fractional-scale-v1.xml"
generate wlr-layer-shell protocols/wlr-layer-shell.xml
cc_flags=$(pkg-config --cflags egl glesv2 wayland-egl wayland-client glib-2.0)
libs=$(pkg-config --libs egl glesv2 wayland-egl wayland-client glib-2.0)
for p in xdg-shell xdg-decoration presentation-time viewporter fractional-scale-v1 wlr-layer-shell; do
    ${CC:-cc} -O2 -fPIC -Wall -Wextra $cc_flags -Ibuild -c "build/$p.c" -o "build/$p.o"
done
${CC:-cc} -O2 -fPIC -Wall -Wextra $cc_flags -I"$include" -Ibuild -c wayland_flutter_host.c -o build/host.o
ar rcs build/libwayland_flutter_host.a build/host.o build/xdg-shell.o build/xdg-decoration.o build/presentation-time.o \
    build/viewporter.o build/fractional-scale-v1.o build/wlr-layer-shell.o
${CC:-cc} -O2 -Wall -Wextra $cc_flags -I"$include" main.c -o build/flutter-wayland \
    build/libwayland_flutter_host.a build/libwayland_flutter_input.a \
    "$engine" $libs -lm -Wl,-rpath,"$(dirname "$engine")"
