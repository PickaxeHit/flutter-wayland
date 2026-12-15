#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct {
 uint64_t period_ns,lead_ns,last_present_ns,last_target_ns;
} FwFrameClock;
typedef struct {uint64_t start_ns,target_ns;} FwFrameWindow;
void fw_clock_update(FwFrameClock *clock,uint64_t presented_ns,bool same_clock,bool fixed_period);
FwFrameWindow fw_clock_next(FwFrameClock *clock,uint64_t now_ns,bool same_clock);
