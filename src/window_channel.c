#define _GNU_SOURCE
#include "host_internal.h"

#include <limits.h>
#include <string.h>

static bool parse_layer_name(const char *name, FwLayer *out) {
    if (!name || !strcmp(name, "top")) { *out = FW_TOP; return true; }
    if (!strcmp(name, "background")) { *out = FW_BACKGROUND; return true; }
    if (!strcmp(name, "bottom")) { *out = FW_BOTTOM; return true; }
    if (!strcmp(name, "overlay")) { *out = FW_OVERLAY; return true; }
    return false;
}

static unsigned parse_anchors(struct json_object *anchors) {
    unsigned mask = 0;
    if (!anchors) return 0;
    if (json_object_is_type(anchors, json_type_array)) {
        size_t len = json_object_array_length(anchors);
        for (size_t i = 0; i < len; ++i) {
            const char *s = fw_json_string(json_object_array_get_idx(anchors, i));
            if (!s) continue;
            if (!strcmp(s, "top")) mask |= FW_ANCHOR_TOP;
            else if (!strcmp(s, "bottom")) mask |= FW_ANCHOR_BOTTOM;
            else if (!strcmp(s, "left")) mask |= FW_ANCHOR_LEFT;
            else if (!strcmp(s, "right")) mask |= FW_ANCHOR_RIGHT;
        }
    }
    return mask;
}

bool fw_window_message(FwHost *h, const FlutterPlatformMessage *message) {
    struct json_object *call = fw_json_decode(message->message, message->message_size);
    const char *method = fw_json_string(fw_json_get(call, "method"));
    struct json_object *args = fw_json_get(call, "args");
    const FlutterPlatformMessageResponseHandle *response = message->response_handle;
    bool handled = true;
    if (!g_strcmp0(method, "createWindow")) {
        struct json_object *width = fw_json_get(args, "width"), *height = fw_json_get(args, "height");
        struct json_object *title = fw_json_get(args, "title"), *app_id = fw_json_get(args, "appId");
        const char *role = fw_json_string(fw_json_get(args, "role"));
        const char *layer_name = fw_json_string(fw_json_get(args, "layer"));
        FwLayer layer = FW_TOP;
        if ((args && !json_object_is_type(args, json_type_object)) ||
            (width && (!json_object_is_type(width, json_type_int) || json_object_get_int64(width) > INT_MAX)) ||
            (height && (!json_object_is_type(height, json_type_int) || json_object_get_int64(height) > INT_MAX)) ||
            (title && !fw_json_string(title)) || (app_id && !fw_json_string(app_id)) ||
            json_object_get_int64(width) < 0 || json_object_get_int64(height) < 0 ||
            (role && strcmp(role, "xdg") && strcmp(role, "layer") && strcmp(role, "popup")) ||
            !parse_layer_name(layer_name, &layer)) {
            fw_bad_arguments(h->engine, response);
        } else {
            struct json_object *parent_obj = fw_json_get(args, "parentView");
            struct json_object *grab_obj = fw_json_get(args, "grab");
            const char *kbd_mode_str = fw_json_string(fw_json_get(args, "keyboardInteractivity"));
            uint32_t kbd_mode = 0;
            if (kbd_mode_str) {
                if (!strcmp(kbd_mode_str, "exclusive")) kbd_mode = 1;
                else if (!strcmp(kbd_mode_str, "on_demand")) kbd_mode = 2;
            }
            FwSurfaceRole fw_role = FW_XDG;
            if (role && !strcmp(role, "layer")) fw_role = FW_LAYER;
            else if (role && !strcmp(role, "popup")) fw_role = FW_POPUP;
            FwWindowConfig config = {
                .title = fw_json_string(title),
                .app_id = fw_json_string(app_id),
                .output_name = fw_json_string(fw_json_get(args, "output")),
                .width = json_object_get_int(width),
                .height = json_object_get_int(height),
                .role = fw_role,
                .layer = layer,
                .anchors = parse_anchors(fw_json_get(args, "anchors")),
                .exclusive_zone = json_object_get_int(fw_json_get(args, "exclusiveZone")),
                .margin_top = json_object_get_int(fw_json_get(args, "marginTop")),
                .margin_right = json_object_get_int(fw_json_get(args, "marginRight")),
                .margin_bottom = json_object_get_int(fw_json_get(args, "marginBottom")),
                .margin_left = json_object_get_int(fw_json_get(args, "marginLeft")),
                .exclusive_keyboard = json_object_get_boolean(fw_json_get(args, "exclusiveKeyboard")),
                .keyboard_interactivity = kbd_mode,
                .parent_view = parent_obj ? json_object_get_int64(parent_obj) : 0,
                .x = json_object_get_int(fw_json_get(args, "x")),
                .y = json_object_get_int(fw_json_get(args, "y")),
                .anchor_width = json_object_get_int(fw_json_get(args, "anchorWidth")),
                .anchor_height = json_object_get_int(fw_json_get(args, "anchorHeight")),
                .grab = grab_obj ? json_object_get_boolean(grab_obj) : true,
            };
            FwView *v = fw_host_open_window_internal(h, &config);
            if (v) v->open_response = response;
            else fw_respond(h->engine, response, NULL);
        }
    } else if (!g_strcmp0(method, "configurePopup")) {
        struct json_object *view_id = fw_json_get(args, "viewId");
        struct json_object *x = fw_json_get(args, "x"), *y = fw_json_get(args, "y");
        struct json_object *width = fw_json_get(args, "width"), *height = fw_json_get(args, "height");
        if (!json_object_is_type(args, json_type_object) ||
            (view_id && !json_object_is_type(view_id, json_type_int)) ||
            !json_object_is_type(width, json_type_int) ||
            !json_object_is_type(height, json_type_int)) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            bool ok = fw_host_configure_popup(h, id,
                json_object_get_int(x),
                json_object_get_int(y),
                json_object_get_int(width),
                json_object_get_int(height));
            fw_respond(h->engine, response, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "setLayerOutput")) {
        struct json_object *view_id = fw_json_get(args, "viewId");
        struct json_object *out_obj = fw_json_get(args, "output");
        if (!json_object_is_type(args, json_type_object) ||
            (view_id && !json_object_is_type(view_id, json_type_int)) ||
            (out_obj && !json_object_is_type(out_obj, json_type_null) && !fw_json_string(out_obj))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            const char *out_name = out_obj ? fw_json_string(out_obj) : NULL;
            bool ok = fw_host_set_layer_output(h, id, out_name);
            fw_respond(h->engine, response, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "configureLayer")) {
        struct json_object *view_id = fw_json_get(args, "viewId");
        struct json_object *width = fw_json_get(args, "width"), *height = fw_json_get(args, "height");
        if (!json_object_is_type(args, json_type_object) ||
            (view_id && !json_object_is_type(view_id, json_type_int)) ||
            (width && (!json_object_is_type(width, json_type_int) || json_object_get_int64(width) < 0)) ||
            (height && (!json_object_is_type(height, json_type_int) || json_object_get_int64(height) < 0))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            bool ok = fw_host_configure_layer(h, id,
                json_object_get_int(width),
                json_object_get_int(height),
                json_object_get_int(fw_json_get(args, "exclusiveZone")),
                json_object_get_int(fw_json_get(args, "marginTop")),
                json_object_get_int(fw_json_get(args, "marginRight")),
                json_object_get_int(fw_json_get(args, "marginBottom")),
                json_object_get_int(fw_json_get(args, "marginLeft")));
            fw_respond(h->engine, response, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "setInputRegion")) {
        struct json_object *view_id = fw_json_get(args, "viewId");
        struct json_object *x = fw_json_get(args, "x"), *y = fw_json_get(args, "y");
        struct json_object *width = fw_json_get(args, "width"), *height = fw_json_get(args, "height");
        if (!json_object_is_type(args, json_type_object) ||
            (view_id && !json_object_is_type(view_id, json_type_int)) ||
            (x && !json_object_is_type(x, json_type_int)) ||
            (y && !json_object_is_type(y, json_type_int)) ||
            (width && !json_object_is_type(width, json_type_int)) ||
            (height && !json_object_is_type(height, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            bool ok = fw_host_set_input_region(h, id,
                x ? json_object_get_int(x) : 0,
                y ? json_object_get_int(y) : 0,
                width ? json_object_get_int(width) : -1,
                height ? json_object_get_int(height) : -1);
            fw_respond(h->engine, response, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "setBlurRegion")) {
        struct json_object *view_id = fw_json_get(args, "viewId");
        struct json_object *rects_arr = fw_json_get(args, "rects");
        struct json_object *defer_obj = fw_json_get(args, "deferCommit");
        bool defer_commit = defer_obj && json_object_is_type(defer_obj, json_type_boolean) &&
                            json_object_get_boolean(defer_obj);
        if (!json_object_is_type(args, json_type_object) ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else if (rects_arr) {
            if (!json_object_is_type(rects_arr, json_type_array)) {
                fw_bad_arguments(h->engine, response);
            } else {
                FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
                size_t len = json_object_array_length(rects_arr);
                if (len > 32) len = 32;
                FwBlurRect rects[32];
                size_t n = 0;
                for (size_t i = 0; i < len; i++) {
                    struct json_object *it = json_object_array_get_idx(rects_arr, i);
                    if (!it || !json_object_is_type(it, json_type_object)) continue;
                    struct json_object *rx = fw_json_get(it, "x");
                    struct json_object *ry = fw_json_get(it, "y");
                    struct json_object *rw = fw_json_get(it, "width");
                    struct json_object *rh = fw_json_get(it, "height");
                    struct json_object *rr = fw_json_get(it, "radius");
                    rects[n].x = rx ? json_object_get_int(rx) : 0;
                    rects[n].y = ry ? json_object_get_int(ry) : 0;
                    rects[n].width = rw ? json_object_get_int(rw) : 0;
                    rects[n].height = rh ? json_object_get_int(rh) : 0;
                    rects[n].radius = rr ? json_object_get_int(rr) : 0;
                    n++;
                }
                bool ok = fw_host_set_blur_regions_ex(h, id, rects, n, defer_commit);
                fw_respond(h->engine, response, json_object_new_boolean(ok));
            }
        } else {
            struct json_object *x = fw_json_get(args, "x"), *y = fw_json_get(args, "y");
            struct json_object *width = fw_json_get(args, "width"), *height = fw_json_get(args, "height");
            struct json_object *radius = fw_json_get(args, "radius");
            if ((x && !json_object_is_type(x, json_type_int)) ||
                (y && !json_object_is_type(y, json_type_int)) ||
                (width && !json_object_is_type(width, json_type_int)) ||
                (height && !json_object_is_type(height, json_type_int)) ||
                (radius && !json_object_is_type(radius, json_type_int))) {
                fw_bad_arguments(h->engine, response);
            } else {
                FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
                int bw = width ? json_object_get_int(width) : 0;
                int bh = height ? json_object_get_int(height) : 0;
                bool ok;
                if (bw <= 0 || bh <= 0) {
                    ok = fw_host_set_blur_regions_ex(h, id, NULL, 0, defer_commit);
                } else {
                    FwBlurRect rect = {
                        x ? json_object_get_int(x) : 0,
                        y ? json_object_get_int(y) : 0,
                        bw,
                        bh,
                        radius ? json_object_get_int(radius) : 0,
                    };
                    ok = fw_host_set_blur_regions_ex(h, id, &rect, 1, defer_commit);
                }
                fw_respond(h->engine, response, json_object_new_boolean(ok));
            }
        }
    } else if (!g_strcmp0(method, "setKeyboardInteractivity")) {
        struct json_object *view_id = fw_json_get(args, "viewId");
        struct json_object *exclusive = fw_json_get(args, "exclusive");
        struct json_object *mode_obj = fw_json_get(args, "mode");
        if (!json_object_is_type(args, json_type_object) ||
            (view_id && !json_object_is_type(view_id, json_type_int)) ||
            (!json_object_is_type(exclusive, json_type_boolean) &&
             !json_object_is_type(mode_obj, json_type_string))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            uint32_t mode = 0;
            if (json_object_is_type(mode_obj, json_type_string)) {
                const char *s = json_object_get_string(mode_obj);
                if (!g_strcmp0(s, "exclusive")) mode = 1;
                else if (!g_strcmp0(s, "on_demand")) mode = 2;
            } else if (json_object_get_boolean(exclusive)) {
                mode = 1;
            }
            bool ok = fw_host_set_keyboard_interactivity_mode(h, id, mode);
            fw_respond(h->engine, response, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "setDismissBackdrop")) {
        struct json_object *enabled = fw_json_get(args, "enabled");
        struct json_object *margin_top = fw_json_get(args, "marginTop");
        struct json_object *output_obj = fw_json_get(args, "output");
        if (!json_object_is_type(args, json_type_object) ||
            !json_object_is_type(enabled, json_type_boolean) ||
            (margin_top && !json_object_is_type(margin_top, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            const char *out_name = fw_json_string(output_obj);
            bool ok = fw_host_set_dismiss_backdrop_on(h,
                json_object_get_boolean(enabled),
                margin_top ? json_object_get_int(margin_top) : 0,
                out_name);
            fw_respond(h->engine, response, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "setTitle")) {
        struct json_object *view_id = json_object_is_type(args, json_type_object) ? fw_json_get(args, "viewId") : NULL;
        struct json_object *title_obj = json_object_is_type(args, json_type_object) ? fw_json_get(args, "title") : NULL;
        const char *title_str = fw_json_string(title_obj);
        if (!json_object_is_type(args, json_type_object) || !title_str ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            fw_respond(h->engine, response, json_object_new_boolean(fw_host_set_title(h, id, title_str)));
        }
    } else if (!g_strcmp0(method, "setBackgroundColor")) {
        struct json_object *view_id = json_object_is_type(args, json_type_object) ? fw_json_get(args, "viewId") : NULL;
        struct json_object *color_obj = json_object_is_type(args, json_type_object) ? fw_json_get(args, "color") : NULL;
        if (!json_object_is_type(args, json_type_object) || !json_object_is_type(color_obj, json_type_int) ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            uint32_t argb = (uint32_t)json_object_get_int64(color_obj);
            fw_respond(h->engine, response, json_object_new_boolean(fw_host_set_background_color(h, id, argb)));
        }
    } else if (!g_strcmp0(method, "startMove")) {
        struct json_object *view_id = json_object_is_type(args, json_type_object) ? fw_json_get(args, "viewId") : NULL;
        if ((args && !json_object_is_type(args, json_type_object) && !json_object_is_type(args, json_type_null)) ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            fw_respond(h->engine, response, json_object_new_boolean(fw_host_start_move(h, id)));
        }
    } else if (!g_strcmp0(method, "startResize")) {
        struct json_object *view_id = json_object_is_type(args, json_type_object) ? fw_json_get(args, "viewId") : NULL;
        struct json_object *edges_obj = json_object_is_type(args, json_type_object) ? fw_json_get(args, "edges") : NULL;
        if (!json_object_is_type(args, json_type_object) || !json_object_is_type(edges_obj, json_type_int) ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            int64_t edges = json_object_get_int64(edges_obj);
            fw_respond(h->engine, response, json_object_new_boolean(
                edges > 0 ? fw_host_start_resize(h, id, (uint32_t)edges) : false));
        }
    } else if (!g_strcmp0(method, "setMaximized")) {
        struct json_object *view_id = json_object_is_type(args, json_type_object) ? fw_json_get(args, "viewId") : NULL;
        struct json_object *max_obj = json_object_is_type(args, json_type_object) ? fw_json_get(args, "maximized") : NULL;
        if (!json_object_is_type(args, json_type_object) || !json_object_is_type(max_obj, json_type_boolean) ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            fw_respond(h->engine, response, json_object_new_boolean(
                fw_host_set_maximized(h, id, json_object_get_boolean(max_obj))));
        }
    } else if (!g_strcmp0(method, "toggleMaximize")) {
        struct json_object *view_id = json_object_is_type(args, json_type_object) ? fw_json_get(args, "viewId") : NULL;
        if ((args && !json_object_is_type(args, json_type_object) && !json_object_is_type(args, json_type_null)) ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            fw_respond(h->engine, response, json_object_new_boolean(fw_host_toggle_maximized(h, id)));
        }
    } else if (!g_strcmp0(method, "getWindowState")) {
        struct json_object *view_id = json_object_is_type(args, json_type_object) ? fw_json_get(args, "viewId") : NULL;
        if ((args && !json_object_is_type(args, json_type_object) && !json_object_is_type(args, json_type_null)) ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            fw_respond(h->engine, response, fw_host_window_state_json(h, id));
        }
    } else if (!g_strcmp0(method, "minimize")) {
        struct json_object *view_id = json_object_is_type(args, json_type_object) ? fw_json_get(args, "viewId") : NULL;
        if ((args && !json_object_is_type(args, json_type_object) && !json_object_is_type(args, json_type_null)) ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            fw_respond(h->engine, response, json_object_new_boolean(fw_host_minimize(h, id)));
        }
    } else if (!g_strcmp0(method, "requestClose")) {
        struct json_object *view_id = json_object_is_type(args, json_type_object) ? fw_json_get(args, "viewId") : NULL;
        if ((args && !json_object_is_type(args, json_type_object) && !json_object_is_type(args, json_type_null)) ||
            (view_id && !json_object_is_type(view_id, json_type_int))) {
            fw_bad_arguments(h->engine, response);
        } else {
            FlutterViewId id = view_id ? json_object_get_int64(view_id) : 0;
            bool ok = true;
            if (id == 0) fw_host_request_close(h);
            else ok = fw_host_close_window(h, id);
            fw_respond(h->engine, response, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "closeWindow")) {
        if (!json_object_is_type(args, json_type_int)) fw_bad_arguments(h->engine, response);
        else {
            FlutterViewId id = json_object_get_int64(args);
            bool ok = true;
            if (id == 0) fw_host_request_close(h);
            else ok = fw_host_close_window(h, id);
            fw_respond(h->engine, response, json_object_new_boolean(ok));
        }
    } else handled = false;
    json_object_put(call);
    return handled;
}
