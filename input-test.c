#include <assert.h>
#include "wayland_flutter_input.c"
static FlutterPointerEvent events[128];
static unsigned count;
uint64_t FlutterEngineGetCurrentTime(void){return 123000;}
FlutterEngineResult FlutterEngineSendPointerEvent(FlutterEngine e,const FlutterPointerEvent *v,size_t n){
 assert(e==(FlutterEngine)(uintptr_t)3&&n==1&&count<128);
 events[count++]=*v;return kSuccess;
}
static bool route(void *data,struct wl_surface *surface,double *scale,FlutterViewId *view){
 struct wl_surface **surfaces=data;
 for(int i=0;i<2;i++)if(surface==surfaces[i]){
  *scale=i?1.5:2.75;
  *view=7+i;
  return true;
 }
 return false;
}
int main(void){
 WfInput *h=wf_input_new();
 struct wl_surface *surf=(void*)(uintptr_t)2;
 wf_input_set_target(h,surf,(FlutterEngine)(uintptr_t)3,2.75,7);
 Pen p={.owner=h,.id=2000,.kind=kFlutterPointerDeviceKindStylus};
 pen_in(&p,NULL,0,NULL,surf);
 pen_motion(&p,NULL,wl_fixed_from_int(8),wl_fixed_from_int(4));
 pen_frame(&p,NULL,0);
 assert(count>=2&&events[0].phase==kAdd&&events[count-1].phase==kHover);
 assert(events[0].x==22&&events[0].y==11&&events[0].view_id==7);
 pen_down(&p,NULL,0);pen_pressure(&p,NULL,32768);pen_frame(&p,NULL,0);
 assert(events[count-1].phase==kDown&&events[count-1].buttons==kFlutterPointerButtonStylusContact);
 assert(fabs(events[count-1].pressure-32768.0/65535.0)<1e-6&&events[count-1].pressure_max==1.0);
 pen_pressure(&p,NULL,65535);pen_frame(&p,NULL,0);
 assert(events[count-1].phase==kMove&&events[count-1].pressure==1.0);
 pen_motion(&p,NULL,wl_fixed_from_int(14),wl_fixed_from_int(4));pen_frame(&p,NULL,0);
 assert(events[count-1].phase==kMove&&events[count-1].x==38.5);
 pen_up(&p,NULL);pen_frame(&p,NULL,0);
 assert(events[count-1].phase==kUp&&events[count-1].buttons==0&&events[count-1].pressure==0);
 pen_out(&p,NULL);pen_frame(&p,NULL,0);
 assert(events[count-1].phase==kRemove&&events[count-1].device_kind==kFlutterPointerDeviceKindStylus);
 unsigned n=count;
 pen_in(&p,NULL,0,NULL,(void*)(uintptr_t)4);
 pen_motion(&p,NULL,wl_fixed_from_int(3),wl_fixed_from_int(3));pen_frame(&p,NULL,0);
 assert(count==n);
 count=0;
 pointer_enter(h,NULL,0,surf,wl_fixed_from_int(8),wl_fixed_from_int(4));
 assert(count==2&&events[0].phase==kAdd&&events[1].phase==kHover);
 pointer_button(h,NULL,0,0,BTN_RIGHT,WL_POINTER_BUTTON_STATE_PRESSED);
 assert(events[count-1].phase==kDown&&events[count-1].buttons==kFlutterPointerButtonMouseSecondary);
 pointer_button(h,NULL,0,0,BTN_LEFT,WL_POINTER_BUTTON_STATE_PRESSED);
 assert(events[count-1].phase==kMove&&events[count-1].buttons==3);
 pointer_button(h,NULL,0,0,BTN_RIGHT,WL_POINTER_BUTTON_STATE_RELEASED);
 assert(events[count-1].phase==kMove&&events[count-1].buttons==1);
 pointer_move(h,NULL,0,wl_fixed_from_int(10),wl_fixed_from_int(20));
 assert(events[count-1].phase==kMove&&events[count-1].x==27.5&&events[count-1].y==55);
 pointer_axis(h,NULL,0,WL_POINTER_AXIS_VERTICAL_SCROLL,wl_fixed_from_int(12));
 assert(events[count-1].signal_kind==kFlutterPointerSignalKindScroll&&events[count-1].scroll_delta_y==33&&events[count-1].buttons==1);
 pointer_button(h,NULL,0,0,BTN_LEFT,WL_POINTER_BUTTON_STATE_RELEASED);
 assert(events[count-1].phase==kUp&&events[count-1].buttons==0);
 pointer_button(h,NULL,0,0,BTN_MIDDLE,WL_POINTER_BUTTON_STATE_PRESSED);
 assert(events[count-1].buttons==kFlutterPointerButtonMouseMiddle);
 pointer_leave(h,NULL,0,surf);
 assert(events[count-2].phase==kCancel&&events[count-1].phase==kRemove);
 count=0;
 touch_down(h,NULL,0,0,surf,42,wl_fixed_from_int(4),wl_fixed_from_int(5));
 touch_down(h,NULL,0,0,surf,43,wl_fixed_from_int(6),wl_fixed_from_int(7));
 assert(count==4&&events[1].device!=events[3].device);
 touch_move(h,NULL,0,42,wl_fixed_from_int(12),wl_fixed_from_int(13));
 assert(events[count-1].phase==kMove&&events[count-1].x==33);
 touch_up(h,NULL,0,0,42);
 assert(events[count-2].phase==kUp&&events[count-1].phase==kRemove);
 touch_cancel(h,NULL);
 assert(events[count-2].phase==kCancel&&events[count-1].phase==kRemove);
 struct wl_surface *surfaces[]={surf,(void*)(uintptr_t)5};
 struct wl_surface *other=surfaces[1];
 wf_input_set_resolver(h,route,surfaces);
 count=0;
 pointer_enter(h,NULL,0,other,wl_fixed_from_int(8),wl_fixed_from_int(4));
 touch_down(h,NULL,0,0,surf,51,wl_fixed_from_int(4),wl_fixed_from_int(5));
 touch_down(h,NULL,0,0,other,52,wl_fixed_from_int(6),wl_fixed_from_int(7));
 assert(count==6&&events[1].view_id==8&&events[1].x==12&&events[3].view_id==7&&events[5].view_id==8);
 wf_input_forget_surface(h,other);
 assert(count==9&&events[6].phase==kRemove&&events[6].view_id==8);
 assert(events[7].phase==kCancel&&events[8].phase==kRemove&&events[8].view_id==8);
 touch_move(h,NULL,0,51,wl_fixed_from_int(12),wl_fixed_from_int(13));
 assert(events[count-1].phase==kMove&&events[count-1].view_id==7&&events[count-1].x==33);
 touch_cancel(h,NULL);
 wf_input_free(h);
}
