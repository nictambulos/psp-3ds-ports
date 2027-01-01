/* Runtime-selected metadata and dispatch table for the local dual-title 3DS build. */
#ifdef RT_MULTI_GAME
#include "psp_rt.h"
#include <string.h>

extern const RtFuncEntry gow_rt_funcs[];
extern const size_t gow_rt_funcs_count;
extern const RtFuncEntry pw_rt_funcs[];
extern const size_t pw_rt_funcs_count;

const RtFuncEntry *rt_funcs;
size_t rt_funcs_count;
const char *RT_GAME_ID;
const char *RT_MODULE_NAME;
uint32_t RT_IMAGE_BASE, RT_IMAGE_SIZE, RT_ENTRY, RT_GP, RT_TEXT_LO, RT_TEXT_HI;

void rt_multi_select(const char *disc_id) {
    RT_IMAGE_BASE = 0x08804000u;
    RT_TEXT_LO = 0x08804000u;
    if (disc_id && !strcmp(disc_id, "ULES01372")) {
        RT_GAME_ID = "ULES01372"; RT_MODULE_NAME = "mgp_main";
        RT_IMAGE_SIZE = 0x5603C0u; RT_ENTRY = 0x08804114u; RT_GP = 0x08C01720u;
        RT_TEXT_HI = 0x08B53490u;
        rt_funcs = pw_rt_funcs; rt_funcs_count = pw_rt_funcs_count;
    } else {
        RT_GAME_ID = "UCES01401"; RT_MODULE_NAME = "dax";
        RT_IMAGE_SIZE = 0x45C92Cu; RT_ENTRY = 0x08804C38u; RT_GP = 0;
        RT_TEXT_HI = 0x08BF81F0u;
        rt_funcs = gow_rt_funcs; rt_funcs_count = gow_rt_funcs_count;
    }
}
#endif
