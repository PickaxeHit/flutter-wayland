#define _GNU_SOURCE
#include "data_control.h"
#include "ext-data-control-v1.h"
#include "platform.h"

#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#define DC_TEXT_LIMIT (2 * 1024 * 1024)
#define DC_IMAGE_LIMIT (32 * 1024 * 1024)
#define DC_TRANSFER_LIMIT 32
#define DC_SELF_MIME_PREFIX "application/x-flutter-wayland-clipboard-owned-"
#define DC_SECRET_MIME "x-kde-passwordManagerHint"

typedef enum {
    DC_KIND_NONE = 0,
    DC_KIND_TEXT = 1,
    DC_KIND_IMAGE = 2,
    DC_KIND_FILES = 3,
} DcKind;

typedef struct {
    char *mime;
    GBytes *bytes;
} DcFormat;

typedef struct {
    FwDataControl *dc;
    struct ext_data_control_offer_v1 *proxy;
    char *file_mime;
    char *text_mime;
    char *rich_mime;
    char *image_mime;
    unsigned file_pref;
    unsigned text_pref;
    unsigned rich_pref;
    unsigned image_pref;
    bool is_self;
    bool is_secret;
} DcOffer;

typedef struct {
    FwDataControl *dc;
    GSource *source;
    GSource *timeout;
    int fd;
    GByteArray *bytes;
    GBytes *output;
    gsize written;
    gsize limit;
    DcKind kind;
    char *mime;
    /* Optional follow-up receive for companion rich MIME (e.g. text/html). */
    struct ext_data_control_offer_v1 *offer_proxy;
    char *pending_rich_mime;
    bool is_rich_followup;
    char *primary_mime;
    GBytes *primary_bytes;
} DcTransfer;

struct FwDataControl {
    FwHost *host;
    FlutterEngine engine;
    GMainContext *context;
    struct wl_display *display;
    struct wl_seat *seat;
    struct ext_data_control_manager_v1 *manager;
    struct ext_data_control_device_v1 *device;
    struct ext_data_control_source_v1 *source;
    GHashTable *offers;
    DcOffer *selection;
    DcTransfer *active_receive;
    GPtrArray *transfers;

    DcKind last_kind;
    char *last_mime;
    GBytes *last_bytes;
    char *last_rich_mime;
    GBytes *last_rich_bytes;

    DcKind owned_kind;
    GPtrArray *owned_formats; /* DcFormat* */
    char *self_mime;

    bool explicit_clear;
    bool shutting_down;
    GSource *persist_timer;
};

static const char *const file_mimes[] = {
    "text/uri-list",
    "x-special/gnome-copied-files",
};

static const char *const text_mimes[] = {
    "text/plain;charset=utf-8",
    "UTF8_STRING",
    "text/plain",
};

static const char *const rich_mimes[] = {
    "text/html",
    "text/tab-separated-values",
    "text/rtf",
};

static const char *const image_mimes[] = {
    "image/png",
    "image/jpeg",
    "image/webp",
    "image/bmp",
    "image/gif",
    "image/svg+xml",
};

static void format_free(gpointer data) {
    DcFormat *f = data;
    if (!f) return;
    g_free(f->mime);
    if (f->bytes) g_bytes_unref(f->bytes);
    g_free(f);
}

static void formats_add(GPtrArray *arr, const char *mime, GBytes *bytes) {
    if (!arr || !mime || !bytes) return;
    for (guint i = 0; i < arr->len; i++) {
        DcFormat *existing = g_ptr_array_index(arr, i);
        if (!g_ascii_strcasecmp(existing->mime, mime)) return;
    }
    DcFormat *f = g_new0(DcFormat, 1);
    f->mime = g_strdup(mime);
    f->bytes = g_bytes_ref(bytes);
    g_ptr_array_add(arr, f);
}

static void flush_display(FwDataControl *dc) {
    if (dc && dc->display) wl_display_flush(dc->display);
}

static void cancel_persist_timer(FwDataControl *dc) {
    if (!dc || !dc->persist_timer) return;
    g_source_destroy(dc->persist_timer);
    g_source_unref(dc->persist_timer);
    dc->persist_timer = NULL;
}

static struct json_object *build_payload(DcKind kind, const char *mime, GBytes *bytes,
                                         const char *rich_mime, GBytes *rich_bytes) {
    if (kind == DC_KIND_NONE || !mime || !bytes) return NULL;
    gsize len = 0;
    const void *ptr = g_bytes_get_data(bytes, &len);
    if (!ptr || len == 0 || len > G_MAXINT) return NULL;

    struct json_object *obj = json_object_new_object();
    json_object_object_add(obj, "mime", json_object_new_string(mime));
    json_object_object_add(obj, "byteSize", json_object_new_int64((int64_t)len));
    if (kind == DC_KIND_TEXT || kind == DC_KIND_FILES) {
        if (!g_utf8_validate((const char *)ptr, (gssize)len, NULL)) {
            json_object_put(obj);
            return NULL;
        }
        json_object_object_add(obj, "kind",
            json_object_new_string(kind == DC_KIND_FILES ? "files" : "text"));
        json_object_object_add(obj, "text",
            json_object_new_string_len((const char *)ptr, (int)len));
        if (kind == DC_KIND_TEXT && rich_mime && rich_bytes) {
            gsize rlen = 0;
            const void *rptr = g_bytes_get_data(rich_bytes, &rlen);
            if (rptr && rlen > 0 && rlen <= G_MAXINT &&
                g_utf8_validate((const char *)rptr, (gssize)rlen, NULL)) {
                json_object_object_add(obj, "richMime", json_object_new_string(rich_mime));
                json_object_object_add(obj, "richText",
                    json_object_new_string_len((const char *)rptr, (int)rlen));
            }
        }
    } else if (kind == DC_KIND_IMAGE) {
        gchar *b64 = g_base64_encode((const guchar *)ptr, len);
        json_object_object_add(obj, "kind", json_object_new_string("image"));
        json_object_object_add(obj, "dataBase64", json_object_new_string(b64));
        g_free(b64);
    } else {
        json_object_put(obj);
        return NULL;
    }
    return obj;
}

static void offer_free(gpointer data) {
    DcOffer *offer = data;
    ext_data_control_offer_v1_destroy(offer->proxy);
    g_free(offer->file_mime);
    g_free(offer->text_mime);
    g_free(offer->rich_mime);
    g_free(offer->image_mime);
    g_free(offer);
}

static void remove_offer(FwDataControl *dc, struct ext_data_control_offer_v1 *proxy) {
    if (!proxy) return;
    if (dc->selection && dc->selection->proxy == proxy) {
        dc->selection = NULL;
    }
    g_hash_table_remove(dc->offers, proxy);
}

static void offer_mime(void *data, struct ext_data_control_offer_v1 *proxy, const char *mime) {
    (void)proxy;
    DcOffer *offer = data;
    if (!mime) return;
    if (offer->dc && offer->dc->self_mime &&
        !g_ascii_strcasecmp(mime, offer->dc->self_mime)) {
        offer->is_self = true;
        return;
    }
    if (!g_ascii_strcasecmp(mime, DC_SECRET_MIME)) {
        offer->is_secret = true;
        return;
    }
    for (unsigned i = 0; i < offer->file_pref; i++) {
        if (!g_ascii_strcasecmp(mime, file_mimes[i])) {
            g_free(offer->file_mime);
            offer->file_mime = g_strdup(mime);
            offer->file_pref = i;
            return;
        }
    }
    for (unsigned i = 0; i < offer->text_pref; i++) {
        if (!g_ascii_strcasecmp(mime, text_mimes[i])) {
            g_free(offer->text_mime);
            offer->text_mime = g_strdup(mime);
            offer->text_pref = i;
            return;
        }
    }
    for (unsigned i = 0; i < offer->rich_pref; i++) {
        if (!g_ascii_strcasecmp(mime, rich_mimes[i])) {
            g_free(offer->rich_mime);
            offer->rich_mime = g_strdup(mime);
            offer->rich_pref = i;
            return;
        }
    }
    for (unsigned i = 0; i < offer->image_pref; i++) {
        if (!g_ascii_strcasecmp(mime, image_mimes[i])) {
            g_free(offer->image_mime);
            offer->image_mime = g_strdup(mime);
            offer->image_pref = i;
            return;
        }
    }
}

static const struct ext_data_control_offer_v1_listener offer_listener = {
    .offer = offer_mime,
};

static void transfer_free(gpointer data) {
    DcTransfer *t = data;
    if (t->dc && t->dc->active_receive == t) {
        t->dc->active_receive = NULL;
    }
    if (t->source) {
        g_source_destroy(t->source);
        g_source_unref(t->source);
    }
    if (t->timeout) {
        g_source_destroy(t->timeout);
        g_source_unref(t->timeout);
    }
    if (t->fd >= 0) close(t->fd);
    if (t->bytes) g_byte_array_unref(t->bytes);
    if (t->output) g_bytes_unref(t->output);
    g_free(t->mime);
    g_free(t->pending_rich_mime);
    g_free(t->primary_mime);
    if (t->primary_bytes) g_bytes_unref(t->primary_bytes);
    g_free(t);
}

static void finish_transfer(DcTransfer *t) {
    g_ptr_array_remove_fast(t->dc->transfers, t);
}

static void complete_incoming(DcTransfer *t, bool eof);

static gboolean transfer_timeout(gpointer data) {
    DcTransfer *t = data;
    if (t->is_rich_followup) {
        complete_incoming(t, false);
    } else {
        finish_transfer(t);
    }
    return G_SOURCE_REMOVE;
}

static DcTransfer *transfer_new(FwDataControl *dc, int fd, bool outgoing);

static void emit_incoming(FwDataControl *dc, DcKind kind, const char *mime, GBytes *bytes,
                          const char *rich_mime, GBytes *rich_bytes) {
    dc->last_kind = kind;
    g_free(dc->last_mime);
    dc->last_mime = g_strdup(mime);
    g_clear_pointer(&dc->last_bytes, g_bytes_unref);
    dc->last_bytes = g_bytes_ref(bytes);
    g_clear_pointer(&dc->last_rich_mime, g_free);
    g_clear_pointer(&dc->last_rich_bytes, g_bytes_unref);
    if (rich_mime && rich_bytes) {
        dc->last_rich_mime = g_strdup(rich_mime);
        dc->last_rich_bytes = g_bytes_ref(rich_bytes);
    }
    dc->explicit_clear = false;

    if (dc->engine) {
        struct json_object *payload = build_payload(
            dc->last_kind, dc->last_mime, dc->last_bytes,
            dc->last_rich_mime, dc->last_rich_bytes);
        if (payload) {
            fw_send_call(dc->engine, "flutter_wayland/clipboard", "changed", payload);
        }
    }
}

static void complete_incoming(DcTransfer *t, bool eof) {
    FwDataControl *dc = t->dc;
    if (dc->shutting_down) {
        finish_transfer(t);
        return;
    }

    if (t->is_rich_followup) {
        GBytes *rich_bytes = NULL;
        const char *rich_mime = NULL;
        if (eof && t->bytes && t->bytes->len > 0 && t->mime &&
            g_utf8_validate((const char *)t->bytes->data, (gssize)t->bytes->len, NULL)) {
            rich_bytes = g_bytes_new(t->bytes->data, t->bytes->len);
            rich_mime = t->mime;
        }
        if (t->primary_mime && t->primary_bytes) {
            emit_incoming(dc, DC_KIND_TEXT, t->primary_mime, t->primary_bytes,
                          rich_mime, rich_bytes);
        }
        if (rich_bytes) g_bytes_unref(rich_bytes);
        finish_transfer(t);
        return;
    }

    if (eof && t->bytes && t->bytes->len > 0 && t->mime) {
        bool valid = false;
        if (t->kind == DC_KIND_TEXT || t->kind == DC_KIND_FILES) {
            valid = g_utf8_validate((const char *)t->bytes->data, (gssize)t->bytes->len, NULL);
        } else if (t->kind == DC_KIND_IMAGE) {
            valid = true;
        }
        if (valid) {
            GBytes *bytes = g_bytes_new(t->bytes->data, t->bytes->len);
            if (t->kind == DC_KIND_TEXT && t->pending_rich_mime &&
                dc->selection && dc->selection->proxy == t->offer_proxy &&
                dc->transfers->len < DC_TRANSFER_LIMIT) {
                int fds[2];
                if (pipe2(fds, O_CLOEXEC) == 0) {
                    if (fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0) {
                        ext_data_control_offer_v1_receive(
                            dc->selection->proxy, t->pending_rich_mime, fds[1]);
                        close(fds[1]);
                        flush_display(dc);

                        DcTransfer *rt = transfer_new(dc, fds[0], false);
                        rt->bytes = g_byte_array_new();
                        rt->kind = DC_KIND_TEXT;
                        rt->mime = g_strdup(t->pending_rich_mime);
                        rt->limit = DC_TEXT_LIMIT;
                        rt->is_rich_followup = true;
                        rt->primary_mime = g_strdup(t->mime);
                        rt->primary_bytes = bytes; /* takes ownership */
                        dc->active_receive = rt;
                        finish_transfer(t);
                        return;
                    }
                    close(fds[0]);
                    close(fds[1]);
                }
            }
            emit_incoming(dc, t->kind, t->mime, bytes, NULL, NULL);
            g_bytes_unref(bytes);
        }
    }
    finish_transfer(t);
}

static gboolean receive_cb(int fd, GIOCondition condition, gpointer data) {
    (void)condition;
    DcTransfer *t = data;
    uint8_t buffer[8192];
    for (unsigned i = 0; i < 8; i++) {
        ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return G_SOURCE_CONTINUE;
        if (n < 0) {
            complete_incoming(t, false);
            return G_SOURCE_REMOVE;
        }
        if (n == 0) {
            complete_incoming(t, true);
            return G_SOURCE_REMOVE;
        }
        if (t->bytes->len + (gsize)n > t->limit) {
            complete_incoming(t, false);
            return G_SOURCE_REMOVE;
        }
        g_byte_array_append(t->bytes, buffer, (guint)n);
    }
    return G_SOURCE_CONTINUE;
}

static ssize_t pipe_write(int fd, const void *data, size_t length) {
    sigset_t mask, old, pending;
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    int error = pthread_sigmask(SIG_BLOCK, &mask, &old);
    if (error) { errno = error; return -1; }
    sigpending(&pending);
    ssize_t n = write(fd, data, length);
    error = errno;
    if (n < 0 && error == EPIPE && !sigismember(&pending, SIGPIPE)) {
        struct timespec zero = {0};
        while (sigtimedwait(&mask, NULL, &zero) < 0 && errno == EINTR) {}
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = error;
    return n;
}

static gboolean transmit_cb(int fd, GIOCondition condition, gpointer data) {
    (void)condition;
    DcTransfer *t = data;
    gsize size = 0;
    const uint8_t *bytes = g_bytes_get_data(t->output, &size);
    if (t->written < size) {
        ssize_t n = pipe_write(fd, bytes + t->written, MIN(size - t->written, (gsize)65536));
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            return G_SOURCE_CONTINUE;
        }
        if (n > 0) {
            t->written += (gsize)n;
            if (t->written < size) return G_SOURCE_CONTINUE;
        }
    }
    finish_transfer(t);
    return G_SOURCE_REMOVE;
}

static DcTransfer *transfer_new(FwDataControl *dc, int fd, bool outgoing) {
    DcTransfer *t = g_new0(DcTransfer, 1);
    t->dc = dc;
    t->fd = fd;
    t->source = g_unix_fd_source_new(fd, (outgoing ? G_IO_OUT : G_IO_IN) | G_IO_HUP | G_IO_ERR);
    g_source_set_callback(t->source, G_SOURCE_FUNC(outgoing ? transmit_cb : receive_cb), t, NULL);
    g_source_attach(t->source, dc->context);
    t->timeout = g_timeout_source_new_seconds(5);
    g_source_set_callback(t->timeout, transfer_timeout, t, NULL);
    g_source_attach(t->timeout, dc->context);
    g_ptr_array_add(dc->transfers, t);
    return t;
}

static GBytes *find_owned_bytes(FwDataControl *dc, const char *mime) {
    if (!dc || !dc->owned_formats || dc->owned_formats->len == 0 || !mime) return NULL;
    for (guint i = 0; i < dc->owned_formats->len; i++) {
        DcFormat *f = g_ptr_array_index(dc->owned_formats, i);
        if (!g_ascii_strcasecmp(f->mime, mime)) return f->bytes;
    }
    DcFormat *first = g_ptr_array_index(dc->owned_formats, 0);
    return first ? first->bytes : NULL;
}

static void source_send(void *data, struct ext_data_control_source_v1 *source,
                        const char *mime, int32_t fd) {
    FwDataControl *dc = data;
    GBytes *payload = (source == dc->source) ? find_owned_bytes(dc, mime) : NULL;
    if (!payload || !mime ||
        (dc->self_mime && !g_ascii_strcasecmp(mime, dc->self_mime)) ||
        dc->transfers->len >= DC_TRANSFER_LIMIT ||
        fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        close(fd);
        return;
    }
    DcTransfer *t = transfer_new(dc, fd, true);
    t->output = g_bytes_ref(payload);
}

static void source_cancelled(void *data, struct ext_data_control_source_v1 *source) {
    FwDataControl *dc = data;
    if (source != dc->source) return;
    ext_data_control_source_v1_destroy(source);
    dc->source = NULL;
    if (dc->owned_formats) g_ptr_array_set_size(dc->owned_formats, 0);
    dc->owned_kind = DC_KIND_NONE;
}

static const struct ext_data_control_source_v1_listener source_listener = {
    .send = source_send,
    .cancelled = source_cancelled,
};

static bool set_selection_formats(FwDataControl *dc, DcKind kind,
                                  const char *primary_mime, GBytes *primary_bytes,
                                  const char *rich_mime, GBytes *rich_bytes,
                                  GPtrArray *offer_formats) {
    cancel_persist_timer(dc);
    if (!dc->manager || !dc->device || !primary_bytes || !primary_mime ||
        kind == DC_KIND_NONE || !offer_formats || offer_formats->len == 0) {
        if (offer_formats) g_ptr_array_unref(offer_formats);
        return false;
    }
    struct ext_data_control_source_v1 *source = ext_data_control_manager_v1_create_data_source(dc->manager);
    if (!source) {
        g_ptr_array_unref(offer_formats);
        return false;
    }
    ext_data_control_source_v1_add_listener(source, &source_listener, dc);
    for (guint i = 0; i < offer_formats->len; i++) {
        DcFormat *f = g_ptr_array_index(offer_formats, i);
        ext_data_control_source_v1_offer(source, f->mime);
    }
    if (dc->self_mime) {
        ext_data_control_source_v1_offer(source, dc->self_mime);
    }

    ext_data_control_device_v1_set_selection(dc->device, source);
    if (dc->source) {
        ext_data_control_source_v1_destroy(dc->source);
    }
    dc->source = source;

    if (dc->owned_formats) g_ptr_array_unref(dc->owned_formats);
    dc->owned_formats = offer_formats; /* takes ownership */
    dc->owned_kind = kind;

    GBytes *last_ref = g_bytes_ref(primary_bytes);
    char *last_mime = g_strdup(primary_mime);
    g_clear_pointer(&dc->last_bytes, g_bytes_unref);
    g_free(dc->last_mime);
    dc->last_bytes = last_ref;
    dc->last_mime = last_mime;
    g_clear_pointer(&dc->last_rich_mime, g_free);
    g_clear_pointer(&dc->last_rich_bytes, g_bytes_unref);
    if (rich_mime && rich_bytes) {
        dc->last_rich_mime = g_strdup(rich_mime);
        dc->last_rich_bytes = g_bytes_ref(rich_bytes);
    }
    dc->last_kind = kind;
    dc->explicit_clear = false;

    flush_display(dc);
    return true;
}

static bool set_selection_simple(FwDataControl *dc, DcKind kind, const char *mime, GBytes *bytes,
                                 const char *rich_mime, GBytes *rich_bytes) {
    GPtrArray *formats = g_ptr_array_new_with_free_func(format_free);
    if (kind == DC_KIND_TEXT) {
        if (rich_mime && rich_bytes) {
            formats_add(formats, rich_mime, rich_bytes);
        }
        for (size_t i = 0; i < G_N_ELEMENTS(text_mimes); i++) {
            formats_add(formats, text_mimes[i], bytes);
        }
    } else if (kind == DC_KIND_FILES) {
        formats_add(formats, mime, bytes);
        if (g_ascii_strcasecmp(mime, "text/uri-list") != 0) {
            formats_add(formats, "text/uri-list", bytes);
        }
        for (size_t i = 0; i < G_N_ELEMENTS(text_mimes); i++) {
            formats_add(formats, text_mimes[i], bytes);
        }
    } else {
        formats_add(formats, mime, bytes);
    }
    return set_selection_formats(dc, kind, mime, bytes, rich_mime, rich_bytes, formats);
}

static void on_data_offer(void *data, struct ext_data_control_device_v1 *device,
                          struct ext_data_control_offer_v1 *proxy) {
    (void)device;
    FwDataControl *dc = data;
    DcOffer *offer = g_new0(DcOffer, 1);
    offer->dc = dc;
    offer->proxy = proxy;
    offer->file_pref = G_N_ELEMENTS(file_mimes);
    offer->text_pref = G_N_ELEMENTS(text_mimes);
    offer->rich_pref = G_N_ELEMENTS(rich_mimes);
    offer->image_pref = G_N_ELEMENTS(image_mimes);
    ext_data_control_offer_v1_add_listener(proxy, &offer_listener, offer);
    g_hash_table_insert(dc->offers, proxy, offer);
}

static gboolean persist_timer_cb(gpointer data) {
    FwDataControl *dc = data;
    if (dc->persist_timer) {
        g_source_unref(dc->persist_timer);
        dc->persist_timer = NULL;
    }
    if (!dc->shutting_down && !dc->selection && !dc->explicit_clear &&
        dc->last_bytes && !dc->source && dc->last_mime) {
        set_selection_simple(dc, dc->last_kind, dc->last_mime, dc->last_bytes,
                             dc->last_rich_mime, dc->last_rich_bytes);
    }
    return G_SOURCE_REMOVE;
}

static void on_selection(void *data, struct ext_data_control_device_v1 *device,
                         struct ext_data_control_offer_v1 *proxy) {
    (void)device;
    FwDataControl *dc = data;
    cancel_persist_timer(dc);
    if (dc->active_receive) {
        g_ptr_array_remove_fast(dc->transfers, dc->active_receive);
        dc->active_receive = NULL;
    }
    if (dc->selection && dc->selection->proxy != proxy) {
        remove_offer(dc, dc->selection->proxy);
    }
    dc->selection = proxy ? g_hash_table_lookup(dc->offers, proxy) : NULL;

    if (!proxy) {
        /* Debounce clipboard persistence: Chromium/Electron/Firefox briefly emit
         * selection(NULL) before setting a new selection on Ctrl+C. Re-persisting
         * synchronously would race with and overwrite the new selection. */
        if (!dc->shutting_down && !dc->explicit_clear &&
            dc->last_bytes && !dc->source && dc->last_mime && dc->context) {
            dc->persist_timer = g_timeout_source_new(150);
            g_source_set_callback(dc->persist_timer, persist_timer_cb, dc, NULL);
            g_source_attach(dc->persist_timer, dc->context);
        }
        return;
    }
    if (!dc->selection) return;
    if (dc->selection->is_self || dc->selection->is_secret) return;

    DcKind kind = DC_KIND_NONE;
    const char *mime = NULL;
    const char *pending_rich = NULL;
    gsize limit = 0;
    if (dc->selection->file_mime) {
        kind = DC_KIND_FILES;
        mime = dc->selection->file_mime;
        limit = DC_TEXT_LIMIT;
    } else if (dc->selection->image_mime && !dc->selection->text_mime) {
        kind = DC_KIND_IMAGE;
        mime = dc->selection->image_mime;
        limit = DC_IMAGE_LIMIT;
    } else if (dc->selection->text_mime) {
        kind = DC_KIND_TEXT;
        mime = dc->selection->text_mime;
        pending_rich = dc->selection->rich_mime;
        limit = DC_TEXT_LIMIT;
    } else if (dc->selection->rich_mime) {
        kind = DC_KIND_TEXT;
        mime = dc->selection->rich_mime;
        limit = DC_TEXT_LIMIT;
    }
    if (kind == DC_KIND_NONE || !mime || dc->transfers->len >= DC_TRANSFER_LIMIT) return;

    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) return;
    if (fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0) {
        close(fds[0]);
        close(fds[1]);
        return;
    }
    ext_data_control_offer_v1_receive(dc->selection->proxy, mime, fds[1]);
    close(fds[1]);
    flush_display(dc);

    DcTransfer *t = transfer_new(dc, fds[0], false);
    t->bytes = g_byte_array_new();
    t->kind = kind;
    t->mime = g_strdup(mime);
    t->limit = limit;
    t->offer_proxy = dc->selection->proxy;
    if (pending_rich) t->pending_rich_mime = g_strdup(pending_rich);
    dc->active_receive = t;
}

static void on_finished(void *data, struct ext_data_control_device_v1 *device) {
    FwDataControl *dc = data;
    cancel_persist_timer(dc);
    if (dc->device == device) {
        ext_data_control_device_v1_destroy(dc->device);
        dc->device = NULL;
    }
    dc->selection = NULL;
    g_hash_table_remove_all(dc->offers);
}

static void on_primary_selection(void *data, struct ext_data_control_device_v1 *device,
                                 struct ext_data_control_offer_v1 *proxy) {
    (void)device;
    FwDataControl *dc = data;
    remove_offer(dc, proxy);
}

static const struct ext_data_control_device_v1_listener device_listener = {
    .data_offer = on_data_offer,
    .selection = on_selection,
    .finished = on_finished,
    .primary_selection = on_primary_selection,
};

static void ensure_device(FwDataControl *dc) {
    if (dc->device || !dc->manager || !dc->seat) return;
    dc->device = ext_data_control_manager_v1_get_data_device(dc->manager, dc->seat);
    if (dc->device) {
        ext_data_control_device_v1_add_listener(dc->device, &device_listener, dc);
    }
}

FwDataControl *fw_data_control_new(FwHost *host, GMainContext *context) {
    FwDataControl *dc = g_new0(FwDataControl, 1);
    dc->host = host;
    dc->context = context;
    dc->offers = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, offer_free);
    dc->transfers = g_ptr_array_new_with_free_func(transfer_free);
    dc->owned_formats = g_ptr_array_new_with_free_func(format_free);
    dc->self_mime = g_strdup_printf("%s%ld", DC_SELF_MIME_PREFIX, (long)getpid());
    return dc;
}

void fw_data_control_set_display(FwDataControl *dc, struct wl_display *display) {
    if (dc) dc->display = display;
}

bool fw_data_control_bind_global(FwDataControl *dc, struct wl_registry *registry,
                                 uint32_t name, const char *interface, uint32_t version) {
    if (!dc || strcmp(interface, ext_data_control_manager_v1_interface.name) != 0) {
        return false;
    }
    if (!dc->manager) {
        dc->manager = wl_registry_bind(registry, name,
            &ext_data_control_manager_v1_interface, MIN(version, 1u));
        ensure_device(dc);
    }
    return true;
}

void fw_data_control_set_seat(FwDataControl *dc, struct wl_seat *seat) {
    if (!dc || dc->seat == seat) return;
    if (dc->device) {
        ext_data_control_device_v1_destroy(dc->device);
        dc->device = NULL;
    }
    if (dc->source) {
        ext_data_control_source_v1_destroy(dc->source);
        dc->source = NULL;
    }
    dc->selection = NULL;
    g_hash_table_remove_all(dc->offers);
    dc->seat = seat;
    ensure_device(dc);
}

void fw_data_control_start(FwDataControl *dc, FlutterEngine engine) {
    if (dc) dc->engine = engine;
}

bool fw_data_control_message(FwDataControl *dc, const FlutterPlatformMessage *message) {
    if (!dc) return false;
    FlutterEngine engine = fw_host_engine(dc->host);
    struct json_object *call = fw_json_decode(message->message, message->message_size);
    const char *method = fw_json_string(fw_json_get(call, "method"));
    struct json_object *args = fw_json_get(call, "args");
    const FlutterPlatformMessageResponseHandle *handle = message->response_handle;
    bool handled = true;

    if (!g_strcmp0(method, "isAvailable")) {
        fw_respond(engine, handle, json_object_new_boolean(dc->manager != NULL && dc->device != NULL));
    } else if (!g_strcmp0(method, "getCurrent")) {
        fw_respond(engine, handle,
            build_payload(dc->last_kind, dc->last_mime, dc->last_bytes,
                          dc->last_rich_mime, dc->last_rich_bytes));
    } else if (!g_strcmp0(method, "setText")) {
        struct json_object *text_obj = fw_json_get(args, "text");
        const char *str = fw_json_string(text_obj);
        int len = str ? json_object_get_string_len(text_obj) : 0;
        if (!str || len <= 0 || len > DC_TEXT_LIMIT || !g_utf8_validate(str, len, NULL)) {
            fw_bad_arguments(engine, handle);
        } else {
            GBytes *bytes = g_bytes_new(str, (gsize)len);
            const char *rich_mime = fw_json_string(fw_json_get(args, "richMime"));
            struct json_object *rich_obj = fw_json_get(args, "richText");
            const char *rich_str = fw_json_string(rich_obj);
            int rich_len = rich_str ? json_object_get_string_len(rich_obj) : 0;
            GBytes *rich_bytes = NULL;
            if (rich_mime && rich_mime[0] && rich_str && rich_len > 0 &&
                rich_len <= DC_TEXT_LIMIT && g_utf8_validate(rich_str, rich_len, NULL)) {
                rich_bytes = g_bytes_new(rich_str, (gsize)rich_len);
            }
            bool ok = set_selection_simple(
                dc, DC_KIND_TEXT, text_mimes[0], bytes,
                rich_bytes ? rich_mime : NULL, rich_bytes);
            if (rich_bytes) g_bytes_unref(rich_bytes);
            g_bytes_unref(bytes);
            fw_respond(engine, handle, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "setFiles")) {
        struct json_object *uri_obj = fw_json_get(args, "uriList");
        const char *uri_str = fw_json_string(uri_obj);
        int uri_len = uri_str ? json_object_get_string_len(uri_obj) : 0;
        if (!uri_str || uri_len <= 0 || uri_len > DC_TEXT_LIMIT ||
            !g_utf8_validate(uri_str, uri_len, NULL)) {
            fw_bad_arguments(engine, handle);
        } else {
            GBytes *uri_bytes = g_bytes_new(uri_str, (gsize)uri_len);
            GPtrArray *formats = g_ptr_array_new_with_free_func(format_free);
            formats_add(formats, "text/uri-list", uri_bytes);

            struct json_object *gnome_obj = fw_json_get(args, "gnomeCopiedFiles");
            const char *gnome_str = fw_json_string(gnome_obj);
            int gnome_len = gnome_str ? json_object_get_string_len(gnome_obj) : 0;
            if (gnome_str && gnome_len > 0 && gnome_len <= DC_TEXT_LIMIT &&
                g_utf8_validate(gnome_str, gnome_len, NULL)) {
                GBytes *gb = g_bytes_new(gnome_str, (gsize)gnome_len);
                formats_add(formats, "x-special/gnome-copied-files", gb);
                g_bytes_unref(gb);
            }

            struct json_object *plain_obj = fw_json_get(args, "plainText");
            const char *plain_str = fw_json_string(plain_obj);
            int plain_len = plain_str ? json_object_get_string_len(plain_obj) : 0;
            GBytes *plain_bytes = NULL;
            if (plain_str && plain_len > 0 && plain_len <= DC_TEXT_LIMIT &&
                g_utf8_validate(plain_str, plain_len, NULL)) {
                plain_bytes = g_bytes_new(plain_str, (gsize)plain_len);
            }
            for (size_t i = 0; i < G_N_ELEMENTS(text_mimes); i++) {
                formats_add(formats, text_mimes[i], plain_bytes ? plain_bytes : uri_bytes);
            }
            if (plain_bytes) g_bytes_unref(plain_bytes);

            bool ok = set_selection_formats(
                dc, DC_KIND_FILES, "text/uri-list", uri_bytes, NULL, NULL, formats);
            g_bytes_unref(uri_bytes);
            fw_respond(engine, handle, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "setImage")) {
        const char *mime = fw_json_string(fw_json_get(args, "mime"));
        const char *b64 = fw_json_string(fw_json_get(args, "dataBase64"));
        if (!mime || !b64) {
            fw_bad_arguments(engine, handle);
        } else {
            gsize decoded_len = 0;
            guchar *decoded = g_base64_decode(b64, &decoded_len);
            if (!decoded || decoded_len == 0 || decoded_len > DC_IMAGE_LIMIT) {
                g_free(decoded);
                fw_bad_arguments(engine, handle);
            } else {
                GBytes *bytes = g_bytes_new_take(decoded, decoded_len);
                bool ok = set_selection_simple(dc, DC_KIND_IMAGE, mime, bytes, NULL, NULL);
                g_bytes_unref(bytes);
                fw_respond(engine, handle, json_object_new_boolean(ok));
            }
        }
    } else if (!g_strcmp0(method, "clear")) {
        cancel_persist_timer(dc);
        dc->explicit_clear = true;
        dc->last_kind = DC_KIND_NONE;
        g_clear_pointer(&dc->last_mime, g_free);
        g_clear_pointer(&dc->last_bytes, g_bytes_unref);
        g_clear_pointer(&dc->last_rich_mime, g_free);
        g_clear_pointer(&dc->last_rich_bytes, g_bytes_unref);
        dc->owned_kind = DC_KIND_NONE;
        if (dc->owned_formats) g_ptr_array_set_size(dc->owned_formats, 0);
        if (dc->source) {
            ext_data_control_source_v1_destroy(dc->source);
            dc->source = NULL;
        }
        if (dc->device) {
            ext_data_control_device_v1_set_selection(dc->device, NULL);
            flush_display(dc);
        }
        fw_respond(engine, handle, json_object_new_boolean(true));
    } else {
        handled = false;
    }

    json_object_put(call);
    return handled;
}

void fw_data_control_shutdown(FwDataControl *dc) {
    if (!dc) return;
    dc->shutting_down = true;
    cancel_persist_timer(dc);
    dc->engine = NULL;
    dc->active_receive = NULL;
    g_ptr_array_set_size(dc->transfers, 0);
}

void fw_data_control_free(FwDataControl *dc) {
    if (!dc) return;
    fw_data_control_shutdown(dc);
    if (dc->source) ext_data_control_source_v1_destroy(dc->source);
    if (dc->device) ext_data_control_device_v1_destroy(dc->device);
    if (dc->manager) ext_data_control_manager_v1_destroy(dc->manager);
    g_ptr_array_free(dc->transfers, TRUE);
    g_hash_table_destroy(dc->offers);
    g_free(dc->last_mime);
    g_clear_pointer(&dc->last_bytes, g_bytes_unref);
    g_free(dc->last_rich_mime);
    g_clear_pointer(&dc->last_rich_bytes, g_bytes_unref);
    if (dc->owned_formats) g_ptr_array_unref(dc->owned_formats);
    g_free(dc->self_mime);
    g_free(dc);
}
