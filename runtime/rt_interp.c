/* Compact MIPS Allegrex interpreter for dynamically loaded PSP PRX modules.
 * Calls into statically recompiled EBOOT functions jump straight to native code via rt_call(),
 * and VFPU instructions reuse rt_vfpu(). Import stubs use SYSCALL indices patched by rt_prxload.c. */
#include "rt_interp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "rt_internal.h"
#include "rt_prxload.h"

#define RA_SENTINEL 0xDEADC0DEu

static uint64_t g_interp_insns;
volatile uint32_t rt_interp_last_pc;
uint64_t rt_interp_insn_count(void) { return g_interp_insns; }

static inline int is_native_eboot(uint32_t a) {
    uint32_t m = a & RT_ADDR_MASK;
#ifdef RT_NATIVE_W00S01A
    {
        extern void *rt_fast_lookup_native_prx(uint32_t addr);
        if (m >= 0x08D80000u && m < 0x09000000u && rt_fast_lookup_native_prx(m)) return 1;
    }
#endif
    const uint32_t img_hi = RT_IMAGE_BASE + RT_IMAGE_SIZE;
    if (__builtin_expect(m >= img_hi || m < rt_fast_eboot_lo, 1)) return 0;
    if (m < rt_fast_eboot_hi) return rt_fast_is_native(m);
    return rt_lookup(m) != NULL;
}

static inline uint32_t fetch_word(uint32_t pc) {
    uint32_t m = pc & RT_ADDR_MASK;
#if defined(__3DS__) && defined(RT_IDENTITY_MEM)
    if (__builtin_expect(m >= RT_IMAGE_BASE + RT_IMAGE_SIZE, 1)) return *(const uint32_t *)(uintptr_t)m;
#endif
    if (__builtin_expect(rt_fast_eboot_text && m >= rt_fast_eboot_lo && m < rt_fast_eboot_hi, 0)) {
        uint32_t w;
        memcpy(&w, rt_fast_eboot_text + (m - rt_fast_eboot_lo), 4);
        return w;
    }
    return rt_r32(m);
}

#if defined(__3DS__) && defined(RT_IDENTITY_MEM)
static inline uint32_t fast_r32(uint32_t a) { uint32_t m = a & RT_ADDR_MASK; return __builtin_expect(m - 0x08400000u < 0x01C00000u, 1) ? *(const uint32_t *)(uintptr_t)m : rt_r32(m); }
static inline uint32_t fast_r16(uint32_t a) { uint32_t m = a & RT_ADDR_MASK; return __builtin_expect(m - 0x08400000u < 0x01C00000u, 1) ? *(const uint16_t *)(uintptr_t)m : rt_r16(m); }
static inline uint32_t fast_r8(uint32_t a)  { uint32_t m = a & RT_ADDR_MASK; return __builtin_expect(m - 0x08400000u < 0x01C00000u, 1) ? *(const uint8_t *)(uintptr_t)m  : rt_r8(m); }
static inline void fast_w32(uint32_t a, uint32_t v) { uint32_t m = a & RT_ADDR_MASK; if (__builtin_expect(m - 0x08400000u < 0x01C00000u, 1)) *(uint32_t *)(uintptr_t)m = v; else rt_w32(m, v); }
static inline void fast_w16(uint32_t a, uint16_t v) { uint32_t m = a & RT_ADDR_MASK; if (__builtin_expect(m - 0x08400000u < 0x01C00000u, 1)) *(uint16_t *)(uintptr_t)m = v; else rt_w16(m, v); }
static inline void fast_w8(uint32_t a, uint8_t v)   { uint32_t m = a & RT_ADDR_MASK; if (__builtin_expect(m - 0x08400000u < 0x01C00000u, 1)) *(uint8_t *)(uintptr_t)m = v;  else rt_w8(m, v); }
#else
#define fast_r32 rt_r32
#define fast_r16 rt_r16
#define fast_r8  rt_r8
#define fast_w32 rt_w32
#define fast_w16 rt_w16
#define fast_w8  rt_w8
#endif

static inline uint32_t fpu_cmp(uint32_t cond, float a, float b) {
    int un = isnan(a) || isnan(b);
    switch (cond & 7) {
    case 0: return 0;
    case 1: return un;
    case 2: return !un && a == b;
    case 3: return un || a == b;
    case 4: return !un && a < b;
    case 5: return un || a < b;
    case 6: return !un && a <= b;
    case 7: return un || a <= b;
    }
    return 0;
}

/* Executes one non-control-flow instruction (used for both normal steps and branch delay slots). */
static inline void exec_simple(RtCtx *c, uint32_t pc, uint32_t w) {
    if (w == 0) return;  /* nop */
    uint32_t opc = w >> 26;
    uint32_t rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31, fn = w & 63;
    uint32_t uimm = w & 0xFFFFu;
    int32_t simm = (int16_t)uimm;
    uint32_t *r = c->r;

    switch (opc) {
    case 0: /* SPECIAL */
        switch (fn) {
        case 0:  if (rd) r[rd] = r[rt] << sa; break;                                                /* sll */
        case 2:  if (rd) r[rd] = (rs == 1) ? rt_rotr(r[rt], sa) : (r[rt] >> sa); break;             /* srl / rotr */
        case 3:  if (rd) r[rd] = (uint32_t)((int32_t)r[rt] >> sa); break;                           /* sra */
        case 4:  if (rd) r[rd] = r[rt] << (r[rs] & 31); break;                                      /* sllv */
        case 6:  if (rd) r[rd] = (sa == 1) ? rt_rotr(r[rt], r[rs] & 31) : (r[rt] >> (r[rs] & 31)); break; /* srlv / rotrv */
        case 7:  if (rd) r[rd] = (uint32_t)((int32_t)r[rt] >> (r[rs] & 31)); break;                 /* srav */
        case 10: if (rd && r[rt] == 0) r[rd] = r[rs]; break;                                        /* movz */
        case 11: if (rd && r[rt] != 0) r[rd] = r[rs]; break;                                        /* movn */
        case 12: rt_prx_syscall(c, (w >> 6) & 0xFFFFFu); break;                                     /* syscall */
        case 13: rt_trap(c, pc, w, "prx break"); break;                                             /* break */
        case 15: break;                                                                             /* sync */
        case 16: if (rd) r[rd] = c->hi; break;                                                      /* mfhi */
        case 17: c->hi = r[rs]; break;                                                              /* mthi */
        case 18: if (rd) r[rd] = c->lo; break;                                                      /* mflo */
        case 19: c->lo = r[rs]; break;                                                              /* mtlo */
        case 22: if (rd) r[rd] = rt_clz32(r[rs]); break;                                            /* clz */
        case 23: if (rd) r[rd] = rt_clz32(~r[rs]); break;                                           /* clo */
        case 24: rt_mult(c, r[rs], r[rt]); break;                                                   /* mult */
        case 25: rt_multu(c, r[rs], r[rt]); break;                                                  /* multu */
        case 26: rt_div(c, r[rs], r[rt]); break;                                                    /* div */
        case 27: rt_divu(c, r[rs], r[rt]); break;                                                   /* divu */
        case 28: rt_madd(c, r[rs], r[rt]); break;                                                   /* madd */
        case 29: rt_maddu(c, r[rs], r[rt]); break;                                                  /* maddu */
        case 32: case 33: if (rd) r[rd] = r[rs] + r[rt]; break;                                     /* add / addu */
        case 34: case 35: if (rd) r[rd] = r[rs] - r[rt]; break;                                     /* sub / subu */
        case 36: if (rd) r[rd] = r[rs] & r[rt]; break;                                              /* and */
        case 37: if (rd) r[rd] = r[rs] | r[rt]; break;                                              /* or */
        case 38: if (rd) r[rd] = r[rs] ^ r[rt]; break;                                              /* xor */
        case 39: if (rd) r[rd] = ~(r[rs] | r[rt]); break;                                           /* nor */
        case 42: if (rd) r[rd] = (int32_t)r[rs] < (int32_t)r[rt]; break;                            /* slt */
        case 43: if (rd) r[rd] = r[rs] < r[rt]; break;                                              /* sltu */
        case 44: if (rd) r[rd] = ((int32_t)r[rs] > (int32_t)r[rt]) ? r[rs] : r[rt]; break;          /* max */
        case 45: if (rd) r[rd] = ((int32_t)r[rs] < (int32_t)r[rt]) ? r[rs] : r[rt]; break;          /* min */
        case 46: rt_msub(c, r[rs], r[rt]); break;                                                   /* msub */
        case 47: rt_msubu(c, r[rs], r[rt]); break;                                                  /* msubu */
        case 48: if ((int32_t)r[rs] >= (int32_t)r[rt]) rt_trap(c, pc, w, "tge"); break;
        case 49: if (r[rs] >= r[rt]) rt_trap(c, pc, w, "tgeu"); break;
        case 50: if ((int32_t)r[rs] < (int32_t)r[rt]) rt_trap(c, pc, w, "tlt"); break;
        case 51: if (r[rs] < r[rt]) rt_trap(c, pc, w, "tltu"); break;
        case 52: if (r[rs] == r[rt]) rt_trap(c, pc, w, "teq"); break;
        case 54: if (r[rs] != r[rt]) rt_trap(c, pc, w, "tne"); break;
        default: rt_trap(c, pc, w, "prx unsupported SPECIAL"); break;
        }
        break;
    case 8: case 9: if (rt) r[rt] = r[rs] + (uint32_t)simm; break;                                  /* addi / addiu */
    case 10: if (rt) r[rt] = (int32_t)r[rs] < simm; break;                                          /* slti */
    case 11: if (rt) r[rt] = r[rs] < (uint32_t)simm; break;                                         /* sltiu */
    case 12: if (rt) r[rt] = r[rs] & uimm; break;                                                   /* andi */
    case 13: if (rt) r[rt] = r[rs] | uimm; break;                                                   /* ori */
    case 14: if (rt) r[rt] = r[rs] ^ uimm; break;                                                   /* xori */
    case 15: if (rt) r[rt] = uimm << 16; break;                                                     /* lui */
    case 17: /* COP1 (FPU) */
        if (rs == 0) { if (rt) r[rt] = c->fpr[rd].i; }                                              /* mfc1 */
        else if (rs == 2) { if (rt) r[rt] = rt_cfc1(c, (int)rd); }                                  /* cfc1 */
        else if (rs == 4) { c->fpr[rd].i = r[rt]; }                                                 /* mtc1 */
        else if (rs == 6) { rt_ctc1(c, (int)rd, r[rt]); }                                           /* ctc1 */
        else if (rs == 16) {
            float fs = c->fpr[rd].f, ft = c->fpr[rt].f;
            if (fn >= 48) c->fpcond = fpu_cmp(fn & 15, fs, ft);
            else switch (fn) {
            case 0:  c->fpr[sa].f = fs + ft; break;
            case 1:  c->fpr[sa].f = fs - ft; break;
            case 2:  c->fpr[sa].f = fs * ft; break;
            case 3:  c->fpr[sa].f = fs / ft; break;
            case 4:  c->fpr[sa].f = sqrtf(fs); break;
            case 5:  c->fpr[sa].f = fabsf(fs); break;
            case 6:  c->fpr[sa].f = fs; break;
            case 7:  c->fpr[sa].f = -fs; break;
            case 12: c->fpr[sa].i = rt_round_w_s(fs); break;
            case 13: c->fpr[sa].i = rt_trunc_w_s(fs); break;
            case 14: c->fpr[sa].i = rt_ceil_w_s(fs); break;
            case 15: c->fpr[sa].i = rt_floor_w_s(fs); break;
            case 36: c->fpr[sa].i = rt_cvt_w_s(c, fs); break;
            default: rt_trap(c, pc, w, "prx unsupported COP1.S"); break;
            }
        } else if (rs == 20 && fn == 32) {
            c->fpr[sa].f = (float)(int32_t)c->fpr[rd].i;                                            /* cvt.s.w */
        } else {
            rt_trap(c, pc, w, "prx unsupported COP1");
        }
        break;
    case 28: /* SPECIAL2 */
        if (fn == 36) { if (rt) r[rt] = c->ic; }                                                    /* mfic */
        else if (fn == 38) { c->ic = r[rt]; }                                                       /* mtic */
        else rt_trap(c, pc, w, "prx unsupported SPECIAL2");
        break;
    case 31: /* SPECIAL3 */
        if (fn == 0) {                                                                              /* ext */
            uint32_t mask = 0xFFFFFFFFu >> (31 - rd);
            if (rt) r[rt] = (r[rs] >> sa) & mask;
        } else if (fn == 4) {                                                                       /* ins */
            uint32_t size = rd + 1 - sa;
            uint32_t mask = (size >= 32 ? 0xFFFFFFFFu : ((1u << size) - 1u)) << sa;
            if (rt) r[rt] = (r[rt] & ~mask) | ((r[rs] << sa) & mask);
        } else if (fn == 24 || fn == 32) {                                                          /* BSHFL */
            uint32_t v = r[rt];
            if (rd) {
                switch (sa) {
                case 2:  r[rd] = ((v & 0xFF00FF00u) >> 8) | ((v & 0x00FF00FFu) << 8); break;        /* wsbh */
                case 3:  r[rd] = rt_bswap32(v); break;                                              /* wsbw */
                case 16: r[rd] = (uint32_t)(int32_t)(int8_t)v; break;                               /* seb */
                case 20: r[rd] = rt_bitrev(v); break;                                               /* bitrev */
                case 24: r[rd] = (uint32_t)(int32_t)(int16_t)v; break;                              /* seh */
                default: rt_trap(c, pc, w, "prx unsupported BSHFL"); break;
                }
            }
        } else {
            rt_trap(c, pc, w, "prx unsupported SPECIAL3");
        }
        break;
    case 32: if (rt) r[rt] = (uint32_t)(int32_t)(int8_t)fast_r8(r[rs] + (uint32_t)simm); break;          /* lb */
    case 33: if (rt) r[rt] = (uint32_t)(int32_t)(int16_t)fast_r16(r[rs] + (uint32_t)simm); break;        /* lh */
    case 34: if (rt) r[rt] = rt_lwl(r[rs] + (uint32_t)simm, r[rt]); break;                               /* lwl */
    case 35: case 48: if (rt) r[rt] = fast_r32(r[rs] + (uint32_t)simm); break;                           /* lw / ll */
    case 36: if (rt) r[rt] = fast_r8(r[rs] + (uint32_t)simm); break;                                     /* lbu */
    case 37: if (rt) r[rt] = fast_r16(r[rs] + (uint32_t)simm); break;                                    /* lhu */
    case 38: if (rt) r[rt] = rt_lwr(r[rs] + (uint32_t)simm, r[rt]); break;                               /* lwr */
    case 40: fast_w8(r[rs] + (uint32_t)simm, (uint8_t)r[rt]); break;                                     /* sb */
    case 41: fast_w16(r[rs] + (uint32_t)simm, (uint16_t)r[rt]); break;                                   /* sh */
    case 42: rt_swl(r[rs] + (uint32_t)simm, r[rt]); break;                                               /* swl */
    case 43: fast_w32(r[rs] + (uint32_t)simm, r[rt]); break;                                             /* sw */
    case 46: rt_swr(r[rs] + (uint32_t)simm, r[rt]); break;                                               /* swr */
    case 47: break;                                                                                      /* cache */
    case 49: c->fpr[rt].i = fast_r32(r[rs] + (uint32_t)simm); break;                                     /* lwc1 */
    case 56: fast_w32(r[rs] + (uint32_t)simm, r[rt]); if (rt) r[rt] = 1; break;                          /* sc */
    case 57: fast_w32(r[rs] + (uint32_t)simm, c->fpr[rt].i); break;                                      /* swc1 */
    case 18: case 24: case 25: case 27: case 50: case 52: case 53: case 54: case 55:
    case 58: case 60: case 61: case 62: case 63:
        rt_vfpu(c, w, pc);
        break;
    default:
        rt_trap(c, pc, w, "prx unsupported opcode");
        break;
    }
    r[0] = 0;
}

__attribute__((hot)) void rt_interp_call(RtCtx *c, uint32_t entry) {
    uint32_t saved_ra = c->r[31];
    uint32_t *const r = c->r;
    r[31] = RA_SENTINEL;
    r[0] = 0;
    uint32_t pc = entry;
    uint64_t insns = 0;

    while (pc != RA_SENTINEL) {
        if ((insns & 63u) == 0) rt_interp_last_pc = pc;
        uint32_t w = fetch_word(pc);
        insns++;
        uint32_t opc = w >> 26;

        /* Control flow: jumps, calls, branches */
        if (opc == 0) {
            uint32_t fn = w & 63;
            if (fn == 8) { /* jr */
                uint32_t target = r[(w >> 21) & 31];
                exec_simple(c, pc + 4, fetch_word(pc + 4));
                insns++;
                if (target == RA_SENTINEL) break;
                if (is_native_eboot(target)) {
                    uint32_t ret_ra = r[31];
                    rt_call(c, target);
                    pc = ret_ra;
                    continue;
                }
                pc = target;
                continue;
            }
            if (fn == 9) { /* jalr */
                uint32_t rs = (w >> 21) & 31, rd = (w >> 11) & 31;
                uint32_t target = r[rs];
                uint32_t next_pc = pc + 8;
                if (rd) r[rd] = next_pc;
                exec_simple(c, pc + 4, fetch_word(pc + 4));
                insns++;
                if (is_native_eboot(target)) {
                    rt_call(c, target);
                    pc = next_pc;
                    continue;
                }
                pc = target;
                continue;
            }
        } else if (opc == 2) { /* j */
            uint32_t target = ((pc + 4) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
            exec_simple(c, pc + 4, fetch_word(pc + 4));
            insns++;
            if (is_native_eboot(target)) {
                uint32_t ret_ra = r[31];
                rt_call(c, target);
                pc = ret_ra;
                continue;
            }
            pc = target;
            continue;
        } else if (opc == 3) { /* jal */
            uint32_t target = ((pc + 4) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
            uint32_t next_pc = pc + 8;
            r[31] = next_pc;
            exec_simple(c, pc + 4, fetch_word(pc + 4));
            insns++;
            if (is_native_eboot(target)) {
                rt_call(c, target);
                pc = next_pc;
                continue;
            }
            pc = target;
            continue;
        } else if (opc == 1) { /* REGIMM branches */
            uint32_t rs = (w >> 21) & 31, rt = (w >> 16) & 31;
            int32_t sv = (int32_t)r[rs];
            int32_t simm = (int16_t)(w & 0xFFFFu);
            uint32_t target = pc + 4 + ((uint32_t)simm << 2);
            int taken = 0, likely = 0, link = 0;
            switch (rt) {
            case 0:  taken = sv < 0; break;
            case 1:  taken = sv >= 0; break;
            case 2:  taken = sv < 0; likely = 1; break;
            case 3:  taken = sv >= 0; likely = 1; break;
            case 16: taken = sv < 0; link = 1; break;
            case 17: taken = sv >= 0; link = 1; break;
            case 18: taken = sv < 0; likely = 1; link = 1; break;
            case 19: taken = sv >= 0; likely = 1; link = 1; break;
            default: rt_trap(c, pc, w, "prx unsupported REGIMM"); break;
            }
            if (link) r[31] = pc + 8;
            if (taken) {
                exec_simple(c, pc + 4, fetch_word(pc + 4));
                insns++;
                if (link && is_native_eboot(target)) {
                    rt_call(c, target);
                    pc = pc + 8;
                } else {
                    pc = target;
                }
            } else {
                if (!likely) { exec_simple(c, pc + 4, fetch_word(pc + 4)); insns++; }
                pc += 8;
            }
            continue;
        } else if ((opc >= 4 && opc <= 7) || (opc >= 20 && opc <= 23)) { /* beq/bne/blez/bgtz (+likely) */
            uint32_t rs = (w >> 21) & 31, rt = (w >> 16) & 31;
            int32_t simm = (int16_t)(w & 0xFFFFu);
            uint32_t target = pc + 4 + ((uint32_t)simm << 2);
            int likely = opc >= 20;
            uint32_t base = likely ? opc - 16 : opc;
            int taken = 0;
            if (base == 4) taken = r[rs] == r[rt];
            else if (base == 5) taken = r[rs] != r[rt];
            else if (base == 6) taken = (int32_t)r[rs] <= 0;
            else taken = (int32_t)r[rs] > 0;
            if (taken) {
                exec_simple(c, pc + 4, fetch_word(pc + 4));
                insns++;
                pc = target;
            } else {
                if (!likely) { exec_simple(c, pc + 4, fetch_word(pc + 4)); insns++; }
                pc += 8;
            }
            continue;
        } else if (opc == 17 && ((w >> 21) & 31) == 8) { /* bc1f/t/fl/tl */
            uint32_t rt = (w >> 16) & 31;
            int32_t simm = (int16_t)(w & 0xFFFFu);
            uint32_t target = pc + 4 + ((uint32_t)simm << 2);
            int taken = (rt & 1) ? (c->fpcond != 0) : (c->fpcond == 0);
            int likely = (rt & 2) != 0;
            if (taken) {
                exec_simple(c, pc + 4, fetch_word(pc + 4));
                insns++;
                pc = target;
            } else {
                if (!likely) { exec_simple(c, pc + 4, fetch_word(pc + 4)); insns++; }
                pc += 8;
            }
            continue;
        } else if (opc == 18 && ((w >> 21) & 31) == 8) { /* bvf/t/fl/tl */
            uint32_t tf = (w >> 16) & 1, likely = (w >> 17) & 1, cc = (w >> 18) & 7;
            int32_t simm = (int16_t)(w & 0xFFFFu);
            uint32_t target = pc + 4 + ((uint32_t)simm << 2);
            int taken = tf ? (RT_VFPU_CC(c, cc) != 0) : (RT_VFPU_CC(c, cc) == 0);
            if (taken) {
                exec_simple(c, pc + 4, fetch_word(pc + 4));
                insns++;
                pc = target;
            } else {
                if (!likely) { exec_simple(c, pc + 4, fetch_word(pc + 4)); insns++; }
                pc += 8;
            }
            continue;
        }

        exec_simple(c, pc, w);
        pc += 4;
    }

    g_interp_insns += insns;
    r[31] = saved_ra;
}
