#include "cursor.h"
#include "cursor-shape-v1.h"

#include <math.h>
#include <string.h>
#include <wayland-cursor.h>

struct FwCursor {
    FwHost *host;
    struct wp_cursor_shape_manager_v1 *manager;
    struct wp_cursor_shape_device_v1 *shape;
    struct wl_shm *shm;
    struct wl_surface *surface;
    struct wl_pointer *pointer;
    struct wl_cursor_theme *theme;
    uint32_t serial, selected;
    int scale, theme_scale;
};

static const struct { const char *kind, *name, *legacy; } cursor_types[] = {
    [0] = {"none"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT] = {"basic", "default", "left_ptr"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CONTEXT_MENU] = {"contextMenu", "context-menu"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP] = {"help", "help", "question_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER] = {"click", "pointer", "hand2"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS] = {"progress", "progress", "left_ptr_watch"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT] = {"wait", "wait", "watch"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CELL] = {"cell", "cell"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR] = {"precise", "crosshair"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT] = {"text", "text", "xterm"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT] = {"verticalText", "vertical-text"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALIAS] = {"alias", "alias"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY] = {"copy", "copy"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE] = {"move", "move", "fleur"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP] = {"noDrop", "no-drop", "dnd-no-drop"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED] = {"forbidden", "not-allowed", "crossed_circle"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB] = {"grab", "grab", "openhand"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING] = {"grabbing", "grabbing", "closedhand"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE] = {"resizeRight", "e-resize", "right_side"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE] = {"resizeUp", "n-resize", "top_side"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE] = {"resizeUpRight", "ne-resize", "top_right_corner"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE] = {"resizeUpLeft", "nw-resize", "top_left_corner"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE] = {"resizeDown", "s-resize", "bottom_side"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE] = {"resizeDownRight", "se-resize", "bottom_right_corner"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE] = {"resizeDownLeft", "sw-resize", "bottom_left_corner"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE] = {"resizeLeft", "w-resize", "left_side"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE] = {"resizeLeftRight", "ew-resize", "sb_h_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE] = {"resizeUpDown", "ns-resize", "sb_v_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE] = {"resizeUpRightDownLeft", "nesw-resize"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE] = {"resizeUpLeftDownRight", "nwse-resize"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE] = {"resizeColumn", "col-resize", "sb_h_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE] = {"resizeRow", "row-resize", "sb_v_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL] = {"allScroll", "all-scroll", "fleur"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_IN] = {"zoomIn", "zoom-in"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT] = {"zoomOut", "zoom-out"},
};

static void apply(FwCursor *cursor) {
    if (!cursor->pointer) return;
    if (!cursor->selected) {
        wl_pointer_set_cursor(cursor->pointer, cursor->serial, NULL, 0, 0);
        return;
    }
    if (cursor->manager) {
        if (!cursor->shape) cursor->shape = wp_cursor_shape_manager_v1_get_pointer(cursor->manager, cursor->pointer);
        wp_cursor_shape_device_v1_set_shape(cursor->shape, cursor->serial, cursor->selected);
        return;
    }
    if (!cursor->shm) return;
    if (!cursor->theme || cursor->theme_scale != cursor->scale) {
        const char *env_size = g_getenv("XCURSOR_SIZE");
        gint64 size = env_size ? g_ascii_strtoll(env_size, NULL, 10) : 24;
        if (size < 1 || size > 128) size = 24;
        struct wl_cursor_theme *theme = wl_cursor_theme_load(g_getenv("XCURSOR_THEME"), size * cursor->scale, cursor->shm);
        if (theme) {
            if (cursor->theme) wl_cursor_theme_destroy(cursor->theme);
            cursor->theme = theme;
            cursor->theme_scale = cursor->scale;
        }
    }
    if (!cursor->theme) return;
    uint32_t selected = cursor->selected;
    struct wl_cursor *image = wl_cursor_theme_get_cursor(cursor->theme, cursor_types[selected].name);
    if (!image && cursor_types[selected].legacy)
        image = wl_cursor_theme_get_cursor(cursor->theme, cursor_types[selected].legacy);
    if (!image) image = wl_cursor_theme_get_cursor(cursor->theme, "left_ptr");
    if (!image || !image->image_count) return;
    struct wl_cursor_image *frame = image->images[0];
    struct wl_buffer *buffer = wl_cursor_image_get_buffer(frame);
    if (!buffer) return;
    int scale = cursor->theme_scale;
    if (frame->width % scale || frame->height % scale) scale = 1;
    if (!cursor->surface) cursor->surface = wl_compositor_create_surface(fw_host_compositor(cursor->host));
    wl_pointer_set_cursor(cursor->pointer, cursor->serial, cursor->surface,
        frame->hotspot_x / scale, frame->hotspot_y / scale);
    wl_surface_set_buffer_scale(cursor->surface, scale);
    wl_surface_attach(cursor->surface, buffer, 0, 0);
    wl_surface_damage(cursor->surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(cursor->surface);
}

FwCursor *fw_cursor_new(FwHost *host) {
    FwCursor *cursor = g_new0(FwCursor, 1);
    cursor->host = host;
    cursor->scale = 1;
    cursor->selected = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    return cursor;
}

void fw_cursor_free(FwCursor *cursor) {
    if (cursor->shape) wp_cursor_shape_device_v1_destroy(cursor->shape);
    if (cursor->surface) wl_surface_destroy(cursor->surface);
    if (cursor->theme) wl_cursor_theme_destroy(cursor->theme);
    if (cursor->shm) wl_shm_destroy(cursor->shm);
    if (cursor->manager) wp_cursor_shape_manager_v1_destroy(cursor->manager);
    g_free(cursor);
}

static void shm_format(void *data, struct wl_shm *shm, uint32_t format) {
    (void)data; (void)shm; (void)format;
}

bool fw_cursor_bind_global(FwCursor *cursor, struct wl_registry *registry,
                           uint32_t name, const char *interface, uint32_t version) {
    if (!version) return false;
    if (!strcmp(interface, wp_cursor_shape_manager_v1_interface.name)) {
        if (!cursor->manager) {
            cursor->manager = wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, 1);
            apply(cursor);
        }
        return true;
    }
    if (!strcmp(interface, wl_shm_interface.name)) {
        static const struct wl_shm_listener listener = {.format = shm_format};
        if (!cursor->shm) {
            cursor->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
            wl_shm_add_listener(cursor->shm, &listener, cursor);
            apply(cursor);
        }
        return true;
    }
    return false;
}

void fw_cursor_pointer(void *data, struct wl_pointer *pointer, uint32_t serial, bool entered) {
    FwCursor *cursor = data;
    if (cursor->shape) {
        wp_cursor_shape_device_v1_destroy(cursor->shape);
        cursor->shape = NULL;
    }
    cursor->pointer = entered ? pointer : NULL;
    cursor->serial = serial;
    if (entered && !cursor->selected) {
        cursor->selected = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    }
    apply(cursor);
}

void fw_cursor_scale(FwCursor *cursor, double scale) {
    int pixels = CLAMP(ceil(scale), 1, 8);
    if (cursor->scale == pixels) return;
    cursor->scale = pixels;
    apply(cursor);
}

static const uint8_t *take(const uint8_t **wire, size_t *remaining, size_t n) {
    if (n > *remaining) return NULL;
    const uint8_t *part = *wire;
    *wire += n;
    *remaining -= n;
    return part;
}

static char *read_string(const uint8_t **wire, size_t *remaining) {
    const uint8_t *header = take(wire, remaining, 2);
    /* System cursor names, method names and argument keys are short strings. */
    if (!header || header[0] != 7 || header[1] >= 254) return NULL;
    const uint8_t *value = take(wire, remaining, header[1]);
    if (!value || !g_utf8_validate((const char *)value, header[1], NULL)) return NULL;
    return g_strndup((const char *)value, header[1]);
}

bool fw_cursor_message(FwCursor *cursor, const FlutterPlatformMessage *message) {
    const uint8_t *wire = message->message;
    size_t remaining = message->message_size;
    g_autofree char *method = read_string(&wire, &remaining);
    if (g_strcmp0(method, "activateSystemCursor")) return false;
    const uint8_t *map = take(&wire, &remaining, 2);
    if (!map || map[0] != 13 || map[1] != 2) return false;
    g_autofree char *kind = NULL;
    bool device = false;
    for (size_t i = 0; i < 2; i++) {
        g_autofree char *key = read_string(&wire, &remaining);
        if (!kind && !g_strcmp0(key, "kind")) kind = read_string(&wire, &remaining);
        else if (!device && !g_strcmp0(key, "device")) {
            const uint8_t *tag = take(&wire, &remaining, 1);
            if (!tag || (*tag != 3 && *tag != 4) || !take(&wire, &remaining, *tag == 3 ? 4 : 8)) return false;
            device = true;
        } else return false;
    }
    if (!kind || !device || remaining) return false;
    uint32_t selected = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    for (size_t i = 0; i < G_N_ELEMENTS(cursor_types); i++) {
        if (!strcmp(kind, cursor_types[i].kind)) {
            selected = i;
            break;
        }
    }
    if (selected != cursor->selected) {
        cursor->selected = selected;
        apply(cursor);
    }
    if (message->response_handle) {
        const uint8_t success[] = {0, 0}; /* StandardMethodCodec success(null). */
        FlutterEngineSendPlatformMessageResponse(fw_host_engine(cursor->host),
            message->response_handle, success, sizeof(success));
    }
    return true;
}
