#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct {
 uint64_t period_ns,lead_ns,last_present_ns,last_target_ns;
} WfFrameClock;
typedef struct {uint64_t start_ns,target_ns;} WfFrameWindow;
void wf_clock_update(WfFrameClock *clock,uint64_t presented_ns,bool same_clock,bool fixed_period);
WfFrameWindow wf_clock_next(WfFrameClock *clock,uint64_t now_ns,bool same_clock);
