#include <glib.h>
#include <math.h>
#include <linux/input-event-codes.h>
#include <string.h>
#include "wayland_flutter_input.h"
#include "tablet-v2.h"

struct WfInput {
 FlutterEngine engine;
 FlutterViewId view_id;
 struct wl_surface *surf;
 struct wl_pointer *point;
 struct wl_touch *touch;
 struct wl_seat *pen_wl_seat;
 struct zwp_tablet_manager_v2 *tablet_manager;
 struct zwp_tablet_seat_v2 *tablet_seat;
 double pixel_ratio,px,py;
 int64_t pointer_buttons;
 bool pointer_inside;
 int next_pen_id;
 struct {bool active;int32_t id;double x,y;} fingers[16];
 GPtrArray *tools,*tablets;
 WfInputTrace trace;
 void *trace_data;
};
static void wf_trace(WfInput *in,const char *event){
 if(in->trace)in->trace(in->trace_data,event);
}
void wf_input_emit(WfInput *in,FlutterPointerPhase phase, FlutterPointerDeviceKind kind,
                        int device,double x,double y,int64_t buttons){
 if(!in->engine)return;
 FlutterPointerEvent event={.struct_size=sizeof(event),.phase=phase,
  .timestamp=FlutterEngineGetCurrentTime()/1000,.x=x*in->pixel_ratio,.y=y*in->pixel_ratio,
  .device=device,.device_kind=kind,.buttons=buttons,.view_id=in->view_id};
 FlutterEngineSendPointerEvent(in->engine,&event,1);
}
static void mouse(WfInput *in,FlutterPointerPhase phase){wf_input_emit(in,phase,kFlutterPointerDeviceKindMouse,1,in->px,in->py,in->pointer_buttons);}
static void pointer_enter(void*d,struct wl_pointer*p,uint32_t s,struct wl_surface*surface,wl_fixed_t x,wl_fixed_t y){
 WfInput *in=d;(void)p;(void)s;
 if(surface!=in->surf)return;
 in->px=wl_fixed_to_double(x);in->py=wl_fixed_to_double(y);in->pointer_inside=true;mouse(in,kAdd);mouse(in,kHover);
}
static void pointer_leave(void*d,struct wl_pointer*p,uint32_t s,struct wl_surface*surface){
 WfInput *in=d;(void)p;(void)s;(void)surface;
 if(in->pointer_inside){if(in->pointer_buttons){in->pointer_buttons=0;mouse(in,kCancel);}mouse(in,kRemove);}
 in->pointer_inside=false;
}
static void pointer_move(void*d,struct wl_pointer*p,uint32_t t,wl_fixed_t x,wl_fixed_t y){
 WfInput *in=d;(void)p;(void)t;if(!in->pointer_inside)return;
 in->px=wl_fixed_to_double(x);in->py=wl_fixed_to_double(y);mouse(in,in->pointer_buttons?kMove:kHover);
}
static void pointer_button(void*d,struct wl_pointer*p,uint32_t serial,uint32_t t,uint32_t b,uint32_t state){
 WfInput *in=d;(void)p;(void)serial;(void)t;
 if(!in->pointer_inside)return;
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
static void pointer_axis(void*d,struct wl_pointer*p,uint32_t t,uint32_t axis,wl_fixed_t v){
 WfInput *in=d;(void)p;(void)t;
 if(!in->engine||!in->pointer_inside)return;
 double val=wl_fixed_to_double(v)*in->pixel_ratio;
 FlutterPointerEvent e={.struct_size=sizeof(e),.phase=in->pointer_buttons?kMove:kHover,.timestamp=FlutterEngineGetCurrentTime()/1000,
   .x=in->px*in->pixel_ratio,.y=in->py*in->pixel_ratio,.device=1,.device_kind=kFlutterPointerDeviceKindMouse,
   .view_id=in->view_id,.buttons=in->pointer_buttons,.signal_kind=kFlutterPointerSignalKindScroll,
   .scroll_delta_x=axis==WL_POINTER_AXIS_HORIZONTAL_SCROLL?val:0,
   .scroll_delta_y=axis==WL_POINTER_AXIS_VERTICAL_SCROLL?val:0};
 FlutterEngineSendPointerEvent(in->engine,&e,1);
}
static const struct wl_pointer_listener pl={.enter=pointer_enter,.leave=pointer_leave,
 .motion=pointer_move,.button=pointer_button,.axis=pointer_axis};
static void finger(WfInput *in,int i,FlutterPointerPhase phase){
 wf_input_emit(in,phase,kFlutterPointerDeviceKindTouch,100+i,in->fingers[i].x,in->fingers[i].y,0);
}
static void touch_down(void*d,struct wl_touch*p,uint32_t serial,uint32_t t,struct wl_surface*surface,int32_t id,wl_fixed_t x,wl_fixed_t y){
 WfInput *in=d;(void)p;(void)serial;(void)t;
 if(!in->engine||surface!=in->surf)return;
 for(int i=0;i<16;i++)if(!in->fingers[i].active){
  in->fingers[i].active=true;in->fingers[i].id=id;in->fingers[i].x=wl_fixed_to_double(x);in->fingers[i].y=wl_fixed_to_double(y);
  finger(in,i,kAdd);finger(in,i,kDown);break;
 }
}
static void touch_up(void*d,struct wl_touch*p,uint32_t serial,uint32_t t,int32_t id){
 WfInput *in=d;(void)p;(void)serial;(void)t;
 for(int i=0;i<16;i++)if(in->fingers[i].active&&in->fingers[i].id==id){finger(in,i,kUp);finger(in,i,kRemove);in->fingers[i].active=false;break;}
}
static void touch_move(void*d,struct wl_touch*p,uint32_t t,int32_t id,wl_fixed_t x,wl_fixed_t y){
 WfInput *in=d;(void)p;(void)t;
 for(int i=0;i<16;i++)if(in->fingers[i].active&&in->fingers[i].id==id){
  in->fingers[i].x=wl_fixed_to_double(x);in->fingers[i].y=wl_fixed_to_double(y);finger(in,i,kMove);break;}
}
static void touch_frame(void*d,struct wl_touch*p){(void)d;(void)p;}
static void touch_cancel(void*d,struct wl_touch*p){WfInput *in=d;(void)p;for(int i=0;i<16;i++)if(in->fingers[i].active){
  finger(in,i,kCancel);finger(in,i,kRemove);in->fingers[i].active=false;
}}
static const struct wl_touch_listener tl={.down=touch_down,.up=touch_up,.motion=touch_move,.frame=touch_frame,.cancel=touch_cancel};
static void seat_caps(void*d,struct wl_seat*s,uint32_t caps){
 WfInput *in=d;
 if((caps&WL_SEAT_CAPABILITY_POINTER)&&!in->point){in->point=wl_seat_get_pointer(s);wl_pointer_add_listener(in->point,&pl,in);}
 if((caps&WL_SEAT_CAPABILITY_TOUCH)&&!in->touch){in->touch=wl_seat_get_touch(s);wl_touch_add_listener(in->touch,&tl,in);}
 if(!(caps&WL_SEAT_CAPABILITY_POINTER)&&in->point){pointer_leave(in,in->point,0,in->surf);wl_pointer_destroy(in->point);in->point=NULL;}
 if(!(caps&WL_SEAT_CAPABILITY_TOUCH)&&in->touch){touch_cancel(in,in->touch);wl_touch_destroy(in->touch);in->touch=NULL;}
}
static const struct wl_seat_listener slist={.capabilities=seat_caps};
typedef struct {
 WfInput *owner; int id; double x,y,pressure;
 bool focused, added, down, moved, press, release, leave, pressure_changed;
 FlutterPointerDeviceKind kind;
} Pen;
static void pen_input(Pen *p,FlutterPointerPhase phase){
 WfInput *in=p->owner;
 if(!in->engine)return;
 FlutterPointerEvent event={.struct_size=sizeof(event),.phase=phase,
  .timestamp=FlutterEngineGetCurrentTime()/1000,
  .x=p->x*in->pixel_ratio,.y=p->y*in->pixel_ratio,.device=p->id,
  .device_kind=p->kind,.buttons=p->down?kFlutterPointerButtonStylusContact:0,
  .view_id=in->view_id,.pressure=p->down?p->pressure:0.0,
  .pressure_min=0.0,.pressure_max=1.0};
 FlutterEngineSendPointerEvent(in->engine,&event,1);
}
static void pen_reset(Pen *p){
 if(p->added){
  if(p->down){p->down=false;pen_input(p,kCancel);}
  pen_input(p,kRemove);
 }
 p->added=p->focused=p->down=p->moved=p->press=p->release=p->leave=p->pressure_changed=false;
  p->pressure=0.0;
}
static void pen_type(void *d,struct zwp_tablet_tool_v2 *t,uint32_t a){
 (void)t;Pen *p=d;
 p->kind=a==ZWP_TABLET_TOOL_V2_TYPE_ERASER?kFlutterPointerDeviceKindInvertedStylus:kFlutterPointerDeviceKindStylus;
}
static void pen_in(void *d,struct zwp_tablet_tool_v2 *t,uint32_t serial,struct zwp_tablet_v2 *tab,struct wl_surface *s){
 (void)t;(void)serial;(void)tab;Pen *p=d;WfInput *in=p->owner;pen_reset(p);p->focused=s==in->surf;
}
static void pen_out(void *d,struct zwp_tablet_tool_v2 *t){(void)t;((Pen*)d)->leave=true;}
static void pen_down(void *d,struct zwp_tablet_tool_v2 *t,uint32_t s){(void)t;(void)s;((Pen*)d)->press=true;}
static void pen_up(void *d,struct zwp_tablet_tool_v2 *t){(void)t;((Pen*)d)->release=true;}
static void pen_motion(void *d,struct zwp_tablet_tool_v2 *t,wl_fixed_t x,wl_fixed_t y){
 (void)t;Pen *p=d;p->x=wl_fixed_to_double(x);p->y=wl_fixed_to_double(y);p->moved=true;
}
static void pen_frame(void *d,struct zwp_tablet_tool_v2 *t,uint32_t time){
 (void)t;(void)time;Pen *p=d;WfInput *in=p->owner;
 if(p->focused&&in->engine){
  if(!p->added&&p->moved){
   p->added=true;pen_input(p,kAdd);pen_input(p,kHover);
   wf_trace(in,"stylus entered");
  }
  if(p->added){
   if(p->press&&!p->down){
    p->down=true;pen_input(p,kDown);
    wf_trace(in,"stylus down");
   }else if((p->moved||(p->down&&p->pressure_changed))&&!p->release){pen_input(p,p->down?kMove:kHover);}
   if(p->release&&p->down){p->down=false;pen_input(p,kUp);}
  }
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
 (void)s;WfInput *in=d;Pen *p=g_new0(Pen,1);p->owner=in;p->id=in->next_pen_id++;p->kind=kFlutterPointerDeviceKindStylus;
 zwp_tablet_tool_v2_add_listener(t,&pen_listener,p);g_ptr_array_add(in->tools,t);
 wf_trace(in,"tool announced");
}
static void tab_string(void*d,struct zwp_tablet_v2*t,const char *a){(void)d;(void)t;(void)a;}
static void tab_id(void*d,struct zwp_tablet_v2*t,uint32_t a,uint32_t b){(void)d;(void)t;(void)a;(void)b;}
static void tab_done(void*d,struct zwp_tablet_v2*t){(void)d;(void)t;}
static void tab_rm(void*d,struct zwp_tablet_v2*t){WfInput *in=d;g_ptr_array_remove_fast(in->tablets,t);zwp_tablet_v2_destroy(t);}
static const struct zwp_tablet_v2_listener tab_listener={
 .name=tab_string,.id=tab_id,.path=tab_string,.done=tab_done,.removed=tab_rm
};
static void tab_new(void*d,struct zwp_tablet_seat_v2*s,struct zwp_tablet_v2*t){
 (void)s;WfInput *in=d;zwp_tablet_v2_add_listener(t,&tab_listener,in);g_ptr_array_add(in->tablets,t);
 wf_trace(in,"device announced");
}
static void tab_pad(void*d,struct zwp_tablet_seat_v2*s,struct zwp_tablet_pad_v2*p){
 (void)d;(void)s;zwp_tablet_pad_v2_destroy(p);
}
static const struct zwp_tablet_seat_v2_listener tab_seat_listener={
 .tablet_added=tab_new,.tool_added=pen_new,.pad_added=tab_pad
};
static void tablet_attach(WfInput *in){
 if(in->tablet_manager&&in->pen_wl_seat&&!in->tablet_seat){
  in->tablet_seat=zwp_tablet_manager_v2_get_tablet_seat(in->tablet_manager,in->pen_wl_seat);
  zwp_tablet_seat_v2_add_listener(in->tablet_seat,&tab_seat_listener,in);
  wf_trace(in,"tablet-v2 bound");
 }
}


WfInput *wf_input_new(void){
 WfInput *in=g_new0(WfInput,1);
 in->pixel_ratio=1;in->next_pen_id=2000;
 in->tools=g_ptr_array_new();in->tablets=g_ptr_array_new();
 return in;
}
void wf_input_set_trace(WfInput *in,WfInputTrace trace,void *userdata){
 in->trace=trace;in->trace_data=userdata;
}
void wf_input_set_target(WfInput *in,struct wl_surface *s,FlutterEngine e,double scale,FlutterViewId view){
 in->surf=s;in->engine=e;in->pixel_ratio=isfinite(scale)&&scale>0?scale:1;in->view_id=view;
}
bool wf_input_bind_global(WfInput *in,struct wl_registry *r,uint32_t n,const char *name,uint32_t version){
 if(version==0)return false;
 if(!strcmp(name,wl_seat_interface.name)){
  if(!in->pen_wl_seat){
   in->pen_wl_seat=wl_registry_bind(r,n,&wl_seat_interface,1);
   wl_seat_add_listener(in->pen_wl_seat,&slist,in);tablet_attach(in);
  }
  return true;
 }
 if(!strcmp(name,zwp_tablet_manager_v2_interface.name)){
  if(!in->tablet_manager){
   in->tablet_manager=wl_registry_bind(r,n,&zwp_tablet_manager_v2_interface,1);tablet_attach(in);
  }
  return true;
 }
 return false;
}
void wf_input_free(WfInput *in){
 if(!in)return;
 while(in->tools->len){
  struct zwp_tablet_tool_v2 *t=g_ptr_array_index(in->tools,in->tools->len-1);
  pen_rm(zwp_tablet_tool_v2_get_user_data(t),t);
 }
 while(in->tablets->len)tab_rm(in,g_ptr_array_index(in->tablets,in->tablets->len-1));
 g_ptr_array_free(in->tools,TRUE);g_ptr_array_free(in->tablets,TRUE);
 if(in->tablet_seat)zwp_tablet_seat_v2_destroy(in->tablet_seat);
 if(in->tablet_manager)zwp_tablet_manager_v2_destroy(in->tablet_manager);
 if(in->point)wl_pointer_destroy(in->point);
 if(in->touch)wl_touch_destroy(in->touch);
 if(in->pen_wl_seat)wl_seat_destroy(in->pen_wl_seat);
 g_free(in);
}
