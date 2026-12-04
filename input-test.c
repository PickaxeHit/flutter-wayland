#include <assert.h>
#include "wayland_flutter_input.c"
static FlutterPointerEvent events[16];
static unsigned count;
uint64_t FlutterEngineGetCurrentTime(void){return 123000;}
FlutterEngineResult FlutterEngineSendPointerEvent(FlutterEngine e,const FlutterPointerEvent *v,size_t n){
 assert(e==(FlutterEngine)(uintptr_t)3&&n==1&&count<16);
 events[count++]=*v;return kSuccess;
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
 pen_down(&p,NULL,0);pen_frame(&p,NULL,0);
 assert(events[count-1].phase==kDown&&events[count-1].buttons==kFlutterPointerButtonStylusContact);
 pen_motion(&p,NULL,wl_fixed_from_int(14),wl_fixed_from_int(4));pen_frame(&p,NULL,0);
 assert(events[count-1].phase==kMove&&events[count-1].x==38.5);
 pen_up(&p,NULL);pen_frame(&p,NULL,0);
 assert(events[count-1].phase==kUp&&events[count-1].buttons==0);
 pen_out(&p,NULL);pen_frame(&p,NULL,0);
 assert(events[count-1].phase==kRemove&&events[count-1].device_kind==kFlutterPointerDeviceKindStylus);
 unsigned n=count;
 pen_in(&p,NULL,0,NULL,(void*)(uintptr_t)4);
 pen_motion(&p,NULL,wl_fixed_from_int(3),wl_fixed_from_int(3));pen_frame(&p,NULL,0);
 assert(count==n);
 wf_input_free(h);
}
