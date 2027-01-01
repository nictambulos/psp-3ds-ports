/* HLE dispatcher plus the smaller PSP modules: display, GE, controller, power, RTC, impose,
 * message dialog, modules. Audio lives in rt_audio.c, rt_sas.c and rt_atrac.c, save
 * data in rt_savedata.c.
 * Unimplemented functions return 0 and are logged the first time they are called. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "rt_frames.h"
#include "rt_ge.h"
#include "rt_host.h"
#include "rt_kernel.h"
#include "rt_prof.h"
#ifdef RT_GE3DS
#include "rt_ge3ds.h"
#endif
#ifdef RT_PRX_LOADER
#include <stdlib.h>
#include "rt_interp.h"
#include "rt_prxload.h"
HleFn rt_zlib_hle_lookup(const char *lib, uint32_t nid);
#endif

int rt_hle_verbose;
const char *volatile rt_hle_last = "";
static RtHleMode g_mode;
static uint64_t g_calls;
static uint64_t g_max_calls;

void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (k_cur) printf("[%9.3f %-12.12s] ", (double)k_now / 1e6, k_cur->name);
    else printf("[%9.3f %-12s] ", (double)k_now / 1e6, "-");
    vprintf(fmt, ap);
    va_end(ap);
}

/* --- dispatcher ------------------------------------------------------------- */
typedef struct {
    uint32_t nid; int resolved; HleFn fn; const char *lib, *name; uint64_t count, ticks, seen;
#ifdef RT_PRX_LOADER
    uint32_t exp_addr, exp_gp, exp_gen;
#endif
} Slot;
static Slot g_slots[2048];
#ifdef RT_HLE_PROF  /* diagnostic 3DS build */
#include <3ds.h>
/* One picture of 8 is measured. Every moment of it counts once: as the game's, for the thread that had it, until a
 * system call begins; from there until a call ends, whichever it is, as that one's (a wait goes on in another thread's). */
static uint64_t g_prof_game, g_prof_last;
static int g_prof_on;
static uint32_t g_prof_frames;
static Slot *g_prof_in;
static struct { char name[16]; uint64_t t; } g_prof_thr[12];
static struct { const char *in, *out; char thr[12]; uint64_t t; } g_prof_pair[64];
static void prof_thread(uint64_t d) {
    const char *n = k_cur ? k_cur->name : "-";
    for (int i = 0; i < 12; i++) {
        if (!g_prof_thr[i].name[0]) snprintf(g_prof_thr[i].name, 16, "%s", n);
        if (!strncmp(g_prof_thr[i].name, n, 15)) { g_prof_thr[i].t += d; return; }
    }
}
static void prof_pair(const char *in, const char *out, uint64_t d) {
    const char *n = k_cur ? k_cur->name : "-";
    for (int i = 0; i < 64; i++) {
        if (!g_prof_pair[i].in) { g_prof_pair[i].in = in; g_prof_pair[i].out = out; snprintf(g_prof_pair[i].thr, 12, "%s", n); }
        if (g_prof_pair[i].in == in && g_prof_pair[i].out == out && !strncmp(g_prof_pair[i].thr, n, 11)) { g_prof_pair[i].t += d; return; }
    }
}
static void prof_frame(uint64_t frame) {
    if (g_prof_on) g_prof_frames++;
    g_prof_on = !(frame & 7);
    if (g_prof_on) g_prof_last = svcGetSystemTick();
}
#endif

static const HleEntry *const g_tables[] = {
    rt_hle_kernel, rt_hle_io, rt_hle_misc, rt_hle_mpeg, rt_hle_audio, rt_hle_sas, rt_hle_atrac, rt_hle_savedata,
#ifdef RT_PRX_LOADER
    rt_hle_font,
#endif
};

static Slot *slot_for(uint32_t nid, const char *lib, const char *name) {
    uint32_t h = (nid * 2654435761u) & 2047;
    while (g_slots[h].resolved && g_slots[h].nid != nid) h = (h + 1) & 2047;
    Slot *s = &g_slots[h];
    if (!s->resolved) {
        s->nid = nid; s->lib = lib; s->name = name; s->resolved = 1;
#ifdef RT_PRX_LOADER
        s->fn = rt_zlib_hle_lookup(lib, nid);
#endif
        for (size_t t = 0; t < sizeof(g_tables) / sizeof(g_tables[0]) && !s->fn; t++)
            for (const HleEntry *e = g_tables[t]; e->name; e++)
                if (!strcmp(e->name, name)) { s->fn = e->fn; break; }
    }
    return s;
}

void rt_hle_init(RtHleMode mode, uint32_t heap_start, uint32_t max_calls) {
    g_mode = mode;
    g_max_calls = max_calls;
    if (heap_start) k_mem_init(heap_start, 0x0A000000u);
}

/* slot: where the caller keeps the function's entry, so that it is looked up once */
void rt_hle_slot(RtCtx *c, uint32_t nid, const char *lib, const char *name, void **slot) {
    if (g_mode == RT_HLE_ABORT) rt_abort(RT_ABORT_HLE, nid, c->r[31], name);
    if (++g_calls > g_max_calls && g_max_calls) rt_abort(RT_ABORT_BUDGET, nid, (uint32_t)g_calls, "HLE call budget exhausted");
    Slot *s = *slot ? *slot : (*slot = slot_for(nid, lib, name));
    s->count++;
    rt_hle_last = name;
    uint32_t a0 = c->r[4], a1 = c->r[5], a2 = c->r[6], a3 = c->r[7];
    if (s->fn) {
#ifdef RT_HLE_PROF
        if (__builtin_expect(g_prof_on, 0)) {
            const uint64_t t0 = svcGetSystemTick(), d = t0 - g_prof_last;
            g_prof_game += d;
            prof_thread(d);
            g_prof_last = t0;
            g_prof_in = s;
        }
        s->fn(c);
        if (__builtin_expect(g_prof_on, 0)) {
            const uint64_t t1 = svcGetSystemTick(), d = t1 - g_prof_last;
            s->ticks += d;
            if (d > 1500 && g_prof_in) prof_pair(g_prof_in->name, s->name, d);
            g_prof_last = t1;
        }
#else
        s->fn(c);
#endif
        if (rt_hle_verbose)
            rt_log("[hle] %s::%s(%08X, %08X, %08X, %08X) -> %08X\n", lib, name, a0, a1, a2, a3, c->r[2]);
    } else {
#ifdef RT_PRX_LOADER
        uint32_t gen = rt_prx_generation();
        if (s->exp_gen != gen) {
            s->exp_addr = rt_prx_find_export(lib, nid, &s->exp_gp);
            s->exp_gen = gen;
        }
        if (s->exp_addr) {
            uint32_t saved_gp = c->r[28];
            if (s->exp_gp) c->r[28] = s->exp_gp;
            rt_call(c, s->exp_addr);
            c->r[28] = saved_gp;
            if (rt_hle_verbose)
                rt_log("[prx-call] %s::%s(%08X, %08X, %08X, %08X) -> %08X\n", lib, name, a0, a1, a2, a3, c->r[2]);
            return;
        }
#endif
        c->r[2] = 0;
        c->r[3] = 0;
        if (s->count == 1 || rt_hle_verbose)
            rt_log("[hle] UNIMPLEMENTED %s::%s(%08X, %08X, %08X, %08X) -> 0%s\n", lib, name, a0, a1, a2, a3,
                   rt_hle_verbose ? "" : "  (logged once)");
    }
}

void rt_hle(RtCtx *c, uint32_t nid, const char *lib, const char *name) {
    void *slot = NULL;
    rt_hle_slot(c, nid, lib, name, &slot);
}

#ifdef RT_HLE_PROF
/* Where the CPU time went since the last call: recompiled code, and the costliest system calls */
void rt_hle_prof_print(uint32_t frames) {
    const double u = 268111.856 * (g_prof_frames ? g_prof_frames : 1);
    printf("[perf] por cuadro: juego %.2f ms", (double)g_prof_game / u);
    for (int k = 0; k < 9; k++) {
        Slot *b = NULL;
        for (int i = 0; i < 2048; i++) if (g_slots[i].resolved && g_slots[i].ticks && (!b || g_slots[i].ticks > b->ticks)) b = &g_slots[i];
        if (!b) break;
        printf(", %s %.2f (%u)", b->name, (double)b->ticks / u, (unsigned)((b->count - b->seen) / frames));
        b->ticks = 0; b->seen = b->count;
    }
    printf("\n[perf] hilos:");
    for (int i = 0; i < 12 && g_prof_thr[i].name[0]; i++) {
        if (g_prof_thr[i].t > (uint64_t)(u * 0.05)) printf(" %s %.2f,", g_prof_thr[i].name, (double)g_prof_thr[i].t / u);
        g_prof_thr[i].t = 0;
    }
    printf(" de una llamada a otra:");
    /* (the waits that end when the clock moves on are the time left over, not work) */
    for (int i = 0; i < 64; i++) if (g_prof_pair[i].out && (strstr(g_prof_pair[i].out, "DelayThread") || strstr(g_prof_pair[i].out, "OutputBlocking") || strstr(g_prof_pair[i].out, "Vblank"))) g_prof_pair[i].t = 0;
    for (int k = 0; k < 8; k++) {
        int b = 0;
        for (int i = 1; i < 64; i++) if (g_prof_pair[i].t > g_prof_pair[b].t) b = i;
        if (!g_prof_pair[b].t) break;
        printf(" %s>%s (%s) %.2f,", g_prof_pair[b].in, g_prof_pair[b].out, g_prof_pair[b].thr, (double)g_prof_pair[b].t / u);
        g_prof_pair[b].t = 0;
    }
    extern uint32_t rt_outs;
    printf(" punteros de fuera %u\n", (unsigned)(rt_outs / (frames ? frames : 1)));
    rt_outs = 0;
    memset(g_prof_pair, 0, sizeof(g_prof_pair));
    for (int i = 0; i < 2048; i++) { g_slots[i].ticks = 0; g_slots[i].seen = g_slots[i].count; }
    g_prof_game = 0; g_prof_frames = 0;
}
#endif

void rt_hle_report(void) {
    Slot *top[2048];
    int n = 0, unimpl = 0;
    for (int i = 0; i < 2048; i++) if (g_slots[i].resolved) top[n++] = &g_slots[i];
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && top[j]->count > top[j - 1]->count; j--) { Slot *t = top[j]; top[j] = top[j - 1]; top[j - 1] = t; }
    printf("[hle] %llu calls to %d distinct functions. Most called:\n", (unsigned long long)g_calls, n);
    for (int i = 0; i < n && i < 15; i++) {
#ifdef RT_PRX_LOADER
        const char *tag = top[i]->fn ? "" : top[i]->exp_addr ? "  [prx]" : "  [unimplemented]";
#else
        const char *tag = top[i]->fn ? "" : "  [unimplemented]";
#endif
        printf("  %8llu  %s::%s%s\n", (unsigned long long)top[i]->count, top[i]->lib, top[i]->name, tag);
    }
    printf("[hle] unimplemented functions that were called:");
    for (int i = 0; i < n; i++) {
#ifdef RT_PRX_LOADER
        if (!top[i]->fn && !top[i]->exp_addr) { printf(" %s", top[i]->name); unimpl++; }
#else
        if (!top[i]->fn) { printf(" %s", top[i]->name); unimpl++; }
#endif
    }
    printf("%s\n", unimpl ? "" : " none");
}

/* --- display ---------------------------------------------------------------- */
/* 59.94 Hz, or --fps N (docs/dev-history/phase13-graphics.md): the vblank period, the vblank count and the
 * flip pacing follow it. Both games step their logic by elapsed time, so they keep their speed. */
static uint32_t g_vblank_us = 16683u;
void rt_display_set_hz(double hz) {
    g_vblank_us = hz >= 30 && hz <= 1000 && (hz < 59.5 || hz > 60.5) ? (uint32_t)(1e6 / hz + 0.5) : 16683u;
}
double rt_display_hz(void) { return g_vblank_us == 16683u ? 59.94 : 1e6 / g_vblank_us; }
#define VBLANK_US g_vblank_us
static uint64_t g_frames;
static uint32_t g_fb_addr, g_fb_width, g_fb_format;
uint64_t rt_hle_frames(void) { return g_frames; }

static void hle_DisplaySetMode(RtCtx *c) { RET(0); }
/* God of War flips faster than 60 Hz and relies on the real GE's rendering time to pace
 * itself; like PPSSPP's ForceMax60FPS compat flag (set for these games), a flip to a new
 * framebuffer that comes early delays the calling thread until the next frame slot. */
static uint64_t g_next_flip;
static void hle_DisplaySetFrameBuf(RtCtx *c) {
    uint32_t prev = g_fb_addr;
    g_frames++;
    g_fb_addr = A0; g_fb_width = A1; g_fb_format = A2;
    rt_prof_frame(g_frames);
#ifdef RT_HLE_PROF
    prof_frame(g_frames);
#endif
    if (g_frames == 1 || g_frames % 600 == 0)
        rt_log("[display] frame %llu: framebuffer %08X width %u format %u\n", (unsigned long long)g_frames, A0, A1, A2);
    rt_ge_skip_draw = g_frames + 1 < rt_fast_forward;  /* the next frame's drawing */
#ifndef RT_GE3DS
    if (rt_draw_every > 1 && (g_frames + 1) % rt_draw_every) rt_ge_skip_draw = 1;
#endif
    if (rt_fast_forward && g_frames + 1 == rt_fast_forward) rt_log("[display] fast-forward over: drawing from frame %u\n", rt_fast_forward);
    rt_frames_present(g_frames, k_now, A0, A1, A2);
    int closed = rt_host_present(g_frames, A0, A1, A2);
    rt_frames_after_present(g_frames, A0, A1, A2);
#ifdef __3DS__
    if (!rt_host_draw_next()) rt_ge_skip_draw = 1;
#endif
    ge_memory_changed();  /* the CPU may change textures before the next frame */
    if (closed) k_stop(RT_ABORT_HLE, 0, (uint32_t)g_frames, "window closed");
    if (rt_max_frames && g_frames >= rt_max_frames) k_stop(RT_ABORT_BUDGET, 0, (uint32_t)g_frames, "frame limit reached");
    if (A0 && prev && A0 != prev) {
        uint64_t now = k_now, wait = g_next_flip > now ? g_next_flip - now : 0;
        g_next_flip = (g_next_flip > now ? g_next_flip : now) + VBLANK_US - 10;
        if (wait > 1000) k_wait(WT_VBLANK, 0, wait);
    }
    RET(0);
}
/* InterruptManager sub-interrupt handlers (intno 0x1E is the vblank interrupt). Peace Walker
 * registers a vblank handler that calls sceKernelWakeupThread on its draw thread; without
 * firing it that thread sleeps forever and the game stays in its frame loop. */
static struct { uint32_t handler, arg; int enabled; } g_subintr[0x20][4];
static void hle_RegisterSubIntrHandler(RtCtx *c) {
    uint32_t intno = A0, sub = A1, handler = A2, arg = A3;
    if (intno < 0x20 && sub < 4) { g_subintr[intno][sub].handler = handler; g_subintr[intno][sub].arg = arg; g_subintr[intno][sub].enabled = 0; }
    RET(0);
}
static void hle_ReleaseSubIntrHandler(RtCtx *c) {
    uint32_t intno = A0, sub = A1;
    if (intno < 0x20 && sub < 4) { g_subintr[intno][sub].handler = 0; g_subintr[intno][sub].enabled = 0; }
    RET(0);
}
static void hle_EnableSubIntr(RtCtx *c) {
    uint32_t intno = A0, sub = A1;
    if (intno < 0x20 && sub < 4) g_subintr[intno][sub].enabled = 1;
    RET(0);
}
static void hle_DisableSubIntr(RtCtx *c) {
    uint32_t intno = A0, sub = A1;
    if (intno < 0x20 && sub < 4) g_subintr[intno][sub].enabled = 0;
    RET(0);
}
static void vblank_dispatch(RtCtx *c) {
    for (uint32_t sub = 0; sub < 4; sub++) {
        if (!g_subintr[0x1E][sub].enabled || !g_subintr[0x1E][sub].handler) continue;
        uint32_t args[2] = { sub, g_subintr[0x1E][sub].arg };
        rt_call_guest(c, g_subintr[0x1E][sub].handler, 2, args);
    }
}
static void hle_DisplayWaitVblankStart(RtCtx *c) {
    uint64_t next = (k_now / VBLANK_US + 1) * VBLANK_US;
    k_wait(WT_VBLANK, 0, next - k_now);
    vblank_dispatch(c);
    RET(0);
}
static void hle_DisplayGetVcount(RtCtx *c) { RET((uint32_t)(k_now / VBLANK_US)); }
static void hle_DisplayGetAccumulatedHcount(RtCtx *c) { RET((uint32_t)(k_now * 286u / VBLANK_US)); }
static void hle_DisplayGetCurrentHcount(RtCtx *c) { RET((uint32_t)((k_now % VBLANK_US) * 286u / VBLANK_US)); }
static void hle_DisplayGetFrameBuf(RtCtx *c) {
    if (A0) rt_w32(A0, g_fb_addr);
    if (A1) rt_w32(A1, g_fb_width);
    if (A2) rt_w32(A2, g_fb_format);
    RET(0);
}
static void hle_DisplayGetFramePerSec(RtCtx *c) { c->fpr[0].f = VBLANK_US == 16683u ? 59.9400599f : 1e6f / (float)VBLANK_US; RET(0); }

/* --- GE (graphics engine): lists are accepted and counted, nothing is drawn yet -- */
static uint32_t g_ge_lists;
static uint32_t g_ge_list_start[1024], g_ge_list_stall[1024];
static struct { int used; uint32_t sig_fn, sig_arg, fin_fn, fin_arg; } g_ge_cb[16];
static void hle_GeSetCallback(RtCtx *c) {
    if (!A0) RET(0x80000103u);
    for (int i = 0; i < 16; i++) {
        if (!g_ge_cb[i].used) {
            g_ge_cb[i].used = 1;
            g_ge_cb[i].sig_fn = rt_r32(A0 + 0);
            g_ge_cb[i].sig_arg = rt_r32(A0 + 4);
            g_ge_cb[i].fin_fn = rt_r32(A0 + 8);
            g_ge_cb[i].fin_arg = rt_r32(A0 + 12);
            RET(i);
        }
    }
    RET(0x80020190u);
}
static void hle_GeUnsetCallback(RtCtx *c) {
    if (A0 < 16) g_ge_cb[A0].used = 0;
    RET(0);
}
static void hle_GeEdramGetAddr(RtCtx *c) { RET(0x04000000u); }
static void hle_GeEdramGetSize(RtCtx *c) { RET(0x00200000u); }
static void hle_GeEdramSetAddrTranslation(RtCtx *c) { RET(0x400u); }
static void hle_GeListEnQueue(RtCtx *c) {
    g_ge_lists++;
    if (g_ge_lists < sizeof(g_ge_list_start) / sizeof(g_ge_list_start[0])) {
        g_ge_list_start[g_ge_lists] = A0;
        g_ge_list_stall[g_ge_lists] = A1;
    }
    rt_ge_run(A0, A1);
    if (g_ge_lists <= 3 || (g_ge_lists & (g_ge_lists - 1)) == 0)
        rt_log("[ge] display list #%u enqueued: list %08X stall %08X cb %d\n", g_ge_lists, A0, A1, (int)A2);
    RET(g_ge_lists);
}
static void hle_GeListUpdateStallAddr(RtCtx *c) {
    uint32_t id = A0, next = A1;
    if (id && id < sizeof(g_ge_list_start) / sizeof(g_ge_list_start[0]) && g_ge_list_start[id]) {
        uint32_t prev = g_ge_list_stall[id];
        if (next && prev && next != prev) rt_ge_run(prev, next);
        g_ge_list_stall[id] = next;
    }
    RET(0);
}
static void hle_GeListSync(RtCtx *c) {
#ifdef RT_GE3DS
    rt_ge3ds_sync();
#endif
    RET(0);  /* PSP_GE_LIST_COMPLETED */
}

/* --- controller --------------------------------------------------------------- */
/* SceCtrlData: TimeStamp, Buttons, Lx, Ly, 6 reserved bytes. Every entry gets the current
 * state (keyboard/gamepad in the window, or the --input script by displayed frame). */
static void hle_CtrlPeekBufferPositive(RtCtx *c) {
    uint32_t n = A1 ? A1 : 1;
    uint8_t lx, ly;
    uint32_t buttons = rt_host_buttons(g_frames, k_now, &lx, &ly);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t p = A0 + i * 16;
        rt_w32(p, (uint32_t)k_now);
        rt_w32(p + 4, buttons);
        rt_w8(p + 8, lx); rt_w8(p + 9, ly);
        memset(rt_ptr(p + 10), 0, 6);
    }
    RET(n);
}
static void hle_CtrlPeekBufferNegative(RtCtx *c) {
    uint32_t n = A1 ? A1 : 1;
    uint8_t lx, ly;
    uint32_t buttons = ~rt_host_buttons(g_frames, k_now, &lx, &ly);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t p = A0 + i * 16;
        rt_w32(p, (uint32_t)k_now);
        rt_w32(p + 4, buttons);
        rt_w8(p + 8, lx); rt_w8(p + 9, ly);
        memset(rt_ptr(p + 10), 0, 6);
    }
    RET(n);
}

/* --- power / volatile memory ----------------------------------------------------- */
static void hle_VolatileMemLock(RtCtx *c) {
    if (A1) rt_w32(A1, 0x08400000u);
    if (A2) rt_w32(A2, 0x00400000u);
    RET(0);
}

/* --- RTC / impose ------------------------------------------------------------- */
/* The guest's wall clock moves with virtual time from a fixed start, so a replay of an
 * input recording sees the same dates as the session it was recorded in. */
static int64_t g_epoch = -1;
void rt_wall_set_epoch(int64_t seconds) { g_epoch = seconds; }
int64_t rt_wall_epoch(void) {
    if (g_epoch < 0) g_epoch = (int64_t)time(NULL);
    return g_epoch;
}
uint64_t rt_wall_time_us(void) { return (uint64_t)rt_wall_epoch() * 1000000u + k_now; }

static void write_psp_datetime(uint32_t addr, time_t sec, uint32_t usec) {
    struct tm *tm = localtime(&sec);
    uint16_t v[6] = {
        (uint16_t)(tm ? tm->tm_year + 1900 : 2026),
        (uint16_t)(tm ? tm->tm_mon + 1 : 1),
        (uint16_t)(tm ? tm->tm_mday : 1),
        (uint16_t)(tm ? tm->tm_hour : 0),
        (uint16_t)(tm ? tm->tm_min : 0),
        (uint16_t)(tm ? tm->tm_sec : 0)
    };
    memcpy(rt_ptr(addr), v, sizeof(v));
    rt_w32(addr + 12, usec);
}
static void hle_RtcGetCurrentClockLocalTime(RtCtx *c) {
    uint64_t us = rt_wall_time_us();
    write_psp_datetime(A0, (time_t)(us / 1000000u), (uint32_t)(us % 1000000u));
    RET(0);
}
static void hle_RtcConvertUtcToLocalTime(RtCtx *c) {
    if (A0 && A1) {
        rt_w32(A1, rt_r32(A0));
        rt_w32(A1 + 4, rt_r32(A0 + 4));
    }
    RET(0);
}
static void hle_RtcSetTick(RtCtx *c) {
    if (A0 && A1) {
        uint64_t ticks = (uint64_t)rt_r32(A1) | ((uint64_t)rt_r32(A1 + 4) << 32);
        const uint64_t epoch = 62135596800000000ull;
        uint64_t us = ticks > epoch ? ticks - epoch : 0;
        write_psp_datetime(A0, (time_t)(us / 1000000u), (uint32_t)(us % 1000000u));
    }
    RET(0);
}
static void hle_RtcGetDosTime(RtCtx *c) {
    if (A0 && A1) {
        uint32_t y = rt_r16(A0 + 0), mo = rt_r16(A0 + 2), d = rt_r16(A0 + 4);
        uint32_t h = rt_r16(A0 + 6), mi = rt_r16(A0 + 8), s = rt_r16(A0 + 10);
        if (y < 1980) y = 1980;
        uint32_t dos = (((y - 1980) & 0x7Fu) << 25) | ((mo & 0xFu) << 21) | ((d & 0x1Fu) << 16)
                     | ((h & 0x1Fu) << 11) | ((mi & 0x3Fu) << 5) | ((s >> 1) & 0x1Fu);
        rt_w32(A1, dos);
    }
    RET(0);
}
static void hle_RtcGetTime64_t(RtCtx *c) {
    if (A0 && A1) {
        struct tm tm;
        memset(&tm, 0, sizeof(tm));
        int y = (int)rt_r16(A0 + 0);
        tm.tm_year = (y >= 1900 ? y : 2026) - 1900;
        tm.tm_mon = (int)rt_r16(A0 + 2) - 1;
        tm.tm_mday = (int)rt_r16(A0 + 4);
        if (tm.tm_mon < 0) tm.tm_mon = 0;
        if (tm.tm_mday < 1) tm.tm_mday = 1;
        tm.tm_hour = (int)rt_r16(A0 + 6);
        tm.tm_min = (int)rt_r16(A0 + 8);
        tm.tm_sec = (int)rt_r16(A0 + 10);
        int64_t t = (int64_t)mktime(&tm);
        if (t < 0) t = 1798500000LL;
        rt_w32(A1, (uint32_t)t);
        rt_w32(A1 + 4, (uint32_t)((uint64_t)t >> 32));
    }
    RET(0);
}
int rt_language = 1, rt_confirm_cross = 1;
static void hle_ImposeGetLanguageMode(RtCtx *c) {
    if (A0) rt_w32(A0, (uint32_t)rt_language);  /* English unless --language */
    if (A1) rt_w32(A1, (uint32_t)rt_confirm_cross);  /* 1: cross confirms; 0: circle (Japan; --confirm circle) */
    RET(0);
}

/* --- message dialog: completes at once with OK (save data: rt_savedata.c) ----------- */
static int g_msg_status;
static int dialog_status(int *st) {
    int s = *st;
    if (s == 1) *st = 2;
    else if (s == 4) *st = 0;
    return s;
}
static void hle_MsgDialogInitStart(RtCtx *c) { g_msg_status = 1; rt_log("[utility] message dialog\n"); RET(0); }
static void hle_MsgDialogGetStatus(RtCtx *c) { RET(dialog_status(&g_msg_status)); }
static void hle_MsgDialogUpdate(RtCtx *c) { if (g_msg_status == 2) g_msg_status = 3; RET(0); }
static void hle_MsgDialogShutdownStart(RtCtx *c) { g_msg_status = 4; RET(0); }

/* --- OSK (on-screen keyboard): auto-confirms default/entered name (e.g. "SNAKE") --- */
static int g_osk_status;
static void hle_OskInitStart(RtCtx *c) {
    uint32_t params = A0;
    if (params) {
        int32_t count = (int32_t)rt_r32(params + 0x30);
        uint32_t data_ptr = rt_r32(params + 0x34);
        for (int32_t i = 0; i < count && i < 8 && data_ptr; i++) {
            uint32_t d = data_ptr + (uint32_t)i * 0x34u;
            uint32_t intext = rt_r32(d + 0x20);
            int32_t outlen = (int32_t)rt_r32(d + 0x24);
            uint32_t outtext = rt_r32(d + 0x28);
            if (outtext && outlen > 1) {
                uint16_t first = intext ? (uint16_t)rt_r16(intext) : 0;
                if (first) {
                    int k = 0;
                    for (; k < outlen - 1; k++) {
                        uint16_t ch = (uint16_t)rt_r16(intext + (uint32_t)k * 2u);
                        rt_w16(outtext + (uint32_t)k * 2u, ch);
                        if (!ch) break;
                    }
                    rt_w16(outtext + (uint32_t)(outlen - 1) * 2u, 0);
                } else {
                    static const char def_name[] = "SNAKE";
                    int k = 0;
                    for (; def_name[k] && k < outlen - 1; k++)
                        rt_w16(outtext + (uint32_t)k * 2u, (uint16_t)(uint8_t)def_name[k]);
                    rt_w16(outtext + (uint32_t)k * 2u, 0);
                }
            }
            rt_w32(d + 0x2C, 2u); /* PSP_UTILITY_OSK_RESULT_CHANGED */
        }
    }
    g_osk_status = 1;
    rt_log("[utility] OSK auto-confirmed\n");
    RET(0);
}
static void hle_OskGetStatus(RtCtx *c) { RET(dialog_status(&g_osk_status)); }
static void hle_OskUpdate(RtCtx *c) { if (g_osk_status == 2) g_osk_status = 3; RET(0); }
static void hle_OskShutdownStart(RtCtx *c) { g_osk_status = 4; RET(0); }
static void hle_RtcGetCurrentTick(RtCtx *c) {
    if (A0) {
        uint64_t ticks = 62135596800000000ull + rt_wall_time_us();
        rt_w32(A0, (uint32_t)ticks);
        rt_w32(A0 + 4, (uint32_t)(ticks >> 32));
    }
    RET(0);
}
static void hle_UtilityGetSystemParamInt(RtCtx *c) {
    uint32_t val = 0;
    switch (A0) {
    case 4: val = 0; break; /* DATE_FORMAT: YYYYMMDD */
    case 5: val = 0; break; /* TIME_FORMAT: 24HR */
    case 6: val = 0; break; /* TIMEZONE */
    case 7: val = 0; break; /* DAYLIGHTSAVINGS */
    case 8: val = (uint32_t)rt_language; break;
    case 9: val = (uint32_t)rt_confirm_cross; break;
    default: RET(0x80110103u);
    }
    if (A1) rt_w32(A1, val);
    RET(0);
}
static void hle_UtilityGetSystemParamString(RtCtx *c) {
    if (A0 == 1 && A1 && A2) {
        strncpy((char *)rt_ptr(A1), "Player", A2 - 1);
        rt_w8(A1 + A2 - 1, 0);
        RET(0);
    }
    RET(0x80110103u);
}
static void hle_OpenPSIDGetOpenPSID(RtCtx *c) {
    if (A0) {
        static const uint8_t psid[16] = {0x50,0x57,0x33,0x44,0x53,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B};
        memcpy(rt_ptr(A0), psid, 16);
    }
    RET(0);
}
static void hle_PowerGetCpuClock(RtCtx *c) { RET(333); }

/* --- modules / process ------------------------------------------------------------ */
static void hle_LoadModule(RtCtx *c) {
    const char *path = A0 ? (const char *)rt_ptr(A0) : "";
#ifdef RT_PRX_LOADER
    size_t sz = 0;
    int high = (A2 && rt_r32(A2) >= 16 && rt_r32(A2 + 12) == 1) ? 1 : 0;
    uint8_t *buf = rt_io_read_path_buf(path, &sz);
    if (buf) {
        int uid = rt_prx_load_buf(path, buf, sz, high);
        free(buf);
        RET((uint32_t)uid);
    }
#endif
    rt_log("[module] load \"%s\" (system module: emulated by HLE)\n", path);
    RET(k_obj_new(OBJ_MODULE, NULL));
}
static unsigned g_fake_module;
/* On-disc PRX modules (Peace Walker loads zlibdec.prx and friends from PSP_GAME/USRDIR/modules by fd):
 * under RT_PRX_LOADER, unencrypted ELF PRXs are loaded into guest RAM and executed by rt_interp.c. */
static void hle_LoadModuleByID(RtCtx *c) {
#ifdef RT_PRX_LOADER
    size_t sz = 0;
    char name[128] = {0};
    int high = (A2 && rt_r32(A2) >= 16 && rt_r32(A2 + 12) == 1) ? 1 : 0;
    uint8_t *buf = rt_io_read_fd_buf((int)A0, &sz, name, sizeof(name));
    if (buf) {
        int uid = rt_prx_load_buf(name[0] ? name : "fd", buf, sz, high);
        free(buf);
        RET((uint32_t)uid);
    }
#endif
    rt_log("[module] load by fd %d (on-disc PRX: its exports are answered by HLE)\n", (int)A0);
    RET(0x100 + ++g_fake_module);
}
static void hle_StartModule(RtCtx *c) {
#ifdef RT_PRX_LOADER
    RET((uint32_t)rt_prx_start(c, (int)A0, A1, A2, A3));
#else
    if (A3) rt_w32(A3, 0);
    RET(0);
#endif
}
static void hle_StopModule(RtCtx *c) {
#ifdef RT_PRX_LOADER
    RET((uint32_t)rt_prx_stop(c, (int)A0, A1, A2, A3));
#else
    if (A3) rt_w32(A3, 0);
    RET(0);
#endif
}
static void hle_UnloadModule(RtCtx *c) {
#ifdef RT_PRX_LOADER
    RET((uint32_t)rt_prx_unload((int)A0));
#else
    RET(0);
#endif
}
static void hle_GetModuleIdByAddress(RtCtx *c) {
#ifdef RT_PRX_LOADER
    RET((uint32_t)rt_prx_modid_by_addr(A0));
#else
    RET(1);
#endif
}
/* sceUtilityLoadModule (Ghost of Sparta loads its codecs this way, Chains of Olympus loads PRX
 * files): the modules themselves are HLE, so a load does what PPSSPP's sceUtility books for it:
 * the module's memory in the user partition, its dependencies, an error for a second load, and
 * 25 ms of load time (0.13 ms for 0x3FF). */
typedef struct { uint16_t id; uint32_t size; uint16_t deps[6]; const char *name; } UtilModule;
static const UtilModule g_util_mods[] = {
    {0x100, 0x14000, {0}, "net_common"}, {0x101, 0x20000, {0}, "net_adhoc"}, {0x102, 0x58000, {0}, "net_inet"},
    {0x103, 0x06000, {0}, "net_parse_uri"}, {0x104, 0x02000, {0}, "net_parse_http"},
    {0x105, 0x28000, {0x102, 0x103, 0x104}, "net_http"}, {0x106, 0x44000, {0x102}, "net_ssl"},
    {0x107, 0x10000, {0}, "unk_0x107"}, {0x108, 0x08000, {0x100, 0x102, 0x103, 0x104, 0x105}, "usb_pspcm"},
    {0x200, 0, {0}, "usb_mic"}, {0x201, 0, {0}, "usb_cam"}, {0x202, 0, {0}, "usb_gps"}, {0x203, 0, {0}, "usb_unk_0x203"},
    {0x2FF, 0, {0}, "unk_0x2ff"}, {0x300, 0, {0}, "av_avcodec"}, {0x301, 0, {0}, "av_sascore"},
    {0x302, 0x08000, {0x300}, "av_atrac3plus"}, {0x303, 0x0C000, {0x300}, "av_mpegbase"}, {0x304, 0x04000, {0}, "av_mp3"},
    {0x305, 0x0A300, {0}, "av_vaudio"}, {0x306, 0x04000, {0}, "av_aac"}, {0x307, 0, {0}, "av_g729"},
    {0x308, 0x3C000, {0x300}, "av_mp4"}, {0x3FE, 0, {0}, "me_stuff"}, {0x3FF, 0, {0}, "me_core"},
    {0x400, 0x0C000, {0}, "np_common"}, {0x401, 0x18000, {0}, "np_service"}, {0x402, 0x48000, {0}, "np_matching2"},
    {0x403, 0x0E000, {0}, "np_unk_0x403"}, {0x500, 0, {0}, "np_drm"}, {0x600, 0, {0}, "irda"}, {0x601, 0, {0}, "unk_0x601"},
};
#define N_UTIL_MODS (sizeof(g_util_mods) / sizeof(g_util_mods[0]))
static int g_util_loaded[N_UTIL_MODS];
static uint32_t g_util_addr[N_UTIL_MODS];

static int util_module(uint32_t id) {
    for (int i = 0; i < (int)N_UTIL_MODS; i++) if (g_util_mods[i].id == id) return i;
    return -1;
}
static void hle_UtilityLoadModule(RtCtx *c) {
    int m = util_module(A0);
    if (m < 0) RET(0x80111101u);                     /* SCE_ERROR_MODULE_BAD_ID */
    if (g_util_loaded[m]) RET(0x80111102u);          /* SCE_ERROR_MODULE_ALREADY_LOADED */
    for (int d = 0; d < 6 && g_util_mods[m].deps[d]; d++) {
        int dm = util_module(g_util_mods[m].deps[d]);
        if (dm < 0 || !g_util_loaded[dm]) RET(0x8002013Cu);  /* SCE_KERNEL_ERROR_LIBRARY_NOTFOUND */
    }
    g_util_loaded[m] = 1;
#ifdef RT_PRX_LOADER
    /* Under Peace Walker, net_* utility modules (0x100..0x108) are pure HLE stubs;
     * reserving 208 KB of guest RAM for them fragments the PRX load zone and starves
     * large stage PRXs (e.g. w00s01a.prx, 1.27 MB). */
    uint32_t alloc_sz = (A0 >= 0x100 && A0 <= 0x108) ? 0 : g_util_mods[m].size;
    g_util_addr[m] = alloc_sz ? k_alloc(alloc_sz, 0, 0x100) : 0;
#else
    g_util_addr[m] = g_util_mods[m].size ? k_alloc(g_util_mods[m].size, 0, 0x100) : 0;
#endif
    rt_log("[module] utility module 0x%03X %s: emulated by HLE, %X bytes at %08X\n", A0, g_util_mods[m].name,
           g_util_mods[m].size, g_util_addr[m]);
    k_wait(WT_DELAY, 0, A0 == 0x3FF ? 130 : 25000);
    RET(0);
}
static void hle_UtilityUnloadModule(RtCtx *c) {
    int m = util_module(A0);
    if (m < 0) RET(0x80111101u);
    if (!g_util_loaded[m]) RET(0x80111103u);         /* SCE_ERROR_MODULE_NOT_LOADED */
    if (g_util_addr[m]) k_free(g_util_addr[m]);
    g_util_loaded[m] = 0;
    g_util_addr[m] = 0;
    k_wait(WT_DELAY, 0, A0 == 0x3FF ? 110 : 400);
    RET(0);
}

static void hle_GetModuleId(RtCtx *c) { RET(1); }
static void hle_ExitGame(RtCtx *c) { k_stop(RT_ABORT_HLE, 0, 0, "game called sceKernelExitGame"); }
static void hle_StopUnloadSelf(RtCtx *c) { k_stop(RT_ABORT_HLE, 0, 0, "module unloaded itself"); }
static void hle_Zero(RtCtx *c) { RET(0); }
static void hle_Stdin(RtCtx *c) { RET(3); }
static void hle_Stdout(RtCtx *c) { RET(1); }
static void hle_Stderr(RtCtx *c) { RET(2); }

const HleEntry rt_hle_misc[] = {
    {"sceDisplaySetMode", hle_DisplaySetMode}, {"sceDisplaySetFrameBuf", hle_DisplaySetFrameBuf},
    {"sceDisplayWaitVblankStart", hle_DisplayWaitVblankStart}, {"sceDisplayWaitVblankStartCB", hle_DisplayWaitVblankStart},
    {"sceDisplayGetVcount", hle_DisplayGetVcount}, {"sceDisplayGetFramePerSec", hle_DisplayGetFramePerSec},
    {"sceDisplayGetAccumulatedHcount", hle_DisplayGetAccumulatedHcount},
    {"sceDisplayGetCurrentHcount", hle_DisplayGetCurrentHcount}, {"sceDisplayGetFrameBuf", hle_DisplayGetFrameBuf},
    {"sceGeEdramGetAddr", hle_GeEdramGetAddr}, {"sceGeEdramGetSize", hle_GeEdramGetSize},
    {"sceGeEdramSetAddrTranslation", hle_GeEdramSetAddrTranslation}, {"sceGeListEnQueue", hle_GeListEnQueue},
    {"sceGeListEnQueueHead", hle_GeListEnQueue}, {"sceGeListUpdateStallAddr", hle_GeListUpdateStallAddr},
    {"sceGeDrawSync", hle_GeListSync}, {"sceGeListSync", hle_GeListSync}, {"sceGeContinue", hle_Zero},
    {"sceGeSetCallback", hle_GeSetCallback}, {"sceGeUnsetCallback", hle_GeUnsetCallback}, {"sceGeBreak", hle_Zero},
    {"sceCtrlSetSamplingCycle", hle_Zero}, {"sceCtrlSetSamplingMode", hle_Zero},
    {"sceCtrlSetIdleCancelThreshold", hle_Zero}, {"sceCtrlPeekBufferPositive", hle_CtrlPeekBufferPositive},
    {"sceCtrlReadBufferPositive", hle_CtrlPeekBufferPositive},
    {"sceCtrlPeekBufferNegative", hle_CtrlPeekBufferNegative}, {"sceCtrlReadBufferNegative", hle_CtrlPeekBufferNegative},
    {"scePowerSetClockFrequency350", hle_Zero}, {"scePower_469989ad", hle_Zero},
    {"scePowerGetCpuClockFrequencyInt", hle_PowerGetCpuClock},
    {"scePowerRegisterCallback", hle_Zero}, {"scePowerUnregisterCallback", hle_Zero},
    {"sceKernelPowerLock", hle_Zero}, {"sceKernelPowerUnlock", hle_Zero}, {"sceKernelPowerTick", hle_Zero},
    {"sceKernelVolatileMemLock", hle_VolatileMemLock}, {"sceKernelVolatileMemTryLock", hle_VolatileMemLock},
    {"sceKernelVolatileMemUnlock", hle_Zero},
    {"sceRtcGetCurrentClockLocalTime", hle_RtcGetCurrentClockLocalTime}, {"sceRtcGetCurrentTick", hle_RtcGetCurrentTick},
    {"sceRtcConvertUtcToLocalTime", hle_RtcConvertUtcToLocalTime}, {"sceRtcSetTick", hle_RtcSetTick},
    {"sceRtcGetDosTime", hle_RtcGetDosTime}, {"sceRtcGetTime64_t", hle_RtcGetTime64_t},
    {"sceAtracReinit", hle_Zero}, {"sceAtracIsSecondBufferNeeded", hle_Zero},
    {"sceOpenPSIDGetOpenPSID", hle_OpenPSIDGetOpenPSID}, {"sceUmdRegisterUMDCallBack", hle_Zero},
    {"sceImposeGetLanguageMode", hle_ImposeGetLanguageMode}, {"sceImposeSetLanguageMode", hle_Zero},
    {"sceUtilityGetSystemParamInt", hle_UtilityGetSystemParamInt},
    {"sceUtilityGetSystemParamString", hle_UtilityGetSystemParamString},
    {"sceUtilityMsgDialogInitStart", hle_MsgDialogInitStart}, {"sceUtilityMsgDialogGetStatus", hle_MsgDialogGetStatus},
    {"sceUtilityMsgDialogUpdate", hle_MsgDialogUpdate}, {"sceUtilityMsgDialogShutdownStart", hle_MsgDialogShutdownStart},
    {"sceUtilityOskInitStart", hle_OskInitStart}, {"sceUtilityOskGetStatus", hle_OskGetStatus},
    {"sceUtilityOskUpdate", hle_OskUpdate}, {"sceUtilityOskShutdownStart", hle_OskShutdownStart},
    {"sceUtilityLoadModule", hle_UtilityLoadModule}, {"sceUtilityUnloadModule", hle_UtilityUnloadModule},
    {"sceKernelLoadModule", hle_LoadModule}, {"sceKernelLoadModuleByID", hle_LoadModuleByID},
    {"sceKernelStartModule", hle_StartModule}, {"sceKernelStopModule", hle_StopModule},
    {"sceKernelUnloadModule", hle_UnloadModule}, {"sceKernelGetModuleId", hle_GetModuleId},
    {"sceKernelGetModuleIdByAddress", hle_GetModuleIdByAddress}, {"sceKernelStopUnloadSelfModuleWithStatus", hle_StopUnloadSelf},
    {"sceKernelRegisterSubIntrHandler", hle_RegisterSubIntrHandler}, {"sceKernelReleaseSubIntrHandler", hle_ReleaseSubIntrHandler},
    {"sceKernelEnableSubIntr", hle_EnableSubIntr}, {"sceKernelDisableSubIntr", hle_DisableSubIntr},
    {"sceKernelRegisterExitCallback", hle_Zero}, {"sceKernelExitGame", hle_ExitGame}, {"sceKernelLoadExec", hle_ExitGame},
    {"sceKernelStdin", hle_Stdin}, {"sceKernelStdout", hle_Stdout}, {"sceKernelStderr", hle_Stderr},
    {NULL, NULL},
};
