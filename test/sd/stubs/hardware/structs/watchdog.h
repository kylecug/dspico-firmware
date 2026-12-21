#pragma once
#include <stdint.h>
struct sim_watchdog_hw_t { uint32_t scratch[8]; };
extern sim_watchdog_hw_t* watchdog_hw;
