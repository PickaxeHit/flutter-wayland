#pragma once

#include "wayland_flutter_host.h"

typedef struct WfEgl WfEgl;
typedef struct WfEglWindow WfEglWindow;

WfEgl *wf_egl_create(struct wl_display *display, const WfHostConfig *config);
void wf_egl_destroy(WfEgl *egl);
WfEglWindow *wf_egl_window_create(WfEgl *egl, struct wl_surface *surface, int width, int height);
void wf_egl_window_resize(WfEglWindow *window, int width, int height);
void wf_egl_window_destroy(WfEglWindow *window);
FlutterRendererConfig wf_egl_renderer(void);
bool wf_egl_create_store(WfEgl *egl, const FlutterBackingStoreConfig *config, FlutterBackingStore *store);
bool wf_egl_collect_store(WfEgl *egl, const FlutterBackingStore *store);
bool wf_egl_present(WfEglWindow *window, int width, int height, const FlutterPresentViewInfo *info);

/* Engine renderer callbacks receive WfHost as their user data. */
WfEgl *wf_host_egl(WfHost *host);
