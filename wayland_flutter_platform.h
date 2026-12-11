#pragma once
#include <glib.h>
#include <json-c/json.h>
#include <wayland-client.h>
#include "wayland_flutter_host.h"

typedef struct WfPlatform WfPlatform;

WfPlatform *wf_platform_new(WfHost *host);
void wf_platform_free(WfPlatform *platform);
void wf_platform_start(WfPlatform *platform, FlutterEngine engine);
void wf_platform_shutdown(WfPlatform *platform);
void wf_platform_forget_surface(WfPlatform *platform, struct wl_surface *surface);
void wf_platform_request_exit(WfPlatform *platform);
bool wf_platform_bind_global(WfPlatform *platform, struct wl_registry *registry,
                             uint32_t name, const char *interface, uint32_t version);
void wf_platform_seat(void *data, struct wl_seat *seat, uint32_t capabilities);
void wf_platform_serial(void *data, uint32_t serial);
bool wf_platform_message(WfPlatform *platform, const FlutterPlatformMessage *message);
GMainContext *wf_platform_context(WfPlatform *platform);

/* JSONMethodCodec helpers. send_call and respond take ownership of args/result. */
struct json_object *wf_json_decode(const uint8_t *data, size_t size);
struct json_object *wf_json_get(struct json_object *object, const char *key);
const char *wf_json_string(struct json_object *object);
void wf_send_call(FlutterEngine engine, const char *channel, const char *method,
                  struct json_object *args);
void wf_respond(FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle,
                struct json_object *result);
void wf_bad_arguments(FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle);
