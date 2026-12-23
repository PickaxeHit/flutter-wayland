#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>
#include "embedder.h"

typedef struct FwHost FwHost;
typedef enum { FW_XDG, FW_LAYER, FW_POPUP } FwSurfaceRole;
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
    int min_width, min_height; /* Optional XDG toplevel min size (0 = unset). */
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
    const char *output_name;          /* Optional wl_output name for FW_LAYER primary view. */
    bool enable_virtual_keyboard;     /* Opt-in: bind zwp_virtual_keyboard_v1 protocol. */
    bool enable_data_control;         /* Opt-in: bind ext_data_control_v1 clipboard monitor. */
    bool enable_screencopy;           /* Opt-in: bind ext_image_copy_capture_v1 + foreign toplevels. */
} FwHostConfig;

typedef struct {
    const char *title, *app_id; /* NULL inherits the host defaults. */
    const char *output_name;   /* Optional wl_output name for FW_LAYER (NULL = compositor default). */
    int width, height;         /* Logical pixels; zero inherits or stretches for layer-shell. */
    FwSurfaceRole role;        /* Default FW_XDG. */
    FwLayer layer;
    unsigned anchors;
    int exclusive_zone;
    int margin_top, margin_right, margin_bottom, margin_left;
    bool exclusive_keyboard;
    uint32_t keyboard_interactivity; /* 0=none, 1=exclusive, 2=on_demand (overrides exclusive_keyboard if non-zero). */
    FlutterViewId parent_view; /* Parent view ID for FW_POPUP (default 0). */
    int x, y;                  /* Anchor x, y in parent logical coordinates for FW_POPUP. */
    int anchor_width, anchor_height; /* Anchor rect size for FW_POPUP (default 1x1). */
    bool grab;                 /* Whether FW_POPUP grabs seat input on open. */
} FwWindowConfig;

/* All accessors and the message handler run on the platform thread.
 * The handler returns true when it owns the response (if any). */
void fw_host_config_init(FwHostConfig *config);
int fw_host_run(const FwHostConfig *config);
FlutterEngine fw_host_engine(FwHost *host);
struct wl_surface *fw_host_surface(FwHost *host);
struct wl_surface *fw_host_view_surface(FwHost *host, FlutterViewId view);
bool fw_host_view_from_surface(FwHost *host, struct wl_surface *surface, FlutterViewId *view);
struct wl_surface *fw_host_surface_for_view(FwHost *host, FlutterViewId view);
struct wl_compositor *fw_host_compositor(FwHost *host);
/* Accepts a new xdg-toplevel or layer-shell window with its own view ID. The surface
 * becomes available through fw_host_view_surface after configuration and registration. */
bool fw_host_open_window(FwHost *host, const FwWindowConfig *config, FlutterViewId *view);
/* Updates size, exclusive zone and margins of an existing layer-shell view. */
bool fw_host_configure_layer(FwHost *host, FlutterViewId view, int width, int height,
                             int exclusive_zone, int margin_top, int margin_right,
                             int margin_bottom, int margin_left);
/* Rebinds an existing layer-shell view to a specific wl_output by name (NULL = compositor default). */
bool fw_host_set_layer_output(FwHost *host, FlutterViewId view, const char *output_name);
/* Repositions and resizes an existing xdg_popup view. */
bool fw_host_configure_popup(FwHost *host, FlutterViewId view, int x, int y,
                             int width, int height);
void fw_host_set_serial(FwHost *host, uint32_t serial);
/* Sets the pointer input region of a view in logical coordinates.
 * Passing negative width or height resets the input region to the full surface. */
bool fw_host_set_input_region(FwHost *host, FlutterViewId view,
                              int x, int y, int width, int height);
typedef struct FwBlurRect {
    int x, y, width, height, radius;
} FwBlurRect;

/* Sets the compositor background blur region of a view in logical coordinates
 * via ext-background-effect-v1. Passing width <= 0 or height <= 0 clears blur. */
bool fw_host_set_blur_region(FwHost *host, FlutterViewId view,
                             int x, int y, int width, int height, int radius);
/* Sets multiple rounded blur rects on a single view (count == 0 clears blur). */
bool fw_host_set_blur_regions(FwHost *host, FlutterViewId view,
                              const FwBlurRect *rects, size_t count);
/* Updates keyboard interactivity of an existing layer-shell view. */
bool fw_host_set_keyboard_interactivity(FwHost *host, FlutterViewId view, bool exclusive);
/* Updates keyboard interactivity mode (0=none, 1=exclusive, 2=on_demand). */
bool fw_host_set_keyboard_interactivity_mode(FwHost *host, FlutterViewId view, uint32_t mode);
/* Enables or disables the lightweight click-outside dismiss backdrop below overlay popovers. */
bool fw_host_set_dismiss_backdrop(FwHost *host, bool enabled, int margin_top);
bool fw_host_set_dismiss_backdrop_on(FwHost *host, bool enabled, int margin_top, const char *output_name);
/* Requests removal of a secondary window. The implicit view is closed with the host. */
bool fw_host_close_window(FwHost *host, FlutterViewId view);
bool fw_host_set_title(FwHost *host, FlutterViewId view, const char *title);
/* Sets the solid ARGB background color for an XDG toplevel's resize backing subsurface. */
bool fw_host_set_background_color(FwHost *host, FlutterViewId view, uint32_t argb);
bool fw_host_start_move(FwHost *host, FlutterViewId view);
bool fw_host_start_resize(FwHost *host, FlutterViewId view, uint32_t edges);
bool fw_host_set_maximized(FwHost *host, FlutterViewId view, bool maximized);
bool fw_host_toggle_maximized(FwHost *host, FlutterViewId view);
bool fw_host_minimize(FwHost *host, FlutterViewId view);
void fw_host_request_close(FwHost *host);
