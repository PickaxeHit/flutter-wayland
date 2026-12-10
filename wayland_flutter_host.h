#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>
#include "embedder.h"

typedef struct WfHost WfHost;
typedef enum { WF_XDG, WF_LAYER } WfSurfaceRole;
typedef enum { WF_DECORATION_AUTO, WF_DECORATION_SERVER, WF_DECORATION_NONE } WfDecoration;
typedef enum { WF_BACKGROUND, WF_BOTTOM, WF_TOP, WF_OVERLAY } WfLayer;
enum { WF_ANCHOR_TOP=1, WF_ANCHOR_BOTTOM=2, WF_ANCHOR_LEFT=4, WF_ANCHOR_RIGHT=8 };
typedef bool (*WfPlatformMessage)(WfHost *, const FlutterPlatformMessage *, void *);

typedef struct {
    const char *assets, *icu_data, *aot_library;
    const char *title, *app_id;
    WfSurfaceRole role;
    WfDecoration decoration;
    WfLayer layer;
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
    WfPlatformMessage message;
    void *userdata;
} WfHostConfig;

/* All accessors and the message handler run on the platform thread.
 * The handler returns true when it owns the response (if any). */
void wf_host_config_init(WfHostConfig *config);
int wf_host_run(const WfHostConfig *config);
FlutterEngine wf_host_engine(WfHost *host);
struct wl_surface *wf_host_surface(WfHost *host);
struct wl_compositor *wf_host_compositor(WfHost *host);
void wf_host_request_close(WfHost *host);
