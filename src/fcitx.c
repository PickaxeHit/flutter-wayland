#define _GNU_SOURCE
#include "fcitx.h"
#include "platform.h"

#include <gio/gio.h>
#include <json-c/json.h>
#include <stdio.h>
#include <string.h>

#define MARIAL_PANEL_SERVICE "org.marial.InputPanel"
#define FCITX_SERVICE "org.fcitx.Fcitx5"
#define MARIAL_PANEL_PATH "/org/marial/Fcitx5Panel"
#define MARIAL_PANEL_IFACE "org.marial.Fcitx5Panel1"

struct FwFcitx {
    FwHost *host;
    GMainContext *context;
    FlutterEngine engine;
    GDBusConnection *bus;
    GCancellable *cancellable;
    guint name_owner_id;
    guint panel_sub_id;
    guint fcitx_watch_id;
    bool shutting_down;
    bool connected;
    int offset;
    char *last_state_json;
};

static struct json_object *build_disconnected_state(void) {
    struct json_object *obj = json_object_new_object();
    json_object_object_add(obj, "connected", json_object_new_boolean(false));
    json_object_object_add(obj, "enabled", json_object_new_boolean(false));
    json_object_object_add(obj, "imName", json_object_new_string(""));
    json_object_object_add(obj, "imLabel", json_object_new_string(""));
    json_object_object_add(obj, "showPreedit", json_object_new_boolean(false));
    json_object_object_add(obj, "preedit", json_object_new_string(""));
    json_object_object_add(obj, "caret", json_object_new_int(0));
    json_object_object_add(obj, "showCandidates", json_object_new_boolean(false));
    json_object_object_add(obj, "hasPrev", json_object_new_boolean(false));
    json_object_object_add(obj, "hasNext", json_object_new_boolean(false));
    json_object_object_add(obj, "offset", json_object_new_int(0));
    json_object_object_add(obj, "totalSize", json_object_new_int(0));
    json_object_object_add(obj, "candidates", json_object_new_array());
    json_object_object_add(obj, "labels", json_object_new_array());
    return obj;
}

static struct json_object *current_state_object(FwFcitx *f) {
    if (f->connected && f->last_state_json && f->last_state_json[0]) {
        struct json_object *parsed = json_tokener_parse(f->last_state_json);
        if (parsed && json_object_is_type(parsed, json_type_object)) {
            return parsed;
        }
        if (parsed) json_object_put(parsed);
    }
    return build_disconnected_state();
}

static void apply_state_json(FwFcitx *f, const char *json_str) {
    if (!json_str || !json_str[0] || f->shutting_down) return;
    struct json_object *parsed = json_tokener_parse(json_str);
    if (!parsed || !json_object_is_type(parsed, json_type_object)) {
        if (parsed) json_object_put(parsed);
        return;
    }

    struct json_object *off_obj = NULL;
    if (json_object_object_get_ex(parsed, "offset", &off_obj) &&
        json_object_is_type(off_obj, json_type_int)) {
        f->offset = json_object_get_int(off_obj);
    } else {
        f->offset = 0;
    }

    g_free(f->last_state_json);
    f->last_state_json = g_strdup(json_str);
    f->connected = true;

    if (f->engine) {
        fw_send_call(f->engine, "flutter_wayland/fcitx", "stateChanged", parsed);
    } else {
        json_object_put(parsed);
    }
}

static void on_get_state_done(GObject *src, GAsyncResult *res, gpointer user_data) {
    FwFcitx *f = user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err) {
        g_error_free(err);
        return;
    }
    if (!f->shutting_down && ret && g_variant_is_of_type(ret, G_VARIANT_TYPE("(s)"))) {
        const char *json_str = NULL;
        g_variant_get(ret, "(&s)", &json_str);
        apply_state_json(f, json_str);
    }
    if (ret) g_variant_unref(ret);
}

static void query_panel_state(FwFcitx *f) {
    if (!f->bus || f->shutting_down) return;
    g_main_context_push_thread_default(f->context);
    g_dbus_connection_call(
        f->bus,
        FCITX_SERVICE,
        MARIAL_PANEL_PATH,
        MARIAL_PANEL_IFACE,
        "GetState",
        NULL,
        G_VARIANT_TYPE("(s)"),
        G_DBUS_CALL_FLAGS_NONE,
        1000,
        f->cancellable,
        on_get_state_done,
        f);
    g_main_context_pop_thread_default(f->context);
}

static void on_panel_signal(
    GDBusConnection *connection,
    const gchar *sender_name,
    const gchar *object_path,
    const gchar *interface_name,
    const gchar *signal_name,
    GVariant *parameters,
    gpointer user_data) {
    (void)connection;
    (void)sender_name;
    (void)object_path;
    (void)interface_name;
    FwFcitx *f = user_data;
    if (f->shutting_down || !parameters) return;

    if (!g_strcmp0(signal_name, "StateChanged") &&
        g_variant_is_of_type(parameters, G_VARIANT_TYPE("(s)"))) {
        const char *json_str = NULL;
        g_variant_get(parameters, "(&s)", &json_str);
        apply_state_json(f, json_str);
    }
}

static void on_name_acquired(GDBusConnection *connection, const gchar *name, gpointer user_data) {
    (void)connection;
    (void)name;
    FwFcitx *f = user_data;
    if (f->shutting_down) return;
    if (f->connected) {
        query_panel_state(f);
    }
}

static void on_fcitx_appeared(
    GDBusConnection *connection,
    const gchar *name,
    const gchar *name_owner,
    gpointer user_data) {
    (void)connection;
    (void)name;
    (void)name_owner;
    FwFcitx *f = user_data;
    if (f->shutting_down) return;
    f->connected = true;
    query_panel_state(f);
}

static void on_fcitx_vanished(GDBusConnection *connection, const gchar *name, gpointer user_data) {
    (void)connection;
    (void)name;
    FwFcitx *f = user_data;
    if (f->shutting_down) return;
    f->connected = false;
    f->offset = 0;
    g_clear_pointer(&f->last_state_json, g_free);
    if (f->engine) {
        fw_send_call(f->engine, "flutter_wayland/fcitx", "stateChanged",
                     build_disconnected_state());
    }
}

static void on_bus_ready(GObject *src, GAsyncResult *res, gpointer user_data) {
    (void)src;
    FwFcitx *f = user_data;
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_finish(res, &err);
    if (err) {
        g_error_free(err);
        return;
    }
    if (f->shutting_down) {
        g_object_unref(bus);
        return;
    }
    f->bus = bus;

    g_main_context_push_thread_default(f->context);

    f->panel_sub_id = g_dbus_connection_signal_subscribe(
        f->bus,
        FCITX_SERVICE,
        MARIAL_PANEL_IFACE,
        "StateChanged",
        MARIAL_PANEL_PATH,
        NULL,
        G_DBUS_SIGNAL_FLAGS_NONE,
        on_panel_signal,
        f,
        NULL);

    f->name_owner_id = g_bus_own_name_on_connection(
        f->bus,
        MARIAL_PANEL_SERVICE,
        G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE,
        on_name_acquired,
        NULL,
        f,
        NULL);

    f->fcitx_watch_id = g_bus_watch_name_on_connection(
        f->bus,
        FCITX_SERVICE,
        G_BUS_NAME_WATCHER_FLAGS_NONE,
        on_fcitx_appeared,
        on_fcitx_vanished,
        f,
        NULL);

    g_main_context_pop_thread_default(f->context);
}

static void call_panel_method(FwFcitx *f, const char *method, GVariant *params) {
    if (!f->bus || !f->connected || f->shutting_down) {
        if (params) g_variant_unref(params);
        return;
    }
    g_main_context_push_thread_default(f->context);
    g_dbus_connection_call(
        f->bus,
        FCITX_SERVICE,
        MARIAL_PANEL_PATH,
        MARIAL_PANEL_IFACE,
        method,
        params,
        NULL,
        G_DBUS_CALL_FLAGS_NONE,
        1000,
        f->cancellable,
        NULL,
        NULL);
    g_main_context_pop_thread_default(f->context);
}

static void call_controller_method(FwFcitx *f, const char *method) {
    if (!f->bus || !f->connected || f->shutting_down) return;
    g_main_context_push_thread_default(f->context);
    g_dbus_connection_call(
        f->bus,
        FCITX_SERVICE,
        "/controller",
        "org.fcitx.Fcitx.Controller1",
        method,
        NULL,
        NULL,
        G_DBUS_CALL_FLAGS_NONE,
        1000,
        f->cancellable,
        NULL,
        NULL);
    g_main_context_pop_thread_default(f->context);
}

FwFcitx *fw_fcitx_new(FwHost *host, GMainContext *context) {
    FwFcitx *f = g_new0(FwFcitx, 1);
    f->host = host;
    f->context = context;
    f->cancellable = g_cancellable_new();
    return f;
}

void fw_fcitx_start(FwFcitx *f, FlutterEngine engine) {
    if (!f) return;
    f->engine = engine;
    g_main_context_push_thread_default(f->context);
    g_bus_get(G_BUS_TYPE_SESSION, f->cancellable, on_bus_ready, f);
    g_main_context_pop_thread_default(f->context);
}

void fw_fcitx_shutdown(FwFcitx *f) {
    if (!f) return;
    f->shutting_down = true;
    f->engine = NULL;
    if (f->cancellable) g_cancellable_cancel(f->cancellable);
}

void fw_fcitx_free(FwFcitx *f) {
    if (!f) return;
    fw_fcitx_shutdown(f);
    if (f->fcitx_watch_id) g_bus_unwatch_name(f->fcitx_watch_id);
    if (f->panel_sub_id && f->bus)
        g_dbus_connection_signal_unsubscribe(f->bus, f->panel_sub_id);
    if (f->name_owner_id) g_bus_unown_name(f->name_owner_id);
    if (f->bus) g_object_unref(f->bus);
    if (f->cancellable) g_object_unref(f->cancellable);
    g_free(f->last_state_json);
    g_free(f);
}

bool fw_fcitx_message(FwFcitx *f, const FlutterPlatformMessage *message) {
    FlutterEngine engine = fw_host_engine(f->host);
    struct json_object *call = fw_json_decode(message->message, message->message_size);
    const char *method = fw_json_string(fw_json_get(call, "method"));
    struct json_object *args = fw_json_get(call, "args");
    const FlutterPlatformMessageResponseHandle *response = message->response_handle;
    bool handled = true;

    if (!g_strcmp0(method, "getState")) {
        fw_respond(engine, response, current_state_object(f));
    } else if (!g_strcmp0(method, "selectCandidate")) {
        struct json_object *idx_obj = fw_json_get(args, "index");
        if (!json_object_is_type(args, json_type_object) ||
            !json_object_is_type(idx_obj, json_type_int)) {
            fw_bad_arguments(engine, response);
        } else {
            int idx = json_object_get_int(idx_obj);
            call_panel_method(f, "SelectCandidate",
                              g_variant_new("(i)", (gint32)(f->offset + idx)));
            fw_respond(engine, response, json_object_new_boolean(f->connected));
        }
    } else if (!g_strcmp0(method, "pageDown")) {
        call_panel_method(f, "PageDown", NULL);
        fw_respond(engine, response, json_object_new_boolean(f->connected));
    } else if (!g_strcmp0(method, "pageUp")) {
        call_panel_method(f, "PageUp", NULL);
        fw_respond(engine, response, json_object_new_boolean(f->connected));
    } else if (!g_strcmp0(method, "setIm")) {
        const char *name = fw_json_string(fw_json_get(args, "name"));
        if (!name) {
            fw_bad_arguments(engine, response);
        } else {
            call_panel_method(f, "SetCurrentIM", g_variant_new("(s)", name));
            fw_respond(engine, response, json_object_new_boolean(f->connected));
        }
    } else if (!g_strcmp0(method, "toggleIm")) {
        call_controller_method(f, "Toggle");
        fw_respond(engine, response, json_object_new_boolean(f->connected));
    } else if (!g_strcmp0(method, "reset")) {
        call_controller_method(f, "Reset");
        fw_respond(engine, response, json_object_new_boolean(f->connected));
    } else {
        handled = false;
    }

    json_object_put(call);
    return handled;
}
