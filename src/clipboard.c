#define _GNU_SOURCE
#include "clipboard.h"

#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#define CLIPBOARD_LIMIT (16 * 1024 * 1024)
#define TRANSFER_LIMIT 32

typedef struct {
    struct wl_data_offer *proxy;
    char *mime;
    unsigned preference;
} Offer;

typedef struct {
    FwClipboard *clipboard;
    GSource *source;
    GSource *timeout;
    int fd;
    GByteArray *bytes;
    GBytes *output;
    gsize written;
    FlutterEngine engine;
    const FlutterPlatformMessageResponseHandle *handle;
} Transfer;

struct FwClipboard {
    FwHost *host;
    GMainContext *context;
    struct wl_data_device_manager *manager;
    struct wl_seat *seat;
    struct wl_data_device *device;
    struct wl_data_source *source;
    struct wl_surface *drag_surface;
    GHashTable *offers;
    Offer *selection, *drag;
    char *owned, *pending;
    uint32_t serial;
    bool has_serial;
    GPtrArray *transfers;
};

static const char *const formats[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain"};

static void remove_offer(FwClipboard *clipboard, Offer **offer) {
    if (*offer) g_hash_table_remove(clipboard->offers, (*offer)->proxy);
    *offer = NULL;
}

static void offer_free(gpointer data) {
    Offer *offer = data;
    wl_data_offer_destroy(offer->proxy);
    g_free(offer->mime);
    g_free(offer);
}

static void offer_type(void *data, struct wl_data_offer *proxy, const char *mime) {
    (void)proxy;
    Offer *offer = data;
    for (unsigned i = 0; i < offer->preference; i++) {
        if (!g_ascii_strcasecmp(mime, formats[i])) {
            g_free(offer->mime);
            offer->mime = g_strdup(mime);
            offer->preference = i;
            break;
        }
    }
}

static const struct wl_data_offer_listener offer_listener = {.offer = offer_type};

static void data_offer(void *data, struct wl_data_device *device, struct wl_data_offer *proxy) {
    (void)device;
    FwClipboard *clipboard = data;
    Offer *offer = g_new0(Offer, 1);
    offer->proxy = proxy;
    offer->preference = G_N_ELEMENTS(formats);
    wl_data_offer_add_listener(proxy, &offer_listener, offer);
    g_hash_table_insert(clipboard->offers, proxy, offer);
}

static void send_dnd_hover(FwClipboard *clipboard, wl_fixed_t x, wl_fixed_t y) {
    if (!clipboard->host || !clipboard->drag_surface) return;
    FlutterEngine engine = fw_host_engine(clipboard->host);
    FlutterViewId view = 0;
    if (!engine || !fw_host_view_from_surface(clipboard->host, clipboard->drag_surface, &view)) return;
    struct json_object *args = json_object_new_object();
    json_object_object_add(args, "viewId", json_object_new_int64(view));
    json_object_object_add(args, "x", json_object_new_double(wl_fixed_to_double(x)));
    json_object_object_add(args, "y", json_object_new_double(wl_fixed_to_double(y)));
    fw_send_call(engine, "flutter_wayland/dnd", "hover", args);
}

static void send_dnd_leave(FwClipboard *clipboard) {
    if (!clipboard->host) return;
    FlutterEngine engine = fw_host_engine(clipboard->host);
    if (!engine) return;
    fw_send_call(engine, "flutter_wayland/dnd", "leave", NULL);
}

static void drag_enter(void *data, struct wl_data_device *device, uint32_t serial,
                       struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *proxy) {
    (void)device;
    FwClipboard *clipboard = data;
    remove_offer(clipboard, &clipboard->drag);
    clipboard->drag = g_hash_table_lookup(clipboard->offers, proxy);
    clipboard->drag_surface = surface;
    if (proxy) wl_data_offer_accept(proxy, serial, NULL);
    send_dnd_hover(clipboard, x, y);
}

static void drag_leave(void *data, struct wl_data_device *device) {
    (void)device;
    FwClipboard *clipboard = data;
    remove_offer(clipboard, &clipboard->drag);
    if (clipboard->drag_surface) {
        clipboard->drag_surface = NULL;
        send_dnd_leave(clipboard);
    }
}

static void drag_motion(void *data, struct wl_data_device *device, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    (void)device; (void)time;
    FwClipboard *clipboard = data;
    send_dnd_hover(clipboard, x, y);
}

static void selection(void *data, struct wl_data_device *device, struct wl_data_offer *proxy) {
    (void)device;
    FwClipboard *clipboard = data;
    if (clipboard->selection && clipboard->selection->proxy == proxy) return;
    remove_offer(clipboard, &clipboard->selection);
    clipboard->selection = g_hash_table_lookup(clipboard->offers, proxy);
}

static const struct wl_data_device_listener data_listener = {
    .data_offer = data_offer, .enter = drag_enter, .leave = drag_leave,
    .motion = drag_motion, .drop = drag_leave, .selection = selection
};

static void transfer_free(gpointer data) {
    Transfer *transfer = data;
    g_source_destroy(transfer->source);
    g_source_unref(transfer->source);
    g_source_destroy(transfer->timeout);
    g_source_unref(transfer->timeout);
    close(transfer->fd);
    if (transfer->bytes) g_byte_array_unref(transfer->bytes);
    if (transfer->output) g_bytes_unref(transfer->output);
    g_free(transfer);
}

static void respond_text(FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle,
                         const char *str, size_t size) {
    struct json_object *result = NULL;
    if (str) {
        result = json_object_new_object();
        json_object_object_add(result, "text", json_object_new_string_len(str, size));
    }
    fw_respond(engine, handle, result);
}

static void finish(Transfer *transfer, const char *str, size_t size) {
    if (transfer->bytes) respond_text(transfer->engine, transfer->handle, str, size);
    g_ptr_array_remove_fast(transfer->clipboard->transfers, transfer);
}

static gboolean transfer_timeout(gpointer data) {
    finish(data, NULL, 0);
    return G_SOURCE_REMOVE;
}

static gboolean receive(int fd, GIOCondition condition, gpointer data) {
    (void)condition;
    Transfer *transfer = data;
    uint8_t buffer[8192];
    /* Limit one dispatch so a producer cannot starve input or frames. */
    for (unsigned i = 0; i < 8; i++) {
        ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return G_SOURCE_CONTINUE;
        if (n <= 0 || transfer->bytes->len + (gsize)n > CLIPBOARD_LIMIT) {
            const char *str = transfer->bytes->len ? (const char *)transfer->bytes->data : "";
            bool valid = n == 0 && g_utf8_validate(str, transfer->bytes->len, NULL);
            finish(transfer, valid ? str : NULL, transfer->bytes->len);
            return G_SOURCE_REMOVE;
        }
        g_byte_array_append(transfer->bytes, buffer, n);
    }
    return G_SOURCE_CONTINUE;
}

static ssize_t pipe_write(int fd, const void *data, size_t length) {
    /* A peer may close its read end at any time. Keep SIGPIPE local to this write. */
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

static gboolean transmit(int fd, GIOCondition condition, gpointer data) {
    (void)condition;
    Transfer *transfer = data;
    gsize size;
    const uint8_t *bytes = g_bytes_get_data(transfer->output, &size);
    if (transfer->written < size) {
        ssize_t n = pipe_write(fd, bytes + transfer->written, MIN(size - transfer->written, 65536));
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return G_SOURCE_CONTINUE;
        if (n > 0) {
            transfer->written += n;
            if (transfer->written < size) return G_SOURCE_CONTINUE;
        }
    }
    finish(transfer, NULL, 0);
    return G_SOURCE_REMOVE;
}

static Transfer *transfer_new(FwClipboard *clipboard, int fd, bool outgoing) {
    Transfer *transfer = g_new0(Transfer, 1);
    transfer->clipboard = clipboard;
    transfer->fd = fd;
    transfer->source = g_unix_fd_source_new(fd, (outgoing ? G_IO_OUT : G_IO_IN) | G_IO_HUP | G_IO_ERR);
    g_source_set_callback(transfer->source, G_SOURCE_FUNC(outgoing ? transmit : receive), transfer, NULL);
    g_source_attach(transfer->source, clipboard->context);
    transfer->timeout = g_timeout_source_new_seconds(10);
    g_source_set_callback(transfer->timeout, transfer_timeout, transfer, NULL);
    g_source_attach(transfer->timeout, clipboard->context);
    g_ptr_array_add(clipboard->transfers, transfer);
    return transfer;
}

static void source_target(void *data, struct wl_data_source *source, const char *mime) {
    (void)data; (void)source; (void)mime;
}

static void source_send(void *data, struct wl_data_source *source, const char *mime, int32_t fd) {
    (void)mime;
    FwClipboard *clipboard = data;
    if (source != clipboard->source || !clipboard->owned || clipboard->transfers->len >= TRANSFER_LIMIT ||
        fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        close(fd);
        return;
    }
    Transfer *transfer = transfer_new(clipboard, fd, true);
    transfer->output = g_bytes_new(clipboard->owned, strlen(clipboard->owned));
}

static void source_cancelled(void *data, struct wl_data_source *source) {
    FwClipboard *clipboard = data;
    if (source != clipboard->source) return;
    wl_data_source_destroy(source);
    clipboard->source = NULL;
    g_clear_pointer(&clipboard->owned, g_free);
}

static const struct wl_data_source_listener source_listener = {
    .target = source_target, .send = source_send, .cancelled = source_cancelled
};

static void select_owned(FwClipboard *clipboard) {
    if (!clipboard->pending || !clipboard->has_serial || !clipboard->device) return;
    struct wl_data_source *source = wl_data_device_manager_create_data_source(clipboard->manager);
    wl_data_source_add_listener(source, &source_listener, clipboard);
    for (size_t i = 0; i < G_N_ELEMENTS(formats); i++) wl_data_source_offer(source, formats[i]);
    wl_data_device_set_selection(clipboard->device, source, clipboard->serial);
    if (clipboard->source) wl_data_source_destroy(clipboard->source);
    clipboard->source = source;
    g_free(clipboard->owned);
    clipboard->owned = g_steal_pointer(&clipboard->pending);
}

FwClipboard *fw_clipboard_new(FwHost *host, GMainContext *context) {
    FwClipboard *clipboard = g_new0(FwClipboard, 1);
    clipboard->host = host;
    clipboard->context = context;
    clipboard->offers = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, offer_free);
    clipboard->transfers = g_ptr_array_new_with_free_func(transfer_free);
    return clipboard;
}

void fw_clipboard_attach(FwClipboard *clipboard, struct wl_data_device_manager *manager, struct wl_seat *seat) {
    if (manager == clipboard->manager && seat == clipboard->seat) return;
    if (clipboard->device) wl_data_device_destroy(clipboard->device);
    if (clipboard->source) wl_data_source_destroy(clipboard->source);
    clipboard->device = NULL;
    clipboard->source = NULL;
    clipboard->selection = clipboard->drag = NULL;
    g_hash_table_remove_all(clipboard->offers);
    g_clear_pointer(&clipboard->owned, g_free);
    if (clipboard->seat != seat) clipboard->has_serial = false;
    clipboard->manager = manager;
    clipboard->seat = seat;
    if (seat && manager) {
        clipboard->device = wl_data_device_manager_get_data_device(manager, seat);
        wl_data_device_add_listener(clipboard->device, &data_listener, clipboard);
        select_owned(clipboard);
    }
}

void fw_clipboard_serial(FwClipboard *clipboard, uint32_t serial) {
    clipboard->serial = serial;
    clipboard->has_serial = true;
    select_owned(clipboard);
}

bool fw_clipboard_method(FwClipboard *clipboard, FlutterEngine engine, const char *method,
                         struct json_object *args, const FlutterPlatformMessageResponseHandle *handle) {
    const char *local = clipboard->pending ? clipboard->pending : clipboard->owned;
    if (!strcmp(method, "Clipboard.setData")) {
        struct json_object *field = fw_json_get(args, "text");
        const char *str = fw_json_string(field);
        if (!str || json_object_get_string_len(field) > CLIPBOARD_LIMIT ||
            !g_utf8_validate(str, json_object_get_string_len(field), NULL)) {
            fw_bad_arguments(engine, handle);
        } else {
            g_free(clipboard->pending);
            clipboard->pending = g_strdup(str);
            select_owned(clipboard);
            fw_respond(engine, handle, NULL);
        }
        return true;
    }
    Offer *offer = clipboard->selection;
    if (!strcmp(method, "Clipboard.hasStrings")) {
        struct json_object *result = json_object_new_object();
        json_object_object_add(result, "value", json_object_new_boolean(local || (offer && offer->mime)));
        fw_respond(engine, handle, result);
        return true;
    }
    if (strcmp(method, "Clipboard.getData")) return false;
    if (g_strcmp0(fw_json_string(args), "text/plain")) {
        fw_respond(engine, handle, NULL);
        return true;
    }
    if (local) {
        respond_text(engine, handle, local, strlen(local));
        return true;
    }
    int fds[2];
    if (!handle || !offer || !offer->mime || clipboard->transfers->len >= TRANSFER_LIMIT || pipe2(fds, O_CLOEXEC) < 0) {
        fw_respond(engine, handle, NULL);
        return true;
    }
    if (fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0) {
        close(fds[0]);
        close(fds[1]);
        fw_respond(engine, handle, NULL);
        return true;
    }
    wl_data_offer_receive(offer->proxy, offer->mime, fds[1]);
    close(fds[1]);
    Transfer *transfer = transfer_new(clipboard, fds[0], false);
    transfer->engine = engine;
    transfer->handle = handle;
    transfer->bytes = g_byte_array_new();
    return true;
}

void fw_clipboard_shutdown(FwClipboard *clipboard) {
    while (clipboard->transfers->len) {
        Transfer *transfer = g_ptr_array_index(clipboard->transfers, clipboard->transfers->len - 1);
        finish(transfer, NULL, 0);
    }
}

void fw_clipboard_free(FwClipboard *clipboard) {
    fw_clipboard_attach(clipboard, NULL, NULL);
    g_ptr_array_free(clipboard->transfers, TRUE);
    g_hash_table_destroy(clipboard->offers);
    g_free(clipboard->pending);
    g_free(clipboard);
}
