# Wayland-Flutter input bridge

A standalone C component for Wayland hosts embedding Flutter without GTK. It
translates pointer, scroll, touch, and tablet-v2 hover/contact into Flutter
events. A separate frame clock accepts presentation timestamps and computes Flutter
frame windows. The host still owns presentation protocol subscriptions,
surface roles, EGL/Vulkan, and keyboard-focus policy. The bridge does not depend on a compositor or UI layout.

Build: bash build.sh /path/to/directory/containing/embedder.h
Link build/libwayland_flutter_input.a, Flutter Engine, wayland-client and
glib-2.0. Create one bridge per host, forward registry globals, then set the
target when the Wayland surface and Flutter view are ready. Call from the
platform thread. Free before closing the engine or display. Input uses the
first advertised seat; keyboard, pressure, and tilt are not yet implemented.
