#pragma once
#include "platform.h"

typedef struct FwClipboard FwClipboard;
FwClipboard *fw_clipboard_new(FwHost *host, GMainContext *context);
void fw_clipboard_free(FwClipboard *clipboard);
void fw_clipboard_attach(FwClipboard *clipboard, struct wl_data_device_manager *manager,
                         struct wl_seat *seat);
void fw_clipboard_serial(FwClipboard *clipboard, uint32_t serial);
bool fw_clipboard_method(FwClipboard *clipboard, FlutterEngine engine, const char *method,
                         struct json_object *args,
                         const FlutterPlatformMessageResponseHandle *handle);
bool fw_clipboard_dnd_message(FwClipboard *clipboard, const FlutterPlatformMessage *message);
void fw_clipboard_shutdown(FwClipboard *clipboard);
