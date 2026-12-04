#include "wayland_flutter_clock.h"
#define NS_60HZ 16666667ULL
static uint64_t period(const WfFrameClock *c){return c->period_ns?c->period_ns:NS_60HZ;}
void wf_clock_update(WfFrameClock *c,uint64_t t,bool same_clock,bool fixed){
 if(t<=c->last_present_ns)return;
 uint64_t p=period(c);
 if(c->last_present_ns&&same_clock&&!fixed){
  uint64_t step=t-c->last_present_ns,slots=(step+p/2)/p;
  if(slots>0&&slots<8){
   uint64_t n=step/slots,diff=n>p?n-p:p-n;
   if(diff<150000)c->period_ns=(p*15+n)/16;
  }
 }
 c->last_present_ns=t;
}
WfFrameWindow wf_clock_next(WfFrameClock *c,uint64_t now,bool same_clock){
 uint64_t p=period(c);
 uint64_t base=(same_clock && c->last_present_ns<=now && now-c->last_present_ns<8*p)?c->last_present_ns:0;
 uint64_t target=base+((now+1500000-base)/p+1)*p;
 if(c->last_target_ns && target+p/2<c->last_target_ns+p)target=c->last_target_ns+p;
 c->last_target_ns=target;
 uint64_t lead=c->lead_ns<p?c->lead_ns:p-1;
 return (WfFrameWindow){target-lead,target};
}
