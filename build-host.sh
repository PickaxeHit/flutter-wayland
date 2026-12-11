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
generate text-input-v3 "$protocols/unstable/text-input/text-input-unstable-v3.xml"
generate cursor-shape-v1 "$protocols/staging/cursor-shape/cursor-shape-v1.xml"
cc_flags=$(pkg-config --cflags egl glesv2 wayland-egl wayland-client wayland-cursor glib-2.0 xkbcommon json-c vulkan)
cc_flags="$cc_flags ${CPPFLAGS:-} ${CFLAGS:-}"
libs=$(pkg-config --libs egl glesv2 wayland-egl wayland-client wayland-cursor glib-2.0 xkbcommon json-c vulkan)
for p in xdg-shell xdg-decoration presentation-time viewporter fractional-scale-v1 wlr-layer-shell text-input-v3 cursor-shape-v1; do
    ${CC:-cc} -O2 -fPIC -Wall -Wextra $cc_flags -Ibuild -c "build/$p.c" -o "build/$p.o"
done
for component in host platform text clipboard cursor egl vulkan; do
    ${CC:-cc} -O2 -fPIC -Wall -Wextra $cc_flags -I"$include" -Ibuild -c "wayland_flutter_$component.c" -o "build/$component.o"
done
ar rcs build/libwayland_flutter_host.a build/{host,platform,text,clipboard,cursor,egl,vulkan,xdg-shell,xdg-decoration,presentation-time,viewporter,fractional-scale-v1,wlr-layer-shell,text-input-v3,cursor-shape-v1}.o
${CC:-cc} -O2 -Wall -Wextra $cc_flags -I"$include" -Ibuild main.c -o build/flutter-wayland \
    build/libwayland_flutter_host.a build/libwayland_flutter_input.a \
    "$engine" $libs -lm ${LDFLAGS:-} -Wl,-rpath,"$(dirname "$engine")"
