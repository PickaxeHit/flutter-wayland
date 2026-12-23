#pragma once

#include <flutter_wayland/host.h>
#include <flutter_wayland/input.h>
#include <flutter_wayland/clock.h>
#include "cursor.h"
#include "platform.h"
#include "vkb.h"
#include "data_control.h"
#include "screencopy.h"
#include "egl.h"
#include "vulkan.h"
#include "xdg-shell.h"
#include "xdg-decoration.h"
#include "wlr-layer-shell.h"
#include "presentation-time.h"
#include "viewporter.h"
#include "fractional-scale-v1.h"
#include "ext-background-effect-v1.h"

#include <glib.h>
#include <time.h>

typedef struct {
    FwHost *host;
    struct wl_output *proxy;
    uint32_t name;
    char *wl_name;
    int scale, refresh;
} Output;

typedef struct FwView {
    FwHost *host;
    FlutterViewId id;
    char *title, *app_id;
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *toplevel;
    struct xdg_popup *popup;
    FlutterViewId popup_parent_id;
    bool popup_elevated_parent;
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct zwlr_layer_surface_v1 *layer_surface;
    FwLayer layer_kind;
    unsigned layer_anchors;
    int layer_width, layer_height, layer_zone;
    int layer_margin_top, layer_margin_right, layer_margin_bottom, layer_margin_left;
    uint32_t layer_kbd_mode;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *fractional;
    struct ext_background_effect_surface_v1 *bg_effect;
    struct wl_surface *bg_surface;
    struct wl_subsurface *bg_subsurface;
    struct wp_viewport *bg_viewport;
    struct wl_buffer *bg_buffer;
    uint32_t *bg_pixel;
    uint32_t bg_argb;
    GHashTable *outputs;
    FwEglWindow *egl;
    FwVkWindow *vk;
    const FlutterPlatformMessageResponseHandle *open_response;
    int logical_w, logical_h, pending_w, pending_h, pixel_w, pixel_h;
    int cur_logical_w, cur_logical_h;
    int presented_logical_w, presented_logical_h, presented_pixel_w, presented_pixel_h;
    double presented_scale;
    unsigned refresh_mhz, fractional_scale;
    int integer_scale;
    double scale;
    bool configured, active, adding, closing, removing, presented, last_frame_empty, pending_blur;
    bool maximized, fullscreen, activated;
    bool has_wm_capabilities;
    bool can_window_menu, can_maximize, can_fullscreen, can_minimize;
    bool server_side_decorations;
    bool xdg_resize_pending;
    bool xdg_resize_acked;
    bool xdg_resize_in_flight;
    bool xdg_ack_pending;
    uint32_t xdg_resize_serial, xdg_ack_serial, popup_reposition_token;
    int xdg_resize_w, xdg_resize_h;
    int xdg_ack_logical_w, xdg_ack_logical_h;
    double xdg_ack_scale;
    gint64 xdg_resize_last;
    gint64 xdg_in_flight_since;
    gint64 open_start_us;
    FwBlurRect pending_blur_rects[32];
    size_t pending_blur_count;
} FwView;

typedef struct {
    FwHost *host;
    FlutterViewId view_id;
    gint64 submit_us;
} PresTrace;

typedef enum { JOB_ENGINE, JOB_VSYNC, JOB_ADD_VIEW, JOB_REMOVE_VIEW, JOB_RETRY_FRAME } JobType;

typedef struct {
    uint64_t deadline;
    JobType type;
    union {
        FlutterTask task;
        struct {
            intptr_t baton;
            uint64_t start_ns, target_ns;
            bool scheduled;
        } vsync;
        struct { FwView *view; bool success; } result;
    };
} Job;

struct FwHost {
    FwHostConfig config;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm;
    struct wl_seat *seat;
    uint32_t wm_version, last_serial;
    struct wl_buffer *backdrop_buffer;
    struct wl_surface *backdrop_surface;
    struct zwlr_layer_surface_v1 *backdrop_layer;
    struct wp_viewport *backdrop_viewport;
    char *backdrop_output;
    int backdrop_w, backdrop_h, backdrop_margin_top;
    bool backdrop_active, backdrop_configured;
    struct zxdg_decoration_manager_v1 *decoration_manager;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wp_presentation *presentation;
    struct wp_viewporter *viewporter;
    struct wp_fractional_scale_manager_v1 *fractional_manager;
    struct ext_background_effect_manager_v1 *bg_effect_manager;
    GPtrArray *outputs, *views;
    FwView *primary;
    FlutterViewId last_view_id;
    FwInput *input;
    FwCursor *cursor;
    FwPlatform *desktop;
    FwVkb *vkb;
    FwDataControl *data_control;
    FwScreencopy *screencopy;
    FwFrameClock clock;
    clockid_t presentation_clock;
    FwEgl *egl;
    FwVulkan *vk;
    FlutterEngine engine;
    FlutterEngineAOTData aot;
    GThread *platform;
    GMutex jobs_lock, surface_lock;
    GQueue jobs;
    int wake_fd;
    gint retry_scheduled, render_failed;
    bool closed, stopping;
    gint64 swap_report, swap_sum, swap_max, resize_report, resize_max;
    unsigned swap_count, resize_count, configure_count;
};

/* Internal helpers shared across host translation units. */
FwView *fw_host_find_view(FwHost *h, FlutterViewId id);
struct wl_output *fw_host_find_output_by_name(FwHost *h, const char *name);
FwView *fw_host_open_window_internal(FwHost *h, const FwWindowConfig *config);
struct json_object *fw_host_window_state_json(FwHost *h, FlutterViewId id);

/* Background blur (blur.c) */
bool fw_host_apply_blur_regions_locked(FwHost *h, FwView *v,
                                       const FwBlurRect *rects, size_t count);
bool fw_host_set_blur_regions_ex(FwHost *h, FlutterViewId id,
                                 const FwBlurRect *rects, size_t count,
                                 bool defer_commit);

/* Click-outside dismiss backdrop (backdrop.c) */
void fw_host_init_backdrop(FwHost *h, const char *output_name);
void fw_host_backdrop_unmatched_tap(void *data, struct wl_surface *surface);
void fw_host_destroy_backdrop(FwHost *h);

/* flutter_wayland/window method channel (window_channel.c) */
bool fw_window_message(FwHost *h, const FlutterPlatformMessage *message);
