# flutter-wayland

A native Wayland Flutter embedder written in C, without GTK or GDK.
The same host can run ordinary Flutter applications (xdg-shell) or desktop
components (wlr-layer-shell). It uses the Flutter Engine C API directly.
A single engine can drive several Wayland windows, each with its own Flutter
view. The input and frame-clock components remain available separately.

## Project layout

```text
include/flutter_wayland/   Public C headers (host.h, input.h, clock.h)
src/                       Host, renderer, platform, input and launcher sources
protocols/                 Vendored Wayland XML protocols (wlr-layer-shell)
tests/                     Unit tests (CTest) and Wayland integration scripts
```

## Build (CMake)

Install CMake (3.16+), a C compiler, pkg-config, wayland-scanner,
wayland-protocols (including `cursor-shape-v1`), and the `wayland-client`,
`wayland-cursor`, `wayland-egl`, `EGL`, `GLESv2`, `GLib`, `libxkbcommon`,
`json-c`, Vulkan loader and Vulkan headers development packages. Use the
standalone `libflutter_engine.so` and its `embedder.h` or `flutter_embedder.h`
from the same Flutter engine revision and target architecture as the
application:

```sh
cmake -B build \
    -DFLUTTER_EMBEDDER_INCLUDE_DIR=/path/to/embedder/header \
    -DFLUTTER_ENGINE_LIBRARY=/path/to/libflutter_engine.so
cmake --build build
ctest --test-dir build --output-on-failure
```

This builds `libflutter_wayland_input.a`, `libflutter_wayland_host.a`, the
standalone launcher `build/flutter-wayland`, and unit tests (`clock-test`,
`input-test`). Convenience wrappers `build-host.sh` and `build.sh` invoke CMake
with the same arguments.

To build only the reusable input/clock library and unit tests without the host:

```sh
cmake -B build \
    -DFLUTTER_EMBEDDER_INCLUDE_DIR=/path/to/embedder/header \
    -DFLUTTER_WAYLAND_BUILD_HOST=OFF
cmake --build build
ctest --test-dir build --output-on-failure
```

For a Linux x64 debug build, download the standalone engine matching your
Flutter SDK:

```sh
export FLUTTER_ROOT=/path/to/flutter
engine_revision=$(cat "$FLUTTER_ROOT/bin/cache/engine.stamp")
engine_dir=$(mktemp -d)
curl -fL "https://storage.googleapis.com/flutter_infra_release/flutter/$engine_revision/linux-x64/linux-x64-embedder.zip" \
    -o "$engine_dir/embedder.zip"
unzip "$engine_dir/embedder.zip" -d "$engine_dir"
cmake -B build \
    -DFLUTTER_EMBEDDER_INCLUDE_DIR="$engine_dir" \
    -DFLUTTER_ENGINE_LIBRARY="$engine_dir/libflutter_engine.so"
cmake --build build
```

## Run

For a quick debug run, create a Linux Flutter app and build its assets. The
example uses the ICU data from a Linux x64 Flutter SDK and a matching JIT
standalone engine:

```sh
flutter create --platforms=linux /tmp/wayland_example
(cd /tmp/wayland_example && flutter build bundle)
build/flutter-wayland --assets /tmp/wayland_example/build/flutter_assets \
    --icu "$FLUTTER_ROOT/bin/cache/artifacts/engine/linux-x64/icudtl.dat"
```

With a matching AOT standalone engine, pass the bundle directory produced by
`flutter build linux --release` or `flutter build linux --profile`:

```sh
build/flutter-wayland --bundle /path/to/build/linux/x64/release/bundle
build/flutter-wayland --bundle /path/to/bundle \
    --layer top --width 0 --height 36 --anchors top,left,right --exclusive-zone 36
```

`--bundle` resolves `data/flutter_assets`, `data/icudtl.dat` and, if present,
`lib/libapp.so`. The individual `--assets`, `--icu` and `--aot` options can
override these paths. Supply `--dart-arg` once per argument to pass a list to
the Dart entrypoint. Use `--entrypoint` to select a different top-level function
and mark it with `@pragma('vm:entry-point')` for AOT builds.

Fractional scale is negotiated with fractional-scale-v1 and viewporter.
The primary window's output refresh rate and optional presentation-time
feedback drive the engine's frame clock.

## Multiple windows and renderers

Use `--window TITLE` to add startup windows under the same engine. It can
be repeated. The primary window uses the implicit Flutter view (ID 0).
Secondary windows are xdg-toplevels with their own view IDs, scale, and
input focus. Closing a secondary window removes its view. Closing the
primary window requests application exit.

```sh
build/flutter-wayland --bundle /path/to/multi_view_app/bundle \
    --title Editor --window Inspector --window Preview --renderer vulkan
```

OpenGL is the default and uses Impeller unless `--no-impeller` is passed.
`--renderer vulkan` uses Skia and presents one backing layer per view.
`--renderer vulkan-impeller` uses Impeller's single-view image callbacks.
It uses the implicit view, so extra startup windows and dynamic window creation
are unavailable in this mode. Both Vulkan modes use a Vulkan 1.1 queue, Wayland
swapchains and a standalone Flutter Engine built with the selected renderer.

```sh
build/flutter-wayland --bundle /path/to/bundle --renderer vulkan-impeller
```

The Impeller host supplies a missing depth/stencil dependency in the Vulkan
render passes produced by the tested engine revision. This keeps the mode
usable with the stock standalone engine and Vulkan synchronization validation.

On OpenGL Impeller, `--msaa 0|2|4|8` requests a sample count for the backing
store (default 4). The driver can choose a supported count, which the host logs
when it creates the first store. Vulkan Impeller uses the Flutter engine's
4× MSAA and resolves to a single-sample image. Both Skia paths use
single-sample backing stores with Flutter's drawing and clipping anti-aliasing.

A Dart app can open and close secondary windows while it runs through
`MethodChannel('flutter_wayland/window', JSONMethodCodec())`:

| Method | Argument | Result |
| --- | --- | --- |
| `createWindow` | Optional map with `title`, `appId`, `width`, and `height` in logical pixels | View ID once registered, or `null` if unavailable |
| `closeWindow` | Secondary view ID | Whether the removal request was accepted |

Use `runWidget` with explicit `View` widgets in a `ViewCollection`, and
rebuild when `WidgetsBindingObserver.didChangeMetrics` fires to pick up
additions and removals from `PlatformDispatcher.instance.views`. Apps
using ordinary `runApp` continue rendering in the implicit view. See
[the multi-view test application](tests/multiview_app.dart) for a complete example.

## Window decorations and diagnostics

Use `--decoration auto|server|none` to negotiate xdg-decoration (default:
request server-side decoration). The compositor decides the effective mode.
No client-side frame is drawn; layer-shell surfaces remain undecorated.
`--swap-interval 0|1` requests the EGL swap interval (default 1).
`--trace-frames` logs aggregated swaps and resize-lock waits. XDG configure events are coalesced
and applied at most 60 times per second by default. Use `--resize-hz N`
to adjust the limit (0 coalesces without throttling).

## Desktop integration

- Wayland keyboard input feeds Flutter key events, shortcuts and key repeat
  through libxkbcommon. An editable Flutter widget can receive typed text and
  compose-key input even when the compositor has no input method.
- Compositors with text-input-v3 can send preedit, commit and deletion events
  to Flutter widgets. The host shares the caret rectangle and surrounding text
  for input method candidate placement and editing.
- Flutter's plain-text clipboard uses the Wayland seat selection. A copy made
  before the first seat input serial is kept locally and offered when the host
  receives a serial from a key or pointer press or a touch.
- Flutter system cursors use cursor-shape-v1 when available. Other compositors
  use the local Wayland cursor theme. Keyboard focus feeds Flutter's lifecycle,
  and an xdg-shell close request allows a ready app to cancel the exit.

## Tests

Run `ctest --test-dir build --output-on-failure` for the clock and input unit
tests.

Run `tests/smoke.sh /path/to/flutter_assets /path/to/icudtl.dat` in a
Wayland session to check the input and clock unit tests, CLI validation,
fractional scaling, Skia and both surface roles.

Run `tests/desktop.sh /path/to/icudtl.dat [opengl|vulkan|vulkan-impeller]` in a disposable Sway session with
`flutter`, `swaymsg`, `wtype` and `wl-clipboard`. The test creates a Flutter
app with `flutter create`, builds a JIT bundle, types into a real `TextField`,
and verifies key repeat, clipboard transfers with another Wayland client,
the launch arguments and the window close request. Set `WAYLAND_DISPLAY` and
`SWAYSOCK` to that session.

Run `tests/multiview.sh /path/to/icudtl.dat [opengl|vulkan]` in the same setup
to exercise rendering, window creation and removal, per-window resize,
and keyboard routing. Omit the renderer argument to test both. Vulkan
validation layers can be enabled through the Vulkan loader environment.

## Embedding via CMake

Add `flutter-wayland` as a subdirectory in your CMake project and link
`flutter_wayland::host` (or `flutter_wayland::input` for the standalone input
and frame-clock bridge):

```cmake
set(FLUTTER_WAYLAND_BUILD_LAUNCHER OFF CACHE BOOL "" FORCE)
set(FLUTTER_WAYLAND_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(flutter-wayland)
target_link_libraries(my-app PRIVATE flutter_wayland::host)
```

Include `<flutter_wayland/host.h>`, initialize `FwHostConfig` with
`fw_host_config_init`, set the bundle paths, role and optional platform message
callback, then call `fw_host_run`.
The callback runs before the built-in handlers and can access the engine,
surface and compositor on the platform thread. Returning true transfers
responsibility for the Flutter response to the callback. Unknown channels
receive an empty response.
Use `fw_host_open_window` and `fw_host_close_window` for secondary windows.
The secondary surface becomes available through `fw_host_view_surface` once
Flutter has registered its view ID.

## Scope

The host uses the first Wayland seat. The input bridge
handles pointer, scroll, multitouch and tablet hover, contact and pressure.
Layer-shell surfaces can request keyboard focus with `--exclusive-keyboard`.
Native Linux plugins that require the GTK embedding API need a Wayland-specific
platform handler. Embedded native platform-view composition, stylus tilt and
accessibility bridges remain outside the current implementation.

The layer-shell XML is vendored from wlr-protocols with its original license.
