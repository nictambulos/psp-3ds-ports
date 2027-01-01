/* Included by the code that recomp.py --fast generates (see recomp/emitfast.py) and by rt_fast.c.
 *
 * - `c`, the current thread's RtCtx, lives in a fixed host register. Runtime code doesn't know about it, but it
 *   preserves it like any callee-saved register; rt_fast.c sets it when the runtime calls recompiled code.
 * - Functions are called through a pointer by RT_FN: the guest's own (never executed) text holds, at the address
 *   of every function whose address is taken, the offset of its host code. */
#pragma once
#include "psp_rt.h"

#ifdef __arm__
register RtCtx *c __asm__("r10");
#else
register RtCtx *c __asm__("r15");
#endif

typedef uint32_t (*RtFast)(uint32_t, uint32_t, uint32_t, uint32_t, float, float, float, float, float, float, float, float);
void rt_fast_missing(void);
RtFast rt_fast_indirect(uint32_t addr);
void rt_trap_fast(uint32_t pc, uint32_t word) __attribute__((noreturn, cold));
uint8_t *rt_ptr_slow(uint32_t a) __attribute__((cold));

#if __has_include("vfpu_spec.h")
#include "vfpu_spec.h"  /* recomp/vfpuspec.py */
#endif

#define RT_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define RT_CLZ(x) rt_clz_(x)
static inline uint32_t rt_clz_(uint32_t v) { return v ? (uint32_t)__builtin_clz(v) : 32u; }

/* --- memory: RT_RAM for the main RAM (stack, code, globals), RT_P for any address --- */
#ifdef RT_IDENTITY_MEM
#define RT_RAM(a) ((uint8_t *)((a) & 0x1FFFFFFFu))
#elif defined(RT_COMPACT_MEM)
#define RT_RAM(a) (rt_mem + (((a) & RT_ADDR_MASK) - 0x08400000u))
#else
#define RT_RAM(a) (rt_mem + ((a) & RT_ADDR_MASK))
#endif
#ifdef RT_TRACE_SLOW  /* finds the functions that use pointers outside the main RAM or to its uncached mirror */
#define RT_P(a) (__builtin_expect((a) - 0x08400000u < 0x01C00000u, 1) ? RT_RAM(a) : rt_ptr_slow(a))
#elif defined(RT_COMPACT_MEM)
static inline __attribute__((always_inline)) uint8_t *rt_p_(uint32_t a) {
    const uint32_t m = a & 0x1FFFFFFFu;
    if (__builtin_constant_p(m) && m - 0x08400000u < 0x01C00000u) return RT_RAM(m);
#if defined(__arm__) && defined(RT_LOOSE_MEM) && defined(RT_IDENTITY_MEM) && !defined(RT_TRACE_SLOW)
    /* The same check, but the way out (scratchpad, VRAM, modules, bad pointers) is a routine that leaves every register
     * as it was except the result (rt_fast.c). With an ordinary call there, every pointer of the program made the
     * compiler keep all its values in saved registers or on the stack. */
    uint8_t *p;
    __asm__("bic %0, %1, #0xE0000000\n\tsub lr, %0, #0x08400000\n\tcmp lr, #0x01C00000\n\tblcs rt_out_%0" : "=r"(p) : "r"(a) : "lr", "cc");
    return p;
#endif
    return __builtin_expect(m - 0x08400000u < 0x01C00000u, 1) ? RT_RAM(m) : rt_ptr_slow(m);
}
#define RT_P(a) rt_p_(a)
#else
#define RT_P(a) RT_RAM(a)
#endif
/* RT_Q: main RAM pointer. Peace Walker (RT_LOOSE_MEM) also passes uncached mirrors
 * (0x48xxxxxx) and scratchpad (0x00010000) pointers into functions using RT_Q, so
 * route RT_Q through RT_P there while keeping God of War's zero-overhead path intact. */
#if defined(RT_LOOSE_MEM)
#define RT_Q(a) RT_P(a)
#elif defined(RT_IDENTITY_MEM)
#define RT_Q(a) ((uint8_t *)(a))  /* God of War never does: the pointer as it is, which is most of the program's speed */
#else
#define RT_Q(a) RT_RAM(a)
#endif
#ifdef RT_IDENTITY_MEM
#define RT_SP(a) ((uint8_t *)(a))  /* PSP stack is always in cached main RAM (0x08..0x09xxxxxx) */
#else
#define RT_SP(a) RT_Q(a)
#endif
#define RT_RF(p) (*(float *)(p))
#define RT_WF(p, v) (*(float *)(p) = (v))

#if defined(__arm__) && !defined(RT_LOOSE_MEM)
#define RT_FN(t) (*(RtFast *)RT_RAM(t))
#elif defined(__arm__) && defined(RT_LOOSE_MEM) && defined(RT_IDENTITY_MEM)
extern uint32_t rt_fast_eboot_lo, rt_fast_eboot_hi;
static inline RtFast rt_fn_pw_(uint32_t t) {
    if (__builtin_expect(!(t & 3u) && t >= rt_fast_eboot_lo && t < rt_fast_eboot_hi, 1)) {
        RtFast f = *(RtFast *)(uintptr_t)t;
        if (__builtin_expect(f != (RtFast)rt_fast_missing, 1)) return f;
    }
    return rt_fast_indirect(t);
}
#define RT_FN(t) rt_fn_pw_(t)
#else
#define RT_FN(t) rt_fast_indirect(t)
#endif

static inline uint32_t RT_F2U(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float RT_U2F(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static inline uint32_t rt_lwl_p(const uint8_t *p, uint32_t rt) {
    const uint32_t s = ((uintptr_t)p & 3) * 8, m = *(const uint32_t *)((uintptr_t)p & ~(uintptr_t)3);
    return (rt & (0x00ffffffu >> s)) | (m << (24 - s));
}
static inline uint32_t rt_lwr_p(const uint8_t *p, uint32_t rt) {
    const uint32_t s = ((uintptr_t)p & 3) * 8, m = *(const uint32_t *)((uintptr_t)p & ~(uintptr_t)3);
    return (rt & (0xffffff00u << (24 - s))) | (m >> s);
}
static inline void rt_swl_p(uint8_t *p, uint32_t rt) {
    uint32_t s = ((uintptr_t)p & 3) * 8, *q = (uint32_t *)((uintptr_t)p & ~(uintptr_t)3);
    *q = (rt >> (24 - s)) | (*q & (0xffffff00u << s));
}
static inline void rt_swr_p(uint8_t *p, uint32_t rt) {
    uint32_t s = ((uintptr_t)p & 3) * 8, *q = (uint32_t *)((uintptr_t)p & ~(uintptr_t)3);
    *q = (rt << s) | (*q & (0x00ffffffu >> (24 - s)));
}

/* --- hi/lo are locals of the function --- */
#define RT_HL (((uint64_t)hi << 32) | lo)
#define RT_HILO(x) do { const uint64_t v_ = (uint64_t)(x); lo = (uint32_t)v_; hi = (uint32_t)(v_ >> 32); } while (0)
#define RT_DIV(ua, ub) do { \
    const int32_t a_ = (int32_t)(ua), b_ = (int32_t)(ub); \
    if (RT_UNLIKELY(b_ == 0)) { lo = a_ < 0 ? 1u : 0xFFFFFFFFu; hi = (uint32_t)a_; } \
    else if (RT_UNLIKELY(b_ == -1)) { lo = 0u - (uint32_t)a_; hi = a_ == INT32_MIN ? 0xFFFFFFFFu : 0u; } \
    else { lo = (uint32_t)(a_ / b_); hi = (uint32_t)(a_ % b_); } } while (0)
#define RT_DIVU(ua, ub) do { \
    const uint32_t a_ = (ua), b_ = (ub); \
    if (RT_UNLIKELY(b_ == 0)) { lo = a_ <= 0xFFFFu ? 0xFFFFu : 0xFFFFFFFFu; hi = a_; } \
    else { lo = a_ / b_; hi = a_ % b_; } } while (0)

/* --- floats --- */
#ifdef __arm__
/* the VFP saturates, but gives 0 for a NaN where Allegrex gives 0x7FFFFFFF */
static inline uint32_t RT_TRUNC_W(float f) {
    int32_t v;
    if (RT_UNLIKELY(f != f)) return 0x7FFFFFFFu;
    __asm__("vcvt.s32.f32 %0, %1" : "=t"(v) : "t"(f));
    return (uint32_t)v;
}
static inline uint32_t RT_FLOOR_W(float f) {
    const uint32_t v = RT_TRUNC_W(f);
    return v == 0x7FFFFFFFu ? v : v - ((float)(int32_t)v > f);
}
static inline uint32_t RT_CEIL_W(float f) {
    const uint32_t v = RT_TRUNC_W(f);
    return v == 0x7FFFFFFFu ? v : v + ((float)(int32_t)v < f);
}
static inline uint32_t RT_ROUND_W(float f) { return RT_FLOOR_W(f + 0.5f); }
static inline uint32_t rt_nearest_(float f) {
    int32_t v;
    if (RT_UNLIKELY(f != f)) return 0x7FFFFFFFu;
    __asm__("vcvtr.s32.f32 %0, %1" : "=t"(v) : "t"(f));  /* the FPSCR's mode: to nearest */
    return (uint32_t)v;
}
#define RT_CVT(c, f) (RT_UNLIKELY((c)->fcr31 & 3) ? rt_cvt_w_s(c, f) : rt_nearest_(f))
#else
#define RT_ROUND_W(f) rt_round_w_s(f)
#define RT_TRUNC_W(f) rt_trunc_w_s(f)
#define RT_CEIL_W(f) rt_ceil_w_s(f)
#define RT_FLOOR_W(f) rt_floor_w_s(f)
#define RT_CVT(c, f) rt_cvt_w_s(c, f)
#endif

/* --- VFPU helpers --- */
float rt_vsin(float x);
float rt_vcos(float x);
float rt_vasin(float x);
static inline float rt_vrsq(float x) { return 1.0f / sqrtf(x); }
static inline float rt_vsqrt(float x) { return fabsf(sqrtf(x)); }
static inline float rt_vmin(float s, float t) { return s < t ? s : t; }
static inline float rt_vmax(float s, float t) { return t < s ? s : t; }
static inline float rt_vsat0(float v) { return v >= 1.f ? 1.f : v <= 0.f ? 0.f : v; }
static inline float rt_vsat1(float v) { return v >= 1.f ? 1.f : v <= -1.f ? -1.f : v; }

/* --- system calls: each stub remembers its implementation --- */
uint32_t rt_hle_fast(uint32_t nid, const char *lib, const char *name, void **slot);
#define RT_STUB(nid, lib, name) \
    static void *slot; \
    c->r[4] = r4; c->r[5] = r5; c->r[6] = r6; c->r[7] = r7; \
    return rt_hle_fast(nid, lib, name, &slot)
