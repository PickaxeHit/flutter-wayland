# flutter-wayland

A native Wayland Flutter embedder written in C, without GTK or GDK.
The same host can run ordinary Flutter applications (xdg-shell) or desktop
components (wlr-layer-shell). It uses the Flutter Engine C API directly.
The input and frame-clock components remain available separately.

## Build

Install a C compiler, pkg-config, wayland-client, wayland-egl, wayland-protocols,
wayland-scanner, EGL, GLESv2 and GLib development packages. Use an embedder.h
and libflutter_engine.so from the same Flutter engine revision and target
architecture as the application. Build with:

```sh
bash build-host.sh /path/to/embedder/header /path/to/libflutter_engine.so
```

This builds the existing input/clock tests, two static libraries and
`build/flutter-wayland`. To build only the original components, use
`bash build.sh /path/to/embedder/header`.

## Run

Use the assets, ICU data and AOT shared library from a compatible Flutter
Linux profile or release bundle. The standalone engine is not the GTK
engine library.

```sh
build/flutter-wayland --assets data/flutter_assets --icu data/icudtl.dat --aot lib/libapp.so
build/flutter-wayland --assets data/flutter_assets --icu data/icudtl.dat --aot lib/libapp.so \
    --layer top --width 0 --height 36 --anchors top,left,right --exclusive-zone 36
```

For a debug/JIT engine omit --aot. See --help for the remaining options.
Fractional scale is negotiated with fractional-scale-v1 and viewporter.
The output refresh rate and optional presentation-time feedback drive the
frame clock, with a fallback for compositors lacking presentation-time.
The host uses EGL/GLES, including an alpha and stencil buffer, and defaults
to Impeller.

## Window decorations and diagnostics

Use `--decoration auto|server|none` to negotiate xdg-decoration (default:
request server-side decoration). The compositor decides the effective mode.
No client-side frame is drawn; layer-shell surfaces remain undecorated.
`--swap-interval 0|1` requests the EGL swap interval (default 1).
`--trace-frames` logs aggregated swaps and resize-lock waits. XDG configure events are coalesced
and applied at most 60 times per second by default. Use `--resize-hz N`
to adjust the limit (0 coalesces without throttling).

## Tests

After building the host, run in a Wayland session:

```sh
tests/smoke.sh /path/to/flutter_assets /path/to/icudtl.dat
```

The suite checks input and frame-clock unit tests, invalid CLI options,
decoration modes, fractional scaling, MSAA, Skia and layer-shell startup.
Each case has a timeout and a separate log. This is a smoke test, not a
visual or interactive performance benchmark.

## Embedding

Include wayland_flutter_host.h, initialize WfHostConfig, set the bundle
paths, role and optional platform message callback, then call wf_host_run.
The callback can access the engine, surface and compositor on the platform
thread. A return value of true transfers responsibility for the Flutter
response to the callback; unknown channels receive an empty response.

## Scope

The initial host is single-view and single-seat. Pointer, scroll, multitouch
and tablet hover/contact/pressure are handled by the existing input bridge. Keyboard
events, IME, clipboard, stylus tilt, native Flutter Linux plugin
compatibility, multiple views and Vulkan are not yet implemented. A layer
keyboard-focus request alone does not implement key events. No Shell-specific
Dart channels or layout policies are built into the host.

The layer-shell XML is vendored from wlr-protocols with its original license.
