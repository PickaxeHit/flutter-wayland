#define _GNU_SOURCE
#include "screencopy.h"
#include "host_internal.h"
#include "platform.h"
#include "ext-image-capture-source-v1.h"
#include "ext-image-copy-capture-v1.h"
#include "ext-foreign-toplevel-list-v1.h"

#include <errno.h>
#include <fcntl.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    FwScreencopy *sc;
    struct ext_foreign_toplevel_handle_v1 *handle;
    char *identifier;
    char *app_id;
    char *title;
    bool ready;
} ScToplevel;

typedef struct {
    FwScreencopy *sc;
    const FlutterPlatformMessageResponseHandle *response_handle;
    struct ext_image_capture_source_v1 *source;
    struct ext_image_copy_capture_session_v1 *session;
    struct ext_image_copy_capture_frame_v1 *frame;
    struct wl_shm_pool *pool;
    struct wl_buffer *buffer;
    int shm_fd;
    uint8_t *shm_data;
    size_t shm_size;
    uint32_t width;
    uint32_t height;
    uint32_t shm_format;
    bool has_format;
    uint32_t transform;
    bool paint_cursors;
    bool finished;
} ScCapture;

struct FwScreencopy {
    FwHost *host;
    FlutterEngine engine;
    struct ext_image_copy_capture_manager_v1 *capture_mgr;
    struct ext_output_image_capture_source_manager_v1 *output_src_mgr;
    struct ext_foreign_toplevel_image_capture_source_manager_v1 *toplevel_src_mgr;
    struct ext_foreign_toplevel_list_v1 *toplevel_list;
    GPtrArray *toplevels; /* ScToplevel* */
    GPtrArray *captures;  /* ScCapture* */
    bool shutting_down;
};

static void send_error(FlutterEngine engine,
                       const FlutterPlatformMessageResponseHandle *handle,
                       const char *code, const char *message) {
    if (!engine || !handle) return;
    struct json_object *arr = json_object_new_array();
    json_object_array_add(arr, json_object_new_string(code ? code : "error"));
    json_object_array_add(arr, json_object_new_string(message ? message : ""));
    json_object_array_add(arr, NULL);
    const char *s = json_object_to_json_string_ext(arr, JSON_C_TO_STRING_PLAIN);
    FlutterEngineSendPlatformMessageResponse(engine, handle, (const uint8_t *)s, strlen(s));
    json_object_put(arr);
}

/* ---------- Foreign toplevel tracking ---------- */

static void toplevel_free(gpointer data) {
    ScToplevel *t = data;
    if (!t) return;
    if (t->handle) ext_foreign_toplevel_handle_v1_destroy(t->handle);
    g_free(t->identifier);
    g_free(t->app_id);
    g_free(t->title);
    g_free(t);
}

static void tl_closed(void *data, struct ext_foreign_toplevel_handle_v1 *handle) {
    (void)handle;
    ScToplevel *t = data;
    if (t && t->sc && t->sc->toplevels) {
        g_ptr_array_remove(t->sc->toplevels, t);
    }
}

static void tl_done(void *data, struct ext_foreign_toplevel_handle_v1 *handle) {
    (void)handle;
    ScToplevel *t = data;
    if (t) t->ready = true;
}

static void tl_title(void *data, struct ext_foreign_toplevel_handle_v1 *handle, const char *title) {
    (void)handle;
    ScToplevel *t = data;
    if (!t) return;
    g_free(t->title);
    t->title = g_strdup(title ? title : "");
}

static void tl_app_id(void *data, struct ext_foreign_toplevel_handle_v1 *handle, const char *app_id) {
    (void)handle;
    ScToplevel *t = data;
    if (!t) return;
    g_free(t->app_id);
    t->app_id = g_strdup(app_id ? app_id : "");
}

static void tl_identifier(void *data, struct ext_foreign_toplevel_handle_v1 *handle, const char *id) {
    (void)handle;
    ScToplevel *t = data;
    if (!t) return;
    g_free(t->identifier);
    t->identifier = g_strdup(id ? id : "");
}

static const struct ext_foreign_toplevel_handle_v1_listener tl_handle_listener = {
    .closed = tl_closed,
    .done = tl_done,
    .title = tl_title,
    .app_id = tl_app_id,
    .identifier = tl_identifier,
};

static void tl_list_toplevel(void *data, struct ext_foreign_toplevel_list_v1 *list,
                             struct ext_foreign_toplevel_handle_v1 *handle) {
    (void)list;
    FwScreencopy *sc = data;
    ScToplevel *t = g_new0(ScToplevel, 1);
    t->sc = sc;
    t->handle = handle;
    ext_foreign_toplevel_handle_v1_add_listener(handle, &tl_handle_listener, t);
    g_ptr_array_add(sc->toplevels, t);
}

static void tl_list_finished(void *data, struct ext_foreign_toplevel_list_v1 *list) {
    (void)data;
    (void)list;
}

static const struct ext_foreign_toplevel_list_v1_listener tl_list_listener = {
    .toplevel = tl_list_toplevel,
    .finished = tl_list_finished,
};

/* ---------- Capture lifecycle ---------- */

static void capture_release_buffer(ScCapture *cap) {
    if (cap->buffer) { wl_buffer_destroy(cap->buffer); cap->buffer = NULL; }
    if (cap->pool) { wl_shm_pool_destroy(cap->pool); cap->pool = NULL; }
    if (cap->shm_data && cap->shm_data != MAP_FAILED) {
        munmap(cap->shm_data, cap->shm_size);
        cap->shm_data = NULL;
    }
    if (cap->shm_fd >= 0) { close(cap->shm_fd); cap->shm_fd = -1; }
    cap->shm_size = 0;
}

static void capture_free(gpointer data) {
    ScCapture *cap = data;
    if (!cap) return;
    if (cap->response_handle && cap->sc && cap->sc->engine && !cap->sc->shutting_down) {
        send_error(cap->sc->engine, cap->response_handle, "cancelled", "Capture cancelled");
        cap->response_handle = NULL;
    }
    if (cap->frame) { ext_image_copy_capture_frame_v1_destroy(cap->frame); cap->frame = NULL; }
    if (cap->session) { ext_image_copy_capture_session_v1_destroy(cap->session); cap->session = NULL; }
    if (cap->source) { ext_image_capture_source_v1_destroy(cap->source); cap->source = NULL; }
    capture_release_buffer(cap);
    g_free(cap);
}

static void capture_finish_error(ScCapture *cap, const char *code, const char *msg) {
    if (!cap || cap->finished) return;
    cap->finished = true;
    const FlutterPlatformMessageResponseHandle *h = cap->response_handle;
    cap->response_handle = NULL;
    if (h && cap->sc && cap->sc->engine && !cap->sc->shutting_down) {
        send_error(cap->sc->engine, h, code, msg);
    }
    if (cap->sc && cap->sc->captures) {
        g_ptr_array_remove(cap->sc->captures, cap);
    }
}

static int format_rank(uint32_t fmt) {
    switch (fmt) {
        case WL_SHM_FORMAT_ABGR8888: return 4;
        case WL_SHM_FORMAT_XBGR8888: return 3;
        case WL_SHM_FORMAT_ARGB8888: return 2;
        case WL_SHM_FORMAT_XRGB8888: return 1;
        default: return 0;
    }
}

static inline void convert_pixel_to_rgba(const uint8_t *src, uint8_t *dst, uint32_t fmt) {
    switch (fmt) {
        case WL_SHM_FORMAT_ABGR8888:
            dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = src[3];
            break;
        case WL_SHM_FORMAT_XBGR8888:
            dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 0xFF;
            break;
        case WL_SHM_FORMAT_ARGB8888:
            dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = src[3];
            break;
        case WL_SHM_FORMAT_XRGB8888:
        default:
            dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = 0xFF;
            break;
    }
}

static char *write_rgba_temp(const uint8_t *rgba, size_t len) {
    const char *dir = g_get_user_runtime_dir();
    if (!dir || !dir[0]) dir = "/tmp";
    char *tmpl = g_build_filename(dir, "fw-shot-XXXXXX.rgba", NULL);
    int fd = g_mkstemp(tmpl);
    if (fd < 0) {
        g_free(tmpl);
        return NULL;
    }
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, rgba + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmpl);
            g_free(tmpl);
            return NULL;
        }
        written += (size_t)n;
    }
    close(fd);
    return tmpl;
}

static void frame_transform(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                            uint32_t transform) {
    (void)frame;
    ScCapture *cap = data;
    if (cap) cap->transform = transform;
}

static void frame_damage(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                         int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)data; (void)frame; (void)x; (void)y; (void)width; (void)height;
}

static void frame_presentation_time(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                                    uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec) {
    (void)data; (void)frame; (void)tv_sec_hi; (void)tv_sec_lo; (void)tv_nsec;
}

static void frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *frame) {
    (void)frame;
    ScCapture *cap = data;
    if (!cap || cap->finished) return;
    if (!cap->shm_data || cap->width == 0 || cap->height == 0) {
        capture_finish_error(cap, "invalid_frame", "Empty capture buffer");
        return;
    }

    uint32_t w = cap->width;
    uint32_t h = cap->height;
    uint32_t t = cap->transform;
    bool swap_wh = (t == WL_OUTPUT_TRANSFORM_90 || t == WL_OUTPUT_TRANSFORM_270 ||
                    t == WL_OUTPUT_TRANSFORM_FLIPPED_90 || t == WL_OUTPUT_TRANSFORM_FLIPPED_270);
    uint32_t out_w = swap_wh ? h : w;
    uint32_t out_h = swap_wh ? w : h;
    size_t out_bytes = (size_t)out_w * (size_t)out_h * 4;
    uint8_t *rgba = g_try_malloc(out_bytes);
    if (!rgba) {
        capture_finish_error(cap, "oom", "Out of memory allocating capture buffer");
        return;
    }

    if (t == WL_OUTPUT_TRANSFORM_NORMAL) {
        if (cap->shm_format == WL_SHM_FORMAT_ABGR8888) {
            memcpy(rgba, cap->shm_data, out_bytes);
        } else {
            size_t count = (size_t)w * (size_t)h;
            for (size_t i = 0; i < count; ++i) {
                convert_pixel_to_rgba(cap->shm_data + i * 4, rgba + i * 4, cap->shm_format);
            }
        }
    } else {
        for (uint32_t sy = 0; sy < h; ++sy) {
            for (uint32_t sx = 0; sx < w; ++sx) {
                uint32_t dx = sx, dy = sy;
                switch (t) {
                    case WL_OUTPUT_TRANSFORM_90:
                        dx = sy; dy = w - 1 - sx; break;
                    case WL_OUTPUT_TRANSFORM_180:
                        dx = w - 1 - sx; dy = h - 1 - sy; break;
                    case WL_OUTPUT_TRANSFORM_270:
                        dx = h - 1 - sy; dy = sx; break;
                    case WL_OUTPUT_TRANSFORM_FLIPPED:
                        dx = w - 1 - sx; dy = sy; break;
                    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
                        dx = sy; dy = sx; break;
                    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
                        dx = sx; dy = h - 1 - sy; break;
                    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
                        dx = h - 1 - sy; dy = w - 1 - sx; break;
                    default: break;
                }
                const uint8_t *src = cap->shm_data + ((size_t)sy * w + sx) * 4;
                uint8_t *dst = rgba + ((size_t)dy * out_w + dx) * 4;
                convert_pixel_to_rgba(src, dst, cap->shm_format);
            }
        }
    }

    char *path = write_rgba_temp(rgba, out_bytes);
    g_free(rgba);
    if (!path) {
        capture_finish_error(cap, "io_error", "Failed to write capture buffer");
        return;
    }

    cap->finished = true;
    const FlutterPlatformMessageResponseHandle *rh = cap->response_handle;
    cap->response_handle = NULL;
    if (rh && cap->sc && cap->sc->engine && !cap->sc->shutting_down) {
        struct json_object *res = json_object_new_object();
        json_object_object_add(res, "path", json_object_new_string(path));
        json_object_object_add(res, "width", json_object_new_int64((int64_t)out_w));
        json_object_object_add(res, "height", json_object_new_int64((int64_t)out_h));
        fw_respond(cap->sc->engine, rh, res);
    }
    g_free(path);

    if (cap->sc && cap->sc->captures) {
        g_ptr_array_remove(cap->sc->captures, cap);
    }
}

static void frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                         uint32_t reason) {
    (void)frame;
    ScCapture *cap = data;
    const char *msg = "Capture failed";
    if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) {
        msg = "Buffer constraints mismatch";
    } else if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED) {
        msg = "Capture session stopped";
    }
    capture_finish_error(cap, "capture_failed", msg);
}

static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
    .transform = frame_transform,
    .damage = frame_damage,
    .presentation_time = frame_presentation_time,
    .ready = frame_ready,
    .failed = frame_failed,
};

static void session_buffer_size(void *data, struct ext_image_copy_capture_session_v1 *session,
                                uint32_t width, uint32_t height) {
    (void)session;
    ScCapture *cap = data;
    if (!cap) return;
    cap->width = width;
    cap->height = height;
}

static void session_shm_format(void *data, struct ext_image_copy_capture_session_v1 *session,
                               uint32_t format) {
    (void)session;
    ScCapture *cap = data;
    if (!cap) return;
    if (format_rank(format) > (cap->has_format ? format_rank(cap->shm_format) : 0)) {
        cap->shm_format = format;
        cap->has_format = true;
    }
}

static void session_dmabuf_device(void *data, struct ext_image_copy_capture_session_v1 *session,
                                  struct wl_array *device) {
    (void)data; (void)session; (void)device;
}

static void session_dmabuf_format(void *data, struct ext_image_copy_capture_session_v1 *session,
                                  uint32_t format, struct wl_array *modifiers) {
    (void)data; (void)session; (void)format; (void)modifiers;
}

static void session_done(void *data, struct ext_image_copy_capture_session_v1 *session) {
    ScCapture *cap = data;
    if (!cap || cap->finished || cap->frame) return;
    if (!cap->has_format || cap->width == 0 || cap->height == 0 || !cap->sc->host->shm) {
        capture_finish_error(cap, "unsupported", "No compatible SHM format or size reported");
        return;
    }

    uint32_t stride = cap->width * 4;
    size_t size = (size_t)stride * (size_t)cap->height;
    int fd = memfd_create("fw-screencopy", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size) < 0) {
        if (fd >= 0) close(fd);
        capture_finish_error(cap, "shm_error", "Failed to allocate capture memfd");
        return;
    }
    uint8_t *mapped = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        close(fd);
        capture_finish_error(cap, "shm_error", "Failed to mmap capture buffer");
        return;
    }

    cap->shm_fd = fd;
    cap->shm_data = mapped;
    cap->shm_size = size;
    cap->pool = wl_shm_create_pool(cap->sc->host->shm, fd, (int32_t)size);
    cap->buffer = wl_shm_pool_create_buffer(cap->pool, 0, (int32_t)cap->width,
                                            (int32_t)cap->height, (int32_t)stride,
                                            cap->shm_format);
    cap->frame = ext_image_copy_capture_session_v1_create_frame(session);
    ext_image_copy_capture_frame_v1_add_listener(cap->frame, &frame_listener, cap);
    ext_image_copy_capture_frame_v1_attach_buffer(cap->frame, cap->buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(cap->frame, 0, 0,
                                                  (int32_t)cap->width, (int32_t)cap->height);
    ext_image_copy_capture_frame_v1_capture(cap->frame);
    if (cap->sc->host->display) wl_display_flush(cap->sc->host->display);
}

static void session_stopped(void *data, struct ext_image_copy_capture_session_v1 *session) {
    (void)session;
    ScCapture *cap = data;
    capture_finish_error(cap, "stopped", "Capture session stopped by compositor");
}

static const struct ext_image_copy_capture_session_v1_listener session_listener = {
    .buffer_size = session_buffer_size,
    .shm_format = session_shm_format,
    .dmabuf_device = session_dmabuf_device,
    .dmabuf_format = session_dmabuf_format,
    .done = session_done,
    .stopped = session_stopped,
};

static void start_capture(FwScreencopy *sc,
                          struct ext_image_capture_source_v1 *source,
                          bool paint_cursors,
                          const FlutterPlatformMessageResponseHandle *handle) {
    ScCapture *cap = g_new0(ScCapture, 1);
    cap->sc = sc;
    cap->shm_fd = -1;
    cap->response_handle = handle;
    cap->source = source;
    cap->paint_cursors = paint_cursors;
    uint32_t opts = paint_cursors ? EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS : 0;
    cap->session = ext_image_copy_capture_manager_v1_create_session(sc->capture_mgr, source, opts);
    ext_image_copy_capture_session_v1_add_listener(cap->session, &session_listener, cap);
    g_ptr_array_add(sc->captures, cap);
    if (sc->host->display) wl_display_flush(sc->host->display);
}

/* ---------- Fast native PNG crop & save ---------- */

static bool write_crop_png(const char *rgba_path, int width, int height,
                           int cx, int cy, int cw, int ch,
                           const char *output_path, size_t *out_bytes) {
    if (!rgba_path || !output_path || width <= 0 || height <= 0) return false;
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx >= width || cy >= height) return false;
    if (cw <= 0 || cx + cw > width) cw = width - cx;
    if (ch <= 0 || cy + ch > height) ch = height - cy;
    if (cw <= 0 || ch <= 0) return false;

    gchar *contents = NULL;
    gsize len = 0;
    if (!g_file_get_contents(rgba_path, &contents, &len, NULL)) return false;
    size_t expected = (size_t)width * (size_t)height * 4;
    if (len < expected) {
        g_free(contents);
        return false;
    }

    gchar *dir = g_path_get_dirname(output_path);
    if (dir && dir[0]) g_mkdir_with_parents(dir, 0755);
    g_free(dir);

    FILE *fp = fopen(output_path, "wb");
    if (!fp) {
        g_free(contents);
        return false;
    }

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    if (!png || !info || setjmp(png_jmpbuf(png))) {
        if (png) png_destroy_write_struct(&png, info ? &info : NULL);
        fclose(fp);
        g_free(contents);
        return false;
    }

    png_init_io(png, fp);
    png_set_compression_level(png, 3);
    png_set_IHDR(png, info, (png_uint_32)cw, (png_uint_32)ch, 8,
                 PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    const uint8_t *base = (const uint8_t *)contents;
    size_t row_stride = (size_t)width * 4;
    for (int y = 0; y < ch; ++y) {
        png_bytep row = (png_bytep)(base + (size_t)(cy + y) * row_stride + (size_t)cx * 4);
        png_write_row(png, row);
    }
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);

    long pos = ftell(fp);
    fclose(fp);
    g_free(contents);
    if (out_bytes) *out_bytes = pos > 0 ? (size_t)pos : 0;
    return true;
}

/* ---------- Public API ---------- */

FwScreencopy *fw_screencopy_new(FwHost *host) {
    FwScreencopy *sc = g_new0(FwScreencopy, 1);
    sc->host = host;
    sc->toplevels = g_ptr_array_new_with_free_func(toplevel_free);
    sc->captures = g_ptr_array_new_with_free_func(capture_free);
    return sc;
}

void fw_screencopy_shutdown(FwScreencopy *sc) {
    if (!sc) return;
    sc->shutting_down = true;
    if (sc->captures) g_ptr_array_set_size(sc->captures, 0);
}

void fw_screencopy_free(FwScreencopy *sc) {
    if (!sc) return;
    fw_screencopy_shutdown(sc);
    if (sc->captures) g_ptr_array_unref(sc->captures);
    if (sc->toplevels) g_ptr_array_unref(sc->toplevels);
    if (sc->toplevel_list) ext_foreign_toplevel_list_v1_destroy(sc->toplevel_list);
    if (sc->toplevel_src_mgr) ext_foreign_toplevel_image_capture_source_manager_v1_destroy(sc->toplevel_src_mgr);
    if (sc->output_src_mgr) ext_output_image_capture_source_manager_v1_destroy(sc->output_src_mgr);
    if (sc->capture_mgr) ext_image_copy_capture_manager_v1_destroy(sc->capture_mgr);
    g_free(sc);
}

bool fw_screencopy_bind_global(FwScreencopy *sc, struct wl_registry *registry,
                               uint32_t name, const char *interface, uint32_t version) {
    if (!sc || !interface) return false;
    if (!strcmp(interface, ext_image_copy_capture_manager_v1_interface.name) && !sc->capture_mgr) {
        sc->capture_mgr = wl_registry_bind(registry, name,
            &ext_image_copy_capture_manager_v1_interface, 1);
        return true;
    }
    if (!strcmp(interface, ext_output_image_capture_source_manager_v1_interface.name) && !sc->output_src_mgr) {
        sc->output_src_mgr = wl_registry_bind(registry, name,
            &ext_output_image_capture_source_manager_v1_interface, 1);
        return true;
    }
    if (!strcmp(interface, ext_foreign_toplevel_image_capture_source_manager_v1_interface.name) && !sc->toplevel_src_mgr) {
        sc->toplevel_src_mgr = wl_registry_bind(registry, name,
            &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
        return true;
    }
    if (!strcmp(interface, ext_foreign_toplevel_list_v1_interface.name) && !sc->toplevel_list) {
        uint32_t bind_ver = version < 1 ? 1 : 1;
        sc->toplevel_list = wl_registry_bind(registry, name,
            &ext_foreign_toplevel_list_v1_interface, bind_ver);
        ext_foreign_toplevel_list_v1_add_listener(sc->toplevel_list, &tl_list_listener, sc);
        return true;
    }
    return false;
}

void fw_screencopy_start(FwScreencopy *sc, FlutterEngine engine) {
    if (sc) sc->engine = engine;
}

bool fw_screencopy_message(FwScreencopy *sc, const FlutterPlatformMessage *message) {
    if (!sc || !message || !sc->engine) return false;
    struct json_object *call = fw_json_decode(message->message, message->message_size);
    const char *method = fw_json_string(fw_json_get(call, "method"));
    struct json_object *args = fw_json_get(call, "args");
    if (!method) {
        if (call) json_object_put(call);
        return false;
    }

    if (!strcmp(method, "isAvailable")) {
        struct json_object *res = json_object_new_object();
        bool has_out = sc->capture_mgr && sc->output_src_mgr;
        bool has_tl = sc->capture_mgr && sc->toplevel_src_mgr && sc->toplevel_list;
        json_object_object_add(res, "available", json_object_new_boolean(has_out));
        json_object_object_add(res, "hasOutputSource", json_object_new_boolean(has_out));
        json_object_object_add(res, "hasToplevelSource", json_object_new_boolean(has_tl));
        fw_respond(sc->engine, message->response_handle, res);
        json_object_put(call);
        return true;
    }

    if (!strcmp(method, "listOutputs")) {
        struct json_object *arr = json_object_new_array();
        if (sc->host && sc->host->outputs) {
            for (guint i = 0; i < sc->host->outputs->len; ++i) {
                Output *o = g_ptr_array_index(sc->host->outputs, i);
                struct json_object *obj = json_object_new_object();
                json_object_object_add(obj, "name", json_object_new_string(o->wl_name ? o->wl_name : ""));
                json_object_object_add(obj, "scale", json_object_new_int(o->scale));
                json_object_array_add(arr, obj);
            }
        }
        fw_respond(sc->engine, message->response_handle, arr);
        json_object_put(call);
        return true;
    }

    if (!strcmp(method, "listToplevels")) {
        struct json_object *arr = json_object_new_array();
        for (guint i = 0; i < sc->toplevels->len; ++i) {
            ScToplevel *t = g_ptr_array_index(sc->toplevels, i);
            if (!t->identifier || !t->identifier[0]) continue;
            struct json_object *obj = json_object_new_object();
            json_object_object_add(obj, "identifier", json_object_new_string(t->identifier));
            json_object_object_add(obj, "appId", json_object_new_string(t->app_id ? t->app_id : ""));
            json_object_object_add(obj, "title", json_object_new_string(t->title ? t->title : ""));
            json_object_array_add(arr, obj);
        }
        fw_respond(sc->engine, message->response_handle, arr);
        json_object_put(call);
        return true;
    }

    if (!strcmp(method, "captureOutput")) {
        if (!sc->capture_mgr || !sc->output_src_mgr) {
            send_error(sc->engine, message->response_handle, "unavailable",
                       "ext-image-copy-capture output source unavailable");
            json_object_put(call);
            return true;
        }
        const char *out_name = fw_json_string(fw_json_get(args, "outputName"));
        struct json_object *pc = fw_json_get(args, "paintCursors");
        bool paint_cursors = pc ? json_object_get_boolean(pc) : false;

        struct wl_output *wl_out = NULL;
        if (out_name && out_name[0]) {
            wl_out = fw_host_find_output_by_name(sc->host, out_name);
        }
        if (!wl_out && sc->host->outputs && sc->host->outputs->len > 0) {
            Output *o = g_ptr_array_index(sc->host->outputs, 0);
            wl_out = o->proxy;
        }
        if (!wl_out) {
            send_error(sc->engine, message->response_handle, "no_output", "No Wayland output available");
            json_object_put(call);
            return true;
        }

        struct ext_image_capture_source_v1 *src =
            ext_output_image_capture_source_manager_v1_create_source(sc->output_src_mgr, wl_out);
        start_capture(sc, src, paint_cursors, message->response_handle);
        json_object_put(call);
        return true;
    }

    if (!strcmp(method, "captureToplevel")) {
        if (!sc->capture_mgr || !sc->toplevel_src_mgr) {
            send_error(sc->engine, message->response_handle, "unavailable",
                       "ext-image-copy-capture toplevel source unavailable");
            json_object_put(call);
            return true;
        }
        const char *ident = fw_json_string(fw_json_get(args, "identifier"));
        struct json_object *pc = fw_json_get(args, "paintCursors");
        bool paint_cursors = pc ? json_object_get_boolean(pc) : false;
        if (!ident || !ident[0]) {
            fw_bad_arguments(sc->engine, message->response_handle);
            json_object_put(call);
            return true;
        }

        ScToplevel *target = NULL;
        for (guint i = 0; i < sc->toplevels->len; ++i) {
            ScToplevel *t = g_ptr_array_index(sc->toplevels, i);
            if (t->identifier && !strcmp(t->identifier, ident)) {
                target = t;
                break;
            }
        }
        if (!target || !target->handle) {
            send_error(sc->engine, message->response_handle, "not_found", "Toplevel not found");
            json_object_put(call);
            return true;
        }

        struct ext_image_capture_source_v1 *src =
            ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
                sc->toplevel_src_mgr, target->handle);
        start_capture(sc, src, paint_cursors, message->response_handle);
        json_object_put(call);
        return true;
    }

    if (!strcmp(method, "saveCropPng")) {
        const char *rgba_path = fw_json_string(fw_json_get(args, "rgbaPath"));
        const char *out_path = fw_json_string(fw_json_get(args, "outputPath"));
        struct json_object *jw = fw_json_get(args, "width");
        struct json_object *jh = fw_json_get(args, "height");
        struct json_object *jcx = fw_json_get(args, "cropX");
        struct json_object *jcy = fw_json_get(args, "cropY");
        struct json_object *jcw = fw_json_get(args, "cropW");
        struct json_object *jch = fw_json_get(args, "cropH");
        if (!rgba_path || !out_path || !jw || !jh) {
            fw_bad_arguments(sc->engine, message->response_handle);
            json_object_put(call);
            return true;
        }
        int w = json_object_get_int(jw);
        int h = json_object_get_int(jh);
        int cx = jcx ? json_object_get_int(jcx) : 0;
        int cy = jcy ? json_object_get_int(jcy) : 0;
        int cw = jcw ? json_object_get_int(jcw) : w;
        int ch = jch ? json_object_get_int(jch) : h;
        size_t out_bytes = 0;
        if (!write_crop_png(rgba_path, w, h, cx, cy, cw, ch, out_path, &out_bytes)) {
            send_error(sc->engine, message->response_handle, "png_error", "Failed to save PNG");
            json_object_put(call);
            return true;
        }
        struct json_object *res = json_object_new_object();
        json_object_object_add(res, "path", json_object_new_string(out_path));
        json_object_object_add(res, "bytes", json_object_new_int64((int64_t)out_bytes));
        fw_respond(sc->engine, message->response_handle, res);
        json_object_put(call);
        return true;
    }

    json_object_put(call);
    return false;
}
