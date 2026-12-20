#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>
#include "embedder.h"
typedef struct FwInput FwInput;
typedef void (*FwInputTrace)(void *userdata,const char *event);
typedef void (*FwInputSeat)(void *userdata,struct wl_seat *seat,uint32_t capabilities);
typedef void (*FwInputSerial)(void *userdata,uint32_t serial);
typedef void (*FwInputPointer)(void *userdata,struct wl_pointer *pointer,uint32_t serial,bool entered);
typedef bool (*FwInputResolve)(void *userdata,struct wl_surface *surface,double *scale,FlutterViewId *view);
typedef void (*FwInputSurfaceTap)(void *userdata,struct wl_surface *surface);
/* Use from the Wayland/Flutter platform thread. The caller owns the surface,
 * registry, and engine. Free the bridge before destroying those handles. */
FwInput *fw_input_new(void);
void fw_input_free(FwInput *in);
void fw_input_set_target(FwInput *in,struct wl_surface *surface,
                         FlutterEngine engine,double scale,FlutterViewId view);
void fw_input_set_trace(FwInput *in,FwInputTrace trace,void *userdata);
void fw_input_set_seat_handlers(FwInput *in,FwInputSeat seat,FwInputSerial serial,void *userdata);
void fw_input_set_pointer_handler(FwInput *in,FwInputPointer pointer,void *userdata);
/* Optional surface routing for hosts with several views on the same seat. */
void fw_input_set_resolver(FwInput *in,FwInputResolve resolve,void *userdata);
void fw_input_set_unmatched_tap_handler(FwInput *in,FwInputSurfaceTap handler,void *userdata);
void fw_input_forget_surface(FwInput *in,struct wl_surface *surface);
struct wl_surface *fw_input_pointer_surface(FwInput *in);
bool fw_input_bind_global(FwInput *in,struct wl_registry *registry,uint32_t name,
                          const char *interface,uint32_t version);
void fw_input_remove_global(FwInput *in,uint32_t name);
/* Host-provided logical coordinates, useful for input replay and tests. */
void fw_input_emit(FwInput *in,FlutterPointerPhase phase,FlutterPointerDeviceKind kind,
                   int device,double x,double y,int64_t buttons);
