#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>
#include <flutter_wayland/host.h>

typedef struct FwVkb FwVkb;

FwVkb *fw_vkb_new(FwHost *host);
void fw_vkb_free(FwVkb *vkb);
void fw_vkb_set_display(FwVkb *vkb, struct wl_display *display);
bool fw_vkb_bind_global(FwVkb *vkb, struct wl_registry *registry,
                        uint32_t name, const char *interface, uint32_t version);
void fw_vkb_set_seat(FwVkb *vkb, struct wl_seat *seat);
bool fw_vkb_message(FwVkb *vkb, const FlutterPlatformMessage *message);
