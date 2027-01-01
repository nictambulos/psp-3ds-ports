/* Game functions the runtime provides because the translation alone misbehaves on a PC
 * (wired in by recomp/runtime_funcs.json, like rt_coro.c).
 *
 * Ghost of Sparta: animation controllers at a high frame rate (issues #51, #56, #62, #65, #66)
 *
 * The game advances its animation and event timelines in whole milliseconds. FUN_00261854
 * (0x08A65854, "advance controller CTL by DT ms") scales the frame time by the controller's
 * speed (float at CTL + 0xC) and rounds it to the nearest millisecond:
 *
 *     step = (int)(dt * speed + 0.5)        (dt: 16 or 17 at 60 FPS)
 *
 * and hands the step to the timeline (CTL + 0, its vtable's +0x10 entry; FUN_00262484 adds it
 * to the position at timeline + 0x40). A controller slower than 0.5 ms per frame never moves:
 * at 60 game frames per second that is any speed below 0.03. The PSP runs heavy scenes well
 * below 60 FPS, where the same speed still moves. "The Vortex" (vtx_030_boat) waits on
 * such a timeline: its controller runs at speed 0.026, which is 0.42-0.44 ms per frame at
 * 60 FPS (0 after rounding) and 0.86 ms at 30 FPS (1). In the port it never advances, so the
 * boat never reaches the vortex and the enemy waves go on forever. PPSSPP has the same bug
 * (hrydgard/ppsspp#8299, "gow_vortex_hack" in its ReplaceTables.cpp).
 *
 * The fix: when the rounded step is 0 although the scaled time is above 0, the fraction is
 * carried over for that controller until it makes a whole millisecond, so such a controller
 * runs at its own speed (0.026 ms per ms) at any frame rate. Every other step, including
 * every step of a controller faster than 0.5 ms per frame, is exactly the game's. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "rt_kernel.h"

#define GOS_CURRENT_CTL 0x08C14EE0u  /* the controller being advanced (saved and restored) */
#define GOS_ADVANCE_RA  0x08A65950u  /* the return address of the timeline call in FUN_00261854 */

/* carried fractions of a millisecond, by controller address */
#define SLOW_SLOTS 1024
static struct { uint32_t ctl; float carry; } g_slow[SLOW_SLOTS];
static uint64_t g_slow_steps;

static float *slow_carry(uint32_t ctl) {
    uint32_t h = (ctl >> 2) * 2654435761u >> 22;  /* 10 bits */
    for (int i = 0; i < 8; i++) {
        uint32_t k = (h + i) & (SLOW_SLOTS - 1);
        if (g_slow[k].ctl == ctl) return &g_slow[k].carry;
        if (!g_slow[k].ctl) { g_slow[k].ctl = ctl; g_slow[k].carry = 0.0f; return &g_slow[k].carry; }
    }
    g_slow[h].ctl = ctl;  /* full: a freed controller's leftover fraction is dropped */
    g_slow[h].carry = 0.0f;
    return &g_slow[h].carry;
}

/* the game's rounding: to the nearest integer, halves away from zero (cvt via trunc.w.s) */
static int32_t game_round(float f) {
    const float two31 = 2147483648.0f;
    if (f <= 0.0f) {
        float g = -f + 0.5f;
        return g < two31 ? -(int32_t)rt_trunc_w_s(g) : -(int32_t)(rt_trunc_w_s(g - two31) + 0x80000000u);
    }
    float g = f + 0.5f;
    return g < two31 ? (int32_t)rt_trunc_w_s(g) : (int32_t)(rt_trunc_w_s(g - two31) + 0x80000000u);
}

static float rd_f32(uint32_t a) { uint32_t v = rt_r32(a); float f; memcpy(&f, &v, 4); return f; }

/* FUN_00261854(ctl, dt): the game's code, in its own stack frame and with its own registers, except for
 * the carried fraction above. */
void rt_gos_advance_controller(RtCtx *c) {
    uint32_t ctl = c->r[4], dt = c->r[5], timeline = rt_r32(ctl), sp = c->r[29] - 0x20u;
    rt_w32(sp + 0xCu, c->r[16]);
    rt_w32(sp + 0x10u, c->r[17]);
    rt_w32(sp + 0x14u, c->r[18]);
    rt_w32(sp + 0x18u, c->r[31]);
    c->r[6] = timeline;
    c->r[4] = dt;
    if (!timeline) return;

    uint32_t outer = rt_r32(GOS_CURRENT_CTL);
    rt_w32(GOS_CURRENT_CTL, ctl);
    float scaled = (float)(int32_t)dt * rd_f32(ctl + 0xCu);
    int32_t step = game_round(scaled);
    if (step == 0 && scaled > 0.0f) {
        float *carry = slow_carry(ctl);
        *carry += scaled;
        step = game_round(*carry);
        *carry -= (float)step;
        if (step && !g_slow_steps++)
            rt_log("[gamefix] a controller slower than 0.5 ms per frame (%08X, %.4f ms per frame) moves by its carried fraction\n",
                   ctl, scaled);
    }
    rt_w32(sp + 0x4u, dt);
    rt_w32(sp + 0x8u, (uint32_t)step);

    uint32_t entry = rt_r32(timeline + 0xCu) + 0x10u;  /* vtable + 0x10: this adjustment, function */
    uint32_t adj = (uint32_t)(int32_t)(int16_t)rt_r16(entry), fn = rt_r32(entry + 4u);
    c->r[29] = sp;
    c->r[16] = ctl;
    c->r[17] = outer;
    c->r[18] = 0x08C10000u;
    c->r[4] = timeline + adj;
    c->r[5] = sp + 0x4u;
    c->r[6] = fn;
    c->r[7] = adj;
    c->r[31] = GOS_ADVANCE_RA;
    rt_call(c, fn);
    if (c->r[2]) rt_w32(ctl + 0x10u, rt_r32(ctl + 0x10u) | 1u);
    rt_w32(GOS_CURRENT_CTL, outer);
    c->r[16] = rt_r32(sp + 0xCu);
    c->r[17] = rt_r32(sp + 0x10u);
    c->r[18] = rt_r32(sp + 0x14u);
    c->r[31] = rt_r32(sp + 0x18u);
    c->r[29] = sp + 0x20u;
}

/* Ghost of Sparta (UCES01401): who is told of a hit
 *
 * What can be hit keeps a sorted list of whom to tell, {function, object, order} (pointer at +0x160, count at +0x174).
 * On an Old 3DS the first hit on an enemy of the first fight once ended the program: the entry of 0x088DC77C held the
 * enemy itself in place of the object that asked to be told, and that function goes through a pointer at +0x28 that an
 * enemy has not. How the entry came to be so is not known: it does not happen in an emulator, with slow reads either.
 * Here, where that function begins (two others go through the list), the right object is put back: it is remembered from
 * when it asked, and the enemy is at +0x44 in it. Without one the function is left out. The log gets the list. */
#define GOS_REACT 0x088DC77Cu
static struct { uint32_t target, obj; } g_react[128];
static uint32_t g_react_n;
static int g_react_told;

static int gos_ram(uint32_t a) { return a - 0x08800000u < 0x01800000u - 0x400u && !(a & 3); }
static int gos_react_ok(uint32_t obj) { return gos_ram(obj) && gos_ram(rt_r32(obj + 0x28)); }
static void gos_list(const char *what, uint32_t target) {
    if (g_react_told++ >= 12) return;
    const int in = gos_ram(target);
    const uint32_t n = in ? rt_r32(target + 0x174) : 0, e = in ? rt_r32(target + 0x160) : 0;
    printf("[avisos] %s: %08lX, lista %08lX, %lu:", what, (unsigned long)target, (unsigned long)e, (unsigned long)n);
    for (uint32_t i = 0; i < n && i < 16 && gos_ram(e); i++)
        printf(" %lX %lX %lu,", (unsigned long)rt_r32(e + i * 12), (unsigned long)rt_r32(e + i * 12 + 4), (unsigned long)rt_r32(e + i * 12 + 8));
    printf("\n");
}
/* after an entry was put in: is it there? */
void rt_gos_listener_added(uint32_t list, uint32_t fn, uint32_t obj) {
    if (fn != GOS_REACT) return;
    const uint32_t n = rt_r32(list + 24), e = rt_r32(list + 4);
    g_react[g_react_n % 128].target = list - 0x15Cu;
    g_react[g_react_n++ % 128].obj = obj;
    for (uint32_t i = 0; i < n && i < 64; i++) if (rt_r32(e + i * 12) == fn && rt_r32(e + i * 12 + 4) == obj) return;
    gos_list("una entrada no quedo apuntada", list - 0x15Cu);
}
/* 0x088DC77C begins: the object to go on with, or 0 for none */
uint32_t rt_gos_listener(uint32_t obj) {
    if (__builtin_expect(gos_react_ok(obj), 1)) return obj;
    gos_list("entrada equivocada", obj);
    for (uint32_t k = g_react_n, i = 0; k && i < 128; k--, i++) {
        const uint32_t target = g_react[(k - 1) % 128].target, o = g_react[(k - 1) % 128].obj;
        if (target != obj || !gos_react_ok(o) || rt_r32(o + 0x44) != target) continue;
        const uint32_t n = rt_r32(target + 0x174), e = rt_r32(target + 0x160);
        for (uint32_t j = 0; j < n && j < 64 && gos_ram(e); j++)
            if (rt_r32(e + j * 12) == GOS_REACT && rt_r32(e + j * 12 + 4) == obj) rt_w32(e + j * 12 + 4, o);
        if (g_react_told <= 12) printf("[avisos] corregida: %08lX\n", (unsigned long)o);
        return o;
    }
    return 0;
}
