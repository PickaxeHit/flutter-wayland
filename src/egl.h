#pragma once

#include <flutter_wayland/host.h>

typedef struct FwEgl FwEgl;
typedef struct FwEglWindow FwEglWindow;

FwEgl *fw_egl_create(struct wl_display *display, const FwHostConfig *config);
void fw_egl_destroy(FwEgl *egl);
FwEglWindow *fw_egl_window_create(FwEgl *egl, struct wl_surface *surface, int width, int height);
void fw_egl_window_resize(FwEglWindow *window, int width, int height);
void fw_egl_window_destroy(FwEglWindow *window);
FlutterRendererConfig fw_egl_renderer(void);
bool fw_egl_create_store(FwEgl *egl, const FlutterBackingStoreConfig *config, FlutterBackingStore *store);
bool fw_egl_collect_store(FwEgl *egl, const FlutterBackingStore *store);
bool fw_egl_present(FwEglWindow *window, int width, int height, const FlutterPresentViewInfo *info);

/* Engine renderer callbacks receive FwHost as their user data. */
FwEgl *fw_host_egl(FwHost *host);
