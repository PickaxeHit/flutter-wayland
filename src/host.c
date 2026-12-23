#define _GNU_SOURCE
#include "host_internal.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t interrupted;
static void signal_handler(int sig) { (void)sig; interrupted = 1; }

static void wake(FwHost *h) {
    uint64_t n = 1;
    if (write(h->wake_fd, &n, sizeof(n)) < 0 && errno != EAGAIN && errno != EINTR)
        perror("eventfd");
}

static void enqueue(FwHost *h, Job *job);

FlutterEngine fw_host_engine(FwHost *h) { return h->engine; }
FwEgl *fw_host_egl(FwHost *h) { return h->egl; }
struct wl_compositor *fw_host_compositor(FwHost *h) { return h->compositor; }
void fw_host_request_close(FwHost *h) { h->closed = true; wake(h); }

static FwView *find_view(FwHost *h, FlutterViewId id) {
    for (guint i = 0; i < h->views->len; i++) {
        FwView *v = g_ptr_array_index(h->views, i);
        if (v->id == id) return v;
    }
    return NULL;
}

FwView *fw_host_find_view(FwHost *h, FlutterViewId id) { return find_view(h, id); }

struct wl_surface *fw_host_view_surface(FwHost *h, FlutterViewId id) {
    FwView *v = find_view(h, id);
    return v && v->active && !v->closing ? v->surface : NULL;
}

struct wl_surface *fw_host_surface(FwHost *h) { return h->primary ? h->primary->surface : NULL; }

static bool input_view(void *data, struct wl_surface *surface, double *scale, FlutterViewId *id) {
    FwHost *h = data;
    if (!surface) return false;
    for (guint i = 0; i < h->views->len; i++) {
        FwView *v = g_ptr_array_index(h->views, i);
        if (v->surface == surface && v->active && !v->closing) {
            if (scale) *scale = v->scale;
            if (id) *id = v->id;
            return true;
        }
    }
    return false;
}

bool fw_host_view_from_surface(FwHost *h, struct wl_surface *surface, FlutterViewId *id) {
    if (!surface) return false;
    for (guint i = 0; i < h->views->len; i++) {
        FwView *v = g_ptr_array_index(h->views, i);
        if (v->surface == surface && !v->closing) {
            if (id) *id = v->id;
            return true;
        }
    }
    return false;
}

struct wl_surface *fw_host_surface_for_view(FwHost *h, FlutterViewId id) {
    for (guint i = 0; i < h->views->len; i++) {
        FwView *v = g_ptr_array_index(h->views, i);
        if (v->id == id && !v->closing) return v->surface;
    }
    return NULL;
}

static void seat_handler(void *data, struct wl_seat *seat, uint32_t capabilities) {
    FwHost *h = data;
    h->seat = seat;
    fw_platform_seat(h->desktop, seat, capabilities);
    if (h->vkb) fw_vkb_set_seat(h->vkb, seat);
    if (h->data_control) fw_data_control_set_seat(h->data_control, seat);
}

static void serial_handler(void *data, uint32_t serial) {
    FwHost *h = data;
    h->last_serial = serial;
    fw_platform_serial(h->desktop, serial);
}

void fw_host_set_serial(FwHost *h, uint32_t serial) {
    if (h) h->last_serial = serial;
}

static void cursor_target(void *data, struct wl_pointer *pointer, uint32_t serial, bool entered) {
    FwHost *h = data;
    double scale;
    if (entered && input_view(h, fw_input_pointer_surface(h->input), &scale, NULL))
        fw_cursor_scale(h->cursor, scale);
    fw_cursor_pointer(h->cursor, pointer, serial, entered);
}

void fw_host_config_init(FwHostConfig *c) {
    *c = (FwHostConfig){
        .title = "Flutter", .app_id = "flutter-wayland",
        .role = FW_XDG, .layer = FW_TOP, .width = 960, .height = 540,
        .enable_impeller = true, .lead_us = 6500, .msaa_samples = 4, .swap_interval = 1, .resize_hz = 0
    };
}

static FlutterWindowMetricsEvent view_metrics(FwView *v) {
    return (FlutterWindowMetricsEvent){.struct_size = sizeof(FlutterWindowMetricsEvent),
        .width = v->pixel_w, .height = v->pixel_h, .pixel_ratio = v->scale, .view_id = v->id};
}

static void metrics(FwView *v) {
    FwHost *h = v->host;
    if (!h->engine || !v->active || v->closing) return;
    FlutterWindowMetricsEvent m = view_metrics(v);
    FlutterEngineSendWindowMetricsEvent(h->engine, &m);
    if (fw_input_pointer_surface(h->input) == v->surface) fw_cursor_scale(h->cursor, v->scale);
}

static void apply_toplevel_viewport_locked(FwView *v, int target_w, int target_h,
    int buf_logical_w, int buf_logical_h, int buf_pixel_w, int buf_pixel_h, double buf_scale) {
    if (!v->toplevel || !v->viewport || target_w <= 0 || target_h <= 0 ||
        buf_logical_w <= 0 || buf_logical_h <= 0 || buf_pixel_w <= 0 || buf_pixel_h <= 0)
        return;
    int crop_w = MIN(target_w, buf_logical_w);
    int crop_h = MIN(target_h, buf_logical_h);
    int crop_px_w = (crop_w == buf_logical_w)
        ? buf_pixel_w
        : CLAMP((int)llround(crop_w * buf_scale), 1, buf_pixel_w);
    int crop_px_h = (crop_h == buf_logical_h)
        ? buf_pixel_h
        : CLAMP((int)llround(crop_h * buf_scale), 1, buf_pixel_h);
    wl_surface_set_buffer_scale(v->surface, 1);
    wp_viewport_set_source(v->viewport, wl_fixed_from_int(0), wl_fixed_from_int(0),
        wl_fixed_from_int(crop_px_w), wl_fixed_from_int(crop_px_h));
    wp_viewport_set_destination(v->viewport, crop_w, crop_h);
    if (v->bg_surface && v->bg_viewport && v->bg_buffer) {
        wp_viewport_set_destination(v->bg_viewport, target_w, target_h);
        wl_surface_attach(v->bg_surface, v->bg_buffer, 0, 0);
        wl_surface_damage_buffer(v->bg_surface, 0, 0, 1, 1);
        wl_surface_commit(v->bg_surface);
    }
    if (v->xdg) {
        xdg_surface_set_window_geometry(v->xdg, 0, 0, target_w, target_h);
    }
}

static void resize_with_ack(FwView *v, bool ack, uint32_t serial, bool latch) {
    FwHost *h = v->host;
    if (!v->surface || !v->configured || v->closing) return;
    double scale = h->config.scale > 0 ? h->config.scale :
        (v->fractional_scale ? v->fractional_scale / 120.0 : MAX(1, v->integer_scale));
    scale = CLAMP(scale, 0.1, 8.0);
    if (!v->viewport) scale = ceil(scale);
    int w = MAX(1, (int)llround(MIN(v->logical_w * scale, INT_MAX)));
    int ht = MAX(1, (int)llround(MIN(v->logical_h * scale, INT_MAX)));
    bool changed = w != v->pixel_w || ht != v->pixel_h || scale != v->scale;
    gint64 lock_start = g_get_monotonic_time();
    g_mutex_lock(&h->surface_lock);
    gint64 lock_wait = g_get_monotonic_time() - lock_start;
    v->scale = scale; v->pixel_w = w; v->pixel_h = ht;
    bool instant_bg = v->toplevel && v->bg_surface && v->bg_viewport && v->bg_buffer;
    if (latch && ack && changed) {
        /* Latch ack_configure and viewport destination to commit atomically
         * with the matching-size buffer in before_present_locked(). */
        v->xdg_ack_pending = true;
        v->xdg_ack_serial = serial;
        v->xdg_ack_logical_w = v->logical_w;
        v->xdg_ack_logical_h = v->logical_h;
        v->xdg_ack_scale = scale;
        v->xdg_resize_in_flight = true;
        v->xdg_in_flight_since = g_get_monotonic_time();
    } else {
        if (ack) {
            if (v->xdg_ack_pending) {
                v->xdg_ack_serial = serial;
            } else {
                xdg_surface_ack_configure(v->xdg, serial);
            }
        }
        if (instant_bg && changed) {
            v->xdg_resize_in_flight = true;
            v->xdg_in_flight_since = g_get_monotonic_time();
        }
        if (!v->xdg_ack_pending && !(instant_bg && v->presented)) {
            if (v->viewport) {
                wl_surface_set_buffer_scale(v->surface, 1);
                wp_viewport_set_destination(v->viewport, v->logical_w, v->logical_h);
            } else wl_surface_set_buffer_scale(v->surface, (int)scale);
        }
    }
    if (changed && v->egl) fw_egl_window_resize(v->egl, w, ht);
    if (changed) v->last_frame_empty = false;
    g_mutex_unlock(&h->surface_lock);
    if (h->config.trace_frames && changed) {
        gint64 now = g_get_monotonic_time();
        if (!h->resize_report) h->resize_report = now;
        h->resize_count++;
        h->resize_max = MAX(h->resize_max, lock_wait);
        if (now-h->resize_report >= G_USEC_PER_SEC || lock_wait >= 20000) {
            fprintf(stderr, "FW_RESIZE n=%u configures=%u view=%" G_GINT64_FORMAT
                " logical=%dx%d buffer=%dx%d max_lock_us=%" G_GINT64_FORMAT "\n",
                h->resize_count, h->configure_count, (gint64)v->id, v->logical_w, v->logical_h, w, ht, h->resize_max);
            h->resize_report=now; h->resize_count=0; h->configure_count=0; h->resize_max=0;
        }
    }
    if (changed) metrics(v);
}

static void update_output(FwView *v) {
    FwHost *h = v->host;
    int scale = 1;
    unsigned refresh = 60000;
    bool have = false;
    for (guint i = 0; i < h->outputs->len; i++) {
        Output *o = g_ptr_array_index(h->outputs, i);
        if (g_hash_table_contains(v->outputs, o->proxy)) {
            scale = MAX(scale, o->scale);
            refresh = have ? MAX(refresh, (unsigned)o->refresh) : (unsigned)o->refresh;
            have = true;
        }
    }
    if (!have && h->outputs->len) {
        Output *o = g_ptr_array_index(h->outputs, 0);
        scale = o->scale; refresh = o->refresh;
    }
    if (h->config.refresh_mhz) refresh = h->config.refresh_mhz;
    if (v == h->primary && (refresh != v->refresh_mhz || !h->clock.period_ns)) {
        h->clock = (FwFrameClock){
            .period_ns = UINT64_C(1000000000000) / MAX(1u, refresh),
            .lead_ns = (uint64_t)h->config.lead_us * 1000
        };
    }
    v->refresh_mhz = refresh;
    v->integer_scale = MAX(1, scale);
    resize_with_ack(v, false, 0, false);
}

static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
    int32_t pw, int32_t ph, int32_t sub, const char *make, const char *model, int32_t transform) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub;
    (void)make; (void)model; (void)transform;
}
static void output_mode(void *d, struct wl_output *o, uint32_t flags,
    int32_t w, int32_t ht, int32_t refresh) {
    (void)o; (void)w; (void)ht;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && refresh > 0) ((Output *)d)->refresh = refresh;
}
static void output_scale(void *d, struct wl_output *o, int32_t scale) {
    (void)o; ((Output *)d)->scale = MAX(1, scale);
}
static void output_done(void *d, struct wl_output *o) {
    (void)o; FwHost *h = ((Output *)d)->host;
    for (guint i = 0; i < h->views->len; i++) update_output(g_ptr_array_index(h->views, i));
}
static void output_name(void *d, struct wl_output *o, const char *name) {
    (void)o;
    Output *out = d;
    g_free(out->wl_name);
    out->wl_name = g_strdup(name);
}
static void output_description(void *d, struct wl_output *o, const char *desc) {
    (void)d; (void)o; (void)desc;
}
static const struct wl_output_listener output_listener = {
    .geometry=output_geometry, .mode=output_mode, .done=output_done, .scale=output_scale,
    .name=output_name, .description=output_description,
};
static struct wl_output *find_output_by_name(FwHost *h, const char *name) {
    if (!h || !name || !name[0]) return NULL;
    for (guint i = 0; i < h->outputs->len; i++) {
        Output *o = g_ptr_array_index(h->outputs, i);
        if (o->wl_name && !strcmp(o->wl_name, name)) return o->proxy;
    }
    return NULL;
}
struct wl_output *fw_host_find_output_by_name(FwHost *h, const char *name) {
    return find_output_by_name(h, name);
}
static void surface_enter(void *d, struct wl_surface *s, struct wl_output *o) {
    (void)s; FwView *v = d;
    g_hash_table_add(v->outputs, o);
    update_output(v);
}
static void surface_leave(void *d, struct wl_surface *s, struct wl_output *o) {
    (void)s; FwView *v = d;
    g_hash_table_remove(v->outputs, o);
    update_output(v);
}
static const struct wl_surface_listener surface_listener = {
    .enter=surface_enter, .leave=surface_leave
};
static void preferred_scale(void *d, struct wp_fractional_scale_v1 *f, uint32_t scale) {
    (void)f; FwView *v = d;
    v->fractional_scale = scale;
    resize_with_ack(v, false, 0, false);
}
static const struct wp_fractional_scale_v1_listener fractional_listener = {
    .preferred_scale=preferred_scale
};

static void presentation_sync(void *d, struct wp_presentation_feedback *f, struct wl_output *o) {
    (void)d; (void)f; (void)o;
}
static void presented(void *d, struct wp_presentation_feedback *f, uint32_t hi,
    uint32_t lo, uint32_t ns, uint32_t refresh_ns, uint32_t sh, uint32_t sl, uint32_t flags) {
    FwHost *h = d;
    (void)sh; (void)sl; (void)flags;
    uint64_t t = (((uint64_t)hi << 32) | lo) * UINT64_C(1000000000) + ns;
    if (!h->config.refresh_mhz && refresh_ns >= 1000000 && refresh_ns <= 100000000) {
        uint64_t p = h->clock.period_ns;
        if (p > refresh_ns + 500000 || refresh_ns > p + 500000) {
            h->clock.period_ns = refresh_ns; h->clock.last_target_ns = 0;
        }
    }
    fw_clock_update(&h->clock, t, h->presentation_clock == CLOCK_MONOTONIC,
                    h->config.refresh_mhz != 0);
    wp_presentation_feedback_destroy(f);
}
static void discarded(void *d, struct wp_presentation_feedback *f) {
    (void)d; wp_presentation_feedback_destroy(f);
}
static const struct wp_presentation_feedback_listener feedback_listener = {
    .sync_output=presentation_sync, .presented=presented, .discarded=discarded
};
static void trace_presented(void *d, struct wp_presentation_feedback *f, uint32_t hi,
    uint32_t lo, uint32_t ns, uint32_t refresh_ns, uint32_t sh, uint32_t sl, uint32_t flags) {
    PresTrace *pt = d;
    FwHost *h = pt->host;
    (void)sh; (void)sl; (void)flags;
    uint64_t t = (((uint64_t)hi << 32) | lo) * UINT64_C(1000000000) + ns;
    if (pt->view_id == 0) {
        if (!h->config.refresh_mhz && refresh_ns >= 1000000 && refresh_ns <= 100000000) {
            uint64_t p = h->clock.period_ns;
            if (p > refresh_ns + 500000 || refresh_ns > p + 500000) {
                h->clock.period_ns = refresh_ns; h->clock.last_target_ns = 0;
            }
        }
        fw_clock_update(&h->clock, t, h->presentation_clock == CLOCK_MONOTONIC,
                        h->config.refresh_mhz != 0);
    }
    gint64 cb_us = g_get_monotonic_time() - pt->submit_us;
    fprintf(stderr, "FW_PRES view=%" G_GINT64_FORMAT " t_us=%" G_GUINT64_FORMAT " cb_us=%" G_GINT64_FORMAT " refresh_ns=%u\n",
            (gint64)pt->view_id, (guint64)(t / 1000), cb_us, refresh_ns);
    g_free(pt);
    wp_presentation_feedback_destroy(f);
}
static void trace_discarded(void *d, struct wp_presentation_feedback *f) {
    PresTrace *pt = d;
    fprintf(stderr, "FW_PRES_DISC view=%" G_GINT64_FORMAT "\n", (gint64)pt->view_id);
    g_free(pt);
    wp_presentation_feedback_destroy(f);
}
static const struct wp_presentation_feedback_listener trace_feedback_listener = {
    .sync_output=presentation_sync, .presented=trace_presented, .discarded=trace_discarded
};
static void clock_id(void *d, struct wp_presentation *p, uint32_t id) {
    (void)p; ((FwHost *)d)->presentation_clock = (clockid_t)id;
}
static const struct wp_presentation_listener presentation_listener = {.clock_id=clock_id};

static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t serial) {
    (void)d; xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_listener = {.ping=wm_ping};
static struct json_object *build_window_state_json(FwView *v) {
    struct json_object *obj = json_object_new_object();
    json_object_object_add(obj, "viewId", json_object_new_int64(v->id));
    json_object_object_add(obj, "maximized", json_object_new_boolean(v->maximized));
    json_object_object_add(obj, "fullscreen", json_object_new_boolean(v->fullscreen));
    json_object_object_add(obj, "activated", json_object_new_boolean(v->activated));
    json_object_object_add(obj, "hasWmCapabilities", json_object_new_boolean(v->has_wm_capabilities));
    json_object_object_add(obj, "canWindowMenu", json_object_new_boolean(v->can_window_menu));
    json_object_object_add(obj, "canMaximize", json_object_new_boolean(v->can_maximize));
    json_object_object_add(obj, "canFullscreen", json_object_new_boolean(v->can_fullscreen));
    json_object_object_add(obj, "canMinimize", json_object_new_boolean(v->can_minimize));
    json_object_object_add(obj, "serverSideDecorations", json_object_new_boolean(v->server_side_decorations));
    return obj;
}
static void emit_window_state(FwView *v) {
    if (v->host && v->host->engine && !v->host->stopping) {
        fw_send_call(v->host->engine, "flutter_wayland/window", "windowStateChanged",
                     build_window_state_json(v));
    }
}
struct json_object *fw_host_window_state_json(FwHost *h, FlutterViewId id) {
    FwView *v = fw_host_find_view(h, id);
    if (!v) return NULL;
    return build_window_state_json(v);
}
static void decoration_configure(void *d, struct zxdg_toplevel_decoration_v1 *obj, uint32_t mode) {
    (void)obj;
    FwView *v = d;
    bool ssd = (mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    fprintf(stderr,"XDG decoration: %s (compositor selected)\n", ssd?"server-side":"client-side (no native frame drawn)");
    if (v && v->server_side_decorations != ssd) {
        v->server_side_decorations = ssd;
        emit_window_state(v);
    }
}
static const struct zxdg_toplevel_decoration_v1_listener decoration_listener = {.configure=decoration_configure};
static void top_configure(void *d, struct xdg_toplevel *top, int32_t w, int32_t ht,
    struct wl_array *states) {
    (void)top; FwView *v = d;
    v->pending_w = w; v->pending_h = ht;
    bool maximized = false, fullscreen = false, activated = false;
    if (states) {
        uint32_t *st;
        wl_array_for_each(st, states) {
            if (*st == XDG_TOPLEVEL_STATE_MAXIMIZED) maximized = true;
            else if (*st == XDG_TOPLEVEL_STATE_FULLSCREEN) fullscreen = true;
            else if (*st == XDG_TOPLEVEL_STATE_ACTIVATED) activated = true;
        }
    }
    if (v->maximized != maximized || v->fullscreen != fullscreen || v->activated != activated) {
        v->maximized = maximized;
        v->fullscreen = fullscreen;
        v->activated = activated;
        emit_window_state(v);
    }
}
static void top_close(void *d, struct xdg_toplevel *top) {
    (void)top;
    FwView *v = d;
    if (v->id == 0) fw_platform_request_exit(v->host->desktop);
    else fw_host_close_window(v->host, v->id);
}
static void top_configure_bounds(void *d, struct xdg_toplevel *top, int32_t w, int32_t ht) {
    (void)d; (void)top; (void)w; (void)ht;
}
static void top_wm_capabilities(void *d, struct xdg_toplevel *top, struct wl_array *capabilities) {
    (void)top;
    FwView *v = d;
    bool can_window_menu = false, can_maximize = false, can_fullscreen = false, can_minimize = false;
    if (capabilities) {
        uint32_t *cap;
        wl_array_for_each(cap, capabilities) {
            if (*cap == XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU) can_window_menu = true;
            else if (*cap == XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE) can_maximize = true;
            else if (*cap == XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN) can_fullscreen = true;
            else if (*cap == XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE) can_minimize = true;
        }
    }
    if (!v->has_wm_capabilities ||
        v->can_window_menu != can_window_menu ||
        v->can_maximize != can_maximize ||
        v->can_fullscreen != can_fullscreen ||
        v->can_minimize != can_minimize) {
        v->has_wm_capabilities = true;
        v->can_window_menu = can_window_menu;
        v->can_maximize = can_maximize;
        v->can_fullscreen = can_fullscreen;
        v->can_minimize = can_minimize;
        emit_window_state(v);
    }
}
static const struct xdg_toplevel_listener top_listener = {
    .configure=top_configure,
    .close=top_close,
    .configure_bounds=top_configure_bounds,
    .wm_capabilities=top_wm_capabilities,
};
/* Coalesce configures while a resize frame is in flight and release on present.
 * The first configure is synchronous so the initial surface has a valid size. */
static void apply_xdg_resize(FwView *v) {
    bool was_configured = v->configured;
    bool already_acked = v->xdg_resize_acked;
    v->logical_w = v->xdg_resize_w;
    v->logical_h = v->xdg_resize_h;
    if (v->cur_logical_w <= 0 || !already_acked) {
        v->cur_logical_w = v->logical_w;
        v->cur_logical_h = v->logical_h;
    }
    v->xdg_resize_pending = false;
    v->xdg_resize_acked = false;
    v->configured = true;
    v->xdg_resize_last = g_get_monotonic_time();
    resize_with_ack(v, !already_acked, v->xdg_resize_serial, was_configured && !already_acked);
}
static int xdg_resize_delay(FwView *v) {
    if (!v->xdg_resize_pending) return 1000;
    gint64 now = g_get_monotonic_time();
    g_mutex_lock(&v->host->surface_lock);
    bool in_flight = v->xdg_resize_in_flight;
    gint64 since = v->xdg_in_flight_since;
    g_mutex_unlock(&v->host->surface_lock);
    if (in_flight) {
        gint64 timeout_left = since + 100000 - now; /* 100ms safety fallback */
        if (timeout_left > 0) return (int)((timeout_left + 999) / 1000);
        g_mutex_lock(&v->host->surface_lock);
        v->xdg_resize_in_flight = false;
        g_mutex_unlock(&v->host->surface_lock);
    }
    unsigned hz_mhz = v->host->config.resize_hz
        ? v->host->config.resize_hz * 1000u
        : (v->refresh_mhz ? v->refresh_mhz : 60000u);
    gint64 period = (G_USEC_PER_SEC * 1000LL + hz_mhz - 1) / hz_mhz;
    gint64 left = v->xdg_resize_last + period - now;
    return left > 0 ? (int)((left + 999) / 1000) : 0;
}
static void xdg_configure(void *d, struct xdg_surface *s, uint32_t serial) {
    (void)s; FwView *v = d;
    FwHost *h = v->host;
    int w = v->pending_w > 0 ? v->pending_w : (v->xdg_resize_pending ? v->xdg_resize_w : v->logical_w);
    int ht = v->pending_h > 0 ? v->pending_h : (v->xdg_resize_pending ? v->xdg_resize_h : v->logical_h);
    v->xdg_resize_w = w; v->xdg_resize_h = ht;
    v->xdg_resize_serial = serial;
    v->xdg_resize_pending = true;
    v->xdg_resize_acked = false;
    h->configure_count++;
    if (!v->configured) {
        v->cur_logical_w = w;
        v->cur_logical_h = ht;
        apply_xdg_resize(v);
        return;
    }
    if (v->toplevel && v->viewport && v->bg_surface && v->bg_viewport && v->bg_buffer) {
        g_mutex_lock(&h->surface_lock);
        v->cur_logical_w = w;
        v->cur_logical_h = ht;
        xdg_surface_ack_configure(v->xdg, serial);
        v->xdg_ack_pending = false;
        v->xdg_resize_acked = true;
        if (v->presented && v->presented_logical_w > 0 && v->presented_logical_h > 0 &&
            v->presented_pixel_w > 0 && v->presented_pixel_h > 0) {
            apply_toplevel_viewport_locked(v, w, ht,
                v->presented_logical_w, v->presented_logical_h,
                v->presented_pixel_w, v->presented_pixel_h, v->presented_scale);
            wl_surface_commit(v->surface);
        }
        g_mutex_unlock(&h->surface_lock);
        wl_display_flush(h->display);
    }
}
static const struct xdg_surface_listener xdg_listener = {.configure=xdg_configure};
static void popup_configure(void *d, struct xdg_popup *p,
    int32_t x, int32_t y, int32_t w, int32_t ht) {
    (void)p; (void)x; (void)y;
    FwView *v = d;
    v->pending_w = w;
    v->pending_h = ht;
}
static void popup_done(void *d, struct xdg_popup *p) {
    (void)p;
    FwView *v = d;
    if (v->id == 0) fw_host_request_close(v->host);
    else fw_host_close_window(v->host, v->id);
}
#ifdef XDG_POPUP_REPOSITIONED_SINCE_VERSION
static void popup_repositioned(void *d, struct xdg_popup *p, uint32_t token) {
    (void)d; (void)p; (void)token;
}
#endif
static const struct xdg_popup_listener popup_listener = {
    .configure = popup_configure,
    .popup_done = popup_done,
#ifdef XDG_POPUP_REPOSITIONED_SINCE_VERSION
    .repositioned = popup_repositioned,
#endif
};
static void layer_configure(void *d, struct zwlr_layer_surface_v1 *s,
    uint32_t serial, uint32_t w, uint32_t ht) {
    FwView *v = d;
    zwlr_layer_surface_v1_ack_configure(s, serial);
    if (w) v->logical_w = w;
    if (ht) v->logical_h = ht;
    v->configured = true; resize_with_ack(v, false, 0, false);
}
static void layer_close(void *d, struct zwlr_layer_surface_v1 *s) {
    (void)s; FwView *v = d;
    if (v->id == 0) fw_host_request_close(v->host);
    else fw_host_close_window(v->host, v->id);
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure=layer_configure, .closed=layer_close
};

static void global(void *d, struct wl_registry *r, uint32_t n, const char *s, uint32_t v) {
    FwHost *h = d;
    if (!strcmp(s, wl_shm_interface.name) && !h->shm)
        h->shm = wl_registry_bind(r, n, &wl_shm_interface, 1);
    else if (!strcmp(s, wl_subcompositor_interface.name) && !h->subcompositor)
        h->subcompositor = wl_registry_bind(r, n, &wl_subcompositor_interface, 1);
    if (!strcmp(s, wl_compositor_interface.name) && !h->compositor && v >= 3)
        h->compositor = wl_registry_bind(r,n,&wl_compositor_interface,MIN(v,4));
    else if (!strcmp(s, xdg_wm_base_interface.name) && !h->wm) {
        h->wm_version = MIN(v, 5u);
        h->wm = wl_registry_bind(r,n,&xdg_wm_base_interface,h->wm_version);
        xdg_wm_base_add_listener(h->wm,&wm_listener,h);
    } else if (!strcmp(s,zxdg_decoration_manager_v1_interface.name) && !h->decoration_manager) {
        h->decoration_manager=wl_registry_bind(r,n,&zxdg_decoration_manager_v1_interface,1);
    } else if (!strcmp(s,zwlr_layer_shell_v1_interface.name) && !h->layer_shell)
        h->layer_shell = wl_registry_bind(r,n,&zwlr_layer_shell_v1_interface,1);
    else if (!strcmp(s,wp_presentation_interface.name) && !h->presentation) {
        h->presentation = wl_registry_bind(r,n,&wp_presentation_interface,1);
        wp_presentation_add_listener(h->presentation,&presentation_listener,h);
    } else if (!strcmp(s,wp_viewporter_interface.name) && !h->viewporter)
        h->viewporter = wl_registry_bind(r,n,&wp_viewporter_interface,1);
    else if (!strcmp(s,wp_fractional_scale_manager_v1_interface.name) && !h->fractional_manager)
        h->fractional_manager = wl_registry_bind(r,n,&wp_fractional_scale_manager_v1_interface,1);
    else if (!strcmp(s,ext_background_effect_manager_v1_interface.name) && !h->bg_effect_manager)
        h->bg_effect_manager = wl_registry_bind(r,n,&ext_background_effect_manager_v1_interface,1);
    else if (!strcmp(s,wl_output_interface.name) && v >= 2) {
        Output *o = g_new0(Output,1);
        o->host=h; o->name=n; o->scale=1; o->refresh=60000;
        o->proxy=wl_registry_bind(r,n,&wl_output_interface, v < 4 ? v : 4);
        wl_output_add_listener(o->proxy,&output_listener,o);
        g_ptr_array_add(h->outputs,o);
    } else if (!fw_platform_bind_global(h->desktop,r,n,s,v) &&
               !fw_cursor_bind_global(h->cursor,r,n,s,v) &&
               !(h->vkb && fw_vkb_bind_global(h->vkb,r,n,s,v)) &&
               !(h->data_control && fw_data_control_bind_global(h->data_control,r,n,s,v)) &&
               !(h->screencopy && fw_screencopy_bind_global(h->screencopy,r,n,s,v)))
        fw_input_bind_global(h->input,r,n,s,v);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t n) {
    (void)r; FwHost *h = d;
    fw_input_remove_global(h->input,n);
    for (guint i=0; i<h->outputs->len; i++) {
        Output *o=g_ptr_array_index(h->outputs,i);
        if (o->name==n) {
            g_ptr_array_remove_index(h->outputs, i);
            for (guint j = 0; j < h->views->len; j++) {
                FwView *v = g_ptr_array_index(h->views, j);
                g_hash_table_remove(v->outputs, o->proxy);
                update_output(v);
            }
            wl_output_destroy(o->proxy);
            g_free(o->wl_name);
            g_free(o);
            break;
        }
    }
}
static const struct wl_registry_listener registry_listener = {.global=global,.global_remove=global_remove};

static bool init_wayland(FwHost *h) {
    h->display = wl_display_connect(NULL);
    if (!h->display) { perror("wl_display_connect"); return false; }
    if (h->vkb) fw_vkb_set_display(h->vkb, h->display);
    if (h->data_control) fw_data_control_set_display(h->data_control, h->display);
    h->registry = wl_display_get_registry(h->display);
    wl_registry_add_listener(h->registry,&registry_listener,h);
    if (wl_display_roundtrip(h->display)<0 || wl_display_roundtrip(h->display)<0) return false;
    if (!h->compositor || (h->config.role==FW_LAYER ? !h->layer_shell : !h->wm)) {
        fprintf(stderr,"Required Wayland surface role is unavailable\n"); return false;
    }
    return true;
}

static void detach_popup_locked(FwView *v);

static void destroy_view(FwView *v) {
    FwHost *h = v->host;
    gint64 t0 = h->config.trace_frames ? g_get_monotonic_time() : 0;
    if (v->surface) {
        fw_input_forget_surface(h->input, v->surface);
        fw_platform_forget_surface(h->desktop, v->surface);
    }
    g_mutex_lock(&h->surface_lock);
    g_ptr_array_remove_fast(h->views, v);
    fw_egl_window_destroy(v->egl);
    gint64 t_vk0 = h->config.trace_frames ? g_get_monotonic_time() : 0;
    fw_vk_window_destroy(v->vk);
    gint64 vk_us = h->config.trace_frames ? (g_get_monotonic_time() - t_vk0) : 0;
    if (v->bg_effect) ext_background_effect_surface_v1_destroy(v->bg_effect);
    if (v->bg_viewport) wp_viewport_destroy(v->bg_viewport);
    if (v->bg_subsurface) wl_subsurface_destroy(v->bg_subsurface);
    if (v->bg_surface) wl_surface_destroy(v->bg_surface);
    if (v->bg_buffer) wl_buffer_destroy(v->bg_buffer);
    if (v->bg_pixel && v->bg_pixel != MAP_FAILED) munmap(v->bg_pixel, 4);
    if (v->fractional) wp_fractional_scale_v1_destroy(v->fractional);
    if (v->viewport) wp_viewport_destroy(v->viewport);
    if (v->decoration) zxdg_toplevel_decoration_v1_destroy(v->decoration);
    if (v->toplevel) xdg_toplevel_destroy(v->toplevel);
    if (v->popup) detach_popup_locked(v);
    if (v->xdg) xdg_surface_destroy(v->xdg);
    if (v->layer_surface) zwlr_layer_surface_v1_destroy(v->layer_surface);
    if (v->surface) wl_surface_destroy(v->surface);
    g_mutex_unlock(&h->surface_lock);
    if (h->config.trace_frames) {
        fprintf(stderr, "FW_VIEW_DESTROY view=%" G_GINT64_FORMAT " vk_us=%" G_GINT64_FORMAT " total_us=%" G_GINT64_FORMAT "\n",
                (gint64)v->id, vk_us, g_get_monotonic_time() - t0);
    }
    if (h->primary == v) h->primary = NULL;
    g_hash_table_unref(v->outputs);
    g_free(v->title);
    g_free(v->app_id);
    g_free(v);
}

static FwView *start_view(FwHost *h, FlutterViewId id, const FwWindowConfig *config) {
    FwView *v = g_new0(FwView, 1);
    v->host = h;
    v->id = id;
    v->open_start_us = g_get_monotonic_time();
    v->title = g_strdup(config->title ? config->title : h->config.title);
    v->app_id = g_strdup(config->app_id ? config->app_id : h->config.app_id);
    v->logical_w = config->width > 0 ? config->width : (h->config.width > 0 ? h->config.width : 960);
    v->logical_h = config->height > 0 ? config->height : (h->config.height > 0 ? h->config.height : 540);
    v->integer_scale = 1;
    v->outputs = g_hash_table_new(g_direct_hash, g_direct_equal);
    g_mutex_lock(&h->surface_lock);
    g_ptr_array_add(h->views, v);
    if (id == 0) h->primary = v;
    g_mutex_unlock(&h->surface_lock);
    v->surface=wl_compositor_create_surface(h->compositor);
    if (!v->surface) {
        destroy_view(v);
        return NULL;
    }
    wl_surface_add_listener(v->surface,&surface_listener,v);
    if (h->viewporter) v->viewport=wp_viewporter_get_viewport(h->viewporter,v->surface);
    if (h->fractional_manager && v->viewport) {
        v->fractional=wp_fractional_scale_manager_v1_get_fractional_scale(h->fractional_manager,v->surface);
        wp_fractional_scale_v1_add_listener(v->fractional,&fractional_listener,v);
    }
    bool is_layer = (id == 0 && h->config.role == FW_LAYER) || (id != 0 && config->role == FW_LAYER);
    bool is_popup = (id != 0 && config->role == FW_POPUP);
    if (is_layer) {
        FwLayer layer = id == 0 ? h->config.layer : config->layer;
        int w = id == 0 ? h->config.width : config->width;
        int ht = id == 0 ? h->config.height : config->height;
        unsigned anchors = id == 0 ? h->config.anchors : config->anchors;
        int zone = id == 0 ? h->config.exclusive_zone : config->exclusive_zone;
        uint32_t kbd_mode = id == 0
            ? (h->config.exclusive_keyboard ? 1u : 0u)
            : (config->keyboard_interactivity ? config->keyboard_interactivity
                                              : (config->exclusive_keyboard ? 1u : 0u));
        const char *out_name = id == 0 ? h->config.output_name : config->output_name;
        struct wl_output *target_output = find_output_by_name(h, out_name);
        v->layer_kind = layer;
        v->layer_anchors = anchors;
        v->layer_width = w;
        v->layer_height = ht;
        v->layer_zone = zone;
        v->layer_margin_top = id != 0 ? config->margin_top : 0;
        v->layer_margin_right = id != 0 ? config->margin_right : 0;
        v->layer_margin_bottom = id != 0 ? config->margin_bottom : 0;
        v->layer_margin_left = id != 0 ? config->margin_left : 0;
        v->layer_kbd_mode = kbd_mode;
        v->layer_surface=zwlr_layer_shell_v1_get_layer_surface(h->layer_shell,v->surface,target_output,
            layer,v->app_id);
        zwlr_layer_surface_v1_add_listener(v->layer_surface,&layer_listener,v);
        zwlr_layer_surface_v1_set_size(v->layer_surface,w,ht);
        zwlr_layer_surface_v1_set_anchor(v->layer_surface,anchors);
        zwlr_layer_surface_v1_set_exclusive_zone(v->layer_surface,zone);
        if (id != 0 && (config->margin_top || config->margin_right ||
                        config->margin_bottom || config->margin_left)) {
            zwlr_layer_surface_v1_set_margin(v->layer_surface,
                config->margin_top, config->margin_right,
                config->margin_bottom, config->margin_left);
        }
        enum zwlr_layer_surface_v1_keyboard_interactivity kbd_target =
            kbd_mode == 1 ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE :
            (kbd_mode == 2 ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND :
                             ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        zwlr_layer_surface_v1_set_keyboard_interactivity(v->layer_surface, kbd_target);
    } else if (is_popup) {
        FwView *parent = find_view(h, config->parent_view);
        if (!parent || !parent->surface || (!parent->xdg && !parent->layer_surface)) {
            destroy_view(v);
            return NULL;
        }
        int w = config->width > 0 ? config->width : 320;
        int ht = config->height > 0 ? config->height : 200;
        int aw = config->anchor_width > 0 ? config->anchor_width : 1;
        int ah = config->anchor_height > 0 ? config->anchor_height : 1;
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(h->wm);
        if (!pos) {
            destroy_view(v);
            return NULL;
        }
        xdg_positioner_set_size(pos, w, ht);
        xdg_positioner_set_anchor_rect(pos, config->x, config->y, aw, ah);
        xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        xdg_positioner_set_constraint_adjustment(pos,
            XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
            XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);

        v->xdg = xdg_wm_base_get_xdg_surface(h->wm, v->surface);
        xdg_surface_add_listener(v->xdg, &xdg_listener, v);
        v->popup = xdg_surface_get_popup(v->xdg,
            parent->layer_surface ? NULL : parent->xdg, pos);
        xdg_positioner_destroy(pos);
        if (!v->popup) {
            destroy_view(v);
            return NULL;
        }
        xdg_popup_add_listener(v->popup, &popup_listener, v);
        v->popup_parent_id = parent->id;
        if (parent->layer_surface) {
            if (parent->layer_kbd_mode == 0) {
                zwlr_layer_surface_v1_set_keyboard_interactivity(
                    parent->layer_surface,
                    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND);
                wl_surface_commit(parent->surface);
                v->popup_elevated_parent = true;
            }
            zwlr_layer_surface_v1_get_popup(parent->layer_surface, v->popup);
        }
        if (config->grab && h->seat && h->last_serial) {
            xdg_popup_grab(v->popup, h->seat, h->last_serial);
        }
    } else {
        v->can_window_menu = true;
        v->can_maximize = true;
        v->can_fullscreen = true;
        v->can_minimize = true;
        v->xdg=xdg_wm_base_get_xdg_surface(h->wm,v->surface);
        xdg_surface_add_listener(v->xdg,&xdg_listener,v);
        v->toplevel=xdg_surface_get_toplevel(v->xdg);
        xdg_toplevel_add_listener(v->toplevel,&top_listener,v);
        xdg_toplevel_set_title(v->toplevel,v->title);
        xdg_toplevel_set_app_id(v->toplevel,v->app_id);
        if (id == 0 && (h->config.min_width > 0 || h->config.min_height > 0)) {
            xdg_toplevel_set_min_size(v->toplevel, h->config.min_width, h->config.min_height);
        }
        if (h->decoration_manager) {
            v->decoration=zxdg_decoration_manager_v1_get_toplevel_decoration(h->decoration_manager,v->toplevel);
            zxdg_toplevel_decoration_v1_add_listener(v->decoration,&decoration_listener,v);
            zxdg_toplevel_decoration_v1_set_mode(v->decoration,h->config.decoration==FW_DECORATION_NONE ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        } else if (h->config.decoration != FW_DECORATION_NONE) {
            fprintf(stderr,"XDG decoration protocol unavailable; using undecorated window\n");
        }
        if (id==0 && h->config.fullscreen) xdg_toplevel_set_fullscreen(v->toplevel,NULL);
        if (h->subcompositor && h->shm && h->viewporter && v->viewport) {
            int fd = memfd_create("fw-view-bg", MFD_CLOEXEC);
            if (fd >= 0) {
                if (ftruncate(fd, 4) == 0) {
                    uint32_t *px = mmap(NULL, 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                    if (px != MAP_FAILED) {
                        *px = 0x00000000u;
                        struct wl_shm_pool *pool = wl_shm_create_pool(h->shm, fd, 4);
                        if (pool) {
                            v->bg_buffer = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
                            wl_shm_pool_destroy(pool);
                        }
                        if (v->bg_buffer) {
                            v->bg_pixel = px;
                            v->bg_surface = wl_compositor_create_surface(h->compositor);
                            if (v->bg_surface) {
                                struct wl_region *empty = wl_compositor_create_region(h->compositor);
                                if (empty) {
                                    wl_surface_set_input_region(v->bg_surface, empty);
                                    wl_region_destroy(empty);
                                }
                                v->bg_viewport = wp_viewporter_get_viewport(h->viewporter, v->bg_surface);
                                v->bg_subsurface = wl_subcompositor_get_subsurface(
                                    h->subcompositor, v->bg_surface, v->surface);
                                if (v->bg_subsurface) {
                                    wl_subsurface_place_below(v->bg_subsurface, v->surface);
                                    wl_subsurface_set_position(v->bg_subsurface, 0, 0);
                                }
                            }
                        } else {
                            munmap(px, 4);
                        }
                    }
                }
                close(fd);
            }
        }
    }
    wl_surface_commit(v->surface);
    update_output(v);
    return v;
}

static bool init_graphics(FwHost *h) {
    FwWindowConfig config = {0};
    FwView *v = start_view(h, 0, &config);
    if (!v) return false;
    while (!v->configured && !h->closed && !interrupted)
        if (wl_display_dispatch(h->display) < 0) return false;
    if (!v->configured || h->closed || interrupted) return false;
    if (h->config.renderer != FW_RENDERER_OPENGL) {
        h->vk = fw_vk_create(h->display, v->surface, h->config.swap_interval,
            h->config.renderer == FW_RENDERER_VULKAN_IMPELLER, &v->vk);
        if (!h->vk) return false;
        fw_vk_window_set_oversize(v->vk, v->toplevel != NULL && v->viewport != NULL);
    } else {
        h->egl = fw_egl_create(h->display, &h->config);
        if (!h->egl) return false;
        v->egl = fw_egl_window_create(h->egl, v->surface, v->pixel_w, v->pixel_h);
        if (!v->egl) return false;
    }
    v->active = true;
    fw_host_init_backdrop(h, NULL);
    return true;
}

static bool create_store(const FlutterBackingStoreConfig *config, FlutterBackingStore *store, void *data) {
    FwHost *h = data;
    if (config->size.width <= 0 || config->size.height <= 0 ||
        config->size.width > INT_MAX || config->size.height > INT_MAX) return false;
    if (h->vk) {
        g_mutex_lock(&h->surface_lock);
        FwView *v = find_view(h, config->view_id);
        FwVkWindow *vk_win = (v && v->active && !v->closing) ? v->vk : NULL;
        int vw = vk_win ? v->pixel_w : 0;
        int vh = vk_win ? v->pixel_h : 0;
        bool ok = fw_vk_create_store(h->vk, vk_win, vw, vh, config, store);
        g_mutex_unlock(&h->surface_lock);
        return ok;
    }
    return fw_egl_create_store(h->egl, config, store);
}

static bool collect_store(const FlutterBackingStore *store, void *data) {
    FwHost *h = data;
    return h->vk ? fw_vk_collect_store(store) : fw_egl_collect_store(h->egl, store);
}

static void request_presentation_feedback(void *data) {
    FwView *v = data;
    FwHost *h = v->host;
    if (v->pending_blur) {
        fw_host_apply_blur_regions_locked(h, v, v->pending_blur_rects, v->pending_blur_count);
        v->pending_blur = false;
    }
    if (!h->presentation) return;
    if (h->config.trace_frames) {
        struct wp_presentation_feedback *feedback = wp_presentation_feedback(h->presentation, v->surface);
        if (feedback) {
            PresTrace *pt = g_new0(PresTrace, 1);
            pt->host = h;
            pt->view_id = v->id;
            pt->submit_us = g_get_monotonic_time();
            wp_presentation_feedback_add_listener(feedback, &trace_feedback_listener, pt);
        }
        return;
    }
    if (v != h->primary) return;
    struct wp_presentation_feedback *feedback = wp_presentation_feedback(h->presentation, v->surface);
    if (feedback) wp_presentation_feedback_add_listener(feedback, &feedback_listener, h);
}

/* Completes a presentation and releases the surface lock held by its caller. */
static bool finish_present(FwView *v, FwVkPresentResult result, bool has_content, gint64 start) {
    FwHost *h = v->host;
    gint64 elapsed = g_get_monotonic_time() - start;
    if (result == FW_VK_PRESENTED) {
        v->last_frame_empty = !has_content;
    }
    if (result == FW_VK_PRESENTED && !v->presented && has_content) {
        v->presented = true;
        const char *renderer = h->config.renderer == FW_RENDERER_VULKAN_IMPELLER ? "Vulkan Impeller" :
                               (h->vk ? "Vulkan" : "OpenGL");
        if (h->config.trace_frames) {
            fprintf(stderr, "Wayland view %" G_GINT64_FORMAT " first frame (%s) open_to_first_ms=%.2f\n",
                    (gint64)v->id, renderer, (g_get_monotonic_time() - v->open_start_us) / 1000.0);
        } else {
            fprintf(stderr, "Wayland view %" G_GINT64_FORMAT " first frame (%s)\n", (gint64)v->id, renderer);
        }
    }
    if (h->config.trace_frames) {
        fprintf(stderr, "FW_PRESENT view=%" G_GINT64_FORMAT " swap_us=%" G_GINT64_FORMAT " res=%d content=%d\n",
                (gint64)v->id, elapsed, (int)result, has_content ? 1 : 0);
        gint64 now = g_get_monotonic_time();
        if (!h->swap_report) h->swap_report = now;
        h->swap_count++; h->swap_sum += elapsed; h->swap_max = MAX(h->swap_max, elapsed);
        if (now-h->swap_report >= G_USEC_PER_SEC || elapsed >= 30000) {
            fprintf(stderr, "FW_SWAP n=%u mean_us=%" G_GINT64_FORMAT " max_us=%" G_GINT64_FORMAT "\n",
                h->swap_count, h->swap_sum/h->swap_count, h->swap_max);
            h->swap_report=now; h->swap_count=0; h->swap_sum=0; h->swap_max=0;
        }
    }
    if (result == FW_VK_FAILED) {
        fprintf(stderr, "Unable to present Wayland view %" G_GINT64_FORMAT "\n", (gint64)v->id);
        g_atomic_int_set(&h->render_failed, 1);
    }
    g_mutex_unlock(&h->surface_lock);
    if (result == FW_VK_RETRY && g_atomic_int_compare_and_exchange(&h->retry_scheduled, 0, 1)) {
        Job *job = g_new0(Job, 1);
        job->type = JOB_RETRY_FRAME;
        job->deadline = FlutterEngineGetCurrentTime() + 10000000;
        enqueue(h, job);
    }
    wake(h);
    return result != FW_VK_FAILED;
}

static void before_present_locked(void *data) {
    FwView *v = data;
    v->presented_logical_w = v->logical_w;
    v->presented_logical_h = v->logical_h;
    v->presented_pixel_w = v->pixel_w;
    v->presented_pixel_h = v->pixel_h;
    v->presented_scale = v->scale;
    if (v->xdg_ack_pending) {
        if (v->xdg) xdg_surface_ack_configure(v->xdg, v->xdg_ack_serial);
        if (v->viewport) {
            wl_surface_set_buffer_scale(v->surface, 1);
            wp_viewport_set_destination(v->viewport, v->xdg_ack_logical_w, v->xdg_ack_logical_h);
        } else {
            wl_surface_set_buffer_scale(v->surface, (int)v->xdg_ack_scale);
        }
        v->xdg_ack_pending = false;
    }
    if (v->toplevel && v->viewport && v->pixel_w > 0 && v->pixel_h > 0) {
        if (v->bg_surface && v->bg_viewport && v->bg_buffer) {
            int target_w = v->cur_logical_w > 0 ? v->cur_logical_w : v->logical_w;
            int target_h = v->cur_logical_h > 0 ? v->cur_logical_h : v->logical_h;
            apply_toplevel_viewport_locked(v, target_w, target_h,
                v->logical_w, v->logical_h, v->pixel_w, v->pixel_h, v->scale);
        } else {
            wp_viewport_set_source(v->viewport, wl_fixed_from_int(0), wl_fixed_from_int(0),
                wl_fixed_from_int(v->pixel_w), wl_fixed_from_int(v->pixel_h));
        }
    }
    request_presentation_feedback(v);
}

static bool present_view(const FlutterPresentViewInfo *info) {
    FwHost *h = info->user_data;
    g_mutex_lock(&h->surface_lock);
    FwView *v = find_view(h, info->view_id);
    if (!v || !v->active || !v->configured || v->closing) {
        g_mutex_unlock(&h->surface_lock);
        return true;
    }
    if (info->layers_count == 0 && v->last_frame_empty && !v->pending_blur) {
        g_mutex_unlock(&h->surface_lock);
        return true;
    }
    bool any_updated = !v->presented || v->pending_blur || v->xdg_ack_pending || info->layers_count == 0;
    for (size_t i = 0; i < info->layers_count; ++i) {
        const FlutterLayer *layer = info->layers[i];
        if (layer->type == kFlutterLayerContentTypeBackingStore) {
            if (layer->size.width != v->pixel_w || layer->size.height != v->pixel_h) {
                g_mutex_unlock(&h->surface_lock);
                return true;
            }
            if (!layer->backing_store || layer->backing_store->did_update) {
                any_updated = true;
            }
        } else {
            any_updated = true;
        }
    }
    if (!any_updated) {
        g_mutex_unlock(&h->surface_lock);
        return true;
    }
    if (!h->vk) before_present_locked(v);
    gint64 start = g_get_monotonic_time();
    FwVkPresentResult result = h->vk ? fw_vk_present(v->vk, v->pixel_w, v->pixel_h, info,
        before_present_locked, v) :
        (fw_egl_present(v->egl, v->pixel_w, v->pixel_h, info) ? FW_VK_PRESENTED : FW_VK_FAILED);
    if (result == FW_VK_PRESENTED) {
        v->xdg_resize_in_flight = false;
    }
    if (v->pending_blur) {
        if (fw_host_apply_blur_regions_locked(h, v, v->pending_blur_rects, v->pending_blur_count)) {
            wl_surface_commit(v->surface);
            if (h->display) wl_display_flush(h->display);
        }
        v->pending_blur = false;
    }
    return finish_present(v, result, info->layers_count != 0, start);
}

static gint compare_job(gconstpointer a,gconstpointer b,gpointer d) {
    (void)d; const Job *x=a,*y=b;
    return (x->deadline>y->deadline)-(x->deadline<y->deadline);
}
static void enqueue(FwHost *h,Job *j) {
    g_mutex_lock(&h->jobs_lock);
    if (!h->stopping) { g_queue_insert_sorted(&h->jobs,j,compare_job,NULL); j=NULL; }
    g_mutex_unlock(&h->jobs_lock);
    g_free(j); wake(h);
}
static void add_result(const FlutterAddViewResult *result) {
    FwView *v = result->user_data;
    Job *job = g_new0(Job, 1);
    job->type = JOB_ADD_VIEW;
    job->result.view = v;
    job->result.success = result->added;
    enqueue(v->host, job);
}

static void remove_result(const FlutterRemoveViewResult *result) {
    FwView *v = result->user_data;
    Job *job = g_new0(Job, 1);
    job->type = JOB_REMOVE_VIEW;
    job->result.view = v;
    job->result.success = result->removed;
    enqueue(v->host, job);
}

static void detach_popup_locked(FwView *v) {
    FwHost *h = v->host;
    bool elevated = v->popup_elevated_parent;
    FlutterViewId parent_id = v->popup_parent_id;
    v->popup_elevated_parent = false;
    if (v->popup) {
        xdg_popup_destroy(v->popup);
        v->popup = NULL;
    }
    if (v->xdg && !v->toplevel) {
        xdg_surface_destroy(v->xdg);
        v->xdg = NULL;
    }
    if (elevated) {
        bool other_elevated = false;
        for (guint i = 0; i < h->views->len; i++) {
            FwView *o = g_ptr_array_index(h->views, i);
            if (o != v && o->popup && o->popup_elevated_parent && o->popup_parent_id == parent_id) {
                other_elevated = true;
                break;
            }
        }
        if (!other_elevated) {
            FwView *parent = find_view(h, parent_id);
            if (parent && parent->layer_surface && parent->surface) {
                zwlr_layer_surface_v1_set_keyboard_interactivity(
                    parent->layer_surface,
                    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
                wl_surface_commit(parent->surface);
            }
        }
    }
}

static FwView *open_window(FwHost *h, const FwWindowConfig *config) {
    if (!h->engine || h->closed ||
        config->width < 0 || config->height < 0 || h->last_view_id == INT64_MAX) return NULL;
    if (config->role == FW_LAYER ? !h->layer_shell : !h->wm) return NULL;
    if (config->role == FW_POPUP) {
        FwView *parent = find_view(h, config->parent_view);
        if (!parent || !parent->active || parent->closing ||
            (parent->layer_surface && !h->layer_shell)) return NULL;
        /* Wayland xdg_shell requires a grabbing popup to be created on the topmost
         * existing popup. Dismiss any non-parent popup immediately before creating
         * a sibling popup so we never violate protocol ordering. */
        for (guint i = 0; i < h->views->len; i++) {
            FwView *other = g_ptr_array_index(h->views, i);
            if (other->popup && other->id != config->parent_view) {
                if (!other->closing) {
                    fw_host_close_window(h, other->id);
                } else {
                    g_mutex_lock(&h->surface_lock);
                    detach_popup_locked(other);
                    g_mutex_unlock(&h->surface_lock);
                }
            }
        }
    }
    return start_view(h, ++h->last_view_id, config);
}

FwView *fw_host_open_window_internal(FwHost *h, const FwWindowConfig *config) {
    return open_window(h, config);
}

bool fw_host_open_window(FwHost *h, const FwWindowConfig *config, FlutterViewId *id) {
    if (!config) return false;
    FwView *v = open_window(h, config);
    if (!v) return false;
    if (id) *id = v->id;
    return true;
}

bool fw_host_configure_layer(FwHost *h, FlutterViewId id, int width, int height,
                             int exclusive_zone, int margin_top, int margin_right,
                             int margin_bottom, int margin_left) {
    FwView *v = find_view(h, id);
    if (!v || !v->layer_surface || width < 0 || height < 0) return false;
    g_mutex_lock(&h->surface_lock);
    v->layer_width = width;
    v->layer_height = height;
    v->layer_zone = exclusive_zone;
    v->layer_margin_top = margin_top;
    v->layer_margin_right = margin_right;
    v->layer_margin_bottom = margin_bottom;
    v->layer_margin_left = margin_left;
    zwlr_layer_surface_v1_set_size(v->layer_surface, width, height);
    zwlr_layer_surface_v1_set_exclusive_zone(v->layer_surface, exclusive_zone);
    zwlr_layer_surface_v1_set_margin(v->layer_surface,
        margin_top, margin_right, margin_bottom, margin_left);
    wl_surface_commit(v->surface);
    g_mutex_unlock(&h->surface_lock);
    wl_display_flush(h->display);
    return true;
}

bool fw_host_set_layer_output(FwHost *h, FlutterViewId id, const char *output_name) {
    FwView *v = find_view(h, id);
    if (!v || !v->layer_surface || !v->surface || !h->layer_shell) return false;
    struct wl_output *target = find_output_by_name(h, output_name);
    if (output_name && output_name[0] && !target) return false;
    g_mutex_lock(&h->surface_lock);
    zwlr_layer_surface_v1_destroy(v->layer_surface);
    v->layer_surface = NULL;
    wl_surface_attach(v->surface, NULL, 0, 0);
    wl_surface_commit(v->surface);
    v->configured = false;
    v->presented = false;
    v->last_frame_empty = false;
    v->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        h->layer_shell, v->surface, target, v->layer_kind, v->app_id);
    zwlr_layer_surface_v1_add_listener(v->layer_surface, &layer_listener, v);
    zwlr_layer_surface_v1_set_size(v->layer_surface, v->layer_width, v->layer_height);
    zwlr_layer_surface_v1_set_anchor(v->layer_surface, v->layer_anchors);
    zwlr_layer_surface_v1_set_exclusive_zone(v->layer_surface, v->layer_zone);
    if (v->layer_margin_top || v->layer_margin_right ||
        v->layer_margin_bottom || v->layer_margin_left) {
        zwlr_layer_surface_v1_set_margin(v->layer_surface,
            v->layer_margin_top, v->layer_margin_right,
            v->layer_margin_bottom, v->layer_margin_left);
    }
    enum zwlr_layer_surface_v1_keyboard_interactivity kbd_target =
        v->layer_kbd_mode == 1 ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE :
        (v->layer_kbd_mode == 2 ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND :
                                  ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_set_keyboard_interactivity(v->layer_surface, kbd_target);
    wl_surface_commit(v->surface);
    g_mutex_unlock(&h->surface_lock);
    wl_display_flush(h->display);
    return true;
}

bool fw_host_configure_popup(FwHost *h, FlutterViewId id, int x, int y,
                             int width, int height) {
    FwView *v = find_view(h, id);
    if (!v || !v->popup || !v->surface || width <= 0 || height <= 0) return false;
#ifdef XDG_POPUP_REPOSITION_SINCE_VERSION
    if (h->wm_version >= XDG_POPUP_REPOSITION_SINCE_VERSION && h->wm) {
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(h->wm);
        if (!pos) return false;
        xdg_positioner_set_size(pos, width, height);
        xdg_positioner_set_anchor_rect(pos, x, y, 1, 1);
        xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        xdg_positioner_set_constraint_adjustment(pos,
            XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
            XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
        g_mutex_lock(&h->surface_lock);
        xdg_popup_reposition(v->popup, pos, ++v->popup_reposition_token);
        wl_surface_commit(v->surface);
        g_mutex_unlock(&h->surface_lock);
        xdg_positioner_destroy(pos);
        wl_display_flush(h->display);
        return true;
    }
#endif
    (void)x; (void)y;
    return false;
}

bool fw_host_set_input_region(FwHost *h, FlutterViewId id,
                              int x, int y, int width, int height) {
    FwView *v = find_view(h, id);
    if (!v || !v->surface || !h->compositor) return false;
    g_mutex_lock(&h->surface_lock);
    if (width < 0 || height < 0) {
        wl_surface_set_input_region(v->surface, NULL);
    } else {
        struct wl_region *r = wl_compositor_create_region(h->compositor);
        if (!r) {
            g_mutex_unlock(&h->surface_lock);
            return false;
        }
        if (width > 0 && height > 0)
            wl_region_add(r, x, y, width, height);
        wl_surface_set_input_region(v->surface, r);
        wl_region_destroy(r);
    }
    wl_surface_commit(v->surface);
    g_mutex_unlock(&h->surface_lock);
    wl_display_flush(h->display);
    return true;
}

bool fw_host_set_keyboard_interactivity_mode(FwHost *h, FlutterViewId id, uint32_t mode) {
    FwView *v = find_view(h, id);
    if (!v || !v->layer_surface || !v->surface) return false;
    enum zwlr_layer_surface_v1_keyboard_interactivity target =
        mode == 1 ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE :
        (mode == 2 ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND :
                     ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    g_mutex_lock(&h->surface_lock);
    zwlr_layer_surface_v1_set_keyboard_interactivity(v->layer_surface, target);
    wl_surface_commit(v->surface);
    g_mutex_unlock(&h->surface_lock);
    wl_display_flush(h->display);
    return true;
}

bool fw_host_set_keyboard_interactivity(FwHost *h, FlutterViewId id, bool exclusive) {
    return fw_host_set_keyboard_interactivity_mode(h, id, exclusive ? 1 : 0);
}

bool fw_host_set_title(FwHost *h, FlutterViewId id, const char *title) {
    FwView *v = h ? find_view(h, id) : NULL;
    if (!v || !v->toplevel || !title) return false;
    g_free(v->title);
    v->title = g_strdup(title);
    xdg_toplevel_set_title(v->toplevel, v->title);
    if (h->display) wl_display_flush(h->display);
    return true;
}

bool fw_host_set_background_color(FwHost *h, FlutterViewId id, uint32_t argb) {
    FwView *v = h ? find_view(h, id) : NULL;
    if (!v || !v->toplevel || !v->bg_pixel || v->bg_pixel == MAP_FAILED) return false;
    g_mutex_lock(&h->surface_lock);
    v->bg_argb = argb;
    uint32_t a = (argb >> 24) & 0xFFu;
    uint32_t r = (((argb >> 16) & 0xFFu) * a + 127u) / 255u;
    uint32_t g = (((argb >> 8) & 0xFFu) * a + 127u) / 255u;
    uint32_t b = ((argb & 0xFFu) * a + 127u) / 255u;
    *v->bg_pixel = (a << 24) | (r << 16) | (g << 8) | b;
    if (v->bg_surface && v->bg_viewport && v->bg_buffer) {
        int target_w = v->cur_logical_w > 0 ? v->cur_logical_w : v->logical_w;
        int target_h = v->cur_logical_h > 0 ? v->cur_logical_h : v->logical_h;
        if (target_w > 0 && target_h > 0) {
            wp_viewport_set_destination(v->bg_viewport, target_w, target_h);
            wl_surface_attach(v->bg_surface, v->bg_buffer, 0, 0);
            wl_surface_damage_buffer(v->bg_surface, 0, 0, 1, 1);
            wl_surface_commit(v->bg_surface);
            if (v->presented) wl_surface_commit(v->surface);
        }
    }
    g_mutex_unlock(&h->surface_lock);
    if (h->display) wl_display_flush(h->display);
    return true;
}

bool fw_host_start_move(FwHost *h, FlutterViewId id) {
    FwView *v = h ? find_view(h, id) : NULL;
    if (!v || !v->toplevel || !h->seat || !h->last_serial) return false;
    xdg_toplevel_move(v->toplevel, h->seat, h->last_serial);
    if (h->display) wl_display_flush(h->display);
    return true;
}

bool fw_host_start_resize(FwHost *h, FlutterViewId id, uint32_t edges) {
    FwView *v = h ? find_view(h, id) : NULL;
    if (!v || !v->toplevel || !h->seat || !h->last_serial || !edges) return false;
    xdg_toplevel_resize(v->toplevel, h->seat, h->last_serial, edges);
    if (h->display) wl_display_flush(h->display);
    return true;
}

bool fw_host_set_maximized(FwHost *h, FlutterViewId id, bool maximized) {
    FwView *v = h ? find_view(h, id) : NULL;
    if (!v || !v->toplevel) return false;
    if (maximized) xdg_toplevel_set_maximized(v->toplevel);
    else xdg_toplevel_unset_maximized(v->toplevel);
    if (h->display) wl_display_flush(h->display);
    return true;
}

bool fw_host_toggle_maximized(FwHost *h, FlutterViewId id) {
    FwView *v = h ? find_view(h, id) : NULL;
    if (!v || !v->toplevel) return false;
    return fw_host_set_maximized(h, id, !v->maximized);
}

bool fw_host_minimize(FwHost *h, FlutterViewId id) {
    FwView *v = h ? find_view(h, id) : NULL;
    if (!v || !v->toplevel) return false;
    xdg_toplevel_set_minimized(v->toplevel);
    if (h->display) wl_display_flush(h->display);
    return true;
}

bool fw_host_close_window(FwHost *h, FlutterViewId id) {
    FwView *v = id == 0 ? NULL : find_view(h, id);
    if (!v || v->closing) return false;
    fw_input_forget_surface(h->input, v->surface);
    fw_platform_forget_surface(h->desktop, v->surface);
    g_mutex_lock(&h->surface_lock);
    v->closing = true;
    bool flushed = false;
    if (v->bg_effect) {
        ext_background_effect_surface_v1_set_blur_region(v->bg_effect, NULL);
        ext_background_effect_surface_v1_destroy(v->bg_effect);
        v->bg_effect = NULL;
        flushed = true;
    }
    if (v->popup) {
        detach_popup_locked(v);
        flushed = true;
    }
    if (v->layer_surface) {
        if (h->compositor && v->surface) {
            struct wl_region *empty = wl_compositor_create_region(h->compositor);
            if (empty) {
                wl_surface_set_input_region(v->surface, empty);
                wl_region_destroy(empty);
            }
        }
        zwlr_layer_surface_v1_destroy(v->layer_surface);
        v->layer_surface = NULL;
        if (v->surface) {
            wl_surface_attach(v->surface, NULL, 0, 0);
            wl_surface_commit(v->surface);
        }
        flushed = true;
    } else if (flushed && v->surface) {
        wl_surface_commit(v->surface);
    }
    g_mutex_unlock(&h->surface_lock);
    if (flushed && h->display) wl_display_flush(h->display);
    wake(h);
    return true;
}

static void respond_open(FwView *v, bool ok) {
    if (!v->open_response) return;
    fw_respond(v->host->engine, v->open_response, ok ? json_object_new_int64(v->id) : NULL);
    v->open_response = NULL;
}

static bool register_view(FwView *v) {
    FwHost *h = v->host;
    if (h->config.trace_frames) {
        fprintf(stderr, "FW_VIEW_REG view=%" G_GINT64_FORMAT " configure_ms=%.2f\n",
                (gint64)v->id, (g_get_monotonic_time() - v->open_start_us) / 1000.0);
    }
    if (h->vk) {
        v->vk = fw_vk_window_create(h->vk, v->surface);
        fw_vk_window_set_oversize(v->vk, v->toplevel != NULL && v->viewport != NULL);
    }
    else v->egl = fw_egl_window_create(h->egl, v->surface, v->pixel_w, v->pixel_h);
    if (!v->egl && !v->vk) return false;
    FlutterWindowMetricsEvent m = view_metrics(v);
    FlutterAddViewInfo add = {.struct_size = sizeof(add), .view_id = v->id,
        .view_metrics = &m, .user_data = v, .add_view_callback = add_result};
    v->adding = true;
    return FlutterEngineAddView(h->engine, &add) == kSuccess;
}

static bool unregister_view(FwView *v) {
    FlutterRemoveViewInfo remove = {.struct_size = sizeof(remove), .view_id = v->id,
        .user_data = v, .remove_view_callback = remove_result};
    v->removing = FlutterEngineRemoveView(v->host->engine, &remove) == kSuccess;
    return v->removing;
}

static void reenable_view(FwView *v) {
    FwHost *h = v->host;
    fprintf(stderr, "Unable to remove Wayland view %" G_GINT64_FORMAT "\n", (gint64)v->id);
    g_mutex_lock(&h->surface_lock);
    v->closing = false;
    g_mutex_unlock(&h->surface_lock);
    metrics(v);
    FlutterEngineScheduleFrame(h->engine);
}

static int update_views(FwHost *h) {
    int delay = 1000;
    for (guint i = 0; i < h->views->len;) {
        FwView *v = g_ptr_array_index(h->views, i);
        if (v->closing && !v->adding && !v->removing) {
            if (!v->active) {
                respond_open(v, false);
                destroy_view(v);
                continue;
            }
            if (!unregister_view(v)) reenable_view(v);
        } else if (v->configured && !v->active && !v->closing && !v->adding) {
            if (!register_view(v)) {
                fprintf(stderr, "Unable to register Wayland view %" G_GINT64_FORMAT "\n", (gint64)v->id);
                respond_open(v, false);
                destroy_view(v);
                continue;
            }
        }
        if (!v->closing && v->xdg_resize_pending) {
            int remaining = xdg_resize_delay(v);
            if (!remaining) apply_xdg_resize(v);
            else delay = MIN(delay, remaining);
        }
        i++;
    }
    return delay;
}

static void finish_view_job(const Job *job) {
    FwView *v = job->result.view;
    FwHost *h = v->host;
    if (job->type == JOB_REMOVE_VIEW) {
        v->removing = false;
        if (job->result.success) destroy_view(v);
        else reenable_view(v);
        return;
    }
    v->adding = false;
    if (!job->result.success) {
        respond_open(v, false);
        destroy_view(v);
        return;
    }
    g_mutex_lock(&h->surface_lock);
    v->active = true;
    g_mutex_unlock(&h->surface_lock);
    if (h->config.trace_frames) {
        fprintf(stderr, "FW_VIEW_READY view=%" G_GINT64_FORMAT " open_ms=%.2f\n",
                (gint64)v->id, (g_get_monotonic_time() - v->open_start_us) / 1000.0);
    }
    respond_open(v, !v->closing);
    if (!v->closing) {
        metrics(v);
        fw_platform_view_activated(h->desktop, v->surface);
        FlutterEngineScheduleFrame(h->engine);
    }
}

static bool here(void *d) { return g_thread_self()==((FwHost *)d)->platform; }
static void post(FlutterTask task,uint64_t target,void *d) {
    Job *j=g_new0(Job,1); j->task=task; j->deadline=target; enqueue(d,j);
}
static void vsync(void *d,intptr_t baton) {
    Job *j=g_new0(Job,1); j->type=JOB_VSYNC; j->vsync.baton=baton; enqueue(d,j);
}
static int run_jobs(FwHost *h) {
    /* Bound a batch so Wayland events cannot starve during heavy Dart work. */
    for (unsigned i=0;i<256;i++) {
        uint64_t now=FlutterEngineGetCurrentTime();
        g_mutex_lock(&h->jobs_lock);
        Job *j=g_queue_peek_head(&h->jobs);
        if (!j || j->deadline>now) {
            int wait=j ? (int)MIN((j->deadline-now+999999)/1000000,1000u) : 1000;
            g_mutex_unlock(&h->jobs_lock); return wait;
        }
        g_queue_pop_head(&h->jobs);
        g_mutex_unlock(&h->jobs_lock);
        if (j->type == JOB_VSYNC) {
            if (!j->vsync.scheduled) {
                FwFrameWindow f=fw_clock_next(&h->clock,now,h->presentation_clock==CLOCK_MONOTONIC);
                j->vsync.start_ns=f.start_ns;
                j->vsync.target_ns=f.target_ns;
                j->vsync.scheduled=true;
                if (f.start_ns > now + 200000ULL) {
                    j->deadline=f.start_ns;
                    enqueue(h,j);
                    continue;
                }
            }
            FlutterEngineOnVsync(h->engine,j->vsync.baton,j->vsync.start_ns,j->vsync.target_ns);
        } else if (j->type == JOB_ENGINE) FlutterEngineRunTask(h->engine,&j->task);
        else if (j->type == JOB_RETRY_FRAME) {
            g_atomic_int_set(&h->retry_scheduled, 0);
            FlutterEngineScheduleFrame(h->engine);
        }
        else finish_view_job(j);
        g_free(j);
    }
    return 0;
}
static void platform_message(const FlutterPlatformMessage *m,void *d) {
    FwHost *h=d;
    if (h->config.message && h->config.message(h,m,h->config.userdata)) return;
    if (!strcmp(m->channel,"flutter/mousecursor") && fw_cursor_message(h->cursor,m)) return;
    if (!strcmp(m->channel, "flutter_wayland/window") && fw_window_message(h, m)) return;
    if (!strcmp(m->channel, "flutter_wayland/virtual_keyboard") && h->vkb && fw_vkb_message(h->vkb, m)) return;
    if (!strcmp(m->channel, "flutter_wayland/clipboard") && h->data_control && fw_data_control_message(h->data_control, m)) return;
    if (!strcmp(m->channel, "flutter_wayland/screencopy") && h->screencopy && fw_screencopy_message(h->screencopy, m)) return;
    if (fw_platform_message(h->desktop,m)) return;
    if (m->response_handle)
        FlutterEngineSendPlatformMessageResponse(h->engine,m->response_handle,NULL,0);
}
static bool init_engine(FwHost *h) {
    bool impeller_vk = h->config.renderer == FW_RENDERER_VULKAN_IMPELLER;
    FlutterRendererConfig renderer = h->vk ? fw_vk_renderer(h->vk, NULL, NULL) : fw_egl_renderer();
    FlutterCompositor compositor = {.struct_size = sizeof(compositor), .user_data = h,
        .create_backing_store_callback = create_store, .collect_backing_store_callback = collect_store,
        .present_view_callback = present_view,
        .avoid_backing_store_cache = h->vk != NULL};
    FlutterTaskRunnerDescription task={.struct_size=sizeof(task),.user_data=h,
        .runs_task_on_current_thread_callback=here,.post_task_callback=post,.identifier=1};
    FlutterCustomTaskRunners runners={.struct_size=sizeof(runners),.platform_task_runner=&task};
    const char *flags[]={"flutter-wayland","--disable-vm-service",
        h->config.enable_impeller && (!h->vk || impeller_vk) ? "--enable-impeller" : "--disable-impeller"};
    const char *xdg_cache = g_get_user_cache_dir();
    const char *cache_app = (h->config.app_id && h->config.app_id[0]) ? h->config.app_id : "flutter-wayland";
    g_autofree char *cache_path = xdg_cache ? g_build_filename(xdg_cache, cache_app, NULL) : NULL;
    if (cache_path) g_mkdir_with_parents(cache_path, 0700);
    FlutterProjectArgs args={.struct_size=sizeof(args),.assets_path=h->config.assets,
        .icu_data_path=h->config.icu_data,.command_line_argc=3,.command_line_argv=flags,
        .custom_task_runners=&runners,.platform_message_callback=platform_message,.compositor=&compositor,
        .vsync_callback=vsync,.shutdown_dart_vm_when_done=true,
        .persistent_cache_path=cache_path,
        .custom_dart_entrypoint=h->config.entrypoint,.dart_entrypoint_argc=h->config.dart_argc,
        .dart_entrypoint_argv=h->config.dart_argv};
    if (FlutterEngineRunsAOTCompiledDartCode()) {
        FlutterEngineAOTDataSource src={.type=kFlutterEngineAOTDataSourceTypeElfPath,
            .elf_path=h->config.aot_library};
        if (FlutterEngineCreateAOTData(&src,&h->aot)!=kSuccess) return false;
        args.aot_data=h->aot;
    }
    if (FlutterEngineInitialize(FLUTTER_ENGINE_VERSION,&renderer,&args,h,&h->engine)!=kSuccess) return false;
    if (FlutterEngineRunInitialized(h->engine)!=kSuccess) return false;
    fw_platform_start(h->desktop,h->engine);
    if (h->data_control) fw_data_control_start(h->data_control,h->engine);
    if (h->screencopy) fw_screencopy_start(h->screencopy,h->engine);
    fw_input_set_target(h->input, h->primary->surface, h->engine, h->primary->scale, 0);
    metrics(h->primary);
    for (const char *const *title = h->config.window_titles; title && *title; ++title) {
        FwWindowConfig window = {.title = *title};
        if (!fw_host_open_window(h, &window, NULL)) return false;
    }
    return true;
}

static int event_loop(FwHost *h, GMainContext *context, GArray *poll_fds) {
    int fd=wl_display_get_fd(h->display);
    uint64_t end=h->config.duration_ms ? FlutterEngineGetCurrentTime()+
        (uint64_t)h->config.duration_ms*1000000 : 0;
    while (!h->closed && !interrupted) {
        if (g_atomic_int_get(&h->render_failed)) return 1;
        if (wl_display_dispatch_pending(h->display)<0) return 1;
        int wait = run_jobs(h);
        int view_wait = update_views(h);
        wait = MIN(wait, view_wait);
        if (h->closed || interrupted) break;
        if (end) {
            uint64_t now=FlutterEngineGetCurrentTime();
            if (now>=end) break;
            wait=MIN(wait,(int)MIN((end-now+999999)/1000000,1000u));
        }
        gint priority, context_wait, context_fds;
        if (g_main_context_prepare(context,&priority)) wait=0;
        do {
            context_fds=g_main_context_query(context,priority,&context_wait,
                &g_array_index(poll_fds,GPollFD,2),poll_fds->len-2);
            if ((guint)context_fds<=poll_fds->len-2) break;
            g_array_set_size(poll_fds,context_fds+2);
        } while (true);
        if (context_wait>=0) wait=MIN(wait,context_wait);
        if (wl_display_prepare_read(h->display)!=0) continue;
        int flushed=wl_display_flush(h->display);
        if (flushed<0 && errno!=EAGAIN) { wl_display_cancel_read(h->display); return 1; }
        GPollFD *fds=(GPollFD *)poll_fds->data;
        fds[0]=(GPollFD){.fd=fd,.events=POLLIN|(flushed<0?POLLOUT:0)};
        fds[1]=(GPollFD){.fd=h->wake_fd,.events=POLLIN};
        int n=g_poll(fds,context_fds+2,wait);
        if (n>0 && (fds[0].revents&POLLIN)) {
            if (wl_display_read_events(h->display)<0) return 1;
        } else wl_display_cancel_read(h->display);
        if (n<0 && errno!=EINTR) return 1;
        if (n<0) continue;
        if (fds[0].revents&(POLLERR|POLLHUP|POLLNVAL)) return 1;
        if (fds[1].revents&POLLIN) {
            uint64_t count;
            while (read(h->wake_fd,&count,sizeof(count))<0 && errno==EINTR) {}
        }
        if (wl_display_dispatch_pending(h->display)<0) return 1;
        if (!h->closed && g_main_context_check(context,priority,fds+2,context_fds))
            g_main_context_dispatch(context);
    }
    return 0;
}

static void destroy(FwHost *h) {
    g_mutex_lock(&h->jobs_lock); h->stopping=true; g_mutex_unlock(&h->jobs_lock);
    if (h->screencopy) fw_screencopy_shutdown(h->screencopy);
    if (h->data_control) fw_data_control_shutdown(h->data_control);
    fw_platform_shutdown(h->desktop);
    for (guint i = 0; i < h->views->len; ++i) respond_open(g_ptr_array_index(h->views, i), false);
    if (h->engine) FlutterEngineShutdown(h->engine);
    h->engine = NULL;
    fw_input_set_target(h->input, NULL, NULL, 1, 0);
    while (h->views->len) destroy_view(g_ptr_array_index(h->views, h->views->len - 1));
    fw_host_destroy_backdrop(h);
    if (h->shm) wl_shm_destroy(h->shm);
    g_ptr_array_free(h->views, TRUE);
    fw_egl_destroy(h->egl);
    fw_vk_destroy(h->vk);
    if (h->screencopy) fw_screencopy_free(h->screencopy);
    if (h->data_control) fw_data_control_free(h->data_control);
    if (h->vkb) fw_vkb_free(h->vkb);
    fw_platform_free(h->desktop);
    fw_cursor_free(h->cursor);
    fw_input_free(h->input);
    if (h->aot) FlutterEngineCollectAOTData(h->aot);
    g_queue_clear_full(&h->jobs,g_free);
    if (h->bg_effect_manager) ext_background_effect_manager_v1_destroy(h->bg_effect_manager);
    if (h->fractional_manager) wp_fractional_scale_manager_v1_destroy(h->fractional_manager);
    if (h->viewporter) wp_viewporter_destroy(h->viewporter);
    if (h->presentation) wp_presentation_destroy(h->presentation);
    if (h->layer_shell) wl_proxy_destroy((struct wl_proxy *)h->layer_shell);
    if (h->decoration_manager) zxdg_decoration_manager_v1_destroy(h->decoration_manager);
    if (h->wm) xdg_wm_base_destroy(h->wm);
    for (guint i=0;i<h->outputs->len;i++) {
        Output *o=g_ptr_array_index(h->outputs,i); wl_output_destroy(o->proxy); g_free(o->wl_name); g_free(o);
    }
    g_ptr_array_free(h->outputs,TRUE);
    if (h->subcompositor) wl_subcompositor_destroy(h->subcompositor);
    if (h->compositor) wl_compositor_destroy(h->compositor);
    if (h->registry) wl_registry_destroy(h->registry);
    if (h->display) wl_display_disconnect(h->display);
    if (h->wake_fd>=0) close(h->wake_fd);
    g_mutex_clear(&h->jobs_lock); g_mutex_clear(&h->surface_lock);
}
int fw_host_run(const FwHostConfig *c) {
    if (!c || !c->assets || !c->icu_data || c->width<0 || c->height<0 ||
        !isfinite(c->scale) || c->scale<0 || c->scale>8 ||
        c->dart_argc<0 || (c->dart_argc && !c->dart_argv) ||
        (c->renderer != FW_RENDERER_OPENGL && c->renderer != FW_RENDERER_VULKAN &&
         c->renderer != FW_RENDERER_VULKAN_IMPELLER)) return 2;
    if (c->renderer == FW_RENDERER_VULKAN_IMPELLER && !c->enable_impeller) {
        fputs("vulkan-impeller requires Impeller (cannot combine with --no-impeller)\n", stderr);
        return 2;
    }
    if (FlutterEngineRunsAOTCompiledDartCode() != (c->aot_library != NULL)) {
        fputs(c->aot_library ? "An AOT application requires an AOT Flutter engine\n" :
            "The AOT Flutter engine requires --aot or a bundle containing lib/libapp.so\n",stderr);
        return 2;
    }
    FwHost h={.config=*c,.platform=g_thread_self(),.presentation_clock=(clockid_t)-1,
        .wake_fd=-1};
    g_mutex_init(&h.jobs_lock); g_mutex_init(&h.surface_lock); g_queue_init(&h.jobs);
    h.outputs=g_ptr_array_new(); h.views=g_ptr_array_new(); h.input=fw_input_new();
    h.cursor=fw_cursor_new(&h);
    h.desktop=fw_platform_new(&h);
    if (c->enable_virtual_keyboard) {
        h.vkb=fw_vkb_new(&h);
    }
    if (c->enable_data_control) {
        h.data_control=fw_data_control_new(&h,fw_platform_context(h.desktop));
    }
    if (c->enable_screencopy) {
        h.screencopy=fw_screencopy_new(&h);
    }
    fw_input_set_seat_handlers(h.input,seat_handler,serial_handler,&h);
    fw_input_set_pointer_handler(h.input, cursor_target, &h);
    fw_input_set_resolver(h.input, input_view, &h);
    fw_input_set_unmatched_tap_handler(h.input, fw_host_backdrop_unmatched_tap, &h);
    h.wake_fd=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);
    struct sigaction sa={.sa_handler=signal_handler},old_int,old_term;
    sigemptyset(&sa.sa_mask); interrupted=0;
    sigaction(SIGINT,&sa,&old_int); sigaction(SIGTERM,&sa,&old_term);
    int rc=1;
    if (h.wake_fd<0) perror("eventfd");
    else if (!init_wayland(&h)) fprintf(stderr,"Wayland initialization failed\n");
    else if (!init_graphics(&h)) fprintf(stderr,"Renderer initialization failed\n");
    else if (!init_engine(&h)) fprintf(stderr,"Flutter initialization failed\n");
    else {
        fprintf(stderr,"Wayland %s: logical %dx%d, buffer %dx%d, scale %.3f, refresh %.3f Hz\n",
            c->role==FW_LAYER?"layer":"xdg",h.primary->logical_w,h.primary->logical_h,h.primary->pixel_w,h.primary->pixel_h,
            h.primary->scale,h.primary->refresh_mhz/1000.0);
        GMainContext *context=fw_platform_context(h.desktop);
        GArray *poll_fds=g_array_sized_new(FALSE,FALSE,sizeof(GPollFD),8);
        g_array_set_size(poll_fds,8);
        g_main_context_acquire(context);
        g_main_context_push_thread_default(context);
        rc=event_loop(&h,context,poll_fds);
        g_main_context_pop_thread_default(context);
        g_main_context_release(context);
        g_array_unref(poll_fds);
    }
    destroy(&h);
    sigaction(SIGINT,&old_int,NULL); sigaction(SIGTERM,&old_term,NULL);
    return rc;
}
