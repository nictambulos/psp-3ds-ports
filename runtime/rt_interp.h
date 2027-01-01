/* MIPS Allegrex interpreter for dynamically loaded PSP PRX modules. */
#pragma once
#include "psp_rt.h"

extern uint8_t *rt_fast_eboot_text;
extern uint32_t rt_fast_eboot_lo, rt_fast_eboot_hi;

void rt_interp_call(RtCtx *c, uint32_t entry);
uint64_t rt_interp_insn_count(void);
uint32_t rt_fast_fetch_insn(uint32_t pc);
int rt_fast_is_native(uint32_t addr);
