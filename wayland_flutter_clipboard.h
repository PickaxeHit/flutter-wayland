#pragma once
#include "wayland_flutter_platform.h"

typedef struct WfClipboard WfClipboard;
WfClipboard *wf_clipboard_new(GMainContext *context);
void wf_clipboard_free(WfClipboard *clipboard);
void wf_clipboard_attach(WfClipboard *clipboard, struct wl_data_device_manager *manager,
                         struct wl_seat *seat);
void wf_clipboard_serial(WfClipboard *clipboard, uint32_t serial);
bool wf_clipboard_method(WfClipboard *clipboard, FlutterEngine engine, const char *method,
                         struct json_object *args,
                         const FlutterPlatformMessageResponseHandle *handle);
void wf_clipboard_shutdown(WfClipboard *clipboard);
