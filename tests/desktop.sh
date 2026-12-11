#!/usr/bin/env bash
# Run in a disposable Sway session with wtype and wl-clipboard installed.
set -euo pipefail
cd "$(dirname "$0")/.."
if (( $# < 1 || $# > 2 )) || [[ ${2:-opengl} != @(opengl|vulkan|vulkan-impeller) ]]; then
    echo "Usage: $0 /path/to/icudtl.dat [opengl|vulkan|vulkan-impeller]" >&2
    exit 2
fi
icu=$(realpath "$1")
renderer=${2:-opengl}
host=$(realpath build/flutter-wayland)
fixture=$(realpath tests/desktop_app.dart)
test -f "$icu"
test -x "$host"
for tool in flutter wtype wl-copy wl-paste swaymsg; do command -v "$tool" >/dev/null; done
work=$(mktemp -d)
app_pid=
keys_pid=
clipboard_pid=
cleanup() {
    local status=$?
    for pid in "$keys_pid" "$app_pid" "$clipboard_pid"; do
        if [[ -n $pid ]]; then kill "$pid" 2>/dev/null || true; fi
    done
    if (( status != 0 )); then
        if [[ -e $work/desktop.log ]]; then cat "$work/desktop.log" >&2; fi
        printf 'Logs and test project: %s\n' "$work" >&2
    else
        rm -rf "$work"
    fi
}
trap cleanup EXIT

flutter create --platforms=linux --no-pub "$work/desktop_test"
cp "$fixture" "$work/desktop_test/lib/main.dart"
(
    cd "$work/desktop_test"
    flutter build bundle
)
mkdir -p "$work/bundle/data"
ln -s "$work/desktop_test/build/flutter_assets" "$work/bundle/data/flutter_assets"
ln -s "$icu" "$work/bundle/data/icudtl.dat"

log="$work/desktop.log"
app_id="flutter-wayland-desktop-test-$$"
dart_args=(--dart-arg first --dart-arg second)
expected_args=first,second
if [[ $renderer == vulkan-impeller ]]; then
    for invalid in '--window' '--no-impeller'; do
        invalid_options=("$invalid")
        if [[ $invalid == --window ]]; then invalid_options+=('Second window'); fi
        status=0
        timeout 5s "$host" --bundle "$work/bundle" --renderer "$renderer" "${invalid_options[@]}" >"$log" 2>&1 ||
            status=$?
        test "$status" = 2
        grep -Fq 'vulkan-impeller requires Impeller and a single window' "$log"
    done
    dart_args+=(--dart-arg single-window)
    expected_args+=,single-window
fi
"$host" --bundle "$work/bundle" --renderer "$renderer" --app-id "$app_id" --entrypoint desktopMain \
    "${dart_args[@]}" --duration-ms 30000 >"$log" 2>&1 &
app_pid=$!

expect() {
    for ((i = 0; i < 100; i++)); do
        if grep -Fq -- "$1" "$log"; then return; fi
        sleep 0.05
    done
    printf 'Missing log entry: %s\n' "$1" >&2
    return 1
}

expect "desktop: args=$expected_args route=/"
expect 'desktop: text= selection=0,0'
if [[ $renderer == vulkan-impeller ]]; then
    expect 'Using the Impeller rendering backend (Vulkan)'
    expect 'Wayland view 0 first frame (Vulkan Impeller)'
    expect 'desktop: secondary window=null'
fi
# Keep the virtual keyboard attached while the clipboard is exchanged. A physical
# keyboard stays attached throughout both operations on a real seat.
wtype -s 250 -k Shift_L -s 250 hello -s 150 -P F10 -s 200 -p F10 \
    -P a -s 850 -p a -s 250 -k F8 -s 2500 -k F9 -s 300 -k Return -s 100 -k F7 -s 1000 &
keys_pid=$!
expect 'desktop: text=hello selection=5,5'
expect 'desktop: native F10=true'
expect 'desktop: repeat=a'
for ((i = 0; i < 30; i++)); do
    copied=$(timeout 1 wl-paste --no-newline 2>/dev/null || true)
    if [[ $copied == '来自 Flutter 🙂' ]]; then break; fi
    sleep 0.05
done
test "$copied" = '来自 Flutter 🙂'
wl-copy --foreground '外部剪贴板 🐉' &
clipboard_pid=$!
expect 'desktop: clipboard=外部剪贴板 🐉'
expect 'desktop: submitted=helloa'
expect 'desktop: lifecycle=resumed'
expect 'desktop: app exit=cancel'
wait "$keys_pid"
keys_pid=
swaymsg "[app_id=\"$app_id\"] kill" >/dev/null
expect 'desktop: exit requested'
wait "$app_pid"
app_pid=
if grep -Eq 'Validation Error|VUID-|SYNC-HAZARD' "$log"; then
    printf 'Vulkan validation reported an error\n' >&2
    exit 1
fi
printf 'PASS %s desktop rendering, keyboard, clipboard, lifecycle and bundle startup\n' "$renderer"
