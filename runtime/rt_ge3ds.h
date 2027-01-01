/* The GE on the 3DS's graphics chip (rt_ge3ds.c), used instead of rt_ge.c and rt_gesoft.c (RT_GE3DS). */
#pragma once
#include <stddef.h>
#include <stdint.h>

int rt_ge3ds_init(void);
extern int g_width_fixed, g_detail_fixed, g_no_fat;
extern int g_one_core;              /* --one-core: lists are translated on the game's core */
void rt_ge3ds_show(uint32_t addr);  /* sceDisplaySetFrameBuf */
void rt_ge3ds_leave_linear(uint32_t bytes);  /* tests: only this much linear memory, as on the console */
void rt_ge3ds_idle(void);           /* ... and drawn */
int rt_ge3ds_make_room(uint32_t bytes);
void rt_ge3ds_restore(void);        /* after the movie player */
struct C3D_RenderTarget_tag *rt_ge3ds_target(void);  /* the top screen, for the movie player */
void rt_ge3ds_sync(void);           /* waits until the list in work is translated (sceGeListSync) */
void rt_ge3ds_status(char *s, size_t n);
void rt_ge3ds_hud_info(int *width, int *detail, float *gpu_ms, float *tr_ms, uint32_t *draws, uint32_t *vram_kb);
void rt_ge3ds_shot(const char *path);             /* the top screen as a .ppm file */
int rt_ge3ds_replay(const char *path, int frames);  /* draws a list recorded on the PC (RT_GE_DUMP) */
