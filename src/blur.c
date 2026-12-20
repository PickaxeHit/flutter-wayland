#define _GNU_SOURCE
#include "host_internal.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

static void add_rounded_rect_to_region(struct wl_region *r,
                                       int x, int y, int width, int height,
                                       int radius) {
    if (width <= 0 || height <= 0) return;
    int max_rad = (width < height ? width : height) / 2;
    int rad = radius < 0 ? 0 : (radius > max_rad ? max_rad : radius);
    if (rad <= 0) {
        wl_region_add(r, x, y, width, height);
        return;
    }
    if (height > 2 * rad)
        wl_region_add(r, x, y + rad, width, height - 2 * rad);
    double rd = (double)rad;
    int step = rad >= 12 ? 2 : 1;
    int prev_inset = -1;
    int run_y = 0;
    int run_h = 0;
    for (int dy = 0; dy < rad; dy += step) {
        int bh = rad - dy < step ? rad - dy : step;
        double cy = rd - (double)dy - 0.5;
        int half = (int)floor(sqrt(rd * rd - cy * cy));
        int inset = rad - half;
        if (inset == prev_inset) {
            run_h += bh;
        } else {
            if (prev_inset >= 0 && run_h > 0) {
                int sw = width - 2 * prev_inset;
                if (sw > 0) {
                    wl_region_add(r, x + prev_inset, y + run_y, sw, run_h);
                    wl_region_add(r, x + prev_inset, y + height - run_y - run_h, sw, run_h);
                }
            }
            prev_inset = inset;
            run_y = dy;
            run_h = bh;
        }
    }
    if (prev_inset >= 0 && run_h > 0) {
        int sw = width - 2 * prev_inset;
        if (sw > 0) {
            wl_region_add(r, x + prev_inset, y + run_y, sw, run_h);
            wl_region_add(r, x + prev_inset, y + height - run_y - run_h, sw, run_h);
        }
    }
}

bool fw_host_apply_blur_regions_locked(FwHost *h, FwView *v,
                                       const FwBlurRect *rects, size_t count) {
    if (!v || !v->surface || !h->compositor || !h->bg_effect_manager) return false;
    size_t valid = 0;
    for (size_t i = 0; i < count; i++) {
        if (rects[i].width > 0 && rects[i].height > 0) valid++;
    }
    if (valid == 0) {
        if (v->bg_effect) {
            ext_background_effect_surface_v1_set_blur_region(v->bg_effect, NULL);
            wl_surface_damage_buffer(v->surface, 0, 0, INT32_MAX, INT32_MAX);
        }
        return true;
    }
    if (!v->bg_effect) {
        v->bg_effect = ext_background_effect_manager_v1_get_background_effect(
            h->bg_effect_manager, v->surface);
        if (!v->bg_effect) return false;
    }
    struct wl_region *r = wl_compositor_create_region(h->compositor);
    if (!r) return false;
    for (size_t i = 0; i < count; i++) {
        add_rounded_rect_to_region(r, rects[i].x, rects[i].y,
                                   rects[i].width, rects[i].height,
                                   rects[i].radius);
    }
    ext_background_effect_surface_v1_set_blur_region(v->bg_effect, r);
    wl_surface_damage_buffer(v->surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_region_destroy(r);
    return true;
}

bool fw_host_set_blur_regions_ex(FwHost *h, FlutterViewId id,
                                 const FwBlurRect *rects, size_t count,
                                 bool defer_commit) {
    FwView *v = fw_host_find_view(h, id);
    if (!v || !v->surface || !h->compositor || !h->bg_effect_manager) return false;
    if (count > 32) count = 32;
    g_mutex_lock(&h->surface_lock);
    if (defer_commit) {
        if (count > 0 && rects) {
            memcpy(v->pending_blur_rects, rects, count * sizeof(FwBlurRect));
        }
        v->pending_blur_count = count;
        v->pending_blur = true;
        g_mutex_unlock(&h->surface_lock);
        return true;
    }
    v->pending_blur = false;
    bool ok = fw_host_apply_blur_regions_locked(h, v, rects, count);
    if (ok) wl_surface_commit(v->surface);
    g_mutex_unlock(&h->surface_lock);
    if (ok && h->display) wl_display_flush(h->display);
    return ok;
}

bool fw_host_set_blur_regions(FwHost *h, FlutterViewId id,
                              const FwBlurRect *rects, size_t count) {
    return fw_host_set_blur_regions_ex(h, id, rects, count, false);
}

bool fw_host_set_blur_region(FwHost *h, FlutterViewId id,
                             int x, int y, int width, int height, int radius) {
    if (width <= 0 || height <= 0)
        return fw_host_set_blur_regions_ex(h, id, NULL, 0, false);
    FwBlurRect rect = {x, y, width, height, radius};
    return fw_host_set_blur_regions_ex(h, id, &rect, 1, false);
}
