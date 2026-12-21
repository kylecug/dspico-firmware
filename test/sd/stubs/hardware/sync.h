#pragma once
#include <stdint.h>
// one core, the handlers of the DS commands run whole between steps of the main loop: nothing to mask
static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t) {}
void sim_breakpoint(void);
#define __breakpoint() sim_breakpoint()
