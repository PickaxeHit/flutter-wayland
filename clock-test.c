#include <assert.h>
#include "wayland_flutter_clock.h"
int main(void){
 const uint64_t p=8333333, base=1000000000;
 WfFrameClock c={.period_ns=p,.lead_ns=6500000};
 wf_clock_update(&c,base,true,false);
 WfFrameWindow a=wf_clock_next(&c,base+700000,true);
 assert(a.target_ns==base+p&&a.target_ns-a.start_ns==6500000);
 WfFrameWindow b=wf_clock_next(&c,base+800000,true);
 assert(b.target_ns==a.target_ns+p);
 wf_clock_update(&c,base+3*(p+32000),true,false);
 assert(c.period_ns==p+2000);
 uint64_t old=c.last_present_ns;
 wf_clock_update(&c,base,true,false);
 assert(c.last_present_ns==old);
 wf_clock_update(&c,old+p+34000,false,false);
 assert(c.period_ns==p+2000);
}
