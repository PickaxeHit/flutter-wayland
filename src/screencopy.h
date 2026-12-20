#pragma once
#include <flutter_wayland/host.h>
#include <stdbool.h>
#include <wayland-client.h>

typedef struct FwScreencopy FwScreencopy;

FwScreencopy *fw_screencopy_new(FwHost *host);
void fw_screencopy_free(FwScreencopy *sc);
bool fw_screencopy_bind_global(FwScreencopy *sc, struct wl_registry *registry,
                               uint32_t name, const char *interface, uint32_t version);
void fw_screencopy_start(FwScreencopy *sc, FlutterEngine engine);
bool fw_screencopy_message(FwScreencopy *sc, const FlutterPlatformMessage *message);
void fw_screencopy_shutdown(FwScreencopy *sc);
