#pragma once
#include "wayland_flutter_platform.h"
#include "text-input-v3.h"

typedef struct WfTextInput WfTextInput;
WfTextInput *wf_text_new(WfHost *host);
void wf_text_free(WfTextInput *text);
void wf_text_start(WfTextInput *text, FlutterEngine engine);
void wf_text_forget_surface(WfTextInput *text, struct wl_surface *surface);
void wf_text_attach(WfTextInput *text, struct zwp_text_input_manager_v3 *manager,
                    struct wl_seat *seat);
bool wf_text_message(WfTextInput *text, const FlutterPlatformMessage *message);
uint64_t wf_text_generation(WfTextInput *text);
void wf_text_key(WfTextInput *text, uint64_t generation, const char *characters);
