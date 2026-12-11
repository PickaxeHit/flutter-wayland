#!/usr/bin/env bash
# Run in a disposable Sway session. Pass opengl or vulkan to exercise one backend.
set -euo pipefail
cd "$(dirname "$0")/.."
if (( $# < 1 || $# > 2 )) || [[ ${2:-both} != @(both|opengl|vulkan) ]]; then
    echo "Usage: $0 /path/to/icudtl.dat [opengl|vulkan]" >&2
    exit 2
fi
icu=$(realpath "$1")
host=$(realpath build/flutter-wayland)
fixture=$(realpath tests/multiview_app.dart)
test -f "$icu"
test -x "$host"
for tool in flutter swaymsg wtype; do command -v "$tool" >/dev/null; done

work=$(mktemp -d)
app_pid=
keys_pid=
cleanup() {
    local status=$?
    if [[ -n $keys_pid ]]; then kill "$keys_pid" 2>/dev/null || true; fi
    if [[ -n $app_pid ]]; then kill "$app_pid" 2>/dev/null || true; fi
    if (( status )); then
        printf 'Logs and test project: %s\n' "$work" >&2
        if [[ -n ${log:-} && -e $log ]]; then tail -100 "$log" >&2; fi
    else
        rm -rf "$work"
    fi
}
trap cleanup EXIT

flutter create --platforms=linux --no-pub "$work/multiview_test"
cp "$fixture" "$work/multiview_test/lib/main.dart"
(cd "$work/multiview_test" && flutter build bundle)

expect() {
    for ((i = 0; i < 120; i++)); do
        if grep -Fq -- "$1" "$log"; then return; fi
        if ! kill -0 "$app_pid" 2>/dev/null; then break; fi
        sleep 0.05
    done
    printf 'Missing log entry: %s\n' "$1" >&2
    return 1
}

type_text() {
    # First attach a virtual keyboard and wait for the compositor to deliver focus.
    wtype -s 250 -k Shift_L -s 200 "$1" -s 600 &
    keys_pid=$!
}

run() {
    local renderer=$1 label=$2
    local app_id="wf-multi-test-$$"
    log="$work/$renderer.log"
    "$host" --assets "$work/multiview_test/build/flutter_assets" --icu "$icu" \
        --renderer "$renderer" --title "Multi primary" --window "Multi startup" \
        --app-id "$app_id" --duration-ms 30000 >"$log" 2>&1 &
    app_pid=$!
    local startup="[app_id=\"$app_id\" title=\"^Multi startup$\"]"
    local primary="[app_id=\"$app_id\" title=\"^Multi primary$\"]"
    expect "Wayland view 0 first frame ($label)"
    expect "Wayland view 1 first frame ($label)"
    expect "Wayland view 2 first frame ($label)"
    expect 'multiview: created 2'
    expect 'multiview: closed 2: true'
    expect 'multiview: disposed 2'
    swaymsg "$startup floating enable" >/dev/null
    for ((i = 0; i < 10; i++)); do
        swaymsg "$startup resize set width 460 px height 330 px" >/dev/null
        sleep 0.2
        if grep -Fq 'multiview: view 1 size 460x330' "$log"; then break; fi
    done
    expect 'multiview: view 1 size 460x330'
    swaymsg "$startup focus" >/dev/null
    type_text 'two'
    expect 'multiview: input 1: two'
    wait "$keys_pid"
    keys_pid=
    swaymsg "$startup kill" >/dev/null
    expect 'multiview: disposed 1'
    swaymsg "$primary focus" >/dev/null
    type_text 'one'
    expect 'multiview: input 0: one'
    wait "$keys_pid"
    keys_pid=
    swaymsg "$primary kill" >/dev/null
    timeout 10s tail --pid="$app_pid" -f /dev/null
    wait "$app_pid"
    app_pid=
    if grep -Eq 'Validation Error|VUID-|UNASSIGNED-' "$log"; then
        printf 'Vulkan validation reported an error\n' >&2
        return 1
    fi
    printf 'PASS %s startup, dynamic creation, resize, input routing and close\n' "$label"
}

case ${2:-both} in
    both) run opengl OpenGL; run vulkan Vulkan ;;
    opengl) run opengl OpenGL ;;
    vulkan) run vulkan Vulkan ;;
esac
