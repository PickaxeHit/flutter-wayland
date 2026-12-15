#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>
#include "embedder.h"

typedef struct FwHost FwHost;
typedef enum { FW_XDG, FW_LAYER } FwSurfaceRole;
typedef enum { FW_DECORATION_AUTO, FW_DECORATION_SERVER, FW_DECORATION_NONE } FwDecoration;
typedef enum { FW_BACKGROUND, FW_BOTTOM, FW_TOP, FW_OVERLAY } FwLayer;
typedef enum { FW_RENDERER_OPENGL, FW_RENDERER_VULKAN, FW_RENDERER_VULKAN_IMPELLER } FwRenderer;
enum { FW_ANCHOR_TOP=1, FW_ANCHOR_BOTTOM=2, FW_ANCHOR_LEFT=4, FW_ANCHOR_RIGHT=8 };
typedef bool (*FwPlatformMessage)(FwHost *, const FlutterPlatformMessage *, void *);

typedef struct {
    const char *assets, *icu_data, *aot_library;
    const char *title, *app_id;
    FwSurfaceRole role;
    FwDecoration decoration;
    FwLayer layer;
    int width, height;       /* Logical pixels; layer-shell accepts zero. */
    unsigned anchors;
    int exclusive_zone;
    bool exclusive_keyboard, fullscreen, enable_impeller;
    double scale;            /* Zero selects the compositor's scale. */
    unsigned refresh_mhz;    /* Zero selects the output's refresh rate. */
    unsigned lead_us;
    unsigned msaa_samples;  /* 0 disables MSAA. */
    unsigned resize_hz;      /* XDG resize cap; 0 coalesces without a cap. */
    unsigned swap_interval;  /* 0 or 1; default 1. */
    bool trace_frames;
    unsigned duration_ms;    /* Zero runs until closed. */
    FwPlatformMessage message;
    void *userdata;
    const char *entrypoint;
    int dart_argc;
    const char *const *dart_argv;
    FwRenderer renderer;
    const char *const *window_titles; /* Optional null-terminated list of startup windows. */
} FwHostConfig;

typedef struct {
    const char *title, *app_id; /* NULL inherits the host defaults. */
    int width, height;         /* Logical pixels; zero inherits the host defaults. */
} FwWindowConfig;

/* All accessors and the message handler run on the platform thread.
 * The handler returns true when it owns the response (if any). */
void fw_host_config_init(FwHostConfig *config);
int fw_host_run(const FwHostConfig *config);
FlutterEngine fw_host_engine(FwHost *host);
struct wl_surface *fw_host_surface(FwHost *host);
struct wl_surface *fw_host_view_surface(FwHost *host, FlutterViewId view);
bool fw_host_view_from_surface(FwHost *host, struct wl_surface *surface, FlutterViewId *view);
struct wl_compositor *fw_host_compositor(FwHost *host);
/* Accepts a new xdg-toplevel with its own view ID. The surface becomes available
 * through fw_host_view_surface after asynchronous configuration and registration. */
bool fw_host_open_window(FwHost *host, const FwWindowConfig *config, FlutterViewId *view);
/* Requests removal of a secondary window. The implicit view is closed with the host. */
bool fw_host_close_window(FwHost *host, FlutterViewId view);
void fw_host_request_close(FwHost *host);
