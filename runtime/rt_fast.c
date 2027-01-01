/* The runtime's side of the code that recomp.py --fast generates: entering recompiled code from the
 * runtime, functions by address, traps. The global register variable `c` is only valid in recompiled code
 * and here. */
#ifdef RT_FAST
#include "psp_fast.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_internal.h"
#ifdef RT_PRX_LOADER
#include "rt_interp.h"
#include "rt_prxload.h"

static uint32_t g_interp_target;
int rt_cut = 3;  /* parts of the scene left out (bits; see the uses in the generated code) */
uint8_t *rt_fast_eboot_text;
uint32_t rt_fast_eboot_lo, rt_fast_eboot_hi;

#ifdef RT_NATIVE_W00S01A
typedef struct {
    const RtFuncEntry *tbl;
    size_t count;
    uint32_t lo, hi;
} NativePrxSlot;
#define MAX_NAT_PRX 4
static NativePrxSlot g_nat_prx[MAX_NAT_PRX];
static int g_nat_prx_n;
static struct { uint32_t addr; RtFast fn; } g_nat_cache[1024];

void rt_fast_add_native_prx(const RtFuncEntry *tbl, size_t n, uint32_t lo, uint32_t hi) {
    memset(g_nat_cache, 0, sizeof(g_nat_cache));
    for (int i = 0; i < g_nat_prx_n; i++) {
        if (g_nat_prx[i].lo == lo) { g_nat_prx[i].tbl = tbl; g_nat_prx[i].count = n; g_nat_prx[i].hi = hi; return; }
    }
    if (g_nat_prx_n < MAX_NAT_PRX) {
        g_nat_prx[g_nat_prx_n++] = (NativePrxSlot){ tbl, n, lo, hi };
    }
}

void rt_fast_remove_native_prx(uint32_t base) {
    memset(g_nat_cache, 0, sizeof(g_nat_cache));
    for (int i = 0; i < g_nat_prx_n; i++) {
        if (g_nat_prx[i].lo == base || (base <= g_nat_prx[i].lo && g_nat_prx[i].lo - base < 0x1000u)) {
            g_nat_prx[i] = g_nat_prx[--g_nat_prx_n];
            return;
        }
    }
}

void rt_fast_set_native_prx(const RtFuncEntry *tbl, size_t n, uint32_t lo, uint32_t hi) {
    if (tbl && n) rt_fast_add_native_prx(tbl, n, lo, hi);
}

RtFast rt_fast_lookup_native_prx(uint32_t addr) {
    extern void rt_prx_maybe_activate_native(uint32_t addr);
    uint32_t m = addr & RT_ADDR_MASK;
    uint32_t ci = (m >> 2) & 1023u;
    if (__builtin_expect(g_nat_cache[ci].addr == m && g_nat_cache[ci].fn != NULL, 1))
        return g_nat_cache[ci].fn;
    rt_prx_maybe_activate_native(m);
    for (int s = 0; s < g_nat_prx_n; s++) {
        if (m < g_nat_prx[s].lo || m >= g_nat_prx[s].hi) continue;
        const RtFuncEntry *tbl = g_nat_prx[s].tbl;
        size_t lo = 0, hi = g_nat_prx[s].count;
        while (lo < hi) {
            size_t mid = (lo + hi) >> 1;
            uint32_t a = tbl[mid].addr;
            if (a == m) {
                g_nat_cache[ci].addr = m;
                g_nat_cache[ci].fn = (RtFast)tbl[mid].fn;
                return g_nat_cache[ci].fn;
            }
            if (a < m) lo = mid + 1; else hi = mid;
        }
        return NULL;
    }
    return NULL;
}
#endif

uint32_t rt_fast_fetch_insn(uint32_t pc) {
    uint32_t m = pc & RT_ADDR_MASK;
    if (rt_fast_eboot_text && m >= rt_fast_eboot_lo && m < rt_fast_eboot_hi) {
        uint32_t w;
        memcpy(&w, rt_fast_eboot_text + (m - rt_fast_eboot_lo), 4);
        return w;
    }
    return rt_r32(pc);
}

int rt_fast_is_native(uint32_t addr) {
    uint32_t m = addr & RT_ADDR_MASK;
    if ((m & 3u) || m < rt_fast_eboot_lo || m >= rt_fast_eboot_hi) return 0;
#ifdef __arm__
    return *(uint32_t *)RT_RAM(m) != (uint32_t)(uintptr_t)&rt_fast_missing;
#else
    return *(int32_t *)RT_RAM(m) != 0;
#endif
}

static uint32_t rt_fast_interp_trampoline(uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7,
                                          float f12, float f13, float f14, float f15,
                                          float f16, float f17, float f18, float f19) {
    RtCtx *const ctx = c;
    uint32_t target = g_interp_target;
    ctx->r[4] = r4; ctx->r[5] = r5; ctx->r[6] = r6; ctx->r[7] = r7;
    ctx->fpr[12].f = f12; ctx->fpr[13].f = f13; ctx->fpr[14].f = f14; ctx->fpr[15].f = f15;
    ctx->fpr[16].f = f16; ctx->fpr[17].f = f17; ctx->fpr[18].f = f18; ctx->fpr[19].f = f19;
    rt_interp_call(ctx, target);
    return ctx->r[2];
}
#endif

static uint32_t g_fast_text_lo, g_fast_text_hi;

/* Writes the host address of every function at its guest address, and a trap everywhere else in the text. */
void rt_fast_init(uint32_t text_lo, uint32_t text_hi) {
    g_fast_text_lo = text_lo;
    g_fast_text_hi = text_hi;
#ifdef RT_PRX_LOADER
    free(rt_fast_eboot_text);
    rt_fast_eboot_lo = text_lo;
    rt_fast_eboot_hi = text_hi;
    rt_fast_eboot_text = (uint8_t *)malloc(text_hi - text_lo);
    if (rt_fast_eboot_text) memcpy(rt_fast_eboot_text, RT_RAM(text_lo), text_hi - text_lo);
#endif
    for (uint32_t a = text_lo; a < text_hi; a += 4) {
#ifdef __arm__
        *(uint32_t *)RT_RAM(a) = (uint32_t)(uintptr_t)&rt_fast_missing;
#else
        *(int32_t *)RT_RAM(a) = 0;
#endif
    }
    for (size_t i = 0; i < rt_funcs_count; i++) {
#ifdef __arm__
        *(uint32_t *)RT_RAM(rt_funcs[i].addr) = (uint32_t)(uintptr_t)rt_funcs[i].fn;
#else
        *(int32_t *)RT_RAM(rt_funcs[i].addr) = (int32_t)((char *)rt_funcs[i].fn - (char *)&rt_fast_missing);
#endif
    }
}

/* Validate guest function pointers before jumping through the fast text map. This turns
 * opaque trampoline crashes into a report containing the actual PSP target and call site. */
RtFast rt_fast_indirect(uint32_t addr) {
    if ((addr & 3u) || addr < g_fast_text_lo || addr >= g_fast_text_hi) {
#ifdef RT_NATIVE_W00S01A
        if (!(addr & 3u)) {
            RtFast nf = rt_fast_lookup_native_prx(addr);
            if (nf) return nf;
        }
#endif
#ifdef RT_PRX_LOADER
        if (!(addr & 3u) && rt_prx_contains(addr)) {
            g_interp_target = addr;
            return rt_fast_interp_trampoline;
        }
#endif
        printf("[fast] indirect target %08X from %08X is outside game text %08X-%08X (r4=%08X r29=%08X rt_mem=%p mem[08B54978]=%08X mem[08804000]=%08X)\n",
               addr, c->r[31], g_fast_text_lo, g_fast_text_hi, c->r[4], c->r[29], (void *)rt_mem,
               rt_r32(0x08B54978u), rt_r32(0x08804000u));
        printf("[fast] mem now: 08D64500=%08X 09FBF5D0=%08X 08C01720=%08X 08B41584=%08X\n", rt_r32(0x08D64500u), rt_r32(0x09FBF5D0u), rt_r32(0x08C01720u), rt_r32(0x08B41584u));
        rt_abort(RT_ABORT_MISSING_FUNCTION, addr, c->r[31], "indirect call target outside game text");
        return (RtFast)rt_fast_missing;
    }
#ifdef __arm__
    RtFast f = *(RtFast *)RT_RAM(addr);
    if (f == (RtFast)rt_fast_missing) {
#else
    const int32_t off = *(int32_t *)RT_RAM(addr);
    if (!off) {
#endif
#ifdef RT_PRX_LOADER
        if (rt_fast_eboot_text && addr >= rt_fast_eboot_lo && addr < rt_fast_eboot_hi) {
            g_interp_target = addr;
            return rt_fast_interp_trampoline;
        }
#endif
        printf("[fast] indirect target %08X from %08X has no generated function\n", addr, c->r[31]);
        rt_abort(RT_ABORT_MISSING_FUNCTION, addr, c->r[31], "indirect call target has no generated function");
        return (RtFast)rt_fast_missing;
    }
#ifdef __arm__
    return f;
#else
    return (RtFast)((char *)&rt_fast_missing + off);
#endif
}

void rt_fast_missing(void) {
    rt_abort(RT_ABORT_MISSING_FUNCTION, c->r[31], (uint32_t)(uintptr_t)__builtin_return_address(0), "call of an address that is not a function");
}

void rt_trap_fast(uint32_t pc, uint32_t word) {
    rt_trap(c, pc, word, "trap instruction");
    __builtin_unreachable();
}

/* Not inlined: the caller's compiler must see an ordinary call around the change of `c`. */
void rt_call(RtCtx *ctx, uint32_t addr) {
    RtCtx *const saved = c;
    const RtFunc f = rt_lookup(addr);
    if (!f) {
#ifdef RT_NATIVE_W00S01A
        RtFast nf = rt_fast_lookup_native_prx(addr);
        if (nf) {
            rt_call_count++;
            c = ctx;
            const uint32_t v = nf(ctx->r[4], ctx->r[5], ctx->r[6], ctx->r[7], ctx->fpr[12].f, ctx->fpr[13].f, ctx->fpr[14].f,
                                  ctx->fpr[15].f, ctx->fpr[16].f, ctx->fpr[17].f, ctx->fpr[18].f, ctx->fpr[19].f);
            ctx->r[2] = v;
            c = saved;
            return;
        }
#endif
#ifdef RT_PRX_LOADER
        if (rt_prx_contains(addr) || (rt_fast_eboot_text && (addr & RT_ADDR_MASK) >= rt_fast_eboot_lo && (addr & RT_ADDR_MASK) < rt_fast_eboot_hi)) {
            rt_interp_call(ctx, addr);
            return;
        }
#endif
        rt_abort(RT_ABORT_MISSING_FUNCTION, addr, ctx->r[31], "function not in this build");
    }
    rt_call_count++;
    c = ctx;
    const uint32_t v = ((RtFast)f)(ctx->r[4], ctx->r[5], ctx->r[6], ctx->r[7], ctx->fpr[12].f, ctx->fpr[13].f, ctx->fpr[14].f,
                                   ctx->fpr[15].f, ctx->fpr[16].f, ctx->fpr[17].f, ctx->fpr[18].f, ctx->fpr[19].f);
    ctx->r[2] = v;
    c = saved;
}

#if defined(__arm__) && defined(RT_LOOSE_MEM) && defined(RT_IDENTITY_MEM)
/* RT_P's way out, one per result register: the address comes and goes in it, all others stay as they are. rt_ptr_slow
 * must not use floating point registers (it only compares and adds). */
#define OUT_LOW(R, AT) __asm__(".pushsection .text.rt_out_" #R ",\"ax\",%progbits\n.align 2\n.global rt_out_" #R "\n.type rt_out_" #R ", %function\nrt_out_" #R ":\n" \
    "push {r0-r3, ip, lr}\n mov r0, " #R "\n bl rt_ptr_slow\n str r0, [sp, #" #AT "]\n pop {r0-r3, ip, pc}\n.popsection\n")
#define OUT_HIGH(R) __asm__(".pushsection .text.rt_out_" #R ",\"ax\",%progbits\n.align 2\n.global rt_out_" #R "\n.type rt_out_" #R ", %function\nrt_out_" #R ":\n" \
    "push {r0-r3, ip, lr}\n mov r0, " #R "\n bl rt_ptr_slow\n mov " #R ", r0\n pop {r0-r3, ip, pc}\n.popsection\n")
OUT_LOW(r0, 0); OUT_LOW(r1, 4); OUT_LOW(r2, 8); OUT_LOW(r3, 12); OUT_LOW(ip, 16);
OUT_HIGH(r4); OUT_HIGH(r5); OUT_HIGH(r6); OUT_HIGH(r7); OUT_HIGH(r8); OUT_HIGH(r9); OUT_HIGH(fp);
#endif
uint32_t rt_outs;  /* how often (the log says it per frame) */
uint8_t *rt_ptr_slow(uint32_t a) {
#ifdef RT_TRACE_SLOW
    /* one line per caller and kind of address */
    static struct { void *pc; uint32_t kind; } seen[4096];
    void *pc = __builtin_return_address(0);
    uint32_t kind = a >> 20;
    if ((a & 0x1FFFFFFFu) - 0x08400000u < 0x01C00000u) kind = a >> 28 | 0x10000;
    uint32_t h = ((uint32_t)(uintptr_t)pc * 31u + kind * 2654435761u) >> 20;
    while (seen[h].pc && (seen[h].pc != pc || seen[h].kind != kind)) h = (h + 1) & 4095;
    if (!seen[h].pc) {
        seen[h].pc = pc; seen[h].kind = kind;
        printf("[slow] %08X from %lX\n", a, (unsigned long)((char *)pc - (char *)&rt_fast_missing));
    }
#endif
    rt_outs++;
    return rt_ptr(a);
}

uint32_t rt_hle_fast(uint32_t nid, const char *lib, const char *name, void **slot) {
    RtCtx *const ctx = c;
    rt_hle_slot(ctx, nid, lib, name, slot);
    return ctx->r[2];
}
#endif
