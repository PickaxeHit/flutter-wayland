#pragma once
#include "wayland_flutter_platform.h"

typedef struct WfCursor WfCursor;
WfCursor *wf_cursor_new(WfHost *host);
void wf_cursor_free(WfCursor *cursor);
bool wf_cursor_bind_global(WfCursor *cursor, struct wl_registry *registry,
                           uint32_t name, const char *interface, uint32_t version);
void wf_cursor_pointer(void *data, struct wl_pointer *pointer, uint32_t serial, bool entered);
void wf_cursor_scale(WfCursor *cursor, double scale);
bool wf_cursor_message(WfCursor *cursor, const FlutterPlatformMessage *message);
