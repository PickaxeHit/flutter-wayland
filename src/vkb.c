#define _GNU_SOURCE
#include "vkb.h"
#include "platform.h"
#include "virtual-keyboard-unstable-v1.h"

#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

struct FwVkb {
    FwHost *host;
    struct wl_display *display;
    struct zwp_virtual_keyboard_manager_v1 *manager;
    struct zwp_virtual_keyboard_v1 *kbd;
    struct wl_seat *seat;
    char *base_keymap;
    size_t base_keymap_len;
    bool keymap_uploaded;
    bool keymap_is_unicode;
};

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static bool upload_keymap_str(struct zwp_virtual_keyboard_v1 *kbd, const char *str, size_t len) {
    if (!kbd || !str || !len) return false;
    int fd = memfd_create("fw-vkb-keymap", MFD_CLOEXEC);
    if (fd < 0) return false;
    size_t total = len + 1; /* include NUL terminator */
    ssize_t written = 0;
    while ((size_t)written < total) {
        ssize_t n = write(fd, str + written, total - (size_t)written);
        if (n <= 0) {
            close(fd);
            return false;
        }
        written += n;
    }
    lseek(fd, 0, SEEK_SET);
    zwp_virtual_keyboard_v1_keymap(kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)total);
    close(fd);
    return true;
}

static void build_base_keymap(FwVkb *vkb) {
    if (vkb->base_keymap) return;
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return;
    struct xkb_rule_names names = {
        .rules = "evdev",
        .model = "pc105",
        .layout = "us",
        .variant = "",
        .options = "",
    };
    struct xkb_keymap *map = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (map) {
        char *s = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
        if (s) {
            vkb->base_keymap = s;
            vkb->base_keymap_len = strlen(s);
        }
        xkb_keymap_unref(map);
    }
    xkb_context_unref(ctx);
}

static bool ensure_kbd(FwVkb *vkb) {
    if (vkb->kbd) return true;
    if (!vkb->manager || !vkb->seat) return false;
    vkb->kbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkb->manager, vkb->seat);
    if (!vkb->kbd) return false;
    build_base_keymap(vkb);
    if (vkb->base_keymap && upload_keymap_str(vkb->kbd, vkb->base_keymap, vkb->base_keymap_len)) {
        vkb->keymap_uploaded = true;
        vkb->keymap_is_unicode = false;
        zwp_virtual_keyboard_v1_modifiers(vkb->kbd, 0, 0, 0, 0);
    }
    if (vkb->display) wl_display_flush(vkb->display);
    return vkb->keymap_uploaded;
}

static bool ensure_base_keymap(FwVkb *vkb) {
    if (!ensure_kbd(vkb)) return false;
    if (vkb->keymap_is_unicode) {
        if (!upload_keymap_str(vkb->kbd, vkb->base_keymap, vkb->base_keymap_len)) return false;
        vkb->keymap_is_unicode = false;
    }
    return true;
}

static bool send_unicode_codepoint(FwVkb *vkb, gunichar cp) {
    if (!ensure_kbd(vkb)) return false;
    xkb_keysym_t sym = xkb_utf32_to_keysym(cp);
    if (sym == XKB_KEY_NoSymbol) return false;
    char name[64];
    if (xkb_keysym_get_name(sym, name, sizeof(name)) <= 0) return false;

    char keymap[512];
    int n = g_snprintf(keymap, sizeof(keymap),
        "xkb_keymap {\n"
        "  xkb_keycodes \"(unnamed)\" {\n"
        "    minimum = 8;\n"
        "    maximum = 255;\n"
        "    <K1> = 9;\n"
        "  };\n"
        "  xkb_types \"(unnamed)\" { include \"complete\" };\n"
        "  xkb_compatibility \"(unnamed)\" { include \"complete\" };\n"
        "  xkb_symbols \"(unnamed)\" {\n"
        "    key <K1> { [ %s ] };\n"
        "  };\n"
        "};\n",
        name);
    if (n <= 0 || (size_t)n >= sizeof(keymap)) return false;
    if (!upload_keymap_str(vkb->kbd, keymap, (size_t)n)) return false;
    vkb->keymap_is_unicode = true;

    uint32_t t = now_ms();
    zwp_virtual_keyboard_v1_modifiers(vkb->kbd, 0, 0, 0, 0);
    zwp_virtual_keyboard_v1_key(vkb->kbd, t, 1, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(vkb->kbd, t + 1, 1, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (vkb->display) wl_display_flush(vkb->display);
    return true;
}

FwVkb *fw_vkb_new(FwHost *host) {
    FwVkb *vkb = g_new0(FwVkb, 1);
    vkb->host = host;
    return vkb;
}

void fw_vkb_free(FwVkb *vkb) {
    if (!vkb) return;
    if (vkb->kbd) zwp_virtual_keyboard_v1_destroy(vkb->kbd);
    if (vkb->manager) zwp_virtual_keyboard_manager_v1_destroy(vkb->manager);
    free(vkb->base_keymap);
    g_free(vkb);
}

void fw_vkb_set_display(FwVkb *vkb, struct wl_display *display) {
    if (vkb) vkb->display = display;
}

bool fw_vkb_bind_global(FwVkb *vkb, struct wl_registry *registry,
                        uint32_t name, const char *interface, uint32_t version) {
    if (!vkb || strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name) != 0)
        return false;
    if (!vkb->manager) {
        vkb->manager = wl_registry_bind(registry, name,
            &zwp_virtual_keyboard_manager_v1_interface, MIN(version, 1u));
    }
    return true;
}

void fw_vkb_set_seat(FwVkb *vkb, struct wl_seat *seat) {
    if (!vkb || vkb->seat == seat) return;
    if (vkb->kbd) {
        zwp_virtual_keyboard_v1_destroy(vkb->kbd);
        vkb->kbd = NULL;
        vkb->keymap_uploaded = false;
        vkb->keymap_is_unicode = false;
    }
    vkb->seat = seat;
}

bool fw_vkb_message(FwVkb *vkb, const FlutterPlatformMessage *message) {
    FlutterEngine engine = fw_host_engine(vkb->host);
    struct json_object *call = fw_json_decode(message->message, message->message_size);
    const char *method = fw_json_string(fw_json_get(call, "method"));
    struct json_object *args = fw_json_get(call, "args");
    const FlutterPlatformMessageResponseHandle *response = message->response_handle;
    bool handled = true;

    if (!g_strcmp0(method, "isAvailable")) {
        bool avail = vkb->manager != NULL && vkb->seat != NULL;
        fw_respond(engine, response, json_object_new_boolean(avail));
    } else if (!g_strcmp0(method, "sendKey")) {
        struct json_object *kc_obj = fw_json_get(args, "keycode");
        if (!json_object_is_type(args, json_type_object) ||
            !json_object_is_type(kc_obj, json_type_int)) {
            fw_bad_arguments(engine, response);
        } else {
            uint32_t keycode = (uint32_t)json_object_get_int(kc_obj);
            bool shift = json_object_get_boolean(fw_json_get(args, "shift"));
            bool ctrl = json_object_get_boolean(fw_json_get(args, "ctrl"));
            bool alt = json_object_get_boolean(fw_json_get(args, "alt"));
            bool super_mod = json_object_get_boolean(fw_json_get(args, "super"));
            const char *state = fw_json_string(fw_json_get(args, "state"));
            bool ok = ensure_base_keymap(vkb);
            if (ok) {
                uint32_t mods = (shift ? 1u : 0u) | (ctrl ? 4u : 0u) |
                                (alt ? 8u : 0u) | (super_mod ? 64u : 0u);
                uint32_t t = now_ms();
                if (!state || !strcmp(state, "tap")) {
                    if (ctrl) zwp_virtual_keyboard_v1_key(vkb->kbd, t, 29, WL_KEYBOARD_KEY_STATE_PRESSED);
                    if (alt) zwp_virtual_keyboard_v1_key(vkb->kbd, t, 56, WL_KEYBOARD_KEY_STATE_PRESSED);
                    if (super_mod) zwp_virtual_keyboard_v1_key(vkb->kbd, t, 125, WL_KEYBOARD_KEY_STATE_PRESSED);
                    if (shift) zwp_virtual_keyboard_v1_key(vkb->kbd, t, 54, WL_KEYBOARD_KEY_STATE_PRESSED);
                    zwp_virtual_keyboard_v1_modifiers(vkb->kbd, mods, 0, 0, 0);
                    zwp_virtual_keyboard_v1_key(vkb->kbd, t + 1, keycode, WL_KEYBOARD_KEY_STATE_PRESSED);
                    zwp_virtual_keyboard_v1_key(vkb->kbd, t + 2, keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
                    if (shift) zwp_virtual_keyboard_v1_key(vkb->kbd, t + 3, 54, WL_KEYBOARD_KEY_STATE_RELEASED);
                    if (super_mod) zwp_virtual_keyboard_v1_key(vkb->kbd, t + 3, 125, WL_KEYBOARD_KEY_STATE_RELEASED);
                    if (alt) zwp_virtual_keyboard_v1_key(vkb->kbd, t + 3, 56, WL_KEYBOARD_KEY_STATE_RELEASED);
                    if (ctrl) zwp_virtual_keyboard_v1_key(vkb->kbd, t + 3, 29, WL_KEYBOARD_KEY_STATE_RELEASED);
                    if (mods) zwp_virtual_keyboard_v1_modifiers(vkb->kbd, 0, 0, 0, 0);
                } else if (!strcmp(state, "down")) {
                    if (ctrl) zwp_virtual_keyboard_v1_key(vkb->kbd, t, 29, WL_KEYBOARD_KEY_STATE_PRESSED);
                    if (alt) zwp_virtual_keyboard_v1_key(vkb->kbd, t, 56, WL_KEYBOARD_KEY_STATE_PRESSED);
                    if (super_mod) zwp_virtual_keyboard_v1_key(vkb->kbd, t, 125, WL_KEYBOARD_KEY_STATE_PRESSED);
                    if (shift) zwp_virtual_keyboard_v1_key(vkb->kbd, t, 54, WL_KEYBOARD_KEY_STATE_PRESSED);
                    zwp_virtual_keyboard_v1_modifiers(vkb->kbd, mods, 0, 0, 0);
                    zwp_virtual_keyboard_v1_key(vkb->kbd, t + 1, keycode, WL_KEYBOARD_KEY_STATE_PRESSED);
                } else if (!strcmp(state, "up")) {
                    zwp_virtual_keyboard_v1_key(vkb->kbd, t, keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
                    if (shift) zwp_virtual_keyboard_v1_key(vkb->kbd, t + 1, 54, WL_KEYBOARD_KEY_STATE_RELEASED);
                    if (super_mod) zwp_virtual_keyboard_v1_key(vkb->kbd, t + 1, 125, WL_KEYBOARD_KEY_STATE_RELEASED);
                    if (alt) zwp_virtual_keyboard_v1_key(vkb->kbd, t + 1, 56, WL_KEYBOARD_KEY_STATE_RELEASED);
                    if (ctrl) zwp_virtual_keyboard_v1_key(vkb->kbd, t + 1, 29, WL_KEYBOARD_KEY_STATE_RELEASED);
                    zwp_virtual_keyboard_v1_modifiers(vkb->kbd, 0, 0, 0, 0);
                }
                if (vkb->display) wl_display_flush(vkb->display);
            }
            fw_respond(engine, response, json_object_new_boolean(ok));
        }
    } else if (!g_strcmp0(method, "sendUnicode")) {
        const char *text = fw_json_string(fw_json_get(args, "text"));
        if (!text) {
            fw_bad_arguments(engine, response);
        } else {
            bool ok = true;
            const char *p = text;
            while (*p) {
                gunichar cp = g_utf8_get_char(p);
                if (!send_unicode_codepoint(vkb, cp)) ok = false;
                p = g_utf8_next_char(p);
            }
            fw_respond(engine, response, json_object_new_boolean(ok));
        }
    } else {
        handled = false;
    }

    json_object_put(call);
    return handled;
}
