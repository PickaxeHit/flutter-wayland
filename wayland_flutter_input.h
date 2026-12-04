#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>
#include "embedder.h"
typedef struct WfInput WfInput;
typedef void (*WfInputTrace)(void *userdata,const char *event);
/* Use from the Wayland/Flutter platform thread. The caller owns the surface,
 * registry, and engine. Free the bridge before destroying those handles. */
WfInput *wf_input_new(void);
void wf_input_free(WfInput *in);
void wf_input_set_target(WfInput *in,struct wl_surface *surface,
                         FlutterEngine engine,double scale,FlutterViewId view);
void wf_input_set_trace(WfInput *in,WfInputTrace trace,void *userdata);
bool wf_input_bind_global(WfInput *in,struct wl_registry *registry,uint32_t name,
                          const char *interface,uint32_t version);
/* Host-provided logical coordinates, useful for input replay and tests. */
void wf_input_emit(WfInput *in,FlutterPointerPhase phase,FlutterPointerDeviceKind kind,
                   int device,double x,double y,int64_t buttons);
