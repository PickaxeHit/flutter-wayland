#pragma once
#include "platform.h"
#include "text-input-v3.h"

typedef struct FwTextInput FwTextInput;
FwTextInput *fw_text_new(FwHost *host);
void fw_text_free(FwTextInput *text);
void fw_text_start(FwTextInput *text, FlutterEngine engine);
void fw_text_forget_surface(FwTextInput *text, struct wl_surface *surface);
void fw_text_attach(FwTextInput *text, struct zwp_text_input_manager_v3 *manager,
                    struct wl_seat *seat);
bool fw_text_message(FwTextInput *text, const FlutterPlatformMessage *message);
uint64_t fw_text_generation(FwTextInput *text);
void fw_text_key(FwTextInput *text, uint64_t generation, const char *characters);
