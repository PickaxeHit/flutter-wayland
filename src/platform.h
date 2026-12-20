#pragma once
#include <glib.h>
#include <json-c/json.h>
#include <wayland-client.h>
#include <flutter_wayland/host.h>

typedef struct FwPlatform FwPlatform;

FwPlatform *fw_platform_new(FwHost *host);
void fw_platform_free(FwPlatform *platform);
void fw_platform_start(FwPlatform *platform, FlutterEngine engine);
void fw_platform_shutdown(FwPlatform *platform);
void fw_platform_forget_surface(FwPlatform *platform, struct wl_surface *surface);
void fw_platform_view_activated(FwPlatform *platform, struct wl_surface *surface);
void fw_platform_request_exit(FwPlatform *platform);
bool fw_platform_bind_global(FwPlatform *platform, struct wl_registry *registry,
                             uint32_t name, const char *interface, uint32_t version);
void fw_platform_seat(void *data, struct wl_seat *seat, uint32_t capabilities);
void fw_platform_serial(void *data, uint32_t serial);
bool fw_platform_message(FwPlatform *platform, const FlutterPlatformMessage *message);
GMainContext *fw_platform_context(FwPlatform *platform);

/* JSONMethodCodec helpers. send_call and respond take ownership of args/result. */
struct json_object *fw_json_decode(const uint8_t *data, size_t size);
struct json_object *fw_json_get(struct json_object *object, const char *key);
const char *fw_json_string(struct json_object *object);
void fw_send_call(FlutterEngine engine, const char *channel, const char *method,
                  struct json_object *args);
void fw_respond(FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle,
                struct json_object *result);
void fw_bad_arguments(FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle);
