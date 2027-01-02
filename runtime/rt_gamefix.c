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
 * What can be hit keeps a sorted list of whom to tell, {function, object, order} (pointer at +0x160, count at +0x174), and
 * two functions go through it. On two Old 3DS the game ended there: a function got an object that was not its own, with
 * different functions each time. Why is not known; it does not happen in an emulator. So what is put in and taken out is
 * remembered here, and looked up before each call: an object that is gone, or whose memory is something else now, is not
 * called, and a wrong one is put right. What was never seen being put in is called as the game does. */
typedef struct { uint32_t target, fn, obj, kind; } Tell;  /* kind: what the memory was; fn with bit 0: taken out */
#define TELL_ROW 32
static Tell g_tell[128][TELL_ROW];
static uint8_t g_tell_at[128];
static int g_tell_told;
#define TELL_COMP 0x434F4D50u  /* 'COMP', in the header of the game's components; the kind comes after it */

static int gos_ram(uint32_t a) { return a - 0x08800000u < 0x01800000u - 0x400u && !(a & 3); }
static Tell *tell_row(uint32_t target) { return g_tell[(target >> 4) * 2654435761u >> 25]; }
static uint32_t tell_kind(uint32_t obj) { return gos_ram(obj) && rt_r32(obj + 16) == TELL_COMP ? rt_r32(obj + 20) | 1u : 0; }
/* the two that were seen to fail go through a pointer in the object */
static int tell_sound(uint32_t fn, uint32_t obj) {
    if (fn == 0x088DC77Cu) return gos_ram(obj) && gos_ram(rt_r32(obj + 0x28));
    if (fn == 0x088DB120u) return gos_ram(obj) && gos_ram(rt_r32(obj + 0x20));
    return 1;
}
static void tell_log(const char *what, uint32_t target, uint32_t at, uint32_t fn, uint32_t obj) {
    if (g_tell_told++ >= 24) return;
    const uint32_t n = rt_r32(target + 0x174), e = rt_r32(target + 0x160);
    printf("[avisos] %s: golpeado %08lX, %lu de %lu, funcion %08lX, objeto %08lX, lista %08lX:", what, (unsigned long)target,
           (unsigned long)at, (unsigned long)n, (unsigned long)fn, (unsigned long)obj, (unsigned long)e);
    for (uint32_t i = 0; i < n && i < 16 && gos_ram(e); i++)
        printf(" %lX %lX %lu,", (unsigned long)rt_r32(e + i * 12), (unsigned long)rt_r32(e + i * 12 + 4), (unsigned long)rt_r32(e + i * 12 + 8));
    printf(" apuntados:");
    const Tell *r = tell_row(target);
    for (int i = 0; i < TELL_ROW; i++) if (r[i].target == target)
        printf(" %lX%s %lX %lX,", (unsigned long)(r[i].fn & ~1u), r[i].fn & 1 ? " (quitado)" : "", (unsigned long)r[i].obj, (unsigned long)r[i].kind);
    printf("\n");
}
/* after an entry was put in */
void rt_gos_listener_added(uint32_t list, uint32_t fn, uint32_t obj) {
    const uint32_t target = list - 0x15Cu, n = rt_r32(list + 24), e = rt_r32(list + 4);
    Tell *r = tell_row(target), *to = NULL;
    for (int i = 0; i < TELL_ROW; i++) {
        if (r[i].target == target && (n <= 1 || ((r[i].fn & ~1u) == fn && r[i].obj == obj))) r[i].target = 0;  /* (a new list) */
        if (!r[i].target) to = &r[i];
    }
    for (int i = 0; i < TELL_ROW && !to; i++) if (r[i].fn & 1) to = &r[i];
    if (!to) to = &r[g_tell_at[(r - g_tell[0]) / TELL_ROW]++ % TELL_ROW];
    *to = (Tell){ target, fn, obj, tell_kind(obj) };
    for (uint32_t i = 0; i < n && i < 64; i++) if (rt_r32(e + i * 12) == fn && rt_r32(e + i * 12 + 4) == obj) return;
    tell_log("no quedo apuntado", target, n, fn, obj);
}
/* before an entry is taken out; obj 0: the first one of this function */
void rt_gos_listener_gone(uint32_t list, uint32_t fn, uint32_t obj) {
    const uint32_t target = list - 0x15Cu, n = rt_r32(list + 24), e = rt_r32(list + 4);
    for (uint32_t i = 0; i < n && i < 64 && !obj; i++) if (rt_r32(e + i * 12) == fn) obj = rt_r32(e + i * 12 + 4);
    Tell *r = tell_row(target);
    for (int i = 0; i < TELL_ROW; i++) if (r[i].target == target && r[i].fn == fn && r[i].obj == obj) { r[i].fn |= 1u; return; }
}
/* before the call of entry at: the object to call it with, or 0xFFFFFFFF for none */
uint32_t rt_gos_tell(uint32_t target, uint32_t at, uint32_t fn, uint32_t obj) {
    const uint32_t n = rt_r32(target + 0x174);
    if (at >= n) { tell_log("la lista se acorto", target, at, fn, obj); return 0xFFFFFFFFu; }  /* (what is left after its end) */
    Tell *r = tell_row(target), *same = NULL, *other = NULL, *gone = NULL;
    for (int i = 0; i < TELL_ROW; i++) {
        if (r[i].target != target || (r[i].fn & ~1u) != fn) continue;
        if (r[i].fn & 1) { if (r[i].obj == obj) gone = &r[i]; }
        else if (r[i].obj == obj) same = &r[i];
        else if (r[i].kind == tell_kind(r[i].obj) && tell_sound(fn, r[i].obj)) other = &r[i];
    }
    const int sound = tell_sound(fn, obj);
    if (same && same->kind == tell_kind(obj) && sound) return obj;
    if (!same && !other && !gone && sound) return obj;
    if (!same && other) {
        tell_log("objeto equivocado, corregido", target, at, fn, obj);
        const uint32_t e = rt_r32(target + 0x160);
        if (gos_ram(e) && rt_r32(e + at * 12) == fn) rt_w32(e + at * 12 + 4, other->obj);
        return other->obj;
    }
    tell_log(same ? "su memoria ya es otra cosa" : gone ? "ya estaba quitado" : "objeto sin sentido", target, at, fn, obj);
    return 0xFFFFFFFFu;
}
