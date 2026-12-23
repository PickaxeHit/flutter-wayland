#define _GNU_SOURCE
#include "platform.h"
#include "clipboard.h"
#include "keymap.h"
#include "text.h"

#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>

typedef struct {
    uint64_t physical, logical;
    uint32_t scan_code;
    xkb_keysym_t sym;
} Key;

typedef struct {
    FwPlatform *platform;
    uint64_t focus_generation, text_generation;
    char *characters;
} KeyResponse;

struct FwPlatform {
    FwHost *host;
    FlutterEngine engine;
    GMainContext *context;
    FwTextInput *text;
    FwClipboard *clipboard;
    struct wl_seat *seat;
    struct wl_keyboard *keyboard;
    struct wl_surface *focused_surface;
    FlutterViewId focused_view;
    struct wl_data_device_manager *data_manager;
    struct zwp_text_input_manager_v3 *text_manager;
    struct xkb_context *xkb;
    struct xkb_keymap *keymap;
    struct xkb_state *state;
    struct xkb_compose_state *compose;
    GHashTable *keys, *responses;
    GSource *repeat;
    const FlutterPlatformMessageResponseHandle *exit_request;
    int repeat_rate, repeat_delay;
    uint32_t repeat_key;
    bool focused, shutting_down, initialized, exit_pending;
    uint64_t focus_generation;
};

struct json_object *fw_json_decode(const uint8_t *data, size_t size) {
    if (!data || !size || size > G_MAXINT) return NULL;
    struct json_tokener *tokener = json_tokener_new();
    json_tokener_set_flags(tokener, JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    struct json_object *result = json_tokener_parse_ex(tokener, (const char *)data, size);
    if (json_tokener_get_error(tokener) != json_tokener_success) {
        json_object_put(result);
        result = NULL;
    }
    json_tokener_free(tokener);
    return result;
}

struct json_object *fw_json_get(struct json_object *object, const char *key) {
    struct json_object *result = NULL;
    json_object_object_get_ex(object, key, &result);
    return result;
}

const char *fw_json_string(struct json_object *object) {
    return json_object_is_type(object, json_type_string) ? json_object_get_string(object) : NULL;
}

static FlutterEngineResult send_message(FlutterEngine engine, const char *channel, const char *data,
                                        size_t size, const FlutterPlatformMessageResponseHandle *handle) {
    FlutterPlatformMessage message = {
        .struct_size = sizeof(message), .channel = channel, .message = (const uint8_t *)data,
        .message_size = size, .response_handle = handle
    };
    return FlutterEngineSendPlatformMessage(engine, &message);
}

static struct json_object *new_call(const char *method, struct json_object *args) {
    struct json_object *call = json_object_new_object();
    json_object_object_add(call, "method", json_object_new_string(method));
    json_object_object_add(call, "args", args);
    return call;
}

void fw_send_call(FlutterEngine engine, const char *channel, const char *method, struct json_object *args) {
    struct json_object *call = new_call(method, args);
    const char *wire = json_object_to_json_string_ext(call, JSON_C_TO_STRING_PLAIN);
    send_message(engine, channel, wire, strlen(wire), NULL);
    json_object_put(call);
}

static void respond_json(FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle,
                         struct json_object *envelope) {
    if (handle) {
        const char *wire = json_object_to_json_string_ext(envelope, JSON_C_TO_STRING_PLAIN);
        FlutterEngineSendPlatformMessageResponse(engine, handle, (const uint8_t *)wire, strlen(wire));
    }
    json_object_put(envelope);
}

void fw_respond(FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle,
                struct json_object *result) {
    struct json_object *envelope = json_object_new_array();
    json_object_array_add(envelope, result);
    respond_json(engine, handle, envelope);
}

void fw_bad_arguments(FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle) {
    struct json_object *envelope = json_object_new_array();
    json_object_array_add(envelope, json_object_new_string("bad-arguments"));
    json_object_array_add(envelope, json_object_new_string("Invalid platform method arguments"));
    json_object_array_add(envelope, NULL);
    respond_json(engine, handle, envelope);
}

static int compare_key(const void *code, const void *row) {
    uint32_t value = *(const uint32_t *)code;
    uint32_t key = ((const FwKeyMapping *)row)->code;
    return (value > key) - (value < key);
}

static uint64_t find_key(uint32_t code, const FwKeyMapping *table, size_t length) {
    const FwKeyMapping *result = bsearch(&code, table, length, sizeof(*table), compare_key);
    return result ? result->key : 0;
}

static Key map_key(FwPlatform *platform, uint32_t code) {
    xkb_keycode_t xcode = code + 8;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(platform->state, xcode);
    uint64_t physical = find_key(xcode, physical_keys, G_N_ELEMENTS(physical_keys));
    uint64_t logical = find_key(sym, logical_keys, G_N_ELEMENTS(logical_keys));
    uint64_t linux_plane = UINT64_C(0x01500000000);
    if (!logical) {
        /* Keep shortcuts stable while Shift and other level modifiers are held. */
        xkb_layout_index_t group = xkb_state_key_get_layout(platform->state, xcode);
        const xkb_keysym_t *syms;
        xkb_keysym_t base = sym;
        if (xkb_keymap_key_get_syms_by_level(platform->keymap, xcode, group, 0, &syms) == 1) base = syms[0];
        if (physical >= 0x0007001e && physical <= 0x00070027 &&
            xkb_keymap_key_get_syms_by_level(platform->keymap, xcode, group, 1, &syms) == 1 &&
            syms[0] >= XKB_KEY_0 && syms[0] <= XKB_KEY_9) base = syms[0];
        uint32_t unicode = xkb_keysym_to_utf32(xkb_keysym_to_lower(base));
        logical = unicode >= 0x20 && unicode != 0x7f ? unicode : linux_plane | (sym ? sym : xcode);
    }
    return (Key){physical ? physical : linux_plane | xcode, logical, xcode, sym};
}

static void response_free(gpointer data) {
    KeyResponse *response = data;
    g_free(response->characters);
    g_free(response);
}

static void key_response(const uint8_t *data, size_t size, void *userdata) {
    KeyResponse *response = userdata;
    FwPlatform *platform = response->platform;
    struct json_object *reply = fw_json_decode(data, size);
    bool handled = json_object_get_boolean(fw_json_get(reply, "handled"));
    json_object_put(reply);
    if (!handled && !platform->shutting_down && platform->focused &&
        platform->focus_generation == response->focus_generation)
        fw_text_key(platform->text, response->text_generation, response->characters);
    g_hash_table_remove(platform->responses, response);
}

static unsigned raw_modifiers(FwPlatform *platform) {
    unsigned modifiers = 0;
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, platform->keys);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        switch (((Key *)value)->sym) {
            case XKB_KEY_Shift_L: case XKB_KEY_Shift_R: modifiers |= 1u << 0; break;
            case XKB_KEY_Caps_Lock: case XKB_KEY_Shift_Lock: modifiers |= 1u << 1; break;
            case XKB_KEY_Control_L: case XKB_KEY_Control_R: modifiers |= 1u << 2; break;
            case XKB_KEY_Alt_L: case XKB_KEY_Alt_R: modifiers |= 1u << 3; break;
            case XKB_KEY_Num_Lock: modifiers |= 1u << 4; break;
            case XKB_KEY_Super_L: case XKB_KEY_Super_R: modifiers |= 1u << 26; break;
        }
    }
    return modifiers;
}

static void send_key(FwPlatform *platform, Key key, FlutterKeyEventType type, bool synthesized,
                     const char *character, char *fallback) {
    if (!platform->engine || platform->shutting_down) {
        g_free(fallback);
        return;
    }
    FlutterKeyEvent event = {
        .struct_size = sizeof(event), .timestamp = FlutterEngineGetCurrentTime() / 1000.0,
        .type = type, .physical = key.physical, .logical = key.logical, .character = character,
        .synthesized = synthesized, .device_type = kFlutterKeyEventDeviceTypeKeyboard
    };
    if (FlutterEngineSendKeyEvent(platform->engine, &event, NULL, NULL) != kSuccess) {
        g_free(fallback);
        return;
    }
    /* The desktop framework batches KeyData until the matching Linux raw key
     * message arrives. This wire format uses XKB scan codes and GDK masks. */
    char wire[300];
    g_snprintf(wire, sizeof(wire),
        "{\"keymap\":\"linux\",\"toolkit\":\"gtk\",\"type\":\"%s\",\"scanCode\":%u,"
        "\"keyCode\":%u,\"modifiers\":%u,\"unicodeScalarValues\":%u,\"specifiedLogicalKey\":%" G_GUINT64_FORMAT "}",
        type == kFlutterKeyEventTypeUp ? "keyup" : "keydown", key.scan_code, key.sym,
        raw_modifiers(platform), character ? g_utf8_get_char(character) : 0, (guint64)key.logical);
    KeyResponse *response = NULL;
    FlutterPlatformMessageResponseHandle *handle = NULL;
    if (fallback) {
        response = g_new0(KeyResponse, 1);
        response->platform = platform;
        response->focus_generation = platform->focus_generation;
        response->text_generation = fw_text_generation(platform->text);
        response->characters = fallback;
        g_hash_table_add(platform->responses, response);
        if (FlutterPlatformMessageCreateResponseHandle(platform->engine, key_response, response, &handle) != kSuccess) {
            g_hash_table_remove(platform->responses, response);
            response = NULL;
        }
    }
    if (send_message(platform->engine, "flutter/keyevent", wire, strlen(wire), handle) != kSuccess && response)
        g_hash_table_remove(platform->responses, response);
    if (handle) FlutterPlatformMessageReleaseResponseHandle(platform->engine, handle);
}

static char *key_text(FwPlatform *platform, uint32_t code, char **fallback) {
    xkb_keysym_t sym = xkb_state_key_get_one_sym(platform->state, code + 8);
    if (xkb_state_mod_name_is_active(platform->state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0 ||
        xkb_state_mod_name_is_active(platform->state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0 ||
        xkb_state_mod_name_is_active(platform->state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0) {
        if (platform->compose) xkb_compose_state_reset(platform->compose);
        return NULL;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        *fallback = g_strdup("\n");
        return NULL;
    }
    char *characters = NULL;
    if (platform->compose && xkb_compose_state_feed(platform->compose, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
        enum xkb_compose_status status = xkb_compose_state_get_status(platform->compose);
        if (status == XKB_COMPOSE_COMPOSING) return NULL;
        if (status == XKB_COMPOSE_COMPOSED) {
            int length = xkb_compose_state_get_utf8(platform->compose, NULL, 0);
            if (length > 0) {
                characters = g_malloc(length + 1);
                xkb_compose_state_get_utf8(platform->compose, characters, length + 1);
            }
        }
        xkb_compose_state_reset(platform->compose);
    }
    if (!characters) {
        int length = xkb_state_key_get_utf8(platform->state, code + 8, NULL, 0);
        if (length > 0) {
            characters = g_malloc(length + 1);
            xkb_state_key_get_utf8(platform->state, code + 8, characters, length + 1);
        }
    }
    if (characters && g_unichar_iscntrl(g_utf8_get_char(characters))) g_clear_pointer(&characters, g_free);
    *fallback = g_strdup(characters);
    return characters;
}

static void key_press(FwPlatform *platform, uint32_t code, bool repeat, bool synthesized) {
    if (code > G_MAXUINT32 - 8) return;
    Key *key = g_hash_table_lookup(platform->keys, GUINT_TO_POINTER(code));
    if (repeat != (key != NULL)) return;
    if (!key) {
        key = g_new(Key, 1);
        *key = map_key(platform, code);
        g_hash_table_insert(platform->keys, GUINT_TO_POINTER(code), key);
    }
    char *fallback = NULL;
    g_autofree char *characters = synthesized ? NULL : key_text(platform, code, &fallback);
    send_key(platform, *key, repeat ? kFlutterKeyEventTypeRepeat : kFlutterKeyEventTypeDown,
        synthesized, characters, fallback);
}

static void key_release(FwPlatform *platform, uint32_t code, bool synthesized) {
    Key *key = g_hash_table_lookup(platform->keys, GUINT_TO_POINTER(code));
    if (!key) return;
    Key released = *key;
    g_hash_table_remove(platform->keys, GUINT_TO_POINTER(code));
    send_key(platform, released, kFlutterKeyEventTypeUp, synthesized, NULL, NULL);
}

static void stop_repeat(FwPlatform *platform) {
    if (!platform->repeat) return;
    g_source_destroy(platform->repeat);
    g_source_unref(platform->repeat);
    platform->repeat = NULL;
}

static gboolean repeat_key(gpointer data) {
    FwPlatform *platform = data;
    key_press(platform, platform->repeat_key, true, false);
    g_source_set_ready_time(platform->repeat, g_get_monotonic_time() + G_USEC_PER_SEC / platform->repeat_rate);
    return G_SOURCE_CONTINUE;
}

static gboolean dispatch_repeat(GSource *source, GSourceFunc callback, gpointer data) {
    (void)source;
    return callback(data);
}

static GSourceFuncs repeat_funcs = {.dispatch = dispatch_repeat};

static void start_repeat(FwPlatform *platform, uint32_t code) {
    stop_repeat(platform);
    if (!platform->repeat_rate || !xkb_keymap_key_repeats(platform->keymap, code + 8)) return;
    platform->repeat_key = code;
    platform->repeat = g_source_new(&repeat_funcs, sizeof(GSource));
    g_source_set_callback(platform->repeat, repeat_key, platform, NULL);
    g_source_set_ready_time(platform->repeat, g_get_monotonic_time() + (gint64)platform->repeat_delay * 1000);
    g_source_attach(platform->repeat, platform->context);
}

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int32_t fd, uint32_t size) {
    (void)keyboard;
    FwPlatform *platform = data;
    void *map = MAP_FAILED;
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size)
        map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *keymap = xkb_keymap_new_from_buffer(platform->xkb, map,
        (((const char *)map)[size - 1] == '\0') ? size - 1 : size,
        XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!keymap) return;
    struct xkb_state *state = xkb_state_new(keymap);
    if (!state) { xkb_keymap_unref(keymap); return; }
    xkb_state_unref(platform->state);
    xkb_keymap_unref(platform->keymap);
    platform->keymap = keymap;
    platform->state = state;
}

static void lifecycle(FwPlatform *platform) {
    if (!platform->engine || platform->shutting_down) return;
    const char *state = platform->focused ? "AppLifecycleState.resumed" : "AppLifecycleState.inactive";
    send_message(platform->engine, "flutter/lifecycle", state, strlen(state), NULL);
    FlutterViewFocusEvent focus = {
        .struct_size = sizeof(focus), .view_id = platform->focused_view, .state = platform->focused ? kFocused : kUnfocused,
        .direction = kUndefined
    };
    FlutterEngineSendViewFocusEvent(platform->engine, &focus);
}

static void lose_focus(FwPlatform *platform) {
    stop_repeat(platform);
    if (!platform->focused) return;
    platform->focused = false;
    platform->focused_surface = NULL;
    platform->focus_generation++;
    if (platform->compose) xkb_compose_state_reset(platform->compose);
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, platform->keys);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Key released = *(Key *)value;
        g_hash_table_iter_remove(&iter);
        send_key(platform, released, kFlutterKeyEventTypeUp, true, NULL, NULL);
    }
    lifecycle(platform);
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *keys) {
    (void)keyboard; (void)serial;
    FwPlatform *platform = data;
    FlutterViewId view;
    if (!fw_host_view_from_surface(platform->host, surface, &view)) return;
    if (platform->focused && surface != platform->focused_surface) lose_focus(platform);
    if (!platform->focused) {
        platform->focused = true;
        platform->focused_surface = surface;
        platform->focused_view = view;
        lifecycle(platform);
    }
    if (!platform->state) return;
    uint32_t *code;
    wl_array_for_each(code, keys)
        key_press(platform, *code, false, true);
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface) {
    (void)keyboard; (void)serial;
    FwPlatform *platform = data;
    if (surface == platform->focused_surface) lose_focus(platform);
}

void fw_platform_forget_surface(FwPlatform *platform, struct wl_surface *surface) {
    if (surface == platform->focused_surface) lose_focus(platform);
    fw_text_forget_surface(platform->text, surface);
}

void fw_platform_view_activated(FwPlatform *platform, struct wl_surface *surface) {
    if (platform && platform->focused && platform->focused_surface == surface) {
        lifecycle(platform);
    }
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time,
                         uint32_t code, uint32_t state) {
    (void)keyboard; (void)time;
    FwPlatform *platform = data;
    if (!platform->focused || !platform->state || code > G_MAXUINT32 - 8) return;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        fw_host_set_serial(platform->host, serial);
        fw_platform_serial(platform, serial);
        key_press(platform, code, false, false);
        if (xkb_keymap_key_repeats(platform->keymap, code + 8)) start_repeat(platform, code);
    } else if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (platform->repeat && code == platform->repeat_key) stop_repeat(platform);
        key_release(platform, code, false);
    }
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t pressed,
                               uint32_t latched, uint32_t locked, uint32_t group) {
    (void)keyboard; (void)serial;
    FwPlatform *platform = data;
    if (platform->state) xkb_state_update_mask(platform->state, pressed, latched, locked, 0, 0, group);
}

static void keyboard_repeat(void *data, struct wl_keyboard *keyboard, int32_t rate, int32_t delay) {
    (void)keyboard;
    FwPlatform *platform = data;
    stop_repeat(platform);
    platform->repeat_rate = CLAMP(rate, 0, 1000);
    platform->repeat_delay = MAX(0, delay);
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap, .enter = keyboard_enter, .leave = keyboard_leave,
    .key = keyboard_key, .modifiers = keyboard_modifiers, .repeat_info = keyboard_repeat
};

static void destroy_keyboard(FwPlatform *platform) {
    lose_focus(platform);
    if (!platform->keyboard) return;
    if (wl_keyboard_get_version(platform->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
        wl_keyboard_release(platform->keyboard);
    else wl_keyboard_destroy(platform->keyboard);
    platform->keyboard = NULL;
    xkb_state_unref(platform->state);
    xkb_keymap_unref(platform->keymap);
    platform->state = NULL;
    platform->keymap = NULL;
    platform->repeat_rate = 0;
}

void fw_platform_seat(void *data, struct wl_seat *seat, uint32_t capabilities) {
    FwPlatform *platform = data;
    if (platform->seat != seat || !(capabilities & WL_SEAT_CAPABILITY_KEYBOARD)) destroy_keyboard(platform);
    platform->seat = seat;
    if (platform->xkb && (capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !platform->keyboard) {
        platform->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(platform->keyboard, &keyboard_listener, platform);
    }
    fw_text_attach(platform->text, platform->text_manager, seat);
    fw_clipboard_attach(platform->clipboard, platform->data_manager, seat);
}

void fw_platform_serial(void *data, uint32_t serial) {
    FwPlatform *platform = data;
    fw_clipboard_serial(platform->clipboard, serial);
}

bool fw_platform_bind_global(FwPlatform *platform, struct wl_registry *registry,
                             uint32_t name, const char *interface, uint32_t version) {
    if (!version) return false;
    if (!strcmp(interface, zwp_text_input_manager_v3_interface.name)) {
        if (!platform->text_manager) {
            platform->text_manager = wl_registry_bind(registry, name, &zwp_text_input_manager_v3_interface, 1);
            fw_text_attach(platform->text, platform->text_manager, platform->seat);
        }
        return true;
    }
    if (!strcmp(interface, wl_data_device_manager_interface.name)) {
        if (!platform->data_manager) {
            uint32_t bind_ver = version < 3 ? version : 3;
            platform->data_manager = wl_registry_bind(registry, name, &wl_data_device_manager_interface, bind_ver);
            fw_clipboard_attach(platform->clipboard, platform->data_manager, platform->seat);
        }
        return true;
    }
    return false;
}

static bool keyboard_state(FwPlatform *platform, const FlutterPlatformMessage *message) {
    /* StandardMethodCodec string "getKeyboardState" followed by a null argument. */
    static const uint8_t call[] = "\x07\x10" "getKeyboardState" "\x00";
    if (message->message_size != sizeof(call) - 1 || memcmp(message->message, call, sizeof(call) - 1)) return false;
    if (!message->response_handle) return true;
    GByteArray *wire = g_byte_array_new();
    guint count = g_hash_table_size(platform->keys);
    const uint8_t header[] = {0, 13, MIN(count, 254)};
    g_byte_array_append(wire, header, sizeof(header));
    if (count >= 254) {
        uint16_t length = count;
        g_byte_array_append(wire, (uint8_t *)&length, sizeof(length));
    }
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, platform->keys);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        const uint8_t tag = 4; /* StandardMessageCodec int64. */
        const Key *key = value;
        g_byte_array_append(wire, &tag, 1);
        g_byte_array_append(wire, (const uint8_t *)&key->physical, sizeof(key->physical));
        g_byte_array_append(wire, &tag, 1);
        g_byte_array_append(wire, (const uint8_t *)&key->logical, sizeof(key->logical));
    }
    FlutterEngineSendPlatformMessageResponse(platform->engine, message->response_handle, wire->data, wire->len);
    g_byte_array_unref(wire);
    return true;
}

static void complete_exit(FwPlatform *platform, const FlutterPlatformMessageResponseHandle *request, bool cancel) {
    if (request) {
        struct json_object *result = json_object_new_object();
        json_object_object_add(result, "response", json_object_new_string(cancel ? "cancel" : "exit"));
        fw_respond(platform->engine, request, result);
    }
    if (!cancel) fw_host_request_close(platform->host);
}

static void exit_response(const uint8_t *data, size_t size, void *userdata) {
    FwPlatform *platform = userdata;
    platform->exit_pending = false;
    if (platform->shutting_down) return;
    struct json_object *envelope = fw_json_decode(data, size);
    struct json_object *result = json_object_is_type(envelope, json_type_array) && json_object_array_length(envelope) == 1 ?
        json_object_array_get_idx(envelope, 0) : NULL;
    bool cancel = !g_strcmp0(fw_json_string(fw_json_get(result, "response")), "cancel");
    json_object_put(envelope);
    const FlutterPlatformMessageResponseHandle *request = platform->exit_request;
    platform->exit_request = NULL;
    complete_exit(platform, request, cancel);
}

static void request_exit(FwPlatform *platform, const FlutterPlatformMessageResponseHandle *request) {
    if (platform->exit_pending) {
        if (request && !platform->exit_request) platform->exit_request = request;
        else if (request) complete_exit(platform, request, true);
        return;
    }
    FlutterPlatformMessageResponseHandle *handle = NULL;
    if (!platform->initialized || !platform->engine ||
        FlutterPlatformMessageCreateResponseHandle(platform->engine, exit_response, platform, &handle) != kSuccess) {
        complete_exit(platform, request, false);
        return;
    }
    platform->exit_pending = true;
    platform->exit_request = request;
    const char wire[] = "{\"method\":\"System.requestAppExit\",\"args\":{\"type\":\"cancelable\"}}";
    FlutterEngineResult sent = send_message(platform->engine, "flutter/platform", wire, sizeof(wire) - 1, handle);
    FlutterPlatformMessageReleaseResponseHandle(platform->engine, handle);
    if (sent != kSuccess) exit_response(NULL, 0, platform);
}

void fw_platform_request_exit(FwPlatform *platform) { request_exit(platform, NULL); }

bool fw_platform_message(FwPlatform *platform, const FlutterPlatformMessage *message) {
    if (!strcmp(message->channel, "flutter/textinput")) return fw_text_message(platform->text, message);
    if (!strcmp(message->channel, "flutter/keyboard")) return keyboard_state(platform, message);
    if (!strcmp(message->channel, "flutter_wayland/dnd")) return fw_clipboard_dnd_message(platform->clipboard, message);
    if (strcmp(message->channel, "flutter/platform")) return false;
    FlutterEngine engine = fw_host_engine(platform->host);
    struct json_object *call = fw_json_decode(message->message, message->message_size);
    const char *method = fw_json_string(fw_json_get(call, "method"));
    struct json_object *args = fw_json_get(call, "args");
    const FlutterPlatformMessageResponseHandle *handle = message->response_handle;
    bool handled = true;
    if (!method) fw_bad_arguments(engine, handle);
    else if (!strcmp(method, "System.initializationComplete")) {
        platform->initialized = true;
        fw_respond(engine, handle, NULL);
    } else if (!strcmp(method, "SystemNavigator.pop")) {
        fw_respond(engine, handle, NULL);
        fw_host_request_close(platform->host);
    } else if (!strcmp(method, "System.exitApplication")) {
        const char *type = fw_json_string(fw_json_get(args, "type"));
        if (!g_strcmp0(type, "cancelable")) request_exit(platform, handle);
        else if (!g_strcmp0(type, "required")) complete_exit(platform, handle, false);
        else fw_bad_arguments(engine, handle);
    } else handled = fw_clipboard_method(platform->clipboard, engine, method, args, handle);
    json_object_put(call);
    return handled;
}

static void update_locales(FlutterEngine engine) {
    const char *const *languages = g_get_language_names();
    gsize length = g_strv_length((char **)languages);
    FlutterLocale *locales = g_new0(FlutterLocale, length);
    const FlutterLocale **pointers = g_new(const FlutterLocale *, length);
    char **parts = g_new0(char *, length);
    size_t count = 0;
    for (size_t i = 0; i < length; i++) {
        const char *name = languages[i];
        size_t end = strcspn(name, ".@");
        if (end < 2 || !strncmp(name, "POSIX", end)) continue;
        char *locale = g_strndup(name, end);
        bool duplicate = false;
        for (size_t j = 0; j < count; j++) {
            if (!strcmp(parts[j], locale)) { duplicate = true; break; }
        }
        if (duplicate) { g_free(locale); continue; }
        parts[count] = locale;
        locales[count] = (FlutterLocale){.struct_size = sizeof(FlutterLocale), .language_code = locale};
        pointers[count] = &locales[count];
        count++;
    }
    for (size_t i = 0; i < count; i++) {
        char *territory = strpbrk(parts[i], "_-");
        if (territory) {
            *territory++ = '\0';
            locales[i].country_code = territory;
        }
    }
    if (count) FlutterEngineUpdateLocales(engine, pointers, count);
    for (size_t i = 0; i < count; i++) g_free(parts[i]);
    g_free(parts);
    g_free(pointers);
    g_free(locales);
}

FwPlatform *fw_platform_new(FwHost *host) {
    FwPlatform *platform = g_new0(FwPlatform, 1);
    platform->host = host;
    platform->context = g_main_context_new();
    platform->text = fw_text_new(host);
    platform->clipboard = fw_clipboard_new(host, platform->context);
    platform->keys = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    platform->responses = g_hash_table_new_full(g_direct_hash, g_direct_equal, response_free, NULL);
    platform->xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (platform->xkb) {
        const char *locale = setlocale(LC_CTYPE, NULL);
        struct xkb_compose_table *table = xkb_compose_table_new_from_locale(platform->xkb,
            locale ? locale : "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
        if (table) {
            platform->compose = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
            xkb_compose_table_unref(table);
        }
    }
    return platform;
}

GMainContext *fw_platform_context(FwPlatform *platform) { return platform->context; }

void fw_platform_start(FwPlatform *platform, FlutterEngine engine) {
    platform->engine = engine;
    fw_text_start(platform->text, engine);
    update_locales(engine);
    lifecycle(platform);
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, platform->keys);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        send_key(platform, *(Key *)value, kFlutterKeyEventTypeDown, true, NULL, NULL);
}

void fw_platform_shutdown(FwPlatform *platform) {
    platform->shutting_down = true;
    fw_text_start(platform->text, NULL);
    fw_clipboard_shutdown(platform->clipboard);
    if (platform->exit_request) {
        complete_exit(platform, platform->exit_request, true);
        platform->exit_request = NULL;
    }
}

void fw_platform_free(FwPlatform *platform) {
    if (!platform) return;
    destroy_keyboard(platform);
    fw_text_free(platform->text);
    fw_clipboard_free(platform->clipboard);
    if (platform->text_manager) zwp_text_input_manager_v3_destroy(platform->text_manager);
    if (platform->data_manager) wl_data_device_manager_destroy(platform->data_manager);
    xkb_compose_state_unref(platform->compose);
    xkb_context_unref(platform->xkb);
    g_hash_table_destroy(platform->keys);
    g_hash_table_destroy(platform->responses);
    g_main_context_unref(platform->context);
    g_free(platform);
}
