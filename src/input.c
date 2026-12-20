#include <glib.h>
#include <math.h>
#include <linux/input-event-codes.h>
#include <string.h>
#include <flutter_wayland/input.h>
#include "tablet-v2.h"

struct FwInput {
 FlutterEngine engine;
 FlutterViewId view_id;
 struct wl_surface *surf,*pointer_surface,*unmatched_pointer_surface;
 struct wl_pointer *point;
 struct wl_touch *touch;
 struct wl_seat *pen_wl_seat;
 uint32_t seat_name,seat_capabilities,tablet_name;
 struct zwp_tablet_manager_v2 *tablet_manager;
 struct zwp_tablet_seat_v2 *tablet_seat;
 double pixel_ratio,px,py;
 double axis_x,axis_y;
 int32_t axis_disc_x,axis_disc_y;
 int32_t axis_v120_x,axis_v120_y;
 uint32_t axis_source;
 bool has_axis_x,has_axis_y,has_axis_source;
 bool has_axis_disc_x,has_axis_disc_y;
 bool has_axis_v120_x,has_axis_v120_y;
 int64_t pointer_buttons;
 bool pointer_inside;
 int next_pen_id;
 struct {bool active;int32_t id;double x,y;struct wl_surface *surface;} fingers[16];
 GPtrArray *tools,*tablets;
 FwInputTrace trace;
 void *trace_data;
 FwInputSeat seat_handler;
 FwInputSerial serial_handler;
 void *seat_data;
 FwInputPointer pointer_handler;
 void *pointer_data;
 FwInputResolve resolve;
 void *resolve_data;
 FwInputSurfaceTap unmatched_tap;
 void *unmatched_tap_data;
};
static void fw_trace(FwInput *in,const char *event){
 if(in->trace)in->trace(in->trace_data,event);
}
static bool input_target(FwInput *in,struct wl_surface *surface,double *scale,FlutterViewId *view){
 if(in->resolve)return surface&&in->resolve(in->resolve_data,surface,scale,view);
 if(surface!=in->surf)return false;
 *scale=in->pixel_ratio;*view=in->view_id;
 return true;
}
static void emit_to(FwInput *in,struct wl_surface *surface,FlutterPointerPhase phase,
                    FlutterPointerDeviceKind kind,int device,double x,double y,int64_t buttons){
 double scale;FlutterViewId view;
 if(!in->engine||!input_target(in,surface,&scale,&view))return;
 FlutterPointerEvent event={.struct_size=sizeof(event),.phase=phase,
  .timestamp=FlutterEngineGetCurrentTime()/1000,.x=x*scale,.y=y*scale,
  .device=device,.device_kind=kind,.buttons=buttons,.view_id=view};
 FlutterEngineSendPointerEvent(in->engine,&event,1);
}
void fw_input_emit(FwInput *in,FlutterPointerPhase phase,FlutterPointerDeviceKind kind,
                   int device,double x,double y,int64_t buttons){
 emit_to(in,in->surf,phase,kind,device,x,y,buttons);
}
static void mouse(FwInput *in,FlutterPointerPhase phase){
 emit_to(in,in->pointer_surface,phase,kFlutterPointerDeviceKindMouse,1,in->px,in->py,in->pointer_buttons);
}
static void pointer_enter(void*d,struct wl_pointer*p,uint32_t s,struct wl_surface*surface,wl_fixed_t x,wl_fixed_t y){
 FwInput *in=d;
 double scale;FlutterViewId view;
 if(!input_target(in,surface,&scale,&view)){in->unmatched_pointer_surface=surface;return;}
 in->unmatched_pointer_surface=NULL;
 in->pointer_surface=surface;
 if(in->pointer_handler)in->pointer_handler(in->pointer_data,p,s,true);
 in->px=wl_fixed_to_double(x);in->py=wl_fixed_to_double(y);in->pointer_inside=true;mouse(in,kAdd);mouse(in,kHover);
}
static void reset_pending_axis(FwInput *in);
static void pointer_leave(void*d,struct wl_pointer*p,uint32_t s,struct wl_surface*surface){
 FwInput *in=d;
 if(surface&&surface==in->unmatched_pointer_surface)in->unmatched_pointer_surface=NULL;
 if(surface&&surface!=in->pointer_surface)return;
 if(in->pointer_inside&&in->pointer_handler)in->pointer_handler(in->pointer_data,p,s,false);
 if(in->pointer_inside){if(in->pointer_buttons){in->pointer_buttons=0;mouse(in,kCancel);}mouse(in,kRemove);}
 reset_pending_axis(in);
 in->pointer_inside=false;in->pointer_surface=NULL;
}
static void pointer_move(void*d,struct wl_pointer*p,uint32_t t,wl_fixed_t x,wl_fixed_t y){
 FwInput *in=d;(void)p;(void)t;if(!in->pointer_inside)return;
 in->px=wl_fixed_to_double(x);in->py=wl_fixed_to_double(y);mouse(in,in->pointer_buttons?kMove:kHover);
}
static void pointer_button(void*d,struct wl_pointer*p,uint32_t serial,uint32_t t,uint32_t b,uint32_t state){
 FwInput *in=d;(void)p;(void)t;
 if(!in->pointer_inside){
  if(state==WL_POINTER_BUTTON_STATE_PRESSED&&in->unmatched_pointer_surface&&in->unmatched_tap)
   in->unmatched_tap(in->unmatched_tap_data,in->unmatched_pointer_surface);
  return;
 }
 if(state==WL_POINTER_BUTTON_STATE_PRESSED&&in->serial_handler)in->serial_handler(in->seat_data,serial);
 int64_t bit;
 switch(b){
  case BTN_LEFT: bit=kFlutterPointerButtonMousePrimary;break;
  case BTN_RIGHT: bit=kFlutterPointerButtonMouseSecondary;break;
  case BTN_MIDDLE: bit=kFlutterPointerButtonMouseMiddle;break;
  case BTN_SIDE: case BTN_BACK: bit=kFlutterPointerButtonMouseBack;break;
  case BTN_EXTRA: case BTN_FORWARD: bit=kFlutterPointerButtonMouseForward;break;
  default:return;
 }
 int64_t before=in->pointer_buttons;
 if(state==WL_POINTER_BUTTON_STATE_PRESSED)in->pointer_buttons|=bit;
 else in->pointer_buttons&=~bit;
 if(before==in->pointer_buttons)return;
 mouse(in,!before?kDown:!in->pointer_buttons?kUp:kMove);
}
static const double kWheelLogicalPxPerDetent=80.0;
static void reset_pending_axis(FwInput *in){
 in->axis_x=in->axis_y=0.0;
 in->axis_disc_x=in->axis_disc_y=0;
 in->axis_v120_x=in->axis_v120_y=0;
 in->axis_source=0;
 in->has_axis_x=in->has_axis_y=in->has_axis_source=false;
 in->has_axis_disc_x=in->has_axis_disc_y=false;
 in->has_axis_v120_x=in->has_axis_v120_y=false;
}
static void emit_scroll(FwInput *in,double dx,double dy){
 if(!in->engine||!in->pointer_inside)return;
 if(dx==0.0&&dy==0.0)return;
 double scale;FlutterViewId view;
 if(!input_target(in,in->pointer_surface,&scale,&view))return;
 FlutterPointerEvent e={.struct_size=sizeof(e),.phase=in->pointer_buttons?kMove:kHover,.timestamp=FlutterEngineGetCurrentTime()/1000,
   .x=in->px*scale,.y=in->py*scale,.device=1,.device_kind=kFlutterPointerDeviceKindMouse,
   .view_id=view,.buttons=in->pointer_buttons,.signal_kind=kFlutterPointerSignalKindScroll,
   .scroll_delta_x=dx*scale,
   .scroll_delta_y=dy*scale};
 FlutterEngineSendPointerEvent(in->engine,&e,1);
}
static void pointer_axis(void*d,struct wl_pointer*p,uint32_t t,uint32_t axis,wl_fixed_t v){
 FwInput *in=d;(void)t;
 if(!in->engine||!in->pointer_inside)return;
 double val=wl_fixed_to_double(v);
 if(wl_pointer_get_version(p)<WL_POINTER_FRAME_SINCE_VERSION){
  emit_scroll(in,axis==WL_POINTER_AXIS_HORIZONTAL_SCROLL?val:0.0,axis==WL_POINTER_AXIS_VERTICAL_SCROLL?val:0.0);
  return;
 }
 if(axis==WL_POINTER_AXIS_HORIZONTAL_SCROLL){in->axis_x+=val;in->has_axis_x=true;}
 else if(axis==WL_POINTER_AXIS_VERTICAL_SCROLL){in->axis_y+=val;in->has_axis_y=true;}
}
static void pointer_frame(void*d,struct wl_pointer*p){
 FwInput *in=d;(void)p;
 if(!in->has_axis_x&&!in->has_axis_y&&!in->has_axis_v120_x&&!in->has_axis_v120_y&&!in->has_axis_disc_x&&!in->has_axis_disc_y){
  reset_pending_axis(in);
  return;
 }
 bool is_wheel=in->has_axis_source&&in->axis_source==WL_POINTER_AXIS_SOURCE_WHEEL;
 double dx=0.0,dy=0.0;
 if(in->has_axis_v120_x)dx=(in->axis_v120_x/120.0)*kWheelLogicalPxPerDetent;
 else if(in->has_axis_disc_x)dx=in->axis_disc_x*kWheelLogicalPxPerDetent;
 else if(in->has_axis_x)dx=is_wheel?in->axis_x*(kWheelLogicalPxPerDetent/15.0):in->axis_x;
 if(in->has_axis_v120_y)dy=(in->axis_v120_y/120.0)*kWheelLogicalPxPerDetent;
 else if(in->has_axis_disc_y)dy=in->axis_disc_y*kWheelLogicalPxPerDetent;
 else if(in->has_axis_y)dy=is_wheel?in->axis_y*(kWheelLogicalPxPerDetent/15.0):in->axis_y;
 emit_scroll(in,dx,dy);
 reset_pending_axis(in);
}
static void pointer_axis_source(void*d,struct wl_pointer*p,uint32_t source){
 FwInput *in=d;(void)p;
 in->axis_source=source;
 in->has_axis_source=true;
}
static void pointer_axis_stop(void*d,struct wl_pointer*p,uint32_t t,uint32_t axis){
 (void)d;(void)p;(void)t;(void)axis;
}
static void pointer_axis_discrete(void*d,struct wl_pointer*p,uint32_t axis,int32_t discrete){
 FwInput *in=d;(void)p;
 if(axis==WL_POINTER_AXIS_HORIZONTAL_SCROLL){in->axis_disc_x+=discrete;in->has_axis_disc_x=true;}
 else if(axis==WL_POINTER_AXIS_VERTICAL_SCROLL){in->axis_disc_y+=discrete;in->has_axis_disc_y=true;}
}
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
static void pointer_axis_value120(void*d,struct wl_pointer*p,uint32_t axis,int32_t value120){
 FwInput *in=d;(void)p;
 if(axis==WL_POINTER_AXIS_HORIZONTAL_SCROLL){in->axis_v120_x+=value120;in->has_axis_v120_x=true;}
 else if(axis==WL_POINTER_AXIS_VERTICAL_SCROLL){in->axis_v120_y+=value120;in->has_axis_v120_y=true;}
}
#endif
static const struct wl_pointer_listener pl={.enter=pointer_enter,.leave=pointer_leave,
 .motion=pointer_move,.button=pointer_button,.axis=pointer_axis,
 .frame=pointer_frame,.axis_source=pointer_axis_source,.axis_stop=pointer_axis_stop,
 .axis_discrete=pointer_axis_discrete
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
 ,.axis_value120=pointer_axis_value120
#endif
};
static void finger(FwInput *in,int i,FlutterPointerPhase phase){
 emit_to(in,in->fingers[i].surface,phase,kFlutterPointerDeviceKindTouch,100+i,in->fingers[i].x,in->fingers[i].y,0);
}
static void touch_down(void*d,struct wl_touch*p,uint32_t serial,uint32_t t,struct wl_surface*surface,int32_t id,wl_fixed_t x,wl_fixed_t y){
 FwInput *in=d;(void)p;(void)t;
 double scale;FlutterViewId view;
 if(!in->engine||!input_target(in,surface,&scale,&view)){
  if(surface&&in->unmatched_tap)in->unmatched_tap(in->unmatched_tap_data,surface);
  return;
 }
 if(in->serial_handler)in->serial_handler(in->seat_data,serial);
 for(int i=0;i<16;i++)if(!in->fingers[i].active){
  in->fingers[i].active=true;in->fingers[i].id=id;in->fingers[i].surface=surface;in->fingers[i].x=wl_fixed_to_double(x);in->fingers[i].y=wl_fixed_to_double(y);
  finger(in,i,kAdd);finger(in,i,kDown);break;
 }
}
static void touch_up(void*d,struct wl_touch*p,uint32_t serial,uint32_t t,int32_t id){
 FwInput *in=d;(void)p;(void)serial;(void)t;
 for(int i=0;i<16;i++)if(in->fingers[i].active&&in->fingers[i].id==id){finger(in,i,kUp);finger(in,i,kRemove);in->fingers[i].active=false;break;}
}
static void touch_move(void*d,struct wl_touch*p,uint32_t t,int32_t id,wl_fixed_t x,wl_fixed_t y){
 FwInput *in=d;(void)p;(void)t;
 for(int i=0;i<16;i++)if(in->fingers[i].active&&in->fingers[i].id==id){
  in->fingers[i].x=wl_fixed_to_double(x);in->fingers[i].y=wl_fixed_to_double(y);finger(in,i,kMove);break;}
}
static void touch_frame(void*d,struct wl_touch*p){(void)d;(void)p;}
static void touch_cancel(void*d,struct wl_touch*p){FwInput *in=d;(void)p;for(int i=0;i<16;i++)if(in->fingers[i].active){
  finger(in,i,kCancel);finger(in,i,kRemove);in->fingers[i].active=false;
}}
static const struct wl_touch_listener tl={.down=touch_down,.up=touch_up,.motion=touch_move,.frame=touch_frame,.cancel=touch_cancel};
static void release_pointer(struct wl_pointer *pointer){
 if(wl_pointer_get_version(pointer)>=WL_POINTER_RELEASE_SINCE_VERSION)wl_pointer_release(pointer);
 else wl_pointer_destroy(pointer);
}
static void release_touch(struct wl_touch *touch){
 if(wl_touch_get_version(touch)>=WL_TOUCH_RELEASE_SINCE_VERSION)wl_touch_release(touch);
 else wl_touch_destroy(touch);
}
static void seat_caps(void*d,struct wl_seat*s,uint32_t caps){
 FwInput *in=d;
 in->seat_capabilities=caps;
 if((caps&WL_SEAT_CAPABILITY_POINTER)&&!in->point){in->point=wl_seat_get_pointer(s);wl_pointer_add_listener(in->point,&pl,in);}
 if((caps&WL_SEAT_CAPABILITY_TOUCH)&&!in->touch){in->touch=wl_seat_get_touch(s);wl_touch_add_listener(in->touch,&tl,in);}
 if(!(caps&WL_SEAT_CAPABILITY_POINTER)&&in->point){pointer_leave(in,in->point,0,NULL);release_pointer(in->point);in->point=NULL;}
 if(!(caps&WL_SEAT_CAPABILITY_TOUCH)&&in->touch){touch_cancel(in,in->touch);release_touch(in->touch);in->touch=NULL;}
 if(in->seat_handler)in->seat_handler(in->seat_data,s,caps);
}
static void seat_name(void*d,struct wl_seat*s,const char *name){(void)d;(void)s;(void)name;}
static const struct wl_seat_listener slist={.capabilities=seat_caps,.name=seat_name};
typedef struct {
 FwInput *owner; struct wl_surface *surface; int id; double x,y,pressure;
 bool focused, added, down, moved, press, release, leave, pressure_changed;
 FlutterPointerDeviceKind kind;
} Pen;
static void pen_input(Pen *p,FlutterPointerPhase phase){
 FwInput *in=p->owner;
 double scale;FlutterViewId view;
 if(!in->engine||!input_target(in,p->surface,&scale,&view))return;
 FlutterPointerEvent event={.struct_size=sizeof(event),.phase=phase,
  .timestamp=FlutterEngineGetCurrentTime()/1000,
  .x=p->x*scale,.y=p->y*scale,.device=p->id,
  .device_kind=p->kind,.buttons=p->down?kFlutterPointerButtonStylusContact:0,
  .view_id=view,.pressure=p->down?p->pressure:0.0,
  .pressure_min=0.0,.pressure_max=1.0};
 FlutterEngineSendPointerEvent(in->engine,&event,1);
}
static void pen_reset(Pen *p){
 if(p->added){
  if(p->down){p->down=false;pen_input(p,kCancel);}
  pen_input(p,kRemove);
 }
 p->added=p->focused=p->down=p->moved=p->press=p->release=p->leave=p->pressure_changed=false;
  p->pressure=0.0;p->surface=NULL;
}
static void pen_type(void *d,struct zwp_tablet_tool_v2 *t,uint32_t a){
 (void)t;Pen *p=d;
 p->kind=a==ZWP_TABLET_TOOL_V2_TYPE_ERASER?kFlutterPointerDeviceKindInvertedStylus:kFlutterPointerDeviceKindStylus;
}
static void pen_in(void *d,struct zwp_tablet_tool_v2 *t,uint32_t serial,struct zwp_tablet_v2 *tab,struct wl_surface *s){
 (void)t;(void)serial;(void)tab;Pen *p=d;FwInput *in=p->owner;pen_reset(p);
 double scale;FlutterViewId view;
 p->surface=s;p->focused=input_target(in,s,&scale,&view);
}
static void pen_out(void *d,struct zwp_tablet_tool_v2 *t){(void)t;((Pen*)d)->leave=true;}
static void pen_down(void *d,struct zwp_tablet_tool_v2 *t,uint32_t s){(void)t;(void)s;((Pen*)d)->press=true;}
static void pen_up(void *d,struct zwp_tablet_tool_v2 *t){(void)t;((Pen*)d)->release=true;}
static void pen_motion(void *d,struct zwp_tablet_tool_v2 *t,wl_fixed_t x,wl_fixed_t y){
 (void)t;Pen *p=d;p->x=wl_fixed_to_double(x);p->y=wl_fixed_to_double(y);p->moved=true;
}
static void pen_frame(void *d,struct zwp_tablet_tool_v2 *t,uint32_t time){
 (void)t;(void)time;Pen *p=d;FwInput *in=p->owner;
 if(p->focused&&in->engine){
  if(!p->added&&p->moved){
   p->added=true;pen_input(p,kAdd);pen_input(p,kHover);
   fw_trace(in,"stylus entered");
  }
  if(p->added){
   if(p->press&&!p->down){
    p->down=true;pen_input(p,kDown);
    fw_trace(in,"stylus down");
   }else if((p->moved||(p->down&&p->pressure_changed))&&!p->release){pen_input(p,p->down?kMove:kHover);}
   if(p->release&&p->down){p->down=false;pen_input(p,kUp);}
  }
 }else if(p->press&&p->surface&&in->unmatched_tap){
  in->unmatched_tap(in->unmatched_tap_data,p->surface);
 }
 if(p->leave)pen_reset(p);
 p->moved=p->press=p->release=p->pressure_changed=false;
}
static void pen_pressure(void *d,struct zwp_tablet_tool_v2 *t,uint32_t value){
 (void)t;Pen *p=d;
 p->pressure=MIN(value,65535u)/65535.0;
 p->pressure_changed=true;
}
static void pen_two(void*d,struct zwp_tablet_tool_v2*t,uint32_t a,uint32_t b){(void)d;(void)t;(void)a;(void)b;}
static void pen_u(void*d,struct zwp_tablet_tool_v2*t,uint32_t a){(void)d;(void)t;(void)a;}
static void pen_done(void*d,struct zwp_tablet_tool_v2*t){(void)d;(void)t;}
static void pen_rm(void*d,struct zwp_tablet_tool_v2*t){Pen *p=d;pen_reset(p);g_ptr_array_remove_fast(p->owner->tools,t);zwp_tablet_tool_v2_destroy(t);g_free(p);}
static void pen_tilt(void*d,struct zwp_tablet_tool_v2*t,wl_fixed_t a,wl_fixed_t b){(void)d;(void)t;(void)a;(void)b;}
static void pen_fixed(void*d,struct zwp_tablet_tool_v2*t,wl_fixed_t a){(void)d;(void)t;(void)a;}
static void pen_slider(void*d,struct zwp_tablet_tool_v2*t,int32_t a){(void)d;(void)t;(void)a;}
static void pen_wheel(void*d,struct zwp_tablet_tool_v2*t,wl_fixed_t a,int32_t b){(void)d;(void)t;(void)a;(void)b;}
static void pen_button(void*d,struct zwp_tablet_tool_v2*t,uint32_t a,uint32_t b,uint32_t c){(void)d;(void)t;(void)a;(void)b;(void)c;}
static const struct zwp_tablet_tool_v2_listener pen_listener={
 .type=pen_type,.hardware_serial=pen_two,.hardware_id_wacom=pen_two,.capability=pen_u,
 .done=pen_done,.removed=pen_rm,.proximity_in=pen_in,.proximity_out=pen_out,
 .down=pen_down,.up=pen_up,.motion=pen_motion,.pressure=pen_pressure,.distance=pen_u,
 .tilt=pen_tilt,.rotation=pen_fixed,.slider=pen_slider,.wheel=pen_wheel,.button=pen_button,.frame=pen_frame
};
static void pen_new(void*d,struct zwp_tablet_seat_v2*s,struct zwp_tablet_tool_v2*t){
 (void)s;FwInput *in=d;Pen *p=g_new0(Pen,1);p->owner=in;p->id=in->next_pen_id++;p->kind=kFlutterPointerDeviceKindStylus;
 zwp_tablet_tool_v2_add_listener(t,&pen_listener,p);g_ptr_array_add(in->tools,t);
 fw_trace(in,"tool announced");
}
static void tab_string(void*d,struct zwp_tablet_v2*t,const char *a){(void)d;(void)t;(void)a;}
static void tab_id(void*d,struct zwp_tablet_v2*t,uint32_t a,uint32_t b){(void)d;(void)t;(void)a;(void)b;}
static void tab_done(void*d,struct zwp_tablet_v2*t){(void)d;(void)t;}
static void tab_rm(void*d,struct zwp_tablet_v2*t){FwInput *in=d;g_ptr_array_remove_fast(in->tablets,t);zwp_tablet_v2_destroy(t);}
static const struct zwp_tablet_v2_listener tab_listener={
 .name=tab_string,.id=tab_id,.path=tab_string,.done=tab_done,.removed=tab_rm
};
static void tab_new(void*d,struct zwp_tablet_seat_v2*s,struct zwp_tablet_v2*t){
 (void)s;FwInput *in=d;zwp_tablet_v2_add_listener(t,&tab_listener,in);g_ptr_array_add(in->tablets,t);
 fw_trace(in,"device announced");
}
static void tab_pad(void*d,struct zwp_tablet_seat_v2*s,struct zwp_tablet_pad_v2*p){
 (void)d;(void)s;zwp_tablet_pad_v2_destroy(p);
}
static const struct zwp_tablet_seat_v2_listener tab_seat_listener={
 .tablet_added=tab_new,.tool_added=pen_new,.pad_added=tab_pad
};
static void tablet_attach(FwInput *in){
 if(in->tablet_manager&&in->pen_wl_seat&&!in->tablet_seat){
  in->tablet_seat=zwp_tablet_manager_v2_get_tablet_seat(in->tablet_manager,in->pen_wl_seat);
  zwp_tablet_seat_v2_add_listener(in->tablet_seat,&tab_seat_listener,in);
  fw_trace(in,"tablet-v2 bound");
 }
}


FwInput *fw_input_new(void){
 FwInput *in=g_new0(FwInput,1);
 in->pixel_ratio=1;in->next_pen_id=2000;
 in->tools=g_ptr_array_new();in->tablets=g_ptr_array_new();
 return in;
}
void fw_input_set_trace(FwInput *in,FwInputTrace trace,void *userdata){
 in->trace=trace;in->trace_data=userdata;
}
void fw_input_set_seat_handlers(FwInput *in,FwInputSeat seat,FwInputSerial serial,void *userdata){
 in->seat_handler=seat;in->serial_handler=serial;in->seat_data=userdata;
 if(seat&&in->pen_wl_seat)seat(userdata,in->pen_wl_seat,in->seat_capabilities);
}
void fw_input_set_pointer_handler(FwInput *in,FwInputPointer pointer,void *userdata){
 in->pointer_handler=pointer;in->pointer_data=userdata;
}
void fw_input_set_target(FwInput *in,struct wl_surface *s,FlutterEngine e,double scale,FlutterViewId view){
 in->surf=s;in->engine=e;in->pixel_ratio=isfinite(scale)&&scale>0?scale:1;in->view_id=view;
}
void fw_input_set_resolver(FwInput *in,FwInputResolve resolve,void *userdata){
 in->resolve=resolve;in->resolve_data=userdata;
}
void fw_input_set_unmatched_tap_handler(FwInput *in,FwInputSurfaceTap handler,void *userdata){
 in->unmatched_tap=handler;in->unmatched_tap_data=userdata;
}
struct wl_surface *fw_input_pointer_surface(FwInput *in){return in->pointer_surface;}
void fw_input_forget_surface(FwInput *in,struct wl_surface *surface){
 if(in->pointer_surface==surface)pointer_leave(in,in->point,0,surface);
 for(int i=0;i<16;i++)if(in->fingers[i].active&&in->fingers[i].surface==surface){
  finger(in,i,kCancel);finger(in,i,kRemove);in->fingers[i].active=false;
 }
 for(guint i=0;i<in->tools->len;i++){
  Pen *pen=zwp_tablet_tool_v2_get_user_data(g_ptr_array_index(in->tools,i));
  if(pen->surface==surface)pen_reset(pen);
 }
}
bool fw_input_bind_global(FwInput *in,struct wl_registry *r,uint32_t n,const char *name,uint32_t version){
 if(version==0)return false;
 if(!strcmp(name,wl_seat_interface.name)){
  if(!in->pen_wl_seat){
   in->seat_name=n;
   in->pen_wl_seat=wl_registry_bind(r,n,&wl_seat_interface,MIN(version,8));
   wl_seat_add_listener(in->pen_wl_seat,&slist,in);tablet_attach(in);
  }
  return true;
 }
 if(!strcmp(name,zwp_tablet_manager_v2_interface.name)){
  if(!in->tablet_manager){
   in->tablet_name=n;
   in->tablet_manager=wl_registry_bind(r,n,&zwp_tablet_manager_v2_interface,1);tablet_attach(in);
  }
  return true;
 }
 return false;
}
static void detach_tablet(FwInput *in){
 while(in->tools->len){
  struct zwp_tablet_tool_v2 *t=g_ptr_array_index(in->tools,in->tools->len-1);
  pen_rm(zwp_tablet_tool_v2_get_user_data(t),t);
 }
 while(in->tablets->len)tab_rm(in,g_ptr_array_index(in->tablets,in->tablets->len-1));
 if(in->tablet_seat)zwp_tablet_seat_v2_destroy(in->tablet_seat);
 in->tablet_seat=NULL;
}
void fw_input_remove_global(FwInput *in,uint32_t name){
 if(in->pen_wl_seat&&name==in->seat_name){
  seat_caps(in,NULL,0);
  detach_tablet(in);
  wl_seat_destroy(in->pen_wl_seat);
  in->pen_wl_seat=NULL;
 }
 if(in->tablet_manager&&name==in->tablet_name){
  detach_tablet(in);
  zwp_tablet_manager_v2_destroy(in->tablet_manager);
  in->tablet_manager=NULL;
 }
}
void fw_input_free(FwInput *in){
 if(!in)return;
 detach_tablet(in);
 g_ptr_array_free(in->tools,TRUE);g_ptr_array_free(in->tablets,TRUE);
 if(in->tablet_manager)zwp_tablet_manager_v2_destroy(in->tablet_manager);
 if(in->point)release_pointer(in->point);
 if(in->touch)release_touch(in->touch);
 if(in->pen_wl_seat)wl_seat_destroy(in->pen_wl_seat);
 g_free(in);
}
