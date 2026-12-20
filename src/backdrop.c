#define _GNU_SOURCE
#include "host_internal.h"

#include <sys/mman.h>
#include <unistd.h>

static void apply_backdrop_state(FwHost *h) {
    if (!h->backdrop_surface || !h->compositor) return;
    struct wl_region *r = wl_compositor_create_region(h->compositor);
    if (!r) return;
    if (h->backdrop_active) {
        int top = MAX(0, h->backdrop_margin_top);
        int w = h->backdrop_w > 0 ? h->backdrop_w : 4096;
        int ht = h->backdrop_h > top ? h->backdrop_h - top : 4096;
        wl_region_add(r, 0, top, w, ht);
    }
    wl_surface_set_input_region(h->backdrop_surface, r);
    wl_region_destroy(r);
    if (h->backdrop_configured && h->backdrop_buffer) {
        if (h->backdrop_viewport && h->backdrop_w > 0 && h->backdrop_h > 0) {
            wp_viewport_set_destination(h->backdrop_viewport, h->backdrop_w, h->backdrop_h);
        }
        wl_surface_attach(h->backdrop_surface, h->backdrop_buffer, 0, 0);
        wl_surface_damage_buffer(h->backdrop_surface, 0, 0, 1, 1);
    }
    wl_surface_commit(h->backdrop_surface);
}

static void backdrop_configure(void *d, struct zwlr_layer_surface_v1 *s,
                               uint32_t serial, uint32_t w, uint32_t ht) {
    FwHost *h = d;
    zwlr_layer_surface_v1_ack_configure(s, serial);
    if (w) h->backdrop_w = (int)w;
    if (ht) h->backdrop_h = (int)ht;
    h->backdrop_configured = true;
    apply_backdrop_state(h);
}

static void backdrop_closed(void *d, struct zwlr_layer_surface_v1 *s) {
    (void)s;
    FwHost *h = d;
    h->backdrop_active = false;
    h->backdrop_configured = false;
}

static const struct zwlr_layer_surface_v1_listener backdrop_listener = {
    .configure = backdrop_configure,
    .closed = backdrop_closed,
};

void fw_host_init_backdrop(FwHost *h, const char *output_name) {
    if (!h->layer_shell || !h->compositor || !h->shm) return;
    if (!h->backdrop_surface) {
        int fd = memfd_create("fw-backdrop", MFD_CLOEXEC);
        if (fd < 0) return;
        if (ftruncate(fd, 4) < 0) {
            close(fd);
            return;
        }
        struct wl_shm_pool *pool = wl_shm_create_pool(h->shm, fd, 4);
        close(fd);
        if (!pool) return;
        h->backdrop_buffer = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        if (!h->backdrop_buffer) return;

        h->backdrop_surface = wl_compositor_create_surface(h->compositor);
        if (!h->backdrop_surface) return;
        if (h->viewporter) {
            h->backdrop_viewport = wp_viewporter_get_viewport(h->viewporter, h->backdrop_surface);
        }
    }
    const char *want = (output_name && output_name[0]) ? output_name : NULL;
    bool need_rebind = !h->backdrop_layer || (want && g_strcmp0(h->backdrop_output, want) != 0);
    if (!need_rebind) return;
    if (h->backdrop_layer) {
        zwlr_layer_surface_v1_destroy(h->backdrop_layer);
        h->backdrop_layer = NULL;
        wl_surface_attach(h->backdrop_surface, NULL, 0, 0);
        wl_surface_commit(h->backdrop_surface);
        h->backdrop_configured = false;
    }
    g_free(h->backdrop_output);
    h->backdrop_output = want ? g_strdup(want) : NULL;
    struct wl_output *target = want ? fw_host_find_output_by_name(h, want) : NULL;
    h->backdrop_layer = zwlr_layer_shell_v1_get_layer_surface(
        h->layer_shell, h->backdrop_surface, target,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "flutter-wayland-backdrop");
    zwlr_layer_surface_v1_add_listener(h->backdrop_layer, &backdrop_listener, h);
    zwlr_layer_surface_v1_set_size(h->backdrop_layer, 0, 0);
    zwlr_layer_surface_v1_set_anchor(h->backdrop_layer,
        FW_ANCHOR_TOP | FW_ANCHOR_BOTTOM | FW_ANCHOR_LEFT | FW_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(h->backdrop_layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(h->backdrop_layer,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    apply_backdrop_state(h);
}

void fw_host_backdrop_unmatched_tap(void *data, struct wl_surface *surface) {
    FwHost *h = data;
    if (!h->backdrop_surface || surface != h->backdrop_surface || !h->backdrop_active) return;
    fw_host_set_dismiss_backdrop(h, false, 0);
    if (h->engine && !h->stopping) {
        fw_send_call(h->engine, "flutter_wayland/window", "backdropDismissed", NULL);
    }
}

void fw_host_destroy_backdrop(FwHost *h) {
    if (h->backdrop_viewport) {
        wp_viewport_destroy(h->backdrop_viewport);
        h->backdrop_viewport = NULL;
    }
    if (h->backdrop_layer) {
        zwlr_layer_surface_v1_destroy(h->backdrop_layer);
        h->backdrop_layer = NULL;
    }
    if (h->backdrop_surface) {
        wl_surface_destroy(h->backdrop_surface);
        h->backdrop_surface = NULL;
    }
    if (h->backdrop_buffer) {
        wl_buffer_destroy(h->backdrop_buffer);
        h->backdrop_buffer = NULL;
    }
    g_clear_pointer(&h->backdrop_output, g_free);
}

bool fw_host_set_dismiss_backdrop_on(FwHost *h, bool enabled, int margin_top, const char *output_name) {
    h->backdrop_active = enabled;
    h->backdrop_margin_top = margin_top;
    fw_host_init_backdrop(h, enabled ? output_name : h->backdrop_output);
    if (!h->backdrop_surface) return false;
    apply_backdrop_state(h);
    if (h->display) wl_display_flush(h->display);
    return true;
}

bool fw_host_set_dismiss_backdrop(FwHost *h, bool enabled, int margin_top) {
    return fw_host_set_dismiss_backdrop_on(h, enabled, margin_top, NULL);
}
