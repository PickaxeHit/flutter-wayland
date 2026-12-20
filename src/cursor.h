#pragma once
#include "platform.h"

typedef struct FwCursor FwCursor;
FwCursor *fw_cursor_new(FwHost *host);
void fw_cursor_free(FwCursor *cursor);
bool fw_cursor_bind_global(FwCursor *cursor, struct wl_registry *registry,
                           uint32_t name, const char *interface, uint32_t version);
void fw_cursor_pointer(void *data, struct wl_pointer *pointer, uint32_t serial, bool entered);
void fw_cursor_scale(FwCursor *cursor, double scale);
bool fw_cursor_message(FwCursor *cursor, const FlutterPlatformMessage *message);
