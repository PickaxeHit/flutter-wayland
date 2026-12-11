#include "wayland_flutter_text.h"

#include <math.h>
#include <string.h>

#define TEXT_CHANNEL "flutter/textinput"
#define SURROUNDING_MAX 4000

struct WfTextInput {
    WfHost *host;
    FlutterEngine engine;
    struct zwp_text_input_v3 *ime;
    struct zwp_text_input_manager_v3 *manager;
    struct wl_seat *seat;
    struct wl_surface *focused_surface;
    GString *value;
    int client;
    bool has_client, shown, focused, enabled, sync_blocked;
    bool multiline, obscure, autocorrect;
    uint32_t serial, client_serial, purpose, before, after;
    uint64_t generation;
    gssize base, extent, composing_start, composing_end;
    char *action, *preedit, *commit;
    int preedit_begin, preedit_end;
    double transform[16], caret[4];
    bool has_caret;
    char *selection_affinity;
    bool selection_directional;
};

static int int_field(struct json_object *object, const char *key, int fallback) {
    struct json_object *value = wf_json_get(object, key);
    return json_object_is_type(value, json_type_int) ? json_object_get_int(value) : fallback;
}

static bool bool_field(struct json_object *object, const char *key, bool fallback) {
    struct json_object *value = wf_json_get(object, key);
    return json_object_is_type(value, json_type_boolean) ? json_object_get_boolean(value) : fallback;
}

static gssize utf16_to_byte(const GString *text, int units) {
    if (units < 0) return -1;
    const char *p = text->str;
    const char *end = p + text->len;
    while (p < end && units > 0) {
        units -= g_utf8_get_char(p) > 0xffff ? 2 : 1;
        if (units < 0) break;
        p = g_utf8_next_char(p);
    }
    return p - text->str;
}

static int byte_to_utf16(const GString *text, gssize offset) {
    if (offset < 0) return -1;
    int units = 0;
    for (const char *p = text->str; p < text->str + offset; p = g_utf8_next_char(p))
        units += g_utf8_get_char(p) > 0xffff ? 2 : 1;
    return units;
}

static gssize utf8_boundary(const char *text, gssize offset) {
    while (offset > 0 && (text[offset] & 0xc0) == 0x80) offset--;
    return offset;
}

static void update_dart(WfTextInput *text) {
    if (!text->engine || !text->has_client) return;
    struct json_object *value = json_object_new_object();
    json_object_object_add(value, "text", json_object_new_string_len(text->value->str, text->value->len));
    json_object_object_add(value, "selectionBase", json_object_new_int(byte_to_utf16(text->value, text->base)));
    json_object_object_add(value, "selectionExtent", json_object_new_int(byte_to_utf16(text->value, text->extent)));
    json_object_object_add(value, "selectionAffinity", json_object_new_string(
        text->selection_affinity ? text->selection_affinity : "TextAffinity.downstream"));
    json_object_object_add(value, "selectionIsDirectional", json_object_new_boolean(text->selection_directional));
    json_object_object_add(value, "composingBase", json_object_new_int(byte_to_utf16(text->value, text->composing_start)));
    json_object_object_add(value, "composingExtent", json_object_new_int(byte_to_utf16(text->value, text->composing_end)));
    struct json_object *args = json_object_new_array();
    json_object_array_add(args, json_object_new_int(text->client));
    json_object_array_add(args, value);
    wf_send_call(text->engine, TEXT_CHANNEL, "TextInputClient.updateEditingState", args);
}

static void reset_pending(WfTextInput *text) {
    g_clear_pointer(&text->preedit, g_free);
    g_clear_pointer(&text->commit, g_free);
    text->preedit_begin = text->preedit_end = 0;
    text->before = text->after = 0;
}

static void reset_transform(WfTextInput *text) {
    memset(text->transform, 0, sizeof(text->transform));
    text->transform[0] = text->transform[5] = text->transform[10] = text->transform[15] = 1;
    text->has_caret = false;
}

static void send_surrounding(WfTextInput *text) {
    if (text->obscure || text->extent < 0 || text->base < 0) return;
    GString *plain = g_string_new_len(text->value->str, text->value->len);
    gssize cursor = text->extent, anchor = text->base;
    if (text->composing_start >= 0) {
        gssize length = text->composing_end - text->composing_start;
        cursor -= CLAMP(cursor - text->composing_start, 0, length);
        anchor -= CLAMP(anchor - text->composing_start, 0, length);
        g_string_erase(plain, text->composing_start, length);
    }
    gssize start = MIN(cursor, anchor), end = MAX(cursor, anchor);
    if (end - start <= SURROUNDING_MAX) {
        gssize margin = (SURROUNDING_MAX - (end - start)) / 2;
        end = MIN((gssize)plain->len, MAX(end + margin, SURROUNDING_MAX));
        end = utf8_boundary(plain->str, end);
        start = MAX(0, end - SURROUNDING_MAX);
        while ((plain->str[start] & 0xc0) == 0x80) start++;
        plain->str[end] = '\0';
        zwp_text_input_v3_set_surrounding_text(text->ime, plain->str + start, cursor - start, anchor - start);
    }
    g_string_free(plain, TRUE);
}

static bool transform_point(const double *m, double x, double y, double *out_x, double *out_y) {
    double w = m[3] * x + m[7] * y + m[15];
    if (w == 0) return false;
    *out_x = (m[0] * x + m[4] * y + m[12]) / w;
    *out_y = (m[1] * x + m[5] * y + m[13]) / w;
    return isfinite(*out_x) && isfinite(*out_y) &&
        fabs(*out_x) < G_MAXINT32 / 2.0 && fabs(*out_y) < G_MAXINT32 / 2.0;
}

static void send_caret(WfTextInput *text) {
    if (!text->has_caret) return;
    double left = INFINITY, top = INFINITY, right = -INFINITY, bottom = -INFINITY;
    for (unsigned i = 0; i < 4; i++) {
        double x, y;
        if (!transform_point(text->transform, text->caret[0] + ((i & 1) ? text->caret[2] : 0),
                             text->caret[1] + ((i & 2) ? text->caret[3] : 0), &x, &y)) return;
        left = MIN(left, x); top = MIN(top, y);
        right = MAX(right, x); bottom = MAX(bottom, y);
    }
    zwp_text_input_v3_set_cursor_rectangle(text->ime, floor(left), floor(top),
        MAX(1, ceil(right) - floor(left)), MAX(1, ceil(bottom) - floor(top)));
}

static void sync_ime(WfTextInput *text, uint32_t cause) {
    if (!text->ime || !text->focused) return;
    bool enable = text->has_client && text->shown;
    if (!enable && !text->enabled) return;
    if (!enable) {
        zwp_text_input_v3_disable(text->ime);
        reset_pending(text);
    } else {
        if (!text->enabled) {
            zwp_text_input_v3_enable(text->ime);
            text->client_serial = text->serial + 1;
            text->sync_blocked = false;
        }
        if (text->sync_blocked) return;
        uint32_t hints = text->multiline ? ZWP_TEXT_INPUT_V3_CONTENT_HINT_MULTILINE : 0;
        if (text->obscure)
            hints |= ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT | ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA;
        else if (text->autocorrect)
            hints |= ZWP_TEXT_INPUT_V3_CONTENT_HINT_SPELLCHECK;
        zwp_text_input_v3_set_content_type(text->ime, hints, text->purpose);
        zwp_text_input_v3_set_text_change_cause(text->ime, cause);
        send_surrounding(text);
        send_caret(text);
    }
    text->enabled = enable;
    zwp_text_input_v3_commit(text->ime);
    text->serial++;
}

static void ime_enter(void *data, struct zwp_text_input_v3 *ime, struct wl_surface *surface) {
    (void)ime;
    WfTextInput *text = data;
    text->focused = wf_host_view_from_surface(text->host, surface, NULL);
    text->focused_surface = text->focused ? surface : NULL;
    sync_ime(text, ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
}

static bool remove_preedit(WfTextInput *text) {
    if (text->composing_start < 0) return false;
    g_string_erase(text->value, text->composing_start, text->composing_end - text->composing_start);
    text->base = text->extent = text->composing_start;
    text->composing_start = text->composing_end = -1;
    return true;
}

static void ime_leave(void *data, struct zwp_text_input_v3 *ime, struct wl_surface *surface) {
    (void)ime;
    WfTextInput *text = data;
    if (surface && surface != text->focused_surface) return;
    text->focused_surface = NULL;
    text->focused = text->enabled = text->sync_blocked = false;
    text->generation++;
    reset_pending(text);
    if (remove_preedit(text)) update_dart(text);
}

void wf_text_forget_surface(WfTextInput *text, struct wl_surface *surface) {
    if (surface == text->focused_surface) ime_leave(text, text->ime, surface);
}

static void ime_preedit(void *data, struct zwp_text_input_v3 *ime, const char *str, int32_t begin, int32_t end) {
    (void)ime;
    WfTextInput *text = data;
    g_free(text->preedit);
    text->preedit = str && g_utf8_validate(str, -1, NULL) ? g_strdup(str) : NULL;
    text->preedit_begin = begin;
    text->preedit_end = end;
}

static void ime_commit(void *data, struct zwp_text_input_v3 *ime, const char *str) {
    (void)ime;
    WfTextInput *text = data;
    g_free(text->commit);
    text->commit = str && g_utf8_validate(str, -1, NULL) ? g_strdup(str) : NULL;
}

static void ime_delete(void *data, struct zwp_text_input_v3 *ime, uint32_t before, uint32_t after) {
    (void)ime;
    WfTextInput *text = data;
    text->before = before;
    text->after = after;
}

static void insert(WfTextInput *text, const char *characters) {
    gssize start = MIN(text->base, text->extent), end = MAX(text->base, text->extent);
    if (start < 0) start = end = text->value->len;
    g_string_erase(text->value, start, end - start);
    g_string_insert(text->value, start, characters);
    text->base = text->extent = start + strlen(characters);
    text->selection_directional = false;
}

static void ime_done(void *data, struct zwp_text_input_v3 *ime, uint32_t serial) {
    (void)ime;
    WfTextInput *text = data;
    if (!text->enabled || (int32_t)(serial - text->client_serial) < 0) {
        reset_pending(text);
        return;
    }
    bool was_blocked = text->sync_blocked;
    text->sync_blocked = serial != text->serial;
    bool changed = remove_preedit(text);
    if (text->before || text->after) {
        gssize a = MIN(text->base, text->extent), b = MAX(text->base, text->extent);
        if (a >= 0 && text->before <= (uint64_t)a && text->after <= text->value->len - b) {
            gssize left = a - text->before, right = b + text->after;
            if (utf8_boundary(text->value->str, left) == left && utf8_boundary(text->value->str, right) == right) {
                g_string_erase(text->value, b, text->after);
                g_string_erase(text->value, left, text->before);
                text->base -= text->before;
                text->extent -= text->before;
                changed = true;
            }
        }
    }
    if (text->commit) {
        insert(text, text->commit);
        changed = true;
    }
    if (text->preedit && *text->preedit) {
        gssize start = text->base < 0 || text->extent < 0 ? (gssize)text->value->len : MIN(text->base, text->extent);
        insert(text, text->preedit);
        text->composing_start = start;
        text->composing_end = text->extent;
        if (text->preedit_begin >= 0 && text->preedit_end >= 0) {
            gssize length = text->composing_end - start;
            text->base = start + utf8_boundary(text->preedit, MIN(text->preedit_begin, length));
            text->extent = start + utf8_boundary(text->preedit, MIN(text->preedit_end, length));
        }
        changed = true;
    }
    reset_pending(text);
    if (changed) {
        text->generation++;
        update_dart(text);
    }
    if (changed || was_blocked) sync_ime(text, ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD);
}

static const struct zwp_text_input_v3_listener ime_listener = {
    .enter = ime_enter, .leave = ime_leave, .preedit_string = ime_preedit,
    .commit_string = ime_commit, .delete_surrounding_text = ime_delete, .done = ime_done
};

WfTextInput *wf_text_new(WfHost *host) {
    WfTextInput *text = g_new0(WfTextInput, 1);
    text->host = host;
    text->value = g_string_new(NULL);
    text->base = text->extent = text->composing_start = text->composing_end = -1;
    reset_transform(text);
    return text;
}

void wf_text_start(WfTextInput *text, FlutterEngine engine) {
    text->engine = engine;
}

void wf_text_attach(WfTextInput *text, struct zwp_text_input_manager_v3 *manager, struct wl_seat *seat) {
    if (manager == text->manager && seat == text->seat) return;
    if (text->ime) {
        ime_leave(text, text->ime, NULL);
        zwp_text_input_v3_destroy(text->ime);
        text->ime = NULL;
    }
    text->manager = manager;
    text->seat = seat;
    text->serial = 0;
    if (manager && seat) {
        text->ime = zwp_text_input_manager_v3_get_text_input(manager, seat);
        zwp_text_input_v3_add_listener(text->ime, &ime_listener, text);
    }
}

void wf_text_free(WfTextInput *text) {
    if (text->ime) zwp_text_input_v3_destroy(text->ime);
    reset_pending(text);
    g_string_free(text->value, TRUE);
    g_free(text->action);
    g_free(text->selection_affinity);
    g_free(text);
}

static void clear_client(WfTextInput *text) {
    text->has_client = text->shown = false;
    sync_ime(text, ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
    g_string_truncate(text->value, 0);
    text->base = text->extent = text->composing_start = text->composing_end = -1;
    g_clear_pointer(&text->selection_affinity, g_free);
    text->selection_directional = false;
    text->generation++;
    reset_transform(text);
}

static bool set_client(WfTextInput *text, struct json_object *args) {
    if (!json_object_is_type(args, json_type_array) || json_object_array_length(args) != 2) return false;
    struct json_object *client = json_object_array_get_idx(args, 0);
    struct json_object *config = json_object_array_get_idx(args, 1);
    if (!json_object_is_type(client, json_type_int) || !json_object_is_type(config, json_type_object)) return false;
    clear_client(text);
    text->client = json_object_get_int(client);
    text->has_client = true;
    const char *type = wf_json_string(wf_json_get(wf_json_get(config, "inputType"), "name"));
    text->multiline = !g_strcmp0(type, "TextInputType.multiline");
    text->obscure = bool_field(config, "obscureText", false);
    text->autocorrect = bool_field(config, "autocorrect", true);
    g_free(text->action);
    const char *action = wf_json_string(wf_json_get(config, "inputAction"));
    text->action = g_strdup(action ? action : "TextInputAction.done");
    static const struct { const char *type; uint32_t purpose; } purposes[] = {
        {"number", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NUMBER},
        {"phone", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PHONE},
        {"emailAddress", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_EMAIL},
        {"url", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_URL},
        {"name", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NAME},
        {"streetAddress", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL},
        {"datetime", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_DATETIME},
        {"visiblePassword", ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD}
    };
    text->purpose = text->obscure ? ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD : ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;
    if (!text->obscure && type && g_str_has_prefix(type, "TextInputType.")) {
        for (size_t i = 0; i < G_N_ELEMENTS(purposes); i++)
            if (!strcmp(type + strlen("TextInputType."), purposes[i].type)) text->purpose = purposes[i].purpose;
    }
    return true;
}

static bool set_value(WfTextInput *text, struct json_object *args) {
    struct json_object *field = wf_json_get(args, "text");
    const char *value = wf_json_string(field);
    if (!value || !g_utf8_validate(value, json_object_get_string_len(field), NULL)) return false;
    g_string_assign(text->value, value);
    text->base = utf16_to_byte(text->value, int_field(args, "selectionBase", -1));
    text->extent = utf16_to_byte(text->value, int_field(args, "selectionExtent", -1));
    text->composing_start = utf16_to_byte(text->value, int_field(args, "composingBase", -1));
    text->composing_end = utf16_to_byte(text->value, int_field(args, "composingExtent", -1));
    if (text->composing_start < 0 || text->composing_end <= text->composing_start)
        text->composing_start = text->composing_end = -1;
    g_free(text->selection_affinity);
    text->selection_affinity = g_strdup(wf_json_string(wf_json_get(args, "selectionAffinity")));
    text->selection_directional = bool_field(args, "selectionIsDirectional", false);
    return true;
}

bool wf_text_message(WfTextInput *text, const FlutterPlatformMessage *message) {
    struct json_object *call = wf_json_decode(message->message, message->message_size);
    const char *method = wf_json_string(wf_json_get(call, "method"));
    struct json_object *args = wf_json_get(call, "args");
    bool valid = true, handled = method != NULL;
    if (!method) valid = false;
    else if (!strcmp(method, "TextInput.setClient")) valid = set_client(text, args);
    else if (!strcmp(method, "TextInput.clearClient")) clear_client(text);
    else if (!strcmp(method, "TextInput.show")) text->shown = true;
    else if (!strcmp(method, "TextInput.hide")) {
        text->shown = false;
        text->generation++;
        if (remove_preedit(text)) update_dart(text);
    } else if (!strcmp(method, "TextInput.setEditingState")) valid = set_value(text, args);
    else if (!strcmp(method, "TextInput.setEditableSizeAndTransform")) {
        struct json_object *matrix = wf_json_get(args, "transform");
        valid = json_object_is_type(matrix, json_type_array) && json_object_array_length(matrix) == 16;
        if (valid)
            for (size_t i = 0; i < 16; i++)
                text->transform[i] = json_object_get_double(json_object_array_get_idx(matrix, i));
    } else if (!strcmp(method, "TextInput.setCaretRect")) {
        const char *keys[] = {"x", "y", "width", "height"};
        for (size_t i = 0; i < G_N_ELEMENTS(keys); i++)
            text->caret[i] = json_object_get_double(wf_json_get(args, keys[i]));
        text->has_caret = true;
    } else handled = false;
    json_object_put(call);
    if (!valid) {
        wf_bad_arguments(text->engine, message->response_handle);
        return true;
    }
    if (!handled) return false;
    wf_respond(text->engine, message->response_handle, NULL);
    sync_ime(text, ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
    return true;
}

uint64_t wf_text_generation(WfTextInput *text) { return text->generation; }

void wf_text_key(WfTextInput *text, uint64_t generation, const char *characters) {
    if (!text->has_client || !text->shown || generation != text->generation || !characters || !*characters) return;
    if (!strcmp(characters, "\r") || !strcmp(characters, "\n")) {
        if (strcmp(text->action, "TextInputAction.newline")) {
            struct json_object *args = json_object_new_array();
            json_object_array_add(args, json_object_new_int(text->client));
            json_object_array_add(args, json_object_new_string(text->action));
            wf_send_call(text->engine, TEXT_CHANNEL, "TextInputClient.performAction", args);
            return;
        }
        if (!text->multiline) return;
        characters = "\n";
    }
    if (text->composing_start >= 0) return;
    insert(text, characters);
    update_dart(text);
    sync_ime(text, ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
}
