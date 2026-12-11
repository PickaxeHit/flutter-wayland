#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>
#include "embedder.h"
typedef struct WfInput WfInput;
typedef void (*WfInputTrace)(void *userdata,const char *event);
typedef void (*WfInputSeat)(void *userdata,struct wl_seat *seat,uint32_t capabilities);
typedef void (*WfInputSerial)(void *userdata,uint32_t serial);
typedef void (*WfInputPointer)(void *userdata,struct wl_pointer *pointer,uint32_t serial,bool entered);
typedef bool (*WfInputResolve)(void *userdata,struct wl_surface *surface,double *scale,FlutterViewId *view);
/* Use from the Wayland/Flutter platform thread. The caller owns the surface,
 * registry, and engine. Free the bridge before destroying those handles. */
WfInput *wf_input_new(void);
void wf_input_free(WfInput *in);
void wf_input_set_target(WfInput *in,struct wl_surface *surface,
                         FlutterEngine engine,double scale,FlutterViewId view);
void wf_input_set_trace(WfInput *in,WfInputTrace trace,void *userdata);
void wf_input_set_seat_handlers(WfInput *in,WfInputSeat seat,WfInputSerial serial,void *userdata);
void wf_input_set_pointer_handler(WfInput *in,WfInputPointer pointer,void *userdata);
/* Optional surface routing for hosts with several views on the same seat. */
void wf_input_set_resolver(WfInput *in,WfInputResolve resolve,void *userdata);
void wf_input_forget_surface(WfInput *in,struct wl_surface *surface);
struct wl_surface *wf_input_pointer_surface(WfInput *in);
bool wf_input_bind_global(WfInput *in,struct wl_registry *registry,uint32_t name,
                          const char *interface,uint32_t version);
void wf_input_remove_global(WfInput *in,uint32_t name);
/* Host-provided logical coordinates, useful for input replay and tests. */
void wf_input_emit(WfInput *in,FlutterPointerPhase phase,FlutterPointerDeviceKind kind,
                   int device,double x,double y,int64_t buttons);
