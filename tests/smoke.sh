#!/usr/bin/env bash
# Integration tests: run in an active Wayland session.
set -euo pipefail
cd "$(dirname "$0")/.."
if (( $# != 2 )); then
    echo "Usage: $0 FLUTTER_ASSETS ICU_DATA" >&2
    exit 2
fi
assets=$(realpath "$1")
icu=$(realpath "$2")
host=./build/flutter-wayland
test -d "$assets"
test -f "$icu"
test -x "$host"
logs=$(mktemp -d)
echo "Logs: $logs"
run() {
    local name=$1
    shift
    local log="$logs/$name.log"
    timeout --kill-after=3s 15s "$host" --assets "$assets" --icu "$icu" \
        --width 640 --height 480 --duration-ms 1200 "$@" >"$log" 2>&1 || {
        cat "$log"; return 1;
    }
    grep -q 'Wayland .*logical' "$log"
    grep -q 'GL_RENDERER=' "$log"
    echo "PASS $name"
    grep -E 'Wayland .*logical|XDG decoration:|EGL samples=' "$log" || true
}
reject() {
    local name=$1 rc=0
    shift
    timeout 5s "$host" --assets "$assets" --icu "$icu" "$@" >"$logs/$name.log" 2>&1 || rc=$?
    if (( rc != 2 )); then cat "$logs/$name.log"; echo "FAIL $name (exit $rc)"; return 1; fi
    echo "PASS $name (rejected)"
}
./build/clock-test
./build/input-test
echo "PASS unit tests"
reject invalid-decoration --decoration bogus
reject invalid-msaa --msaa 3
reject invalid-swap --swap-interval 2
reject invalid-resize-hz --resize-hz -1
reject invalid-scale --scale 9
reject invalid-layer --layer top --fullscreen
reject invalid-layer-deco --layer top --decoration server
reject invalid-layer-size --layer top --width 0
run xdg-server --decoration server
run xdg-none --decoration none
run xdg-auto --decoration auto
run scale-125 --scale 1.25 --msaa 0
run scale-275 --scale 2.75 --msaa 2
run skia --no-impeller --msaa 0
run swap-zero --swap-interval 0 --trace-frames
run resize-120 --resize-hz 120
run resize-uncapped --resize-hz 0
run layer --layer top --anchors top,left --width 480 --height 120 --decoration none
echo "PASS all smoke tests"
