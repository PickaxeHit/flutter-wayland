#pragma once
#include <flutter_wayland/host.h>
#include <glib.h>
#include <stdbool.h>
#include <wayland-client.h>

typedef struct FwDataControl FwDataControl;

FwDataControl *fw_data_control_new(FwHost *host, GMainContext *context);
void fw_data_control_free(FwDataControl *dc);
void fw_data_control_set_display(FwDataControl *dc, struct wl_display *display);
bool fw_data_control_bind_global(FwDataControl *dc, struct wl_registry *registry,
                                 uint32_t name, const char *interface, uint32_t version);
void fw_data_control_set_seat(FwDataControl *dc, struct wl_seat *seat);
void fw_data_control_start(FwDataControl *dc, FlutterEngine engine);
bool fw_data_control_message(FwDataControl *dc, const FlutterPlatformMessage *message);
void fw_data_control_shutdown(FwDataControl *dc);
