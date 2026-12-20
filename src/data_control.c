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
#define DC_IMAGE_LIMIT (8 * 1024 * 1024)
#define DC_TRANSFER_LIMIT 32
#define DC_SELF_MIME "application/x-flutter-wayland-clipboard-owned"
#define DC_SECRET_MIME "x-kde-passwordManagerHint"

typedef enum {
    DC_KIND_NONE = 0,
    DC_KIND_TEXT = 1,
    DC_KIND_IMAGE = 2,
} DcKind;

typedef struct {
    struct ext_data_control_offer_v1 *proxy;
    char *text_mime;
    char *image_mime;
    unsigned text_pref;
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

    DcKind owned_kind;
    char *owned_mime;
    GBytes *owned_bytes;

    bool explicit_clear;
    bool shutting_down;
};

static const char *const text_mimes[] = {
    "text/plain;charset=utf-8",
    "UTF8_STRING",
    "text/plain",
};

static const char *const image_mimes[] = {
    "image/png",
    "image/jpeg",
    "image/webp",
};

static void flush_display(FwDataControl *dc) {
    if (dc && dc->display) wl_display_flush(dc->display);
}

static struct json_object *build_payload(DcKind kind, const char *mime, GBytes *bytes) {
    if (kind == DC_KIND_NONE || !mime || !bytes) return NULL;
    gsize len = 0;
    const void *ptr = g_bytes_get_data(bytes, &len);
    if (!ptr || len == 0 || len > G_MAXINT) return NULL;

    struct json_object *obj = json_object_new_object();
    json_object_object_add(obj, "mime", json_object_new_string(mime));
    json_object_object_add(obj, "byteSize", json_object_new_int64((int64_t)len));
    if (kind == DC_KIND_TEXT) {
        if (!g_utf8_validate((const char *)ptr, (gssize)len, NULL)) {
            json_object_put(obj);
            return NULL;
        }
        json_object_object_add(obj, "kind", json_object_new_string("text"));
        json_object_object_add(obj, "text", json_object_new_string_len((const char *)ptr, (int)len));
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
    g_free(offer->text_mime);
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
    if (!g_ascii_strcasecmp(mime, DC_SELF_MIME)) {
        offer->is_self = true;
        return;
    }
    if (!g_ascii_strcasecmp(mime, DC_SECRET_MIME)) {
        offer->is_secret = true;
        return;
    }
    for (unsigned i = 0; i < offer->text_pref; i++) {
        if (!g_ascii_strcasecmp(mime, text_mimes[i])) {
            g_free(offer->text_mime);
            offer->text_mime = g_strdup(mime);
            offer->text_pref = i;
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
    g_free(t);
}

static void finish_transfer(DcTransfer *t) {
    g_ptr_array_remove_fast(t->dc->transfers, t);
}

static gboolean transfer_timeout(gpointer data) {
    DcTransfer *t = data;
    finish_transfer(t);
    return G_SOURCE_REMOVE;
}

static void complete_incoming(DcTransfer *t, bool eof) {
    FwDataControl *dc = t->dc;
    if (!dc->shutting_down && eof && t->bytes && t->bytes->len > 0 && t->mime) {
        bool valid = false;
        if (t->kind == DC_KIND_TEXT) {
            valid = g_utf8_validate((const char *)t->bytes->data, (gssize)t->bytes->len, NULL);
        } else if (t->kind == DC_KIND_IMAGE) {
            valid = true;
        }
        if (valid) {
            GBytes *bytes = g_bytes_new(t->bytes->data, t->bytes->len);
            dc->last_kind = t->kind;
            g_free(dc->last_mime);
            dc->last_mime = g_strdup(t->mime);
            g_clear_pointer(&dc->last_bytes, g_bytes_unref);
            dc->last_bytes = bytes;
            dc->explicit_clear = false;

            if (dc->engine) {
                struct json_object *payload = build_payload(dc->last_kind, dc->last_mime, dc->last_bytes);
                if (payload) {
                    fw_send_call(dc->engine, "flutter_wayland/clipboard", "changed", payload);
                }
            }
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

static void source_send(void *data, struct ext_data_control_source_v1 *source,
                        const char *mime, int32_t fd) {
    FwDataControl *dc = data;
    if (source != dc->source || !dc->owned_bytes || !mime ||
        !g_ascii_strcasecmp(mime, DC_SELF_MIME) ||
        dc->transfers->len >= DC_TRANSFER_LIMIT ||
        fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        close(fd);
        return;
    }
    DcTransfer *t = transfer_new(dc, fd, true);
    t->output = g_bytes_ref(dc->owned_bytes);
}

static void source_cancelled(void *data, struct ext_data_control_source_v1 *source) {
    FwDataControl *dc = data;
    if (source != dc->source) return;
    ext_data_control_source_v1_destroy(source);
    dc->source = NULL;
    g_clear_pointer(&dc->owned_mime, g_free);
    g_clear_pointer(&dc->owned_bytes, g_bytes_unref);
    dc->owned_kind = DC_KIND_NONE;
}

static const struct ext_data_control_source_v1_listener source_listener = {
    .send = source_send,
    .cancelled = source_cancelled,
};

static bool set_selection_internal(FwDataControl *dc, DcKind kind, const char *mime, GBytes *bytes) {
    if (!dc->manager || !dc->device || !bytes || !mime || kind == DC_KIND_NONE) return false;
    struct ext_data_control_source_v1 *source = ext_data_control_manager_v1_create_data_source(dc->manager);
    if (!source) return false;
    ext_data_control_source_v1_add_listener(source, &source_listener, dc);
    if (kind == DC_KIND_TEXT) {
        for (size_t i = 0; i < G_N_ELEMENTS(text_mimes); i++) {
            ext_data_control_source_v1_offer(source, text_mimes[i]);
        }
    } else {
        ext_data_control_source_v1_offer(source, mime);
    }
    ext_data_control_source_v1_offer(source, DC_SELF_MIME);

    ext_data_control_device_v1_set_selection(dc->device, source);
    if (dc->source) {
        ext_data_control_source_v1_destroy(dc->source);
    }
    dc->source = source;

    GBytes *owned_ref = g_bytes_ref(bytes);
    GBytes *last_ref = g_bytes_ref(bytes);
    char *owned_mime = g_strdup(mime);
    char *last_mime = g_strdup(mime);

    g_clear_pointer(&dc->owned_bytes, g_bytes_unref);
    g_free(dc->owned_mime);
    dc->owned_bytes = owned_ref;
    dc->owned_mime = owned_mime;
    dc->owned_kind = kind;

    g_clear_pointer(&dc->last_bytes, g_bytes_unref);
    g_free(dc->last_mime);
    dc->last_bytes = last_ref;
    dc->last_mime = last_mime;
    dc->last_kind = kind;
    dc->explicit_clear = false;

    flush_display(dc);
    return true;
}

static void on_data_offer(void *data, struct ext_data_control_device_v1 *device,
                          struct ext_data_control_offer_v1 *proxy) {
    (void)device;
    FwDataControl *dc = data;
    DcOffer *offer = g_new0(DcOffer, 1);
    offer->proxy = proxy;
    offer->text_pref = G_N_ELEMENTS(text_mimes);
    offer->image_pref = G_N_ELEMENTS(image_mimes);
    ext_data_control_offer_v1_add_listener(proxy, &offer_listener, offer);
    g_hash_table_insert(dc->offers, proxy, offer);
}

static void on_selection(void *data, struct ext_data_control_device_v1 *device,
                         struct ext_data_control_offer_v1 *proxy) {
    (void)device;
    FwDataControl *dc = data;
    if (dc->active_receive) {
        g_ptr_array_remove_fast(dc->transfers, dc->active_receive);
        dc->active_receive = NULL;
    }
    if (dc->selection && dc->selection->proxy != proxy) {
        remove_offer(dc, dc->selection->proxy);
    }
    dc->selection = proxy ? g_hash_table_lookup(dc->offers, proxy) : NULL;

    if (!proxy) {
        if (!dc->explicit_clear && dc->last_bytes && !dc->source && dc->last_mime) {
            set_selection_internal(dc, dc->last_kind, dc->last_mime, dc->last_bytes);
        }
        return;
    }
    if (!dc->selection) return;
    if (dc->selection->is_self || dc->selection->is_secret) return;

    DcKind kind = DC_KIND_NONE;
    const char *mime = NULL;
    gsize limit = 0;
    if (dc->selection->image_mime && !dc->selection->text_mime) {
        kind = DC_KIND_IMAGE;
        mime = dc->selection->image_mime;
        limit = DC_IMAGE_LIMIT;
    } else if (dc->selection->text_mime) {
        kind = DC_KIND_TEXT;
        mime = dc->selection->text_mime;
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
    dc->active_receive = t;
}

static void on_finished(void *data, struct ext_data_control_device_v1 *device) {
    FwDataControl *dc = data;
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
        fw_respond(engine, handle, build_payload(dc->last_kind, dc->last_mime, dc->last_bytes));
    } else if (!g_strcmp0(method, "setText")) {
        struct json_object *text_obj = fw_json_get(args, "text");
        const char *str = fw_json_string(text_obj);
        int len = str ? json_object_get_string_len(text_obj) : 0;
        if (!str || len <= 0 || len > DC_TEXT_LIMIT || !g_utf8_validate(str, len, NULL)) {
            fw_bad_arguments(engine, handle);
        } else {
            GBytes *bytes = g_bytes_new(str, (gsize)len);
            bool ok = set_selection_internal(dc, DC_KIND_TEXT, text_mimes[0], bytes);
            g_bytes_unref(bytes);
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
                bool ok = set_selection_internal(dc, DC_KIND_IMAGE, mime, bytes);
                g_bytes_unref(bytes);
                fw_respond(engine, handle, json_object_new_boolean(ok));
            }
        }
    } else if (!g_strcmp0(method, "clear")) {
        dc->explicit_clear = true;
        dc->last_kind = DC_KIND_NONE;
        g_clear_pointer(&dc->last_mime, g_free);
        g_clear_pointer(&dc->last_bytes, g_bytes_unref);
        dc->owned_kind = DC_KIND_NONE;
        g_clear_pointer(&dc->owned_mime, g_free);
        g_clear_pointer(&dc->owned_bytes, g_bytes_unref);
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
    g_free(dc->owned_mime);
    g_clear_pointer(&dc->owned_bytes, g_bytes_unref);
    g_free(dc);
}
