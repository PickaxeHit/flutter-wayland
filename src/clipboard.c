#define _GNU_SOURCE
#include "clipboard.h"
#include "host_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CLIPBOARD_LIMIT (16 * 1024 * 1024)
#define TRANSFER_LIMIT 32

typedef struct {
    struct wl_data_offer *proxy;
    char *mime;
    char *uri_mime;
    char *gnome_files_mime;
    char *kde_cut_mime;
    unsigned preference;
    uint32_t dnd_action;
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
    bool is_dnd_drop;
    bool is_clipboard_files;
    bool is_gnome_copied_files;
    FlutterViewId drop_view;
    double drop_x;
    double drop_y;
    uint32_t drop_action;
    struct wl_data_offer *drop_offer;
} Transfer;

struct FwClipboard {
    FwHost *host;
    GMainContext *context;
    struct wl_data_device_manager *manager;
    struct wl_seat *seat;
    struct wl_data_device *device;
    struct wl_data_source *source;
    struct wl_data_source *drag_source;
    struct wl_surface *drag_icon_surface;
    struct wp_viewport *drag_icon_viewport;
    struct wl_buffer *drag_icon_buffer;
    char *drag_uris;
    uint32_t drag_source_action;
    struct wl_surface *drag_surface;
    double drag_x;
    double drag_y;
    uint32_t drag_enter_serial;
    GHashTable *offers;
    Offer *selection, *drag;
    char *owned, *pending;
    char *owned_uris, *pending_uris;
    bool owned_uris_cut, pending_uris_cut;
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
    g_free(offer->uri_mime);
    g_free(offer->gnome_files_mime);
    g_free(offer->kde_cut_mime);
    g_free(offer);
}

static void offer_type(void *data, struct wl_data_offer *proxy, const char *mime) {
    (void)proxy;
    Offer *offer = data;
    if (!g_ascii_strcasecmp(mime, "text/uri-list")) {
        g_free(offer->uri_mime);
        offer->uri_mime = g_strdup(mime);
    } else if (!g_ascii_strcasecmp(mime, "x-special/gnome-copied-files")) {
        g_free(offer->gnome_files_mime);
        offer->gnome_files_mime = g_strdup(mime);
    } else if (!g_ascii_strcasecmp(mime, "application/x-kde-cutselection")) {
        g_free(offer->kde_cut_mime);
        offer->kde_cut_mime = g_strdup(mime);
    }
    for (unsigned i = 0; i < offer->preference; i++) {
        if (!g_ascii_strcasecmp(mime, formats[i])) {
            g_free(offer->mime);
            offer->mime = g_strdup(mime);
            offer->preference = i;
            break;
        }
    }
}

static void offer_source_actions(void *data, struct wl_data_offer *proxy, uint32_t actions) {
    (void)data; (void)proxy; (void)actions;
}

static void offer_action(void *data, struct wl_data_offer *proxy, uint32_t action) {
    (void)proxy;
    Offer *offer = data;
    offer->dnd_action = action;
}

static const struct wl_data_offer_listener offer_listener = {
    .offer = offer_type,
    .source_actions = offer_source_actions,
    .action = offer_action,
};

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

static Transfer *transfer_new(FwClipboard *clipboard, int fd, bool outgoing);

static void drag_enter(void *data, struct wl_data_device *device, uint32_t serial,
                       struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *proxy) {
    (void)device;
    FwClipboard *clipboard = data;
    remove_offer(clipboard, &clipboard->drag);
    clipboard->drag = g_hash_table_lookup(clipboard->offers, proxy);
    clipboard->drag_surface = surface;
    clipboard->drag_enter_serial = serial;
    clipboard->drag_x = wl_fixed_to_double(x);
    clipboard->drag_y = wl_fixed_to_double(y);
    if (proxy) {
        const char *accept_mime = (clipboard->drag && clipboard->drag->uri_mime)
                                      ? clipboard->drag->uri_mime
                                      : NULL;
        wl_data_offer_accept(proxy, serial, accept_mime);
        if (accept_mime && wl_data_offer_get_version(proxy) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
            wl_data_offer_set_actions(
                proxy,
                WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE,
                WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        }
    }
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
    clipboard->drag_x = wl_fixed_to_double(x);
    clipboard->drag_y = wl_fixed_to_double(y);
    if (clipboard->drag && clipboard->drag->uri_mime) {
        wl_data_offer_accept(clipboard->drag->proxy, clipboard->drag_enter_serial, clipboard->drag->uri_mime);
    }
    send_dnd_hover(clipboard, x, y);
}

static void drag_drop(void *data, struct wl_data_device *device) {
    (void)device;
    FwClipboard *clipboard = data;
    Offer *offer = clipboard->drag;
    struct wl_surface *surface = clipboard->drag_surface;
    clipboard->drag_surface = NULL;
    if (!offer || !offer->uri_mime || !surface || !clipboard->host ||
        clipboard->transfers->len >= TRANSFER_LIMIT) {
        remove_offer(clipboard, &clipboard->drag);
        send_dnd_leave(clipboard);
        return;
    }
    FlutterEngine engine = fw_host_engine(clipboard->host);
    FlutterViewId view = 0;
    if (!engine || !fw_host_view_from_surface(clipboard->host, surface, &view)) {
        remove_offer(clipboard, &clipboard->drag);
        send_dnd_leave(clipboard);
        return;
    }
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0 || fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0) {
        if (fds[0] >= 0) close(fds[0]);
        if (fds[1] >= 0) close(fds[1]);
        remove_offer(clipboard, &clipboard->drag);
        send_dnd_leave(clipboard);
        return;
    }
    wl_data_offer_receive(offer->proxy, offer->uri_mime, fds[1]);
    close(fds[1]);
    /* Steal offer proxy ownership into transfer so we can call wl_data_offer_finish after reading. */
    struct wl_data_offer *proxy = offer->proxy;
    uint32_t action = offer->dnd_action;
    g_hash_table_steal(clipboard->offers, proxy);
    g_free(offer->mime);
    g_free(offer->uri_mime);
    g_free(offer->gnome_files_mime);
    g_free(offer->kde_cut_mime);
    g_free(offer);
    clipboard->drag = NULL;

    Transfer *transfer = transfer_new(clipboard, fds[0], false);
    transfer->engine = engine;
    transfer->bytes = g_byte_array_new();
    transfer->is_dnd_drop = true;
    transfer->drop_view = view;
    transfer->drop_x = clipboard->drag_x;
    transfer->drop_y = clipboard->drag_y;
    transfer->drop_action = action;
    transfer->drop_offer = proxy;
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
    .motion = drag_motion, .drop = drag_drop, .selection = selection
};

static void transfer_free(gpointer data) {
    Transfer *transfer = data;
    g_source_destroy(transfer->source);
    g_source_unref(transfer->source);
    g_source_destroy(transfer->timeout);
    g_source_unref(transfer->timeout);
    close(transfer->fd);
    if (transfer->drop_offer) wl_data_offer_destroy(transfer->drop_offer);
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
    if (transfer->is_dnd_drop) {
        if (transfer->drop_offer &&
            wl_data_offer_get_version(transfer->drop_offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION) {
            wl_data_offer_finish(transfer->drop_offer);
        }
        if (str && size > 0 && transfer->engine) {
            struct json_object *args = json_object_new_object();
            json_object_object_add(args, "viewId", json_object_new_int64(transfer->drop_view));
            json_object_object_add(args, "x", json_object_new_double(transfer->drop_x));
            json_object_object_add(args, "y", json_object_new_double(transfer->drop_y));
            json_object_object_add(args, "uriList", json_object_new_string_len(str, size));
            json_object_object_add(
                args, "action",
                json_object_new_string(
                    transfer->drop_action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE ? "move" : "copy"));
            fw_send_call(transfer->engine, "flutter_wayland/dnd", "drop", args);
        } else {
            send_dnd_leave(transfer->clipboard);
        }
    } else if (transfer->is_clipboard_files) {
        if (str && size > 0 && transfer->engine) {
            const char *action = "copy";
            const char *uri_start = str;
            size_t uri_len = size;
            if (transfer->is_gnome_copied_files) {
                const char *nl = memchr(str, '\n', size);
                if (nl) {
                    size_t first_len = (size_t)(nl - str);
                    if (first_len > 0 && str[first_len - 1] == '\r') first_len--;
                    if (first_len == 3 && !g_ascii_strncasecmp(str, "cut", 3)) {
                        action = "cut";
                    }
                    uri_start = nl + 1;
                    uri_len = size - (size_t)(uri_start - str);
                }
            }
            struct json_object *result = json_object_new_object();
            json_object_object_add(result, "uriList", json_object_new_string_len(uri_start, uri_len));
            json_object_object_add(result, "action", json_object_new_string(action));
            fw_respond(transfer->engine, transfer->handle, result);
        } else {
            fw_respond(transfer->engine, transfer->handle, NULL);
        }
    } else if (transfer->bytes) {
        respond_text(transfer->engine, transfer->handle, str, size);
    }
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
    FwClipboard *clipboard = data;
    if (source != clipboard->source || (!clipboard->owned && !clipboard->owned_uris) ||
        clipboard->transfers->len >= TRANSFER_LIMIT || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        close(fd);
        return;
    }
    Transfer *transfer = transfer_new(clipboard, fd, true);
    if (clipboard->owned_uris && mime && !g_ascii_strcasecmp(mime, "x-special/gnome-copied-files")) {
        GString *buf = g_string_new(clipboard->owned_uris_cut ? "cut\n" : "copy\n");
        const char *p = clipboard->owned_uris;
        bool first = true;
        while (*p) {
            const char *eol = strpbrk(p, "\r\n");
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            if (len > 0) {
                if (!first) g_string_append_c(buf, '\n');
                g_string_append_len(buf, p, len);
                first = false;
            }
            if (!eol) break;
            p = eol + 1;
            while (*p == '\r' || *p == '\n') p++;
        }
        gsize out_len = buf->len;
        char *out_str = g_string_free(buf, FALSE);
        transfer->output = g_bytes_new_take(out_str, out_len);
    } else if (clipboard->owned_uris && mime && !g_ascii_strcasecmp(mime, "text/uri-list")) {
        transfer->output = g_bytes_new(clipboard->owned_uris, strlen(clipboard->owned_uris));
    } else if (clipboard->owned_uris && mime && !g_ascii_strcasecmp(mime, "application/x-kde-cutselection")) {
        const char *flag = clipboard->owned_uris_cut ? "1" : "0";
        transfer->output = g_bytes_new(flag, 1);
    } else if (clipboard->owned) {
        transfer->output = g_bytes_new(clipboard->owned, strlen(clipboard->owned));
    } else {
        transfer->output = g_bytes_new(clipboard->owned_uris, strlen(clipboard->owned_uris));
    }
}

static void source_cancelled(void *data, struct wl_data_source *source) {
    FwClipboard *clipboard = data;
    if (source != clipboard->source) return;
    wl_data_source_destroy(source);
    clipboard->source = NULL;
    g_clear_pointer(&clipboard->owned, g_free);
    g_clear_pointer(&clipboard->owned_uris, g_free);
    clipboard->owned_uris_cut = false;
}

static const struct wl_data_source_listener source_listener = {
    .target = source_target, .send = source_send, .cancelled = source_cancelled
};

static void select_owned(FwClipboard *clipboard) {
    if ((!clipboard->pending && !clipboard->pending_uris) || !clipboard->has_serial || !clipboard->device) return;
    struct wl_data_source *source = wl_data_device_manager_create_data_source(clipboard->manager);
    wl_data_source_add_listener(source, &source_listener, clipboard);
    if (clipboard->pending_uris) {
        wl_data_source_offer(source, "x-special/gnome-copied-files");
        wl_data_source_offer(source, "text/uri-list");
        wl_data_source_offer(source, "application/x-kde-cutselection");
    }
    for (size_t i = 0; i < G_N_ELEMENTS(formats); i++) wl_data_source_offer(source, formats[i]);
    wl_data_device_set_selection(clipboard->device, source, clipboard->serial);
    if (clipboard->host && clipboard->host->display) {
        wl_display_flush(clipboard->host->display);
    }
    if (clipboard->source) wl_data_source_destroy(clipboard->source);
    clipboard->source = source;
    g_free(clipboard->owned);
    clipboard->owned = g_steal_pointer(&clipboard->pending);
    g_free(clipboard->owned_uris);
    clipboard->owned_uris = g_steal_pointer(&clipboard->pending_uris);
    clipboard->owned_uris_cut = clipboard->pending_uris_cut;
    clipboard->pending_uris_cut = false;
}

FwClipboard *fw_clipboard_new(FwHost *host, GMainContext *context) {
    FwClipboard *clipboard = g_new0(FwClipboard, 1);
    clipboard->host = host;
    clipboard->context = context;
    clipboard->offers = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, offer_free);
    clipboard->transfers = g_ptr_array_new_with_free_func(transfer_free);
    return clipboard;
}

static void drag_icon_destroy(FwClipboard *clipboard);

void fw_clipboard_attach(FwClipboard *clipboard, struct wl_data_device_manager *manager, struct wl_seat *seat) {
    if (manager == clipboard->manager && seat == clipboard->seat) return;
    if (clipboard->device) wl_data_device_destroy(clipboard->device);
    if (clipboard->source) wl_data_source_destroy(clipboard->source);
    if (clipboard->drag_source) wl_data_source_destroy(clipboard->drag_source);
    drag_icon_destroy(clipboard);
    clipboard->device = NULL;
    clipboard->source = NULL;
    clipboard->drag_source = NULL;
    clipboard->selection = clipboard->drag = NULL;
    g_hash_table_remove_all(clipboard->offers);
    g_clear_pointer(&clipboard->owned, g_free);
    g_clear_pointer(&clipboard->owned_uris, g_free);
    clipboard->owned_uris_cut = false;
    g_clear_pointer(&clipboard->drag_uris, g_free);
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
            g_clear_pointer(&clipboard->pending_uris, g_free);
            clipboard->pending_uris_cut = false;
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

static void drag_icon_destroy(FwClipboard *clipboard) {
    if (clipboard->drag_icon_viewport) {
        wp_viewport_destroy(clipboard->drag_icon_viewport);
        clipboard->drag_icon_viewport = NULL;
    }
    if (clipboard->drag_icon_surface) {
        wl_surface_destroy(clipboard->drag_icon_surface);
        clipboard->drag_icon_surface = NULL;
    }
    if (clipboard->drag_icon_buffer) {
        wl_buffer_destroy(clipboard->drag_icon_buffer);
        clipboard->drag_icon_buffer = NULL;
    }
}

static struct wl_surface *drag_icon_create(
    FwClipboard *clipboard,
    const char *rgba_b64,
    int px_w,
    int px_h,
    int logical_w,
    int logical_h
) {
    FwHost *host = clipboard->host;
    if (!host || !host->compositor || !host->shm || !rgba_b64 ||
        px_w <= 0 || px_h <= 0 || px_w > 1024 || px_h > 1024) {
        return NULL;
    }
    gsize decoded_len = 0;
    guchar *rgba = g_base64_decode(rgba_b64, &decoded_len);
    size_t expected = (size_t)px_w * (size_t)px_h * 4;
    if (!rgba || decoded_len != expected) {
        g_free(rgba);
        return NULL;
    }
    int fd = memfd_create("fw-dnd-icon", MFD_CLOEXEC);
    if (fd < 0) {
        g_free(rgba);
        return NULL;
    }
    if (ftruncate(fd, (off_t)expected) < 0) {
        close(fd);
        g_free(rgba);
        return NULL;
    }
    uint8_t *dst = mmap(NULL, expected, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (dst == MAP_FAILED) {
        close(fd);
        g_free(rgba);
        return NULL;
    }
    // Convert premultiplied RGBA -> little-endian WL_SHM_FORMAT_ARGB8888 (BGRA).
    for (size_t i = 0; i < expected; i += 4) {
        dst[i + 0] = rgba[i + 2];
        dst[i + 1] = rgba[i + 1];
        dst[i + 2] = rgba[i + 0];
        dst[i + 3] = rgba[i + 3];
    }
    munmap(dst, expected);
    g_free(rgba);

    struct wl_shm_pool *pool = wl_shm_create_pool(host->shm, fd, (int32_t)expected);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, px_w, px_h, px_w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!buf) return NULL;

    struct wl_surface *surf = wl_compositor_create_surface(host->compositor);
    if (!surf) {
        wl_buffer_destroy(buf);
        return NULL;
    }
    struct wp_viewport *vp = NULL;
    if (host->viewporter && logical_w > 0 && logical_h > 0) {
        vp = wp_viewporter_get_viewport(host->viewporter, surf);
        if (vp) wp_viewport_set_destination(vp, logical_w, logical_h);
    }
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, px_w, px_h);
    wl_surface_commit(surf);

    clipboard->drag_icon_surface = surf;
    clipboard->drag_icon_viewport = vp;
    clipboard->drag_icon_buffer = buf;
    return surf;
}

static void drag_source_end(FwClipboard *clipboard, struct wl_data_source *source, bool accepted) {
    if (source != clipboard->drag_source) return;
    uint32_t act = clipboard->drag_source_action;
    wl_data_source_destroy(source);
    clipboard->drag_source = NULL;
    clipboard->drag_source_action = 0;
    drag_icon_destroy(clipboard);
    g_clear_pointer(&clipboard->drag_uris, g_free);
    if (clipboard->host) {
        FlutterEngine engine = fw_host_engine(clipboard->host);
        if (engine) {
            struct json_object *args = json_object_new_object();
            json_object_object_add(args, "accepted", json_object_new_boolean(accepted));
            json_object_object_add(
                args, "action",
                json_object_new_string(
                    act == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE
                        ? "move"
                        : (act == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY ? "copy" : "none")));
            fw_send_call(engine, "flutter_wayland/dnd", "dragEnd", args);
        }
    }
}

static void drag_source_target(void *data, struct wl_data_source *source, const char *mime) {
    (void)data; (void)source; (void)mime;
}

static void drag_source_send(void *data, struct wl_data_source *source, const char *mime, int32_t fd) {
    FwClipboard *clipboard = data;
    if (source != clipboard->drag_source || !clipboard->drag_uris ||
        clipboard->transfers->len >= TRANSFER_LIMIT ||
        fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        close(fd);
        return;
    }
    Transfer *transfer = transfer_new(clipboard, fd, true);
    if (mime && !strcmp(mime, "x-special/gnome-copied-files")) {
        GString *gnome = g_string_new("copy");
        for (const char *p = clipboard->drag_uris; *p; ) {
            const char *eol = strpbrk(p, "\r\n");
            size_t seg_len = eol ? (size_t)(eol - p) : strlen(p);
            if (seg_len > 0) {
                g_string_append_c(gnome, '\n');
                g_string_append_len(gnome, p, (gssize)seg_len);
            }
            if (!eol) break;
            p = eol;
            while (*p == '\r' || *p == '\n') p++;
        }
        transfer->output = g_string_free_to_bytes(gnome);
    } else {
        transfer->output = g_bytes_new(clipboard->drag_uris, strlen(clipboard->drag_uris));
    }
}

static void drag_source_cancelled(void *data, struct wl_data_source *source) {
    drag_source_end(data, source, false);
}

static void drag_source_dnd_drop_performed(void *data, struct wl_data_source *source) {
    (void)data; (void)source;
}

static void drag_source_dnd_finished(void *data, struct wl_data_source *source) {
    drag_source_end(data, source, true);
}

static void drag_source_action(void *data, struct wl_data_source *source, uint32_t dnd_action) {
    FwClipboard *clipboard = data;
    if (source == clipboard->drag_source) clipboard->drag_source_action = dnd_action;
}

static const struct wl_data_source_listener drag_source_listener = {
    .target = drag_source_target,
    .send = drag_source_send,
    .cancelled = drag_source_cancelled,
    .dnd_drop_performed = drag_source_dnd_drop_performed,
    .dnd_finished = drag_source_dnd_finished,
    .action = drag_source_action,
};

bool fw_clipboard_dnd_message(FwClipboard *clipboard, const FlutterPlatformMessage *message) {
    FlutterEngine engine = fw_host_engine(clipboard->host);
    struct json_object *call = fw_json_decode(message->message, message->message_size);
    const char *method = fw_json_string(fw_json_get(call, "method"));
    struct json_object *args = fw_json_get(call, "args");
    const FlutterPlatformMessageResponseHandle *handle = message->response_handle;
    bool handled = true;

    if (method && !strcmp(method, "startDrag")) {
        struct json_object *uris_obj = fw_json_get(args, "uris");
        struct json_object *view_obj = fw_json_get(args, "viewId");
        FlutterViewId view_id = view_obj ? (FlutterViewId)json_object_get_int64(view_obj) : 0;
        struct wl_surface *surface = fw_host_surface_for_view(clipboard->host, view_id);
        if (!clipboard->device || !clipboard->manager || !clipboard->has_serial || !surface ||
            !uris_obj || !json_object_is_type(uris_obj, json_type_array) ||
            json_object_array_length(uris_obj) == 0) {
            fw_respond(engine, handle, json_object_new_boolean(false));
        } else {
            GString *buf = g_string_new(NULL);
            size_t len = json_object_array_length(uris_obj);
            for (size_t i = 0; i < len; i++) {
                const char *u = fw_json_string(json_object_array_get_idx(uris_obj, i));
                if (u && u[0]) {
                    g_string_append(buf, u);
                    g_string_append(buf, "\r\n");
                }
            }
            if (buf->len == 0) {
                g_string_free(buf, TRUE);
                fw_respond(engine, handle, json_object_new_boolean(false));
            } else {
                if (clipboard->drag_source) {
                    wl_data_source_destroy(clipboard->drag_source);
                    clipboard->drag_source = NULL;
                }
                drag_icon_destroy(clipboard);
                g_free(clipboard->drag_uris);
                clipboard->drag_uris = g_string_free(buf, FALSE);
                clipboard->drag_source_action = 0;

                const char *icon_b64 = fw_json_string(fw_json_get(args, "iconRgbaBase64"));
                struct json_object *iw_obj = fw_json_get(args, "iconWidth");
                struct json_object *ih_obj = fw_json_get(args, "iconHeight");
                struct json_object *lw_obj = fw_json_get(args, "iconLogicalWidth");
                struct json_object *lh_obj = fw_json_get(args, "iconLogicalHeight");
                struct wl_surface *icon_surf = NULL;
                if (icon_b64 && iw_obj && ih_obj) {
                    int px_w = json_object_get_int(iw_obj);
                    int px_h = json_object_get_int(ih_obj);
                    int log_w = lw_obj ? json_object_get_int(lw_obj) : px_w;
                    int log_h = lh_obj ? json_object_get_int(lh_obj) : px_h;
                    icon_surf = drag_icon_create(clipboard, icon_b64, px_w, px_h, log_w, log_h);
                }

                struct wl_data_source *src = wl_data_device_manager_create_data_source(clipboard->manager);
                wl_data_source_add_listener(src, &drag_source_listener, clipboard);
                wl_data_source_offer(src, "text/uri-list");
                wl_data_source_offer(src, "x-special/gnome-copied-files");
                wl_data_source_offer(src, "text/plain;charset=utf-8");
                if (wl_data_source_get_version(src) >= WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION) {
                    wl_data_source_set_actions(
                        src,
                        WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
                }
                clipboard->drag_source = src;
                wl_data_device_start_drag(clipboard->device, src, surface, icon_surf, clipboard->serial);
                if (clipboard->host && clipboard->host->display) {
                    wl_display_flush(clipboard->host->display);
                }
                fw_respond(engine, handle, json_object_new_boolean(true));
            }
        }
    } else if (method && !strcmp(method, "setClipboardFiles")) {
        struct json_object *uris_obj = fw_json_get(args, "uris");
        struct json_object *paths_obj = fw_json_get(args, "paths");
        struct json_object *cut_obj = fw_json_get(args, "isCut");
        bool is_cut = cut_obj && json_object_get_boolean(cut_obj);
        if (!uris_obj || !json_object_is_type(uris_obj, json_type_array) ||
            json_object_array_length(uris_obj) == 0) {
            fw_respond(engine, handle, json_object_new_boolean(false));
        } else {
            GString *uri_buf = g_string_new(NULL);
            GString *text_buf = g_string_new(NULL);
            size_t len = json_object_array_length(uris_obj);
            for (size_t i = 0; i < len; i++) {
                const char *u = fw_json_string(json_object_array_get_idx(uris_obj, i));
                if (u && u[0]) {
                    g_string_append(uri_buf, u);
                    g_string_append(uri_buf, "\r\n");
                }
            }
            if (paths_obj && json_object_is_type(paths_obj, json_type_array)) {
                size_t plen = json_object_array_length(paths_obj);
                for (size_t i = 0; i < plen; i++) {
                    const char *pt = fw_json_string(json_object_array_get_idx(paths_obj, i));
                    if (pt && pt[0]) {
                        if (text_buf->len > 0) g_string_append_c(text_buf, '\n');
                        g_string_append(text_buf, pt);
                    }
                }
            }
            if (uri_buf->len == 0) {
                g_string_free(uri_buf, TRUE);
                g_string_free(text_buf, TRUE);
                fw_respond(engine, handle, json_object_new_boolean(false));
            } else {
                g_free(clipboard->pending_uris);
                clipboard->pending_uris = g_string_free(uri_buf, FALSE);
                clipboard->pending_uris_cut = is_cut;
                g_free(clipboard->pending);
                clipboard->pending = text_buf->len > 0
                                         ? g_string_free(text_buf, FALSE)
                                         : (g_string_free(text_buf, TRUE), g_strdup(clipboard->pending_uris));
                select_owned(clipboard);
                fw_respond(engine, handle, json_object_new_boolean(true));
            }
        }
    } else if (method && !strcmp(method, "hasClipboardFiles")) {
        const char *local_uris = clipboard->pending_uris ? clipboard->pending_uris : clipboard->owned_uris;
        Offer *offer = clipboard->selection;
        bool has_files = local_uris != NULL ||
                         (offer && (offer->gnome_files_mime || offer->uri_mime));
        fw_respond(engine, handle, json_object_new_boolean(has_files));
    } else if (method && !strcmp(method, "getClipboardFiles")) {
        const char *local_uris = clipboard->pending_uris ? clipboard->pending_uris : clipboard->owned_uris;
        bool local_cut = clipboard->pending_uris ? clipboard->pending_uris_cut : clipboard->owned_uris_cut;
        if (local_uris) {
            struct json_object *result = json_object_new_object();
            json_object_object_add(result, "uriList", json_object_new_string(local_uris));
            json_object_object_add(result, "action", json_object_new_string(local_cut ? "cut" : "copy"));
            fw_respond(engine, handle, result);
        } else {
            Offer *offer = clipboard->selection;
            const char *mime = offer ? (offer->gnome_files_mime ? offer->gnome_files_mime : offer->uri_mime) : NULL;
            int fds[2];
            if (!handle || !offer || !mime || clipboard->transfers->len >= TRANSFER_LIMIT ||
                pipe2(fds, O_CLOEXEC) < 0) {
                fw_respond(engine, handle, NULL);
            } else if (fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0) {
                close(fds[0]);
                close(fds[1]);
                fw_respond(engine, handle, NULL);
            } else {
                wl_data_offer_receive(offer->proxy, mime, fds[1]);
                close(fds[1]);
                if (clipboard->host && clipboard->host->display) {
                    wl_display_flush(clipboard->host->display);
                }
                Transfer *transfer = transfer_new(clipboard, fds[0], false);
                transfer->engine = engine;
                transfer->handle = handle;
                transfer->bytes = g_byte_array_new();
                transfer->is_clipboard_files = true;
                transfer->is_gnome_copied_files = (mime == offer->gnome_files_mime);
            }
        }
    } else {
        handled = false;
    }

    json_object_put(call);
    return handled;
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
    g_free(clipboard->pending_uris);
    g_free(clipboard);
}
