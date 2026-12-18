#pragma once
#include <glib.h>
#include <stdbool.h>
#include <flutter_wayland/host.h>

typedef struct FwFcitx FwFcitx;

FwFcitx *fw_fcitx_new(FwHost *host, GMainContext *context);
void fw_fcitx_start(FwFcitx *fcitx, FlutterEngine engine);
void fw_fcitx_shutdown(FwFcitx *fcitx);
void fw_fcitx_free(FwFcitx *fcitx);
bool fw_fcitx_message(FwFcitx *fcitx, const FlutterPlatformMessage *message);
