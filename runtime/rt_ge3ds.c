/* The GE on the 3DS's own graphics chip (PICA200): display lists are translated to PICA commands.
 *
 * What makes it cheap enough for the Old 3DS (numbers from a level of Ghost of Sparta: 62000 list words, 8400
 * strips, 73000 vertices per frame):
 *  - The game copies every model's vertices and lists from RAM to VRAM before drawing it. Those transfers only
 *    note where the data really is (g_vmap); nothing is copied.
 *  - A model's geometry list (strips, vertex types, calls of bone matrix lists) never changes, so it is translated
 *    once (Geo): the strips that share a state become one indexed draw. That leaves about 850 draws per frame.
 *  - The GPU reads those vertices from the guest's RAM itself; the CPU only sends matrices and state.
 * Three things run at the same time: the game on core 0, this translation on core 1 (when the system lends it), and
 * the chip, which draws the list before. Two command buffers and two buffers for vertices made per frame allow that.
 * citro3d sets up the chip, the render target and the way to the screen.
 * Left out: drawing into other buffers than the displayed ones (shadow maps, glow, blur), specular light, morphing. */
#ifdef RT_GE3DS
#include <3ds.h>
#include <citro3d.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_ge3ds.h"
#include "rt_kernel.h"
#include "rt_sd.h"
#include "rt_ge_internal.h"
#include "rt_frames.h"
#include "rt_ge3ds_shbin.h"

Ge ge;
GeStats ge_stats;
int rt_ge_draft, rt_ge_skip_draw;
int g_width_fixed;  /* --width N: tests, always this many columns; -1: another width every 7 frames */
int g_detail_fixed = -1;  /* --detail N: tests, always this much left out */
int g_detail;  /* 0: everything is drawn, up to 2 */
int g_one_core;  /* --one-core: translate on the game's core */

#define RAM_LO 0x08400000u
#define RAM_SIZE 0x01C00000u
#define VRAM_LO 0x04000000u
#define GPU_BASE 0x18000000u  /* citro3d's base for vertex and index addresses */
#ifdef RT_PRX_LOADER
#define CMDBUF_SIZE (768u << 10)
#else
#define CMDBUF_SIZE (512u << 10)
#endif
#define C3DBUF_SIZE (64u << 10)
#ifdef RT_PRX_LOADER
#define DYN_SIZE (1024u << 10)
#else
#define DYN_SIZE (1536u << 10)
#endif
#define IDX_COUNT (640u << 10)
#define NGEO 4096
#define NGROUP 12288
#define NBONE 16384
#define NTEX 512
#define NQUADS 2048
#define NRUN 2048
#define RUN_COPY 512u         /* rows of PRIMs up to this many vertices are copied per frame */

/* Fog is a cut only in Peace Walker: without it the colours of a scene change at once */
#ifdef RT_PRX_LOADER
#define FOG_CUT (g_detail >= 2)
#else
#define FOG_CUT 0
#endif
/* --- addresses ------------------------------------------------------------------------------- */
static uint32_t g_vmap[4096];  /* per 512 bytes of VRAM: the RAM a transfer filled them from, or 0 */
static uint32_t g_pa[RAM_SIZE >> 12];  /* physical address of every page of the guest's RAM; 0: unknown */
static int g_copy_mem;
static int g_direct;           /* the GPU can read the guest's RAM */

static uint32_t resolve(uint32_t a) {
    a &= 0x0FFFFFFFu;
    if (a - VRAM_LO < 0x00800000u) {
        a &= 0x041FFFFFu;
        const uint32_t s = g_vmap[(a - VRAM_LO) >> 9];
        if (s) return s + (a & 511);
    }
    return a;
}
static const uint8_t *gp(uint32_t a) {
    a = resolve(a);
    return a - RAM_LO < RAM_SIZE ? (const uint8_t *)a : rt_ptr(a);
}
static uint32_t rel(uint32_t data) { return (ge.offset + (((ge.cmd[GE_CMD_BASE] & 0x000F0000u) << 8) | data)) & 0x0FFFFFFFu; }
uint32_t ge_rel(uint32_t data) { return rel(data); }

static uint32_t __attribute__((naked, noinline)) va_to_pa(const void *va, uint32_t write) {
    (void)va; (void)write;
    __asm__ volatile("svc 0x90\n bx lr");  /* Luma3DS: svcConvertVAToPA */
}
static void __attribute__((naked, noinline)) luma_flush(const void *p, uint32_t n) {
    (void)p; (void)n;
    __asm__ volatile("svc 0x91\n bx lr");  /* Luma3DS: svcFlushDataCacheRange */
}
static int g_flush_luma;
/* what the CPU wrote there reaches the memory the GPU reads */
static void flush(uint32_t a, uint32_t n) {
    if (g_flush_luma) luma_flush((const void *)a, n);
    else svcFlushProcessDataCache(CUR_PROCESS_HANDLE, a, n);
}
void rt_ge3ds_flush(const void *p, uint32_t n) { flush((uint32_t)p, n); }  /* (by the kernel: no request to a service, which would wait for the second core) */
static void map_pages(void) {
    int64_t luma = 0;
    uint32_t bad = 0, pieces = 0, last = 0;
    const int have = R_SUCCEEDED(svcGetSystemInfo(&luma, 0x10000, 0));
    for (uint32_t i = 0; have && i < RAM_SIZE >> 12; i++) {
        const uint32_t pa = va_to_pa((const void *)(RAM_LO + (i << 12)), 0);
        if (pa - 0x20000000u < 0x08000000u) { g_pa[i] = pa; pieces += pa != last + 0x1000; last = pa; }
        else { if (!bad) printf("[ge3ds] pagina %08lX fuera del alcance del chip: fisica %08lX\n", (unsigned long)(RAM_LO + (i << 12)), (unsigned long)pa); bad++; }
    }
    g_direct = have && !bad && !g_copy_mem;
    const Result res = svcFlushProcessDataCache(CUR_PROCESS_HANDLE, RAM_LO, 4096);
    g_flush_luma = R_FAILED(res);
    printf("[ge3ds] memoria para la GPU: %s (%lu tramos, %lu paginas sin direccion, volcado %08lX, Luma %lX)\n", g_direct ? "directa" : "por copia",
           (unsigned long)pieces, (unsigned long)bad, (unsigned long)res, (unsigned long)luma);
}
void rt_ge3ds_copy_mem(void) { g_copy_mem = 1; g_direct = 0; }  /* --copy-mem: as on a console where the chip cannot read it */
/* physical address of n bytes of guest RAM, 0 when the GPU cannot read them in one piece */
static uint32_t ram_pa(uint32_t a, uint32_t n) {
    a -= RAM_LO;
    if (!g_direct || a + n > RAM_SIZE) return 0;
    uint32_t p = a >> 12, e = (a + n - 1) >> 12;
    const uint32_t pa = g_pa[p] + (a & 0xFFF);
    for (; p < e; p++) if (g_pa[p + 1] != g_pa[p] + 0x1000) return 0;
    return pa;
}

/* one frame in 64 is timed in detail, for the log: 0 vertices, 1 state, 2 textures, 3 geometry lists */
static uint32_t g_part[4], g_part_last[4];
static int g_timed;
#define T_BEGIN const uint64_t t_0 = g_timed ? svcGetSystemTick() : 0
#define T_END(i) do { if (g_timed) g_part[i] += (uint32_t)(svcGetSystemTick() - t_0); } while (0)
/* --- command buffer -------------------------------------------------------------------------- */
static uint32_t *cp, *cp_end;
static inline void W(uint32_t reg, uint32_t v) { cp[0] = v; cp[1] = reg | 0xF0000u; cp += 2; }
static inline void WM(uint32_t reg, uint32_t mask, uint32_t v) { cp[0] = v; cp[1] = reg | mask << 16; cp += 2; }
/* Numbers the chip must not get: NaN, infinity, or so large that a matrix makes them infinite in its 24-bit floats.
 * It can hang on them. (bit 31 of BADF is set for these) */
#define BADF(w) (((w) & 0x7FFFFFFFu) + 0x2C800000u)
#define BADF24(w) (((w) & 0x7FFFFFu) + 0x8000u)  /* the same for a GE float (bit 23): infinity and NaN */
static uint32_t bad_floats(const float *v, int n) {
    const uint32_t *s = (const uint32_t *)v;
    uint32_t b = 0;
    for (int i = 0; i < n; i++) b |= BADF(s[i]);
    return b >> 31;
}
/* n vec4 (x y z w) to the vertex shader's registers from reg on */
static void uni_clean(uint32_t reg, const float *v, int n) {
    W(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | reg);
    const uint32_t *s = (const uint32_t *)v;
    uint32_t *d = cp;
    d[0] = s[3]; d[1] = GPUREG_VSH_FLOATUNIFORM_DATA | 0xF0000u | (uint32_t)(n * 4 - 1) << 20;
    d[2] = s[2]; d[3] = s[1]; d[4] = s[0];
    d += 5;
    for (int i = 1; i < n; i++) { s += 4; d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0]; d += 4; }
    if ((d - cp) & 1) *d++ = 0;
    cp = d;
}
static void uni(uint32_t reg, const float *v, int n) {
    static const uint32_t none[32];
    if (n <= 8 && bad_floats(v, n * 4)) { uni_clean(reg, (const float *)none, n); return; }
    uni_clean(reg, v, n);
}


/* --- shader ---------------------------------------------------------------------------------- */
static DVLB_s *g_dvlb;
static shaderProgram_s g_prog;
static int u_mvp, u_fogrow, u_tcx, u_k0, u_envu, u_lpos, u_lcol, u_latt, u_bone;
enum { B_SKIN, B_W2, B_W3, B_W4, B_W5, B_W6, B_W7, B_W8, B_TC16, B_4444, B_LIT, B_POINT, B_ENV, B_VDIF, B_PAL, B_COUNT };
_Static_assert(B_COUNT <= 15, "the chip sets b15 by itself");
static uint32_t g_bool[B_COUNT];

/* --- frame ----------------------------------------------------------------------------------- */
static C3D_RenderTarget *g_rt;
static uint32_t g_list;       /* the list being drawn */
static int g_open;            /* a frame is being built */
static int g_nodraw;          /* this frame is not drawn */
static int g_drawn_any;       /* something was drawn since the frame began */
static uint32_t g_frame_no = 16;
static uint32_t *g_cmd[2];    /* command buffers: one is being written while the chip may read the other */
static uint8_t *g_dyn[2], *g_dynp, *g_dyn_end;  /* vertices made per frame */
static uint32_t g_dyn_pa[2], g_seq_pa, g_idx_pa, g_quads_pa;
static int g_buf_i;
static inline uint32_t dyn_pa(const void *p) { return g_dyn_pa[g_buf_i] + (uint32_t)((const uint8_t *)p - g_dyn[g_buf_i]); }
static int g_clear;           /* the frame begins with a clear, to these values */
static uint32_t g_clear_color, g_clear_z, g_clear_seen;
static int g_bad_matrix;      /* the matrices of the current state cannot be used */
static uint32_t g_safe_until; /* after the chip hung: no effects until this frame */
static uint16_t *g_quads;     /* NQUADS strips of four vertices as triangles */
static uint16_t *g_seq;       /* 0 1 2 ... : indices of plain strips */
static float *g_zero;         /* three equal vertices */
static uint32_t g_white_pa, g_ramp_pa;
static uint32_t g_dirty;      /* D_*: state the chip does not have yet */
static uint32_t g_main[4];    /* the displayed buffers */
static int g_nmain;
static struct { uint32_t lo, hi; } g_rtt[32];  /* other buffers drawn into: textures there cannot be used */
static int g_nrtt;
static struct { uint32_t draws, thr, tris, geo_hit, geo_new, tex_new, skipped, dynbytes, cmdbytes, bad, why[6]; uint64_t ticks, wait; float gpu; } S, S_last;

enum {
    D_PV = 1, D_WORLD = 2, D_LIGHT = 4, D_TEX = 8, D_UV = 16, D_TEV = 32, D_BLEND = 64, D_DEPTH = 128, D_ALPHA = 256,
    D_CULL = 512, D_SCISSOR = 1024, D_FOG = 2048, D_TARGET = 4096, D_FMT = 8192, D_ALL = 0xFFFFFFFF
};
static uint16_t g_dtab[256];

static void init_tables(void) {
    static const struct { uint8_t lo, hi; uint16_t d; } t[] = {
        { GE_CMD_LIGHTINGENABLE, 0x1B, D_LIGHT }, { GE_CMD_CULLFACEENABLE, 0x1D, D_CULL }, { GE_CMD_TEXTUREMAPENABLE, 0x1E, D_TEX | D_TEV | D_UV | D_TARGET },
        { GE_CMD_FOGENABLE, 0x1F, D_FOG | D_TEV }, { GE_CMD_ALPHABLENDENABLE, 0x21, D_BLEND }, { GE_CMD_ALPHATESTENABLE, 0x22, D_ALPHA },
        { GE_CMD_ZTESTENABLE, 0x23, D_DEPTH }, { GE_CMD_VIEWPORTXSCALE, GE_CMD_VIEWPORTZCENTER, D_PV },
        { GE_CMD_TEXSCALEU, GE_CMD_TEXOFFSETV, D_UV }, { GE_CMD_OFFSETX, GE_CMD_OFFSETY, D_PV },
        { GE_CMD_REVERSENORMAL, 0x51, D_LIGHT }, { GE_CMD_MATERIALUPDATE, GE_CMD_MATERIALALPHA, D_LIGHT },
        { GE_CMD_AMBIENTCOLOR, 0x9A, D_LIGHT }, { GE_CMD_CULL, 0x9B, D_CULL }, { GE_CMD_FRAMEBUFPTR, GE_CMD_FRAMEBUFWIDTH, D_TARGET },
        { GE_CMD_TEXADDR0, 0xA0, D_TEX | D_TARGET }, { GE_CMD_TEXBUFWIDTH0, 0xA8, D_TEX | D_TARGET }, { GE_CMD_TEXSIZE0, 0xB8, D_TEX | D_UV },
        { GE_CMD_TEXMAPMODE, GE_CMD_TEXSHADELS, D_UV | D_LIGHT | D_TARGET }, { GE_CMD_TEXMODE, GE_CMD_TEXFORMAT, D_TEX | D_TEV },
        { GE_CMD_CLUTFORMAT, GE_CMD_TEXWRAP, D_TEX }, { GE_CMD_TEXFUNC, GE_CMD_TEXENVCOLOR, D_TEV }, { GE_CMD_FOG1, GE_CMD_FOGCOLOR, D_FOG },
        { GE_CMD_FRAMEBUFPIXFORMAT, 0xD2, D_TARGET }, { GE_CMD_SCISSOR1, GE_CMD_SCISSOR2, D_SCISSOR }, { GE_CMD_ALPHATEST, 0xDB, D_ALPHA },
        { GE_CMD_ZTEST, 0xDE, D_DEPTH }, { GE_CMD_BLENDMODE, GE_CMD_BLENDFIXEDB, D_BLEND }, { GE_CMD_ZWRITEDISABLE, GE_CMD_MASKALPHA, D_DEPTH },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) for (int c = t[i].lo; c <= t[i].hi; c++) g_dtab[c] |= t[i].d;
}

static float ge_float(uint32_t op) { union { uint32_t u; float f; } v = { op << 8 }; return v.f; }
static void rgb(float o[3], uint32_t c) { o[0] = (float)(c & 255) / 255; o[1] = (float)(c >> 8 & 255) / 255; o[2] = (float)(c >> 16 & 255) / 255; }

/* --- vertex formats --------------------------------------------------------------------------- */
typedef struct {
    uint32_t vt;
    uint8_t stride, otc, ocol, onrm, opos, owt, nw, ok;
    uint8_t tc, col, nrm, pos;
    uint32_t bools, fmt_lo, fmt_hi, cfg1, cfg2, perm_lo, nattr;
    uint8_t nf, fw[16];            /* the words that are floats, the position last */
} VF;
static VF g_vf[256];
static int g_nvf;
static int g_geo_full;
#ifdef RT_PRX_LOADER
static void pool_turn(void);
static uint32_t g_nleaf, g_nlops, *g_lops;
static void leaf_reset(void);
#define NLEAF 1024
#define NLOPS 32768
#endif

static const VF *vformat(uint32_t vt) {
    static const uint8_t sz[4] = { 0, 1, 2, 4 }, csz[8] = { 0, 0, 0, 0, 2, 2, 2, 4 };
    static const uint8_t ptype[4] = { 0, 0, 2, 3 };  /* signed byte, short, float */
    vt &= 0x00FFFFFFu;
    static const VF *last;
    if (last && last->vt == vt) return last;
    for (int i = 0; i < g_nvf; i++) if (g_vf[i].vt == vt) return last = &g_vf[i];
    if (g_nvf == 256) { g_nvf = 0; g_geo_full = 1; }
    VF *f = &g_vf[g_nvf++];
    memset(f, 0, sizeof(*f));
    f->vt = vt;
    f->tc = vt & 3; f->col = vt >> 2 & 7; f->nrm = vt >> 5 & 3; f->pos = vt >> 7 & 3;
    const uint32_t wt = vt >> 9 & 3;
    f->nw = wt ? (uint8_t)((vt >> 14 & 7) + 1) : 0;
    uint32_t o = 0, al = 1;
#define FIELD(off, size, n) do { if (size) { o = (o + (size) - 1) & ~((size) - 1u); (off) = (uint8_t)o; o += (size) * (n); if ((size) > al) al = (size); } } while (0)
    FIELD(f->owt, sz[wt], f->nw);
    FIELD(f->otc, sz[f->tc], 2u);
    FIELD(f->ocol, (uint32_t)csz[f->col], 1u);
    FIELD(f->onrm, sz[f->nrm], 3u);
    FIELD(f->opos, sz[f->pos], 3u);
#undef FIELD
    f->stride = (uint8_t)((o + al - 1) & ~(al - 1));
    /* the same fields as PICA attributes, in memory order; the chip aligns each to its element size too */
    uint32_t n = 0, perm = 0, fl = 0, fh = 0;
#define ATTR(type, count, reg) do { const uint32_t d = (uint32_t)(type) | ((uint32_t)(count) - 1) << 2; \
        if (n < 8) fl |= d << n * 4; else fh |= d << (n - 8) * 4; perm |= (uint32_t)(reg) << n * 4; n++; } while (0)
    static const uint8_t wtype[4] = { 0, 1, 2, 3 };  /* unsigned byte, short, float */
    if (f->nw) ATTR(wtype[wt], f->nw > 4 ? 4 : f->nw, 4);
    if (f->nw > 4) ATTR(wtype[wt], f->nw - 4, 5);
    if (f->tc) ATTR(f->tc == 1 ? 1 : f->tc, 2, 3);
    if (f->col == 7) ATTR(1, 4, 2);
    else if (f->col >= 4) ATTR(2, 1, 2);
    if (f->nrm) ATTR(ptype[f->nrm], (f->nrm == 1 && f->opos - f->onrm == 4) ? 4 : 3, 1);
    ATTR(ptype[f->pos], 3, 0);
#undef ATTR
    f->nattr = n;
    f->fmt_lo = fl;
    f->fmt_hi = fh | ((0xFFFu << n) & 0xFFFu) << 16 | (n - 1) << 28;
    f->cfg1 = 0x76543210u & (n >= 8 ? 0xFFFFFFFFu : (1u << n * 4) - 1);
    f->cfg2 = (uint32_t)f->stride << 16 | n << 28;
    f->perm_lo = perm;
    for (int i = 0; i < f->nw; i++) f->bools |= g_bool[B_SKIN + i];
    if (wt == 1) f->bools |= g_bool[B_PAL];  /* (with B_SKIN: weights of 8 bits) */
    if (wt == 3) for (int i = 0; i < f->nw; i++) f->fw[f->nf++] = (uint8_t)(f->owt / 4 + i);
    if (f->tc == 3) for (int i = 0; i < 2; i++) f->fw[f->nf++] = (uint8_t)(f->otc / 4 + i);
    if (f->nrm == 3) for (int i = 0; i < 3; i++) f->fw[f->nf++] = (uint8_t)(f->onrm / 4 + i);
    if (f->pos == 3) for (int i = 0; i < 3; i++) f->fw[f->nf++] = (uint8_t)(f->opos / 4 + i);
    if (f->tc == 2) f->bools |= g_bool[B_TC16];
    if (f->col >= 4 && f->col < 7) f->bools |= g_bool[B_4444];
    f->ok = f->pos && (!wt || wt == 3 || (wt == 1 && f->pos == 2 && (f->nw & 1) == 0)) && !(vt >> 11 & 3) && !(vt >> 18 & 7) && f->col != 4 && f->col != 5;
    if (!f->ok) printf("[ge3ds] formato de vertices %06lX sin soporte completo\n", (unsigned long)vt);
    return f;
}

/* --- translated geometry lists ----------------------------------------------------------------- */
typedef struct {
    const VF *f;
    uint32_t vaddr;                /* first vertex (as the list addresses it) */
    uint32_t idx, bones;           /* first index, first bone reference */
    uint32_t src, pa;              /* where the vertices were at the last draw, for the GPU; pa 0: copied per frame */
    uint32_t sum, full;            /* of some words, looked at often, and of all of them */
    uint16_t nv, nstrip, ntri, nbones;
    void *copy;
    float mid[3], reach;           /* a ball around the vertices, in their own units; reach 0: not worked out */
    uint8_t steady, phase;         /* draws since the vertices last changed (up to 255), and when they are looked at again */
} Group;
typedef struct Geo {
    struct Geo *next;
    const uint32_t *w;             /* the list */
    uint32_t off0, base0, sig, vt_end, va_end, base_end;
    Group *g;
    uint16_t words, ngroups;
    uint8_t kind, uses_off;        /* kind 1: geometry list, 0: anything else */
    uint8_t fat_wait;              /* draws until it is tried to put it together; 255: never */
    struct Fat *fat;               /* its pieces put together */
} Geo;
static Geo *g_geoh[1024], *g_geos;
static Group *g_groups;
static uint32_t *g_bones;          /* address of a bone matrix list | slot << 28 */
static uint16_t *g_idx;
static uint32_t g_ngeo, g_ngroup, g_nbone, g_nidx;
static uint32_t g_idx_new = 0xFFFFFFFF;  /* the first index written since the last frame went to the chip */
#define IDX_FROM(i) do { if ((i) < g_idx_new) g_idx_new = (i); } while (0)

/* a row of PRIMs in the frame's own list; found again by what it says, not by where it is */
typedef struct Run { struct Run *next; uint32_t h1, h2, vaddr, vt; Group g; } Run;
static Run *g_runh[256], *g_runs, *g_run_last;
static uint32_t g_run_gen;
static uint32_t g_nrun;

static void fat_free(Geo *g);
static void geo_reset(void) {
    for (uint32_t i = 0; i < g_ngeo; i++) fat_free(&g_geos[i]);
    memset(g_geoh, 0, sizeof(g_geoh));
    memset(g_runh, 0, sizeof(g_runh));
    g_run_gen++;
    for (uint32_t i = 0; i < g_nrun; i++) if (g_runs[i].g.copy) linearFree(g_runs[i].g.copy);
    g_nrun = 0;
    for (uint32_t i = 0; i < g_ngroup; i++) if (g_groups[i].copy) linearFree(g_groups[i].copy);
    g_ngeo = g_ngroup = g_nbone = g_nidx = 0;
    g_geo_full = 0;
}
static uint32_t list_sig(const uint32_t *w, uint32_t n) { return w[0] ^ w[n >> 1] * 3u ^ w[n - 1] * 5u ^ w[n >> 2] * 7u ^ w[n - 1 - (n >> 2)] * 11u; }


static Geo *geo_translate(Geo *g, const uint32_t *w) {
    fat_free(g); g->fat_wait = 20;
    g->w = w; g->off0 = ge.offset; g->base0 = ge.cmd[GE_CMD_BASE]; g->kind = 0; g->uses_off = 1; g->ngroups = 0; g->g = g_groups + g_ngroup;
    uint32_t off = ge.offset, base = ge.cmd[GE_CMD_BASE], vt = ge.cmd[GE_CMD_VERTEXTYPE] & 0xFFFFFF, va = 0, slot = 0, n = 0;
    int have_vt = 0, have_va = 0, own_off = 0, own_base = 0;
    const uint32_t groups0 = g_ngroup, bones0 = g_nbone, idx0 = g_nidx;
    IDX_FROM(idx0);
    Group *cur = NULL;
    uint32_t pend = g_nbone;       /* bone references since the last draw */
    const VF *f = NULL;
    static uint16_t tri[8192];
    uint32_t ntri = 0;
#define CLOSE() do { if (cur) { if (g_nidx + ntri > IDX_COUNT) goto full; memcpy(g_idx + g_nidx, tri, ntri * 2); g_nidx += ntri; cur->ntri = (uint16_t)ntri; ntri = 0; cur = NULL; } } while (0)
#define REL(d) ((off + (((base & 0x000F0000u) << 8) | (d))) & 0x0FFFFFFFu)
    for (;; n++) {
        if (n == 0xFFFF) goto other;
        const uint32_t op = w[n], c = op >> 24, d = op & 0xFFFFFF;
        if (c == GE_CMD_PRIM) {
            const uint32_t type = d >> 16 & 7, cnt = d & 0xFFFF;
            if (!have_vt || !have_va || type < 3 || type > 5) goto other;
            if (!cnt) continue;
            if (!cur) {
                if (g_ngroup == NGROUP) goto full;
                if (!f || f->vt != vt) f = vformat(vt);
                if (!f->ok || vt >> 23 & 1) goto other;
                cur = &g_groups[g_ngroup++];
                memset(cur, 0, sizeof(*cur));
                cur->f = f; cur->phase = (uint8_t)g_ngroup; cur->vaddr = va; cur->idx = g_nidx; cur->bones = pend; cur->nbones = (uint16_t)(g_nbone - pend);
                pend = g_nbone;
                g->ngroups++;
            }
            const uint32_t first = cur->nv;
            if (first + cnt > 0xFFFF) goto other;
            if (type == 4 && cnt >= 3) {
                if (cur->nstrip + cnt + 3 > 0xFFFF) goto other;
                if (g_nidx + cnt + 3 > IDX_COUNT) goto full;
                uint16_t *q = g_idx + g_nidx;
                if (cur->nstrip) { q[0] = q[-1]; q[1] = (uint16_t)first; q += 2; if (cur->nstrip & 1) *q++ = (uint16_t)first; }
                for (uint32_t i = 0; i < cnt; i++) *q++ = (uint16_t)(first + i);
                cur->nstrip = (uint16_t)(cur->nstrip + (q - (g_idx + g_nidx)));
                g_nidx = (uint32_t)(q - g_idx);
            } else if (type != 4) {
                if (ntri + cnt * 3 > sizeof(tri) / 2) goto other;
                if (type == 3) for (uint32_t i = 0; i < cnt / 3 * 3; i++) tri[ntri++] = (uint16_t)(first + i);
                else for (uint32_t i = 2; i < cnt; i++) { tri[ntri++] = (uint16_t)first; tri[ntri++] = (uint16_t)(first + i - 1); tri[ntri++] = (uint16_t)(first + i); }
            }
            cur->nv = (uint16_t)(first + cnt);
            va += cnt * f->stride;
            continue;
        }
        if (c == GE_CMD_NOP || c == 0xFF || c == GE_CMD_TEXFLUSH) continue;
        if (c == GE_CMD_RET) break;
        CLOSE();
        if (c == GE_CMD_VERTEXTYPE) { vt = d; have_vt = 1; }
        else if (c == GE_CMD_OFFSETADDR) { off = d << 8; own_off = 1; }
        else if (c == GE_CMD_BASE) { base = d; own_base = 1; }
        else if (c == GE_CMD_VADDR) { va = REL(d); have_va = 1; if (!own_off || !own_base) g->uses_off |= 2; }
        else if (c == GE_CMD_BONEMATRIXNUMBER) slot = d & 0x7F;
        else if (c == GE_CMD_CALL) {
            const uint32_t t = REL(d & 0xFFFFFC);
            const uint32_t *b = (const uint32_t *)gp(t);
            if (!own_off || !own_base) g->uses_off |= 2;
            if (b[0] >> 24 != GE_CMD_BONEMATRIXDATA || b[11] >> 24 != GE_CMD_BONEMATRIXDATA || b[12] >> 24 != GE_CMD_RET || slot % 12 || slot >= 96) goto other;
            if (g_nbone == NBONE) goto full;
            g_bones[g_nbone++] = t | (slot / 12) << 28;
            slot += 12;
        } else goto other;
    }
    CLOSE();
    if (!g->ngroups || pend != g_nbone) goto other;
    g->kind = 1; g->uses_off = (g->uses_off & 2) != 0; g->vt_end = vt; g->va_end = va; g->base_end = base & 0xFFFFFF;
    g->words = (uint16_t)(n + 1);
    g->sig = list_sig(w, n + 1);
    S.geo_new++;
    return g;
full:
    g_geo_full = 1;
other:
    g_ngroup = groups0; g_nbone = bones0; g_nidx = idx0;
    g->ngroups = 0; g->words = 1; g->sig = list_sig(w, 1); g->uses_off = 0;
    return g;
#undef CLOSE
#undef REL
}

static Geo *geo_get(const uint32_t *w) {
    Geo **h = &g_geoh[((uint32_t)w >> 4 ^ (uint32_t)w >> 14) & 1023], *g;
    for (g = *h; g; g = g->next)
        if (g->w == w) {
            if (g->sig == list_sig(w, g->words) && (!g->uses_off || (g->off0 == ge.offset && g->base0 == ge.cmd[GE_CMD_BASE]))) { S.geo_hit++; return g; }
            return geo_translate(g, w);  /* other content at the same place: its old groups stay unused until a reset */
        }
    if (g_ngeo == NGEO) { g_geo_full = 1; return NULL; }
    g = &g_geos[g_ngeo++];
    g->fat = NULL;
    g->next = *h;
    *h = g;
    return geo_translate(g, w);
}

/* --- textures ---------------------------------------------------------------------------------- */
#ifdef RT_PRX_LOADER
extern volatile uint32_t rt_font_dirty_gen;
extern volatile uint32_t rt_font_buf_lo, rt_font_buf_hi;
extern volatile uint32_t rt_font_addrs[8];
#endif
typedef struct Tex {
    struct Tex *next;
    uint32_t addr, clut, k1, k2;   /* what it was made from */
    uint32_t sig, seen, dim, pa, font_gen;
    uint8_t type, used, steady, phase, vram, mips, font_recheck;
    void *data;
} Tex;
#define VRAM_TEX_MAX (3072u << 10)  /* the movie player and the screen need the rest */
static void *g_stage[8];      /* main memory of textures that moved to VRAM: free once the chip has drawn that frame */
static int g_nstage;
static uint32_t g_vrambytes, g_vram_out;
static Tex *g_texh[256], g_tex[NTEX];
static uint32_t g_clut_addr, g_texbytes;
static uint8_t g_morton[8][8];

static uint32_t tex_sig(uint32_t addr, uint32_t bytes, uint32_t clut, uint32_t clutbytes) {
    uint32_t s = 0;
    const uint8_t *p = gp(addr);
    const uint32_t step = (bytes >> 4) & ~3u;
    for (uint32_t i = 0; i < 12; i++) s = (s << 5 | s >> 27) ^ *(const uint32_t *)(p + (i * step < bytes ? i * step : 0));
    if (clutbytes) {
        const uint32_t *c = (const uint32_t *)gp(clut), cstep = (clutbytes >> 5) ? (clutbytes >> 5) : 1;
        for (uint32_t i = 0; i < (clutbytes >> 2); i += cstep) s = (s << 5 | s >> 27) ^ c[i];
    }
    return s;
}
static uint32_t tex_bytes(const Tex *t) {
    uint32_t n = (t->dim & 0xFFFF) * (t->dim >> 16), b;
    n = t->type == GPU_RGBA8 ? n * 4 : t->type == GPU_ETC1 ? n / 2 : t->type == GPU_ETC1A4 ? n : n * 2;
    b = n;
    for (int i = 0; i < t->mips; i++) b += n >>= 2;
    return b;
}
/* Smaller copies of a 16-bit texture behind it: what is far away costs the chip fewer reads, and flickers less. Four
 * texels of a square follow each other in memory, and make one. */
static void tex_mips(uint16_t *s, uint32_t w, uint32_t h, int levels, int type) {
    const uint32_t m = type == GPU_RGB565 ? 0xF7DE : type == GPU_RGBA5551 ? 0xF7BC : 0xEEEE;
    for (; levels; levels--) {
        uint16_t *d = s + w * h;
        const uint32_t tw = w / 8;
        uint16_t *o = d;
        for (uint32_t ty = 0; ty < h / 16; ty++) for (uint32_t tx = 0; tx < w / 16; tx++)
            for (uint32_t q = 0; q < 4; q++) {
                const uint16_t *p = s + ((ty * 2 + (q >> 1)) * tw + tx * 2 + (q & 1)) * 64;
                for (int i = 0; i < 16; i++, p += 4) {
                    const uint32_t a = (p[0] & p[1]) + ((p[0] ^ p[1]) & m) / 2, b = (p[2] & p[3]) + ((p[2] ^ p[3]) & m) / 2;
                    *o++ = (uint16_t)((a | b) - ((a ^ b) & m) / 2);
                }
            }
        s = d; w /= 2; h /= 2;
    }
}
static void tex_free(Tex *t) {
    Tex **h = &g_texh[(t->addr >> 4 ^ t->clut >> 5) & 255];
    while (*h && *h != t) h = &(*h)->next;
    if (*h) *h = t->next;
    if (t->data) {
        if (t->vram) { vramFree(t->data); g_vrambytes -= tex_bytes(t); } else linearFree(t->data);
        g_texbytes -= t->used ? tex_bytes(t) : 0;
    }
    memset(t, 0, sizeof(*t));
}
/* frees the texture that was not used for the longest time (C3D_FrameBegin has waited for the last frame) */
#ifdef RT_PRX_LOADER
static int models_evict(uint32_t unseen);
#endif
static int tex_evict(void) {
#ifdef RT_PRX_LOADER
    if (models_evict(300)) return 1;  /* people of places left behind */
#endif
    Tex *o = NULL;
    for (int i = 0; i < NTEX; i++) if (g_tex[i].used && g_tex[i].seen + (g_tex[i].addr >= 0xF0000000u ? 60 : 1) < g_frame_no && (!o || g_tex[i].seen < o->seen)) o = &g_tex[i];
    if (!o) return 0;
    tex_free(o);
    return 1;
}

static uint32_t to8888(uint32_t v, int fmt) {
    uint32_t r, g, b, a = 255;
    switch (fmt) {
    case 0: r = v & 31; g = v >> 5 & 63; b = v >> 11 & 31; r = r << 3 | r >> 2; g = g << 2 | g >> 4; b = b << 3 | b >> 2; break;
    case 1: r = v & 31; g = v >> 5 & 31; b = v >> 10 & 31; a = v >> 15 ? 255 : 0; r = r << 3 | r >> 2; g = g << 3 | g >> 2; b = b << 3 | b >> 2; break;
    case 2: r = (v & 15) * 17; g = (v >> 4 & 15) * 17; b = (v >> 8 & 15) * 17; a = (v >> 12 & 15) * 17; break;
    default: return v;
    }
    return r | g << 8 | b << 16 | a << 24;
}
static uint16_t to_pica16(uint32_t c, int type) {
    const uint32_t r = c & 255, g = c >> 8 & 255, b = c >> 16 & 255, a = c >> 24;
    if (type == GPU_RGB565) return (uint16_t)(r >> 3 << 11 | g >> 2 << 5 | b >> 3);
    if (type == GPU_RGBA5551) return (uint16_t)(r >> 3 << 11 | g >> 3 << 6 | b >> 3 << 1 | a >> 7);
    return (uint16_t)(r >> 4 << 12 | g >> 4 << 8 | b >> 4 << 4 | a >> 4);
}

static int g_through, g_want_mips;

static int tex_make(Tex *t, uint32_t w, uint32_t h, int fmt, int swz, uint32_t stride, uint32_t clutfmt) {
    static const uint8_t bits[8] = { 16, 16, 16, 32, 4, 8, 16, 32 };
    const uint32_t bpp = bits[fmt], row = stride * bpp / 8;
    const uint8_t *src = gp(t->addr);
    static uint16_t pal[256];
    int type = GPU_RGBA8;
    if (fmt == 4 || fmt == 5) {
        const int pf = clutfmt & 3, n = fmt == 4 ? 16 : 256;
        const uint32_t shift = clutfmt >> 2 & 31, mask = clutfmt >> 8 & 255, start = (clutfmt >> 16 & 31) << 4;
        const uint8_t *c = gp(t->clut);
        static uint32_t full[256];
        uint32_t lo = 255, mid = 0;
        for (int i = 0; i < n; i++) {
            const uint32_t k = ((uint32_t)i >> shift & mask) | start;
            const uint32_t v = pf == 3 ? ((const uint32_t *)c)[k & 255] : to8888(((const uint16_t *)c)[k & 511], pf);
            full[i] = v;
            if (v >> 24 < lo) lo = v >> 24;
            mid |= (v >> 24) - 8 < 240;
        }
        type = lo >= 248 ? GPU_RGB565 : mid ? GPU_RGBA4 : GPU_RGBA5551;
        for (int i = 0; i < n; i++) pal[i] = to_pica16(full[i], type);
    } else if (fmt == 0) type = GPU_RGB565;
    else if (fmt == 1) type = GPU_RGBA5551;
    else if (fmt == 2) type = GPU_RGBA4;
    else if (fmt != 3) return 0;
    const uint32_t pw = w < 8 ? 8 : w, ph = h < 8 ? 8 : h, base = pw * ph * (type == GPU_RGBA8 ? 4 : 2);
    uint32_t bytes = base;
    int mips = 0;
#ifndef RT_PRX_LOADER
    if (type != GPU_RGBA8 && (g_detail < 1 || g_through)) while (mips < 4 && (pw >> mips) >= 16 && (ph >> mips) >= 16) { mips++; bytes += base >> mips * 2; }
#endif
    if (g_want_mips && type != GPU_RGBA8) while (mips < 3 && (pw >> mips) >= 16 && (ph >> mips) >= 16) { mips++; bytes += base >> mips * 2; }
    while (!(t->data = linearMemAlign(bytes, 128))) if (!tex_evict()) return 0;
    uint16_t *d16 = t->data;
    uint32_t *d32 = t->data;
    for (uint32_t ty = 0; ty < ph; ty += 8)
        for (uint32_t tx = 0; tx < pw; tx += 8, d16 += 64, d32 += 64) {
            const uint32_t xb = tx * bpp / 8;
            const uint8_t *p = swz ? src + ty * row + (xb & ~15u) * 8 + (xb & 15) : src + ty * row + xb;
            const uint32_t step = swz ? 16 : row;
            for (uint32_t y = 0; y < 8; y++) {
                const uint8_t *q = p + (h < 8 ? y & (h - 1) : y) * step;
                const uint8_t *m = g_morton[y];
                if (w < 8) {
                    for (uint32_t x = 0; x < 8; x++) {
                        const uint32_t sx = x & (w - 1);
                        if (fmt == 4) d16[m[x]] = pal[q[sx >> 1] >> (sx & 1) * 4 & 15];
                        else if (fmt == 5) d16[m[x]] = pal[q[sx]];
                        else if (fmt == 3) d32[m[x]] = __builtin_bswap32(((const uint32_t *)q)[sx]);
                        else d16[m[x]] = to_pica16(to8888(((const uint16_t *)q)[sx], fmt), type);
                    }
                } else if (fmt == 4) {
                    const uint32_t v = *(const uint32_t *)q;
                    for (uint32_t x = 0; x < 8; x++) d16[m[x]] = pal[v >> x * 4 & 15];
                } else if (fmt == 5) {
                    for (uint32_t x = 0; x < 8; x++) d16[m[x]] = pal[q[x]];
                } else if (fmt == 3) {
                    /* swizzled 32-bit rows of 8 texels span two blocks */
                    for (uint32_t x = 0; x < 8; x++) d32[m[x]] = __builtin_bswap32(((const uint32_t *)(swz && x > 3 ? q + 128 - 16 : q))[x]);
                } else {
                    for (uint32_t x = 0; x < 8; x++) d16[m[x]] = to_pica16(to8888(((const uint16_t *)q)[x], fmt), type);
                }
            }
        }
    tex_mips(t->data, pw, ph, mips, type);
    GSPGPU_FlushDataCache(t->data, bytes);
    t->mips = (uint8_t)mips;
    t->type = (uint8_t)type;
    t->dim = ph | pw << 16;
    t->pa = osConvertVirtToPhys(t->data);
    t->used = 1;
    g_texbytes += bytes;
    S.tex_new++;
    return 1;
}

static Tex *tex_get(void) {
    const uint32_t a = resolve((ge.cmd[GE_CMD_TEXADDR0] & 0xFFFFF0) | ((ge.cmd[GE_CMD_TEXBUFWIDTH0] & 0x0F0000) << 8));
    const uint32_t ts = ge.cmd[GE_CMD_TEXSIZE0], fmt = ge.cmd[GE_CMD_TEXFORMAT] & 15, swz = ge.cmd[GE_CMD_TEXMODE] & 1;
    const uint32_t stride = ge.cmd[GE_CMD_TEXBUFWIDTH0] & 0x7FF, cf = ge.cmd[GE_CMD_CLUTFORMAT] & 0x1FFFFF;
    const int pal = fmt == 4 || fmt == 5;
    const uint32_t clut = pal ? g_clut_addr : 0, k1 = (ts & 0xF0F) | fmt << 16 | swz << 20, k2 = stride | (pal ? cf : 0) << 11;
    uint32_t lw = ts & 15, lh = ts >> 8 & 15;
    if (fmt > 5 || lw > 9 || lh > 9 || !stride) {
        static uint32_t told;
        if (!(told >> fmt & 1)) { told |= 1u << fmt; printf("[ge3ds] textura de formato %lu (%lu x %lu) sin soporte\n", (unsigned long)fmt, 1ul << lw, 1ul << lh); }
        return NULL;
    }
    Tex **h = &g_texh[(a >> 4 ^ clut >> 5) & 255], *t;
    static const uint8_t bits[6] = { 16, 16, 16, 32, 4, 8 };
    const uint32_t bytes = (stride << lh) * bits[fmt] / 8, cb = !pal ? 0 : (fmt == 4 ? 16u : 256u) * ((cf & 3) == 3 ? 4 : 2);
    for (t = *h; t; t = t->next) if (t->addr == a && t->clut == clut && t->k1 == k1 && t->k2 == k2) break;
#ifdef RT_PRX_LOADER
    uint8_t next_recheck = 0;
#endif
    if (t) {
        /* NEVER free a texture already bound earlier in this same frame (prevents white box glitch in credits). */
        if (t->seen == g_frame_no) return t->used ? t : NULL;
#ifdef RT_PRX_LOADER
        /* Match Peace Walker's exact CPU-written font atlases (both the swizzled menu/HUD/subtitle atlas
         * at FontMgr+4536 and the pspfont_queue yellow tutorial atlas), regardless of g_through or swizzle,
         * with ZERO false positives on 3D world textures. Re-upload for 3 frames after sceFont writes. */
        const uint32_t fgen = rt_font_dirty_gen;
        int is_dyn_font = 0;
        for (int fi = 0; fi < 8; fi++) {
            uint32_t fa = rt_font_addrs[fi];
            if (fa && a >= fa && a < fa + 262144u) { is_dyn_font = 1; break; }
        }
        if (!is_dyn_font && g_through && bytes <= 131072u && (fmt == 4 || fmt == 5)) is_dyn_font = 1;
        const int gen_bump = is_dyn_font && (t->font_gen != fgen);
        const int recheck_due = is_dyn_font && (t->font_recheck > 0);
        const int font_changed = gen_bump || recheck_due;
        if (gen_bump) next_recheck = 3;
        else if (recheck_due) next_recheck = (uint8_t)(t->font_recheck - 1);
#else
        const int is_dyn_font = (bytes <= 131072u && (fmt == 4 || fmt == 5));
        const int font_changed = 0;
#endif
        if (!font_changed && ((!is_dyn_font && t->steady > 16 && (t->phase + g_frame_no) & 7) || t->sig == tex_sig(a, bytes, clut, cb))) {
            if (t->steady < 255) t->steady++;
            t->seen = g_frame_no;
            return t->used ? t : NULL;
        }
        tex_free(t);
    }
    for (;;) {
        t = NULL;
        for (int i = 0; i < NTEX && !t; i++) if (!g_tex[i].addr) t = &g_tex[i];
        if (t || !tex_evict()) break;
    }
    if (!t) return NULL;
    t->addr = a; t->clut = clut; t->k1 = k1; t->k2 = k2; t->seen = g_frame_no;
    t->sig = tex_sig(a, bytes, clut, cb);
#ifdef RT_PRX_LOADER
    t->font_gen = rt_font_dirty_gen;
    t->font_recheck = next_recheck;
#endif
    t->phase = (uint8_t)(t - g_tex);
    t->next = *h;
    *h = t;
    if (tex_make(t, 1u << lw, 1u << lh, (int)fmt, (int)swz, stride, cf)) return t;
    t->sig ^= 1;  /* no memory: tried again in the next frame */
    return NULL;
}

/* --- state --------------------------------------------------------------------------------------- */
static float g_pv[4][4], g_mvp[4][4];
static uint32_t g_vt_now = 0xFFFFFFFF, g_bools_now, g_prim_now;
static const VF *g_vf_now;
static const uint32_t *g_bone_now[24];  /* the matrix each bone slot holds */
static uint32_t g_bone_val[8][12];
static uint8_t g_bone_val_ok[8];
static const uint32_t *g_bone_src[8];  /* named by the list and not sent yet: many are for pieces nobody will see */
static uint32_t g_bone_dirty;
static float g_lod;      /* surfaces smaller than this many pixels are left out */
float g_lod_min;
static uint8_t g_mvp_through, g_fog_ident, g_k0_ok, g_tcx_ok, g_tex_ok, g_tev_ok;
static float g_k0_now[8], g_tcx_now[4];
static uint32_t g_tex_dim, g_tex_par, g_tex_lod, g_tex_pa, g_tex_type;
static uint32_t g_tev_now[8];
static int g_skip_state;      /* draws with the current target and texture are left out */

static aptHookCookie g_hook;  /* aptHook leaves citro3d's own hook in here */

/* The chip did not finish its list. What it was doing goes to the log (and the list to a file), it is reset, and the
 * queue goes on as if it had finished: one bad picture instead of a frozen console. */
static void gpu_hung(void) {
    static int times;
    extern void gxCmdQueueInterrupt(GSPGPU_Event irq);
    const uint32_t *list = g_cmd[g_buf_i ^ g_open];
    times++;
    if (times <= 8) {
        static uint32_t reg[0x300];
        uint32_t busy = 0;
        GSPGPU_ReadHWRegs(0x400034, (u32 *)&busy, 4);
        for (uint32_t i = 0; i < 0x300; i += 0x20) GSPGPU_ReadHWRegs(0x401000 + i * 4, (u32 *)&reg[i], 0x80);
        /* the draw it hangs on: the last one before the registers it holds change again */
        uint32_t nd = 0, at = 0;
        for (uint32_t i = 0; i + 8 < CMDBUF_SIZE / 4 && (list[i + 1] & 0xFFFF) != GPUREG_FINALIZE; i += 2)
            if (list[i + 1] == (GPUREG_DRAWELEMENTS | 0xF0000u)) nd++;
            else if (list[i + 1] == (GPUREG_ATTRIBBUFFER0_OFFSET | 0xF0000u) && list[i] == reg[GPUREG_ATTRIBBUFFER0_OFFSET] &&
                     list[i + 5] == (GPUREG_INDEXBUFFER_CONFIG | 0xF0000u) && list[i + 4] == reg[GPUREG_INDEXBUFFER_CONFIG]) at = nd + 1;
        printf("[ge3ds] EL CHIP GRAFICO SE PARO (vez %d): cuadro %lu, lista %08lX, ocupado %08lX, dibujo %lu\n", times, (unsigned long)g_frame_no,
               (unsigned long)g_list, (unsigned long)busy, (unsigned long)at);
        printf("[ge3ds]   vertices %08lX formato %08lX %08lX indices %08lX x %lu primitiva %08lX textura %08lX\n", (unsigned long)reg[0x203], (unsigned long)reg[0x201],
               (unsigned long)reg[0x205], (unsigned long)reg[0x227], (unsigned long)reg[0x228], (unsigned long)reg[0x25E], (unsigned long)reg[0x85]);
        if (times <= 2) {
            FILE *f = fopen(times == 1 ? RT_SD_DIR "/chip1.bin" : RT_SD_DIR "/chip2.bin", "wb");
            if (f) {
                const uint32_t h[8] = { 0x50494843, CMDBUF_SIZE, DYN_SIZE, osConvertVirtToPhys(g_dyn[g_buf_i ^ g_open]), g_nidx, osConvertVirtToPhys(g_idx), at, g_frame_no };
                fwrite(h, 4, 8, f); fwrite(reg, 4, 0x300, f); fwrite(list, 1, CMDBUF_SIZE, f);
                fwrite(g_dyn[g_buf_i ^ g_open], 1, DYN_SIZE, f); fwrite(g_idx, 2, g_nidx, f);
                fclose(f);
            }
        }
    }
    const Result res = GSPGPU_ResetGpuCore();
    if (times <= 8) printf("[ge3ds]   chip reiniciado (%08lX)\n", (unsigned long)res);
    if (g_hook.callback) g_hook.callback(APTHOOK_ONRESTORE, g_hook.param);  /* citro3d sends everything again */
    g_safe_until = g_frame_no + 60;
    gxCmdQueueInterrupt(GSPGPU_EVENT_P3D);
}
static void gpu_idle(void) { while (!gxCmdQueueWait(NULL, SYSCLOCK_ARM11 * 3 / 4)) gpu_hung(); }

/* When the chip cannot keep up, the frame is drawn with fewer columns than the screen's 400 and stretched, smoothly, at
 * its end. Two targets as one switch in the command list. */
static C3D_Tex g_lo_tex;
static C3D_RenderTarget *g_lo;
static int g_w = 400, g_w_next = 400;
static void target_to(const C3D_FrameBuf *f, float h) {
    const uint32_t dim = 0x01000000u | (uint32_t)(f->height - 1) << 12 | f->width;
    W(GPUREG_FRAMEBUFFER_FLUSH, 1);
    W(GPUREG_FRAMEBUFFER_INVALIDATE, 1);
    W(GPUREG_DEPTHBUFFER_LOC, osConvertVirtToPhys(f->depthBuf) >> 3);
    W(GPUREG_COLORBUFFER_LOC, osConvertVirtToPhys(f->colorBuf) >> 3);
    W(GPUREG_FRAMEBUFFER_DIM, dim);
    W(GPUREG_RENDERBUF_DIM, dim);
    W(GPUREG_VIEWPORT_WIDTH, f32tof24(120));
    W(GPUREG_VIEWPORT_INVW, f32tof31(2.0f / 240) << 1);
    W(GPUREG_VIEWPORT_HEIGHT, f32tof24(h / 2));
    W(GPUREG_VIEWPORT_INVH, f32tof31(2.0f / h) << 1);
    W(GPUREG_VIEWPORT_XY, 0);
}
/* a frame of 33 ms leaves the chip about 30 */
#ifdef RT_PRX_LOADER
static struct { uint32_t draws, thr, rows; uint64_t ticks; } g_drawn;  /* the last frame that was drawn: every other one may be skipped */
#endif
float g_slow = 1;  /* (tests: as if the translation took so many times longer) */
static void width_choose(void) {
    static float avg, tr;
    /* when the translation cannot keep up, or the chip even with the fewest columns, less is drawn */
    if (g_detail_fixed >= 0) g_detail = g_detail_fixed > 2 ? 2 : g_detail_fixed;
#ifdef RT_PRX_LOADER
    else {
        /* Only enable heavy 3D cuts in actual 3D scenes (>=150 draws); keep menus/credits/title 100% intact. */
        if (g_drawn.draws > 0) g_detail = (g_drawn.draws + g_drawn.rows >= 150 && g_drawn.thr != g_drawn.draws) ? 2 : 0;  /* pure-2D frames (menus, credits, text) are never cut */
    }
    /* 50 ms a picture, and the game waits for this: small things go until it takes no more than 34 */
    if (g_detail >= 2 && g_drawn.ticks) {
        const float t = (float)g_drawn.ticks / 268112 * g_slow;
        tr += (t - tr) * (t > tr ? 0.5f : 0.2f);
        if (tr > 34) g_lod += tr > 60 ? 2.0f : tr > 45 ? 1.0f : 0.3f;
        else if (tr < 28) g_lod -= 0.06f;
        g_lod = g_lod > 14 ? 14 : g_lod < g_lod_min ? g_lod_min : g_lod;
    } else if (g_detail < 2) g_lod = 0;
    g_drawn.ticks = 0;
#else
    else if (S_last.ticks) {
        static int wait;
        tr += ((float)S_last.ticks / 268112 - tr) * 0.25f;
        if (wait) wait--;
        else if (g_detail < 2 && (tr > (g_detail ? 19.5f : 16.0f) || (avg > 24.0f && g_w_next <= 304))) { g_detail++; wait = 20; }
        else if (g_detail && tr < (g_detail > 1 ? 13.0f : 11.0f) && avg < 18.5f) { g_detail--; wait = 120; }
    }
#endif
    static int hold;
#ifdef RT_PRX_LOADER
    if (g_width_fixed < 0) { g_w_next = 256 + (int)(g_frame_no / 7 % 10) * 16; return; }  /* test sweep */
    if (g_drawn.draws == 0) return;
    /* Pure-2D frames (menus, credits, title, tutorial text) always render at full 400 columns: UI and text are never reduced. */
    if (g_drawn.thr == g_drawn.draws) { g_w_next = 400; return; }
    if (g_width_fixed > 0) { g_w_next = g_width_fixed; return; }
    /* The texts lie in the same picture as the scene, and fewer columns blur them. The game makes 20 pictures a second:
     * the chip has 50 ms, and the time is lost elsewhere. */
    if (S_last.gpu > 0 && S_last.gpu < 200) avg += (S_last.gpu - avg) * 0.1f;
    g_w_next = avg > (g_w_next < 400 ? 34.0f : 44.0f) ? 352 : 400;
    return;
#else
    if (g_width_fixed) { g_w_next = g_width_fixed > 0 ? g_width_fixed : 256 + (int)(g_frame_no / 7 % 10) * 16; return; }
#endif
    if (S_last.gpu <= 0 || S_last.gpu > 200) return;
    avg += (S_last.gpu - avg) * 0.25f;
    if (hold) { hold--; return; }
    if (avg > 23.5f && g_w_next > 256) { g_w_next -= g_w_next == 400 ? 32 : 16; hold = 5; }
    else if (avg < 19.0f && g_w_next < 400) { g_w_next += g_w_next == 368 ? 32 : 16; hold = 50; }
}
static void frame_open(void) {
    if (g_open) return;
#ifdef RT_PRX_LOADER
    pool_turn();
#endif
#ifdef RT_PRX_LOADER
    if (g_nleaf == NLEAF || g_nlops + 256 > NLOPS) leaf_reset();
#endif
    if (g_geo_full) { gpu_idle(); geo_reset(); printf("[ge3ds] cache de geometria llena: se vacia\n"); }
    g_open = 1;
    g_drawn_any = g_clear = 0;
    width_choose();
    g_w = g_lo ? g_w_next : 400;
    g_buf_i ^= 1;
    g_dynp = g_dyn[g_buf_i];
    g_dyn_end = g_dynp + DYN_SIZE;
    cp = g_cmd[g_buf_i];
    cp_end = cp + CMDBUF_SIZE / 4 - 4096;
    /* texture 1: the fog ramp */
    const uint32_t t1[5] = { 0, 8 | 64 << 16, GPU_TEXTURE_MAG_FILTER(GPU_LINEAR) | GPU_TEXTURE_MIN_FILTER(GPU_LINEAR), 0, g_ramp_pa >> 3 };
    for (int i = 0; i < 5; i++) W(GPUREG_TEXUNIT1_BORDER_COLOR + (uint32_t)i, t1[i]);
    W(GPUREG_TEXUNIT1_TYPE, GPU_L8);
    W(GPUREG_VERTEX_OFFSET, 0);
    if (g_w < 400) target_to(&g_lo->frameBuf, (float)g_w);
    g_dirty = D_ALL;
    g_vt_now = g_bools_now = 0xFFFFFFFF;
    memset(g_bone_now, 0, sizeof(g_bone_now));
    memset(g_bone_val_ok, 0, sizeof(g_bone_val_ok));
    memset(g_bone_src, 0, sizeof(g_bone_src)); g_bone_dirty = 0;
    g_mvp_through = g_fog_ident = g_k0_ok = g_tcx_ok = g_tex_ok = g_tev_ok = 0;
    g_prim_now = 0;
}
static int state_ready(const VF *f);
static inline void draw(uint32_t vpa, uint32_t ipa, uint32_t n, int strip);
static uint8_t *dyn_alloc(uint32_t n);
static void *g_stretch_v;
static void stretch(void) {
    typedef struct { float u, v; uint32_t c; float x, y, z; } V;
    static uint32_t keep[sizeof(ge.cmd) / 4];
    /* Use dedicated pre-allocated buffer so stretch() NEVER fails and freezes the top screen when g_dyn is full! */
    V *v = g_stretch_v ? ((V *)g_stretch_v + g_buf_i * 4) : (V *)dyn_alloc(4 * sizeof(V));
    target_to(&g_rt->frameBuf, 400);
    if (!v) return;
    for (int i = 0; i < 4; i++) v[i] = (V){ i & 2 ? 0 : 240, i & 1 ? 512 : (float)(512 - g_w), 0xFFFFFFFF, i & 1 ? 480 : 0, i & 2 ? 272 : 0, 0 };
    if (g_stretch_v) flush((uint32_t)v, 4 * sizeof(V));
    /* drawn as the game would: a picture in screen coordinates, nothing else on */
    memcpy(keep, ge.cmd, sizeof(ge.cmd));
    memset(ge.cmd, 0, sizeof(ge.cmd));
    ge.cmd[GE_CMD_TEXTUREMAPENABLE] = 1; ge.cmd[GE_CMD_TEXFUNC] = 3; ge.cmd[GE_CMD_TEXSIZE0] = 8 | 9 << 8;
    ge.cmd[GE_CMD_SCISSOR2] = 479 | 271 << 10;
    const VF *f = vformat(0x0080019Fu);
    g_through = 1; g_skip_state = 0; g_vt_now = 0xFFFFFFFF;
    g_mvp_through = g_fog_ident = g_k0_ok = g_tcx_ok = g_tex_ok = g_tev_ok = 0;
    g_dirty = D_ALL & ~(uint32_t)(D_TARGET | D_TEX);
    const uint32_t t[5] = { 0, 256 | 512 << 16 , 6, 0, osConvertVirtToPhys(g_lo_tex.data) >> 3 };
    for (uint32_t i = 0; i < 5; i++) W(GPUREG_TEXUNIT0_BORDER_COLOR + i, i == 1 ? (512u | 256u << 16) : t[i]);
    W(GPUREG_TEXUNIT0_TYPE, GPU_RGBA8);
    W(GPUREG_TEXUNIT_CONFIG, 0x00011003u);
    if (state_ready(f)) draw(osConvertVirtToPhys(v), osConvertVirtToPhys(g_seq), 4, 1);
    memcpy(ge.cmd, keep, sizeof(ge.cmd));
    g_dirty = D_ALL;
}
/* Textures that stay go to the chip's own memory, a few per frame: it reads them there without getting in the way of the
 * two processors. This frame still draws from the old place, which is freed when the next one is sent. */
static void textures_up(void) {
    /* those of places left behind make room (the chip is idle here): one that comes back is made again */
    if (g_vrambytes > VRAM_TEX_MAX - (256u << 10))
        for (int i = 0, n = 0; i < NTEX && n < 4; i++)
            if (g_tex[i].used && g_tex[i].vram && g_frame_no - g_tex[i].seen > 300) { tex_free(&g_tex[i]); g_vram_out++; n++; }
    for (int i = 0, n = 0; i < NTEX && n < 8; i++) {
        Tex *t = &g_tex[i];
        if (!t->used || t->vram || t->steady < 8) continue;
        const uint32_t bytes = tex_bytes(t);
        if (bytes < 2048 || g_vrambytes + bytes > VRAM_TEX_MAX) continue;
        void *v = vramMemAlign(bytes, 128);
        if (!v) continue;
        GX_TextureCopy(t->data, 0, v, 0, bytes, 8);
        g_stage[g_nstage++] = t->data;
        t->data = v; t->vram = 1; t->pa = osConvertVirtToPhys(v);
        g_vrambytes += bytes;
        n++;
    }
}
/* Even pictures. Peace Walker makes one every 3 frames (God of War: 2) of the screen, but its work and the chip's vary by some
 * milliseconds, and a picture shown as soon as it is finished stays now 2, now 4 frames: jerks without any fall in
 * their number. So none goes to the chip before it would come out 3 frames after the one before; whatever one comes
 * late moves the rest back, which from then on have that much time to spare. */
int rt_ge3ds_flip;  /* frames of the screen from one picture of the game to the next, by its own clock (0: not known) */
#define VB_TICKS 4481136
#define VB_MARGIN (268112 * 4)  /* finished this long after the frame of the screen begins that is to be its last wait */
static volatile uint32_t g_vb_n;
static volatile uint64_t g_vb_t;
static uint32_t g_paced, g_uneven;  /* for the log */
/* Buttons that went down since the game last looked: it looks once a picture (50 ms in Peace Walker), and a quick tap
 * fits between two looks. The console keeps the last 8 samples (32 ms), so every refresh sees them all. */
static volatile uint32_t g_tapped;
uint32_t rt_pad_taps(void) { return __atomic_exchange_n(&g_tapped, 0u, __ATOMIC_RELAXED); }
static void on_vblank(void *arg) {
    (void)arg; g_vb_t = svcGetSystemTick(); __dmb(); g_vb_n++;
    if (hidSharedMem) { uint32_t d = 0; for (int i = 0; i < 8; i++) d |= hidSharedMem[10 + i * 4 + 1]; if (d) __atomic_fetch_or(&g_tapped, d, __ATOMIC_RELAXED); }
}
static void pace(void) {
    static uint32_t shown;  /* the screen's frame in which the last picture appeared */
    if (!g_vb_n) return;
    uint32_t n; uint64_t t;
    do { n = g_vb_n; __dmb(); t = g_vb_t; __dmb(); } while (n != g_vb_n);
    const uint64_t now = svcGetSystemTick();
    const float ms = S_last.gpu > 1.0f && S_last.gpu < 45.0f ? S_last.gpu : 15.0f;
    const int64_t ready = (int64_t)(now - t) + (int64_t)((ms + 1.5f) * 268112.0f);  /* from frame n on */
    uint32_t v = n + 1 + (uint32_t)(ready / VB_TICKS);
    const int want = rt_ge3ds_flip;
    if (want >= 2 && want <= 3 && shown && n - shown < 12) {
        const int64_t first = ((int64_t)(int32_t)(shown + (uint32_t)want - 1 - n)) * VB_TICKS + VB_MARGIN;
        if (ready < first && first - ready < 3 * VB_TICKS) {
            svcSleepThread((first - ready) * 1000 / 268);
            v = shown + (uint32_t)want;
            g_paced++;
        }
        if (v != shown + (uint32_t)want) g_uneven++;
    }
    shown = v;
}
static void j_release(void);
static void stage_free(void) { while (g_nstage) linearFree(g_stage[--g_nstage]); }  /* (the chip is idle) */
/* The translated frame goes to the chip as soon as that has finished the one before. */
static void frame_submit(void) {
    if (!g_open) return;
    if (g_w < 400) stretch();
    W(GPUREG_FRAMEBUFFER_FLUSH, 1);
    W(GPUREG_FRAMEBUFFER_INVALIDATE, 1);
    W(GPUREG_EARLYDEPTH_CLEAR, 1);
    if ((cp - g_cmd[g_buf_i]) & 3) W(GPUREG_VERTEX_OFFSET, 0);
    W(GPUREG_FINALIZE, 0x12345678);
    W(GPUREG_FINALIZE, 0x12345678);
    S.cmdbytes = (uint32_t)(cp - g_cmd[g_buf_i]) * 4;
    const uint64_t t0 = svcGetSystemTick();
    gpu_idle();
    /* Not before the chip is done with the picture before: the game makes its vertices by turns in two places, and with this
     * frame read it may write in the one that picture's are in. The chip would draw half of each, or hang on a NaN. */
    j_release();
    pace();
    S.wait = svcGetSystemTick() - t0;
    stage_free();
    /* What the chip reads and this core wrote. (citro3d would go through all linear memory: 8 ms per frame) */
    flush((uint32_t)g_cmd[g_buf_i], S.cmdbytes);
    if (g_dynp > g_dyn[g_buf_i]) flush((uint32_t)g_dyn[g_buf_i], (uint32_t)(g_dynp - g_dyn[g_buf_i]));
    if (g_idx_new < g_nidx) flush((uint32_t)(g_idx + g_idx_new), (g_nidx - g_idx_new) * 2);
    g_idx_new = 0xFFFFFFFF;
    C3D_FrameBegin(0);
    textures_up();
    S_last.gpu = C3D_GetDrawingTime();
    if (g_clear) C3D_RenderTargetClear(g_w < 400 ? g_lo : g_rt, C3D_CLEAR_ALL, g_clear_color, g_clear_z);
    C3D_FrameDrawOn(g_rt);
    /* one empty triangle through citro3d puts the whole chip into a known state */
    C3D_BindProgram(&g_prog);
    C3D_AttrInfo *ai = C3D_GetAttrInfo();
    AttrInfo_Init(ai);
    AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 3);
    C3D_BufInfo *bi = C3D_GetBufInfo();
    BufInfo_Init(bi);
    BufInfo_Add(bi, g_zero, 12, 1, 0x0);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_DepthMap(true, -1.0f, 0.0f);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    for (int i = 0; i < 6; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_DrawArrays(GPU_TRIANGLE_STRIP, 0, 3);
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    GX_ProcessCommandList((u32 *)g_cmd[g_buf_i], S.cmdbytes, 0);
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    g_open = 0;
    g_frame_no++;
}

static void mark_rtt(void) {
    const uint32_t a = ge.cmd[GE_CMD_FRAMEBUFPTR] & 0x1FFFF0, w = ge.cmd[GE_CMD_FRAMEBUFWIDTH] & 0x7FC;
    const uint32_t h = (ge.cmd[GE_CMD_SCISSOR2] >> 10 & 0x3FF) + 1, bpp = (ge.cmd[GE_CMD_FRAMEBUFPIXFORMAT] & 3) == 3 ? 4 : 2;
    for (int i = 0; i < g_nrtt; i++) if (g_rtt[i].lo == a) { if (a + w * h * bpp > g_rtt[i].hi) g_rtt[i].hi = a + w * h * bpp; return; }
    if (g_nrtt == 32) return;
    g_rtt[g_nrtt].lo = a; g_rtt[g_nrtt++].hi = a + w * h * bpp;
}
static int is_main(uint32_t a) {
    for (int i = 0; i < g_nmain; i++) if (g_main[i] == a) return 1;
    return !g_nmain;
}
static void set_target(void) {
    g_skip_state = 0;
    if (!is_main(ge.cmd[GE_CMD_FRAMEBUFPTR] & 0x1FFFF0)) { g_skip_state = 1; mark_rtt(); return; }
    if (ge.cmd[GE_CMD_TEXTUREMAPENABLE] & 1 && !(ge.cmd[GE_CMD_CLEARMODE] & 1)) {
        const uint32_t a = (ge.cmd[GE_CMD_TEXADDR0] & 0xFFFFF0) | ((ge.cmd[GE_CMD_TEXBUFWIDTH0] & 0x0F0000) << 8);
        if (a >> 24 == 4) {
            const uint32_t v = a & 0x1FFFF0;
            const uint32_t fb_sz = (ge.cmd[GE_CMD_FRAMEBUFPIXFORMAT] & 3) == 3 ? 512 * 272 * 4 : 512 * 272 * 2;
            for (int i = 0; i < g_nmain; i++) if (v - g_main[i] < fb_sz) g_skip_state = 2;
            for (int i = 0; i < g_nrtt; i++) if (v - g_rtt[i].lo < g_rtt[i].hi - g_rtt[i].lo) g_skip_state = 2;
        }
        if ((ge.cmd[GE_CMD_TEXMAPMODE] & 3) == 1 && !g_through) g_skip_state = 3;  /* projected textures: shadows */
    }
}

static void set_pv(void) {
    const float *p = ge.proj, *v = ge.view;
    const float xs = ge_float(ge.cmd[GE_CMD_VIEWPORTXSCALE]), ys = ge_float(ge.cmd[GE_CMD_VIEWPORTYSCALE]), zs = ge_float(ge.cmd[GE_CMD_VIEWPORTZSCALE]);
    const float xc = ge_float(ge.cmd[GE_CMD_VIEWPORTXCENTER]) - (float)(ge.cmd[GE_CMD_OFFSETX] & 0xFFFF) / 16;
    const float yc = ge_float(ge.cmd[GE_CMD_VIEWPORTYCENTER]) - (float)(ge.cmd[GE_CMD_OFFSETY] & 0xFFFF) / 16;
    const float zc = ge_float(ge.cmd[GE_CMD_VIEWPORTZCENTER]);
    float pv[4][4];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            pv[i][j] = p[i] * v[j * 3] + p[4 + i] * v[j * 3 + 1] + p[8 + i] * v[j * 3 + 2] + (j == 3 ? p[12 + i] : 0);
    const float a0 = -ys / 136, b0 = 1 - yc / 136, a1 = -xs / 240, b1 = 1 - xc / 240, a2 = -zs / 65535, b2 = -zc / 65535;
    for (int j = 0; j < 4; j++) {
        g_pv[0][j] = a0 * pv[1][j] + b0 * pv[3][j];
        g_pv[1][j] = a1 * pv[0][j] + b1 * pv[3][j];
        g_pv[2][j] = a2 * pv[2][j] + b2 * pv[3][j];
        g_pv[3][j] = pv[3][j];
    }
}

static void set_fogrow(void) {
    if (g_through || FOG_CUT || !(ge.cmd[GE_CMD_FOGENABLE] & 1)) {
        if (g_fog_ident) return;
        static const float id[4] = { 0, 0, 0, 1 };
        g_fog_ident = 1;
        uni_clean((uint32_t)u_fogrow, id, 1);
        return;
    }
    g_fog_ident = 0;
    float r[4] = { 0, 0, 0, 1 };
    const float end = ge_float(ge.cmd[GE_CMD_FOG1]), slope = ge_float(ge.cmd[GE_CMD_FOG2]), k = 63.0f / 64;
    for (int j = 0; j < 4; j++) r[j] = -slope * k * g_mvp[3][j];
    r[3] += end * slope * k + 0.5f / 64;
    uni((uint32_t)u_fogrow, r, 1);
}

static void set_world(const VF *f) {
    if (g_through) {
        if (g_mvp_through) { g_bad_matrix = 0; return; }
        static const float m[4][4] = { { 0, -1.0f / 136, 0, 1 }, { -1.0f / 240, 0, 0, 1 }, { 0, 0, -1.0f / 65535, 0 }, { 0, 0, 0, 1 } };
        memcpy(g_mvp, m, sizeof(m));
        g_bad_matrix = 0;
        g_mvp_through = 1;
        uni_clean((uint32_t)u_mvp, g_mvp[0], 4);
        return;
    }
    g_mvp_through = 0;
    const float *w = ge.world, s = f->nw || f->pos == 3 ? 1 : f->pos == 2 ? 1.0f / 32768 : 1.0f / 128;
    for (int i = 0; i < 4; i++) {
        const float a = g_pv[i][0], b = g_pv[i][1], c = g_pv[i][2];
        g_mvp[i][0] = (a * w[0] + b * w[1] + c * w[2]) * s;
        g_mvp[i][1] = (a * w[3] + b * w[4] + c * w[5]) * s;
        g_mvp[i][2] = (a * w[6] + b * w[7] + c * w[8]) * s;
        g_mvp[i][3] = a * w[9] + b * w[10] + c * w[11] + g_pv[i][3];
    }
    g_bad_matrix = (int)bad_floats(g_mvp[0], 16);
    if (!g_bad_matrix) uni_clean((uint32_t)u_mvp, g_mvp[0], 4);
}

/* v in world space -> object space (the world matrix is a rotation times a scale s) */
static void to_object(float o[3], const float v[3], float k) {
    const float *w = ge.world;
    for (int i = 0; i < 3; i++) o[i] = (w[i * 3] * v[0] + w[i * 3 + 1] * v[1] + w[i * 3 + 2] * v[2]) * k;
}
static float world_scale(void) { const float *w = ge.world; const float s = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]); return s > 1e-9f ? s : 1; }

static uint32_t g_light_bools;
static void set_light(const VF *f) {
    float k[8] = { 0, 0, 0, 0, 1, 1, 1, 1 };  /* k0, k1 */
    g_light_bools = 0;
    const uint32_t *c = ge.cmd;
    const int has = f->col != 0, lit = !g_through && c[GE_CMD_LIGHTINGENABLE] & 1;
    if (!lit) {
        if (!has) { rgb(k, c[GE_CMD_MATERIALAMBIENT]); k[3] = (float)(c[GE_CMD_MATERIALALPHA] & 255) / 255; k[4] = k[5] = k[6] = k[7] = 0; }
    } else {
        const uint32_t upd = has ? c[GE_CMD_MATERIALUPDATE] & 7 : 0;
        float amb[4], mat[4], dif[3];
        rgb(amb, c[GE_CMD_AMBIENTCOLOR]); amb[3] = (float)(c[GE_CMD_AMBIENTALPHA] & 255) / 255;
        rgb(k, c[GE_CMD_MATERIALEMISSIVE]);
        rgb(dif, c[GE_CMD_MATERIALDIFFUSE]);
        float lp[12] = { 0 }, lc[12] = { 0 }, la[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
        int n = 0, point = 0, have_s = 0;
#ifdef RT_PRX_LOADER
        const int max_lights = g_detail >= 2 ? 0 : g_detail == 1 ? 1 : 2;
#else
        const int max_lights = 3;  /* always: the chip works out three anyway, and with fewer people went dark or pale at once */
#endif
        float s = 1.0f, inv_s = 1.0f;
        for (int i = 0; i < 4; i++) {
            if (!(c[GE_CMD_LIGHTENABLE0 + i] & 1)) continue;
            float la0[3], ld[3], v[3];
            rgb(la0, c[GE_CMD_LAC0 + i * 3]); rgb(ld, c[GE_CMD_LAC0 + 1 + i * 3]);
            for (int j = 0; j < 3; j++) amb[j] += la0[j];
            if (n >= max_lights) {
#ifdef RT_PRX_LOADER
                /* Fold 45% of directional diffuse into ambient so flat shading stays bright & legible with 0 sqrtf cost. */
                if ((c[GE_CMD_LIGHTTYPE0 + i] >> 8 & 3) == 0)
                    for (int j = 0; j < 3; j++) amb[j] += ld[j] * 0.45f;
#endif
                continue;
            }
            if (!have_s) { s = world_scale(); inv_s = 1.0f / s; have_s = 1; }
            for (int j = 0; j < 3; j++) v[j] = ge_float(c[GE_CMD_LX0 + i * 3 + j]);
            if ((c[GE_CMD_LIGHTTYPE0 + i] >> 8 & 3) == 0) {
                const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                to_object(lp + n * 4, v, l > 1e-9f ? inv_s / l : 0);
            } else {
                for (int j = 0; j < 3; j++) v[j] -= ge.world[9 + j];
                to_object(lp + n * 4, v, inv_s * inv_s);
                lp[n * 4 + 3] = 1;
                la[n * 4] = ge_float(c[GE_CMD_LKA0 + i * 3]); la[n * 4 + 1] = ge_float(c[GE_CMD_LKA0 + 1 + i * 3]) * s; la[n * 4 + 2] = ge_float(c[GE_CMD_LKA0 + 2 + i * 3]) * s * s;
                point = 1;
            }
            for (int j = 0; j < 3; j++) lc[n * 4 + j] = upd & 2 ? ld[j] : ld[j] * dif[j];
            n++;
        }
        if (upd & 1) for (int j = 0; j < 4; j++) k[4 + j] = amb[j];
        else {
            rgb(mat, c[GE_CMD_MATERIALAMBIENT]); mat[3] = (float)(c[GE_CMD_MATERIALALPHA] & 255) / 255;
            for (int j = 0; j < 3; j++) k[j] += amb[j] * mat[j];
            k[3] = amb[3] * mat[3];
            k[4] = k[5] = k[6] = k[7] = 0;
        }
        if (n && f->nrm) {
            uni((uint32_t)u_lpos, lp, 3);
            uni((uint32_t)u_lcol, lc, 3);
            if (point) uni((uint32_t)u_latt, la, 3);
            g_light_bools = g_bool[B_LIT] | (point ? g_bool[B_POINT] : 0) | (upd & 2 ? g_bool[B_VDIF] : 0);
        }
    }
    if (g_k0_ok && memcmp(g_k0_now, k, sizeof(k)) == 0) return;
    memcpy(g_k0_now, k, sizeof(k));
    g_k0_ok = 1;
    uni((uint32_t)u_k0, k, 2);
}

static uint32_t g_env_bools;
static void set_uv(const VF *f) {
    static const float inv_p2[16] = {
        1.0f, 0.5f, 0.25f, 0.125f, 0.0625f, 0.03125f, 0.015625f, 0.0078125f,
        0.00390625f, 0.001953125f, 0.0009765625f, 0.00048828125f,
        0.000244140625f, 0.0001220703125f, 0.00006103515625f, 0.000030517578125f
    };
    const uint32_t *c = ge.cmd;
    float m[4] = { 1, 1, 0, 0 };
    g_env_bools = 0;
    if (g_through) {
        m[0] = inv_p2[c[GE_CMD_TEXSIZE0] & 15]; m[1] = inv_p2[c[GE_CMD_TEXSIZE0] >> 8 & 15];
#if defined(RT_PRX_LOADER) && !defined(__3DS__)
        {   /* diag: what scale/offset does the game use in 2D? (PC only) */
            static uint32_t ns;
            const float su = ge_float(c[GE_CMD_TEXSCALEU]), sv = ge_float(c[GE_CMD_TEXSCALEV]);
            const float ou = ge_float(c[GE_CMD_TEXOFFSETU]), ov = ge_float(c[GE_CMD_TEXOFFSETV]);
            if (ns < 40 && (su != 1.0f || sv != 1.0f || ou != 0.0f || ov != 0.0f || (c[GE_CMD_TEXMAPMODE] & 3) != 0)) {
                ns++;
                printf("[uvdiag] through mm=%lu su=%.5f sv=%.5f ou=%.3f ov=%.3f tex=%lux%lu fmt=%lu vf=%06lx\n",
                       (unsigned long)(c[GE_CMD_TEXMAPMODE] & 3), su, sv, ou, ov,
                       1ul << (c[GE_CMD_TEXSIZE0] & 15), 1ul << (c[GE_CMD_TEXSIZE0] >> 8 & 15),
                       (unsigned long)(c[GE_CMD_TEXFORMAT] & 15), (unsigned long)(ge.cmd[GE_CMD_VERTEXTYPE] & 0xFFFFFF));
            }
        }
#endif
    } else if ((c[GE_CMD_TEXMAPMODE] & 3) == 2 && f->nrm) {
        /* environment map: the texture coordinates are the normal's products with two light directions */
        float e[8] = { 0, 0, 0, 0.5f, 0, 0, 0, 0.5f };
        const uint32_t ls = c[GE_CMD_TEXSHADELS] & 3, lt = c[GE_CMD_TEXSHADELS] >> 8 & 3;
        for (int k = 0; k < 2; k++) {
            float v[3];
            for (int j = 0; j < 3; j++) v[j] = ge_float(c[GE_CMD_LX0 + (k ? lt : ls) * 3 + (uint32_t)j]);
            const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            to_object(e + k * 4, v, l > 1e-9f ? (k ? -0.5f : 0.5f) / (l * world_scale()) : 0);
        }
        uni((uint32_t)u_envu, e, 2);
        g_env_bools = g_bool[B_ENV];
        return;
    } else {
        const float s = f->tc == 1 ? 1.0f / 128 : f->tc == 2 ? 1.0f / 32768 : 1;
        m[0] = ge_float(c[GE_CMD_TEXSCALEU]) * s; m[1] = ge_float(c[GE_CMD_TEXSCALEV]) * s;
        m[2] = ge_float(c[GE_CMD_TEXOFFSETU]); m[3] = ge_float(c[GE_CMD_TEXOFFSETV]);
    }
    const uint32_t lw = c[GE_CMD_TEXSIZE0] & 15, lh = c[GE_CMD_TEXSIZE0] >> 8 & 15;
    if (lw < 3) { m[0] *= (float)(1u << lw) / 8; m[2] *= (float)(1u << lw) / 8; }  /* tex_make repeats small ones */
    if (lh < 3) { m[1] *= (float)(1u << lh) / 8; m[3] *= (float)(1u << lh) / 8; }
    m[1] = -m[1]; m[3] = 1 - m[3];
    if (g_tcx_ok && memcmp(g_tcx_now, m, sizeof(m)) == 0) return;
    memcpy(g_tcx_now, m, sizeof(m));
    g_tcx_ok = 1;
    uni((uint32_t)u_tcx, m, 1);
}

static void tex_bind(uint32_t dim, uint32_t par, uint32_t lod, uint32_t pa, uint32_t type);
static int set_tex(void) {
    uint32_t dim = 8 | 8 << 16, par = 0, lod = 0, pa = g_white_pa, type = GPU_RGB565;
    if (ge.cmd[GE_CMD_TEXTUREMAPENABLE] & 1) {
        Tex *t = tex_get();
        if (t) {
            dim = t->dim; pa = t->pa; type = t->type; lod = (uint32_t)t->mips << 16;
            const uint32_t fl = ge.cmd[GE_CMD_TEXFILTER], wr = ge.cmd[GE_CMD_TEXWRAP];
            par = (fl >> 8 & 1) << 1 | (fl & 1) << 2 | (wr & 1 ? 0u : 2u) << 12 | (wr >> 8 & 1 ? 0u : 2u) << 8;
        }
    }
    tex_bind(dim, par, lod, pa, type);
    return 1;
}
static void tex_bind(uint32_t dim, uint32_t par, uint32_t lod, uint32_t pa, uint32_t type) {
    if (g_tex_ok && pa == g_tex_pa && dim == g_tex_dim && par == g_tex_par && lod == g_tex_lod && type == g_tex_type) return;
    g_tex_ok = 1; g_tex_pa = pa; g_tex_dim = dim; g_tex_par = par; g_tex_lod = lod; g_tex_type = type;
    uint32_t *d = cp;
    d[0] = 0; d[1] = GPUREG_TEXUNIT0_BORDER_COLOR | 0xF0000u | 4u << 20 | 0x80000000u;
    d[2] = dim; d[3] = par; d[4] = lod; d[5] = pa >> 3;
    cp += 6;
    W(GPUREG_TEXUNIT0_TYPE, type);
    W(GPUREG_TEXUNIT_CONFIG, 0x00011003u);  /* units 0 and 1, texture cache cleared */
}

static int g_text_now;
static inline int is_text(void) {  /* a page of the game's font, drawn on top of everything */
#ifdef RT_PRX_LOADER
    const uint32_t *c = ge.cmd;
    return (c[GE_CMD_TEXSIZE0] & 0xF0F) == 0x909 && (c[GE_CMD_TEXFORMAT] & 15) == 4 && !(c[GE_CMD_ZTESTENABLE] & 1) && c[GE_CMD_ALPHABLENDENABLE] & 1;
#else
    return 0;
#endif
}
static void set_tev(void) {
    const uint32_t *c = ge.cmd;
    const uint32_t fn = c[GE_CMD_TEXFUNC], op = fn & 7;
    const int tex = c[GE_CMD_TEXTUREMAPENABLE] & 1 && !(c[GE_CMD_CLEARMODE] & 1), alpha = fn >> 8 & 1;
    uint32_t src = 0, ope = 0, com = 0, col = 0, scale = 0;  /* plain vertex colour */
    if (tex) {
        /* sources: 0 vertex, 3 texture, 14 constant */
        switch (op) {
        case 0: src = 0x030; com = 1; break;                             /* modulate */
        case 1: src = 0x303; ope = 0x200; com = 4; break;                /* decal: mix by the texture's alpha */
        case 2: src = 0x30E; com = 4; col = c[GE_CMD_TEXENVCOLOR] & 0xFFFFFF; break;  /* blend */
        case 3: src = 0x003; com = 0; break;                             /* replace */
        default: src = 0x030; com = 2; break;                            /* add */
        }
        if (op == 1 || !alpha) { /* the vertex's alpha */ }
        else if (op == 3) src |= 0x003u << 16;
        else { src |= 0x030u << 16; com |= 1u << 16; }
        scale = fn >> 16 & 1;
    }
    g_text_now = tex && is_text();
    if (g_text_now && op == 0 && alpha) {
        /* the font shrinks to 5/6 on this screen, and its edges get soft: more contrast for them, (a - 0.15) * 2 */
        src = 0x030u | 0x0E3u << 16; com = 1u | 5u << 16; col = 38u << 24; scale |= 1u << 16;
    }
    const int fog = !g_through && !FOG_CUT && (c[GE_CMD_FOGENABLE] & 1);
    const uint32_t s1_src = fog ? (0x4EFu | (0x00Fu << 16)) : (0x00Fu | (0x00Fu << 16));  /* (alpha: what came before, by the vertex's for letters) */
    const uint32_t s1_com = (fog ? 4u : 0u) | (scale >> 16 ? 1u << 16 : 0);
    const uint32_t s1_col = fog ? ((c[GE_CMD_FOGCOLOR] & 0xFFFFFFu) | 0xFF000000u) : 0u;
    const uint32_t cur[8] = { src, ope, com, col, scale, s1_src, s1_com, s1_col };
    if (g_tev_ok && memcmp(g_tev_now, cur, sizeof(cur)) == 0) return;
    memcpy(g_tev_now, cur, sizeof(cur));
    g_tev_ok = 1;
    uint32_t *d = cp;
    d[0] = src; d[1] = GPUREG_TEXENV0_SOURCE | 0xF0000u | 4u << 20 | 0x80000000u;
    d[2] = ope; d[3] = com; d[4] = col; d[5] = scale;
    d[6] = s1_src; d[7] = GPUREG_TEXENV1_SOURCE | 0xF0000u | 4u << 20 | 0x80000000u;
    d[8] = 0; d[9] = s1_com; d[10] = s1_col; d[11] = 0;
    cp += 12;
}

static void set_blend(void) {
    const uint32_t *c = ge.cmd;
    uint32_t v = 1u << 16 | 1u << 24;  /* one, zero */
    if (c[GE_CMD_ALPHABLENDENABLE] & 1 && !(c[GE_CMD_CLEARMODE] & 1)) {
        static const uint8_t sf[11] = { 4, 5, 6, 7, 8, 9, 6, 7, 8, 9, 10 }, df[11] = { 2, 3, 6, 7, 8, 9, 6, 7, 8, 9, 10 };
        static const uint8_t eq[8] = { 0, 1, 2, 3, 4, 0, 0, 0 };  /* add, subtract, reverse subtract, min, max */
        const uint32_t m = c[GE_CMD_BLENDMODE], fa = c[GE_CMD_BLENDFIXEDA] & 0xFFFFFF, fb = c[GE_CMD_BLENDFIXEDB] & 0xFFFFFF;
        uint32_t s = m & 15, d = m >> 4 & 15, col = 0;
        s = s > 10 ? 10 : s; d = d > 10 ? 10 : d;
        uint32_t ps = sf[s], pd = df[d];
        if (s == 10) { if (!fa) ps = 0; else if (fa == 0xFFFFFF) ps = 1; else col = fa; }
        if (d == 10) {
            if (!fb) pd = 0;
            else if (fb == 0xFFFFFF) pd = 1;
            else if (!col || col == fb) col = fb;
            else pd = (fa ^ fb) == 0xFFFFFF || fa + fb == 0xFFFFFF ? 11 : 10;  /* one constant only */
        }
        W(GPUREG_BLEND_COLOR, col | 0xFF000000u);
        v = eq[m >> 8 & 7] | ps << 16 | pd << 20 | 1u << 24;
    }
    W(GPUREG_BLEND_FUNC, v);
}
static void set_depth(void) {
    const uint32_t *c = ge.cmd;
    uint32_t v;
    if (c[GE_CMD_CLEARMODE] & 1) v = 1 | 1 << 4 | (c[GE_CMD_CLEARMODE] >> 8 & 1 ? 0x700u : 0) | (c[GE_CMD_CLEARMODE] >> 9 & 1) << 11 | (c[GE_CMD_CLEARMODE] >> 10 & 1) << 12;
    else {
        const uint32_t m = c[GE_CMD_MASKRGB];
        v = ((m & 255) != 255) << 8 | ((m >> 8 & 255) != 255) << 9 | ((m >> 16 & 255) != 255) << 10;
        if (c[GE_CMD_ZTESTENABLE] & 1) v |= 1 | (c[GE_CMD_ZTEST] & 7) << 4 | (c[GE_CMD_ZWRITEDISABLE] & 1 ? 0u : 1u) << 12;
        else v |= 1 << 4;
    }
    W(GPUREG_DEPTH_COLOR_MASK, v);
}
static void set_scissor(void) {
    const uint32_t a = ge.cmd[GE_CMD_SCISSOR1], b = ge.cmd[GE_CMD_SCISSOR2];
    int x0 = (int)(a & 0x3FF), y0 = (int)(a >> 10 & 0x3FF), x1 = (int)(b & 0x3FF) + 1, y1 = (int)(b >> 10 & 0x3FF) + 1;
    if (x0 <= 0 && y0 <= 0 && x1 >= 480 && y1 >= 272) { W(GPUREG_SCISSORTEST_MODE, 0); return; }
    x0 = x0 * g_w / 480; x1 = x1 * g_w / 480; y0 = y0 * 240 / 272; y1 = y1 * 240 / 272;
    if (x1 > g_w) x1 = g_w;
    if (y1 > 240) y1 = 240;
    if (x1 <= x0) x1 = x0 + 1;
    if (y1 <= y0) y1 = y0 + 1;
    /* the chip's x runs up the screen, its y from right to left */
    W(GPUREG_SCISSORTEST_MODE, 3);
    W(GPUREG_SCISSORTEST_POS, (uint32_t)(240 - y1) | (uint32_t)(g_w - x1) << 16);
    W(GPUREG_SCISSORTEST_DIM, (uint32_t)(240 - y0 - 1) | (uint32_t)(g_w - x0 - 1) << 16);
}

/* Brings the chip up to date for a draw with this vertex format; 0 when the draw is left out. */
/* These paths account for most of the GE worker time in GoW's saved console profile.
 * Keep the rest of the runtime at its size-oriented flags, and let GCC optimize only
 * the per-draw/per-object loops aggressively on the Old 3DS ARM11. */
static __attribute__((hot, optimize("O3"))) int state_ready_(const VF *f) {
    const int thr = (int)(f->vt >> 23 & 1);
    if (thr != g_through) { g_through = thr; g_dirty |= D_WORLD | D_LIGHT | D_UV | D_TEV | D_FOG | D_TARGET; }
    if (g_dirty & D_TARGET) { set_target(); g_dirty &= ~D_TARGET; }
    if (g_skip_state) { S.skipped++; S.why[g_skip_state]++; return 0; }
    if (!thr) {
        const uint32_t env = (ge.cmd[GE_CMD_TEXMAPMODE] & 3) == 2 && ge.cmd[GE_CMD_TEXTUREMAPENABLE] & 1, mix = ge.cmd[GE_CMD_ALPHABLENDENABLE] & 1;
        S.why[4] += env; S.why[5] += mix && !env;
        if (g_detail >= 1 && env && mix) { S.skipped++; return 0; }  /* reflections on top of what is there */
    }
    if (cp > cp_end) { static int told; if (!told) { told = 1; printf("[ge3ds] lista de comandos llena\n"); } return 0; }
    if (f->vt != g_vt_now) {
        uint32_t *d = cp;
        d[0] = f->fmt_lo; d[1] = GPUREG_ATTRIBBUFFERS_FORMAT_LOW | 0xF0000u | 1u << 20 | 0x80000000u; d[2] = f->fmt_hi; d[3] = 0;
        d[4] = f->cfg1; d[5] = GPUREG_ATTRIBBUFFER0_CONFIG1 | 0xF0000u | 1u << 20 | 0x80000000u; d[6] = f->cfg2; d[7] = 0;
        cp += 8;
        WM(GPUREG_VSH_INPUTBUFFER_CONFIG, 0xB, 0xA0000000u | (f->nattr - 1));
        W(GPUREG_VSH_NUM_ATTR, f->nattr - 1);
        W(GPUREG_VSH_ATTRIBUTES_PERMUTATION_LOW, f->perm_lo);
        W(GPUREG_VSH_ATTRIBUTES_PERMUTATION_HIGH, 0);
        const VF *o = g_vt_now == 0xFFFFFFFF ? NULL : g_vf_now;
        if (!o || o->col != f->col || o->nrm != f->nrm) g_dirty |= D_LIGHT | D_UV;
        if (!o || o->tc != f->tc) g_dirty |= D_UV;
        if (!o || o->pos != f->pos || !o->nw != !f->nw) g_dirty |= D_WORLD;
        g_dirty |= D_FMT;
        g_vt_now = f->vt;
        g_vf_now = f;
    }
    const uint32_t d = g_dirty;
    if (d) {
        if (d & D_PV) set_pv();
        if (d & (D_PV | D_WORLD)) set_world(f);
        if (d & (D_PV | D_WORLD | D_FOG)) set_fogrow();
#ifdef RT_PRX_LOADER
        if ((d & D_LIGHT) || ((d & D_WORLD) && (g_detail < 2 || g_light_bools))) set_light(f);
#else
        if (d & (D_WORLD | D_LIGHT)) set_light(f);
#endif
        if (d & D_UV || (d & (D_WORLD | D_LIGHT) && g_env_bools)) set_uv(f);
        if (d & D_TEX) { T_BEGIN; set_tex(); T_END(2); }
        if (d & (D_TEV | D_FOG) || is_text() != g_text_now) set_tev();
        if (d & D_BLEND) set_blend();
        if (d & D_DEPTH) set_depth();
        if (d & D_ALPHA) {
            const uint32_t a = ge.cmd[GE_CMD_ALPHATEST];
            W(GPUREG_FRAGOP_ALPHA_TEST, ge.cmd[GE_CMD_ALPHATESTENABLE] & 1 && !(ge.cmd[GE_CMD_CLEARMODE] & 1) ? 1 | (a & 7) << 4 | (a >> 8 & 255) << 8 : 0x10);
        }
        if (d & D_CULL) W(GPUREG_FACECULLING_CONFIG, g_through || !(ge.cmd[GE_CMD_CULLFACEENABLE] & 1) ? 0 : ge.cmd[GE_CMD_CULL] & 1 ? 1 : 2);
        if (d & D_SCISSOR) set_scissor();
        const uint32_t b = f->bools | g_light_bools | g_env_bools;
        if (b != g_bools_now) { g_bools_now = b; W(GPUREG_VSH_BOOLUNIFORM, 0x7FFF0000u | b); }
        g_dirty = 0;
    }
    if (g_bad_matrix) { S.bad++; return 0; }
    g_drawn_any = 1;
    return 1;
}

static void bones_send(uint32_t n);
static int state_ready(const VF *f) {
    T_BEGIN;
    const int r = state_ready_(f);
    if (r && f->nw && g_bone_dirty) bones_send(f->nw < 8 ? f->nw : 8);
    T_END(1);
    return r;
}

/* n indices at physical address ipa over vertices at vpa; strip or triangle list */
static inline void draw(uint32_t vpa, uint32_t ipa, uint32_t n, int strip) {
    const uint32_t prim = strip ? 0x100 : 0x300;
    S.thr += g_through;
    if (prim != g_prim_now) { g_prim_now = prim; WM(GPUREG_PRIMITIVE_CONFIG, 2, prim); }
    W(GPUREG_ATTRIBBUFFER0_OFFSET, vpa - GPU_BASE);
    W(GPUREG_RESTART_PRIMITIVE, 1);
    W(GPUREG_INDEXBUFFER_CONFIG, (ipa - GPU_BASE) | 0x80000000u);
    W(GPUREG_NUMVERTICES, n);
    if (!strip) { WM(GPUREG_GEOSTAGE_CONFIG, 2, 0x100); WM(GPUREG_GEOSTAGE_CONFIG2, 2, 0x100); }
    WM(GPUREG_START_DRAW_FUNC0, 1, 0);
    W(GPUREG_DRAWELEMENTS, 1);
    WM(GPUREG_START_DRAW_FUNC0, 1, 1);
    if (!strip) { WM(GPUREG_GEOSTAGE_CONFIG, 2, 0); WM(GPUREG_GEOSTAGE_CONFIG2, 2, 0); }
    W(GPUREG_VTX_FUNC, 1);
    WM(GPUREG_PRIMITIVE_CONFIG, 8, 0);
    WM(GPUREG_PRIMITIVE_CONFIG, 8, 0);
    S.draws++;
    S.tris += n;
}

static inline void bone_up(uint32_t slot, const uint32_t *b) {
    if (g_bone_now[slot] == b) return;
    g_bone_now[slot] = b;
    if (slot < 8) g_bone_val_ok[slot] = 0;
    W(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | ((uint32_t)u_bone + slot * 3));
    uint32_t *d = cp, bad = 0;
    for (int i = 0; i < 12; i++) bad |= BADF24(b[i]);
    static uint32_t fixed[12];
    if (bad & 0x800000u) { for (int i = 0; i < 12; i++) fixed[i] = BADF24(b[i]) & 0x800000u ? 0 : b[i]; b = fixed; S.bad++; }
    d[0] = b[9] << 8; d[1] = GPUREG_VSH_FLOATUNIFORM_DATA | 0xF0000u | 11u << 20;
    d[2] = b[6] << 8; d[3] = b[3] << 8; d[4] = b[0] << 8;
    d[5] = b[10] << 8; d[6] = b[7] << 8; d[7] = b[4] << 8; d[8] = b[1] << 8;
    d[9] = b[11] << 8; d[10] = b[8] << 8; d[11] = b[5] << 8; d[12] = b[2] << 8; d[13] = 0;
    cp += 14;
}

/* for the log: who needs vertices per frame. 0 effects, 1 short rows, 2 long rows, 3 scenery, 4 PRIMs, 5 rest; [6] did not fit */
static uint32_t g_why[7], g_why_last[7], g_who = 5;
static __attribute__((noinline)) void bones_send(uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (!(g_bone_dirty >> i & 1)) continue;
        const uint32_t *b = g_bone_src[i];
        g_bone_dirty &= ~(1u << i);
        if (g_bone_now[i] == b) continue;
        if (g_bone_val_ok[i] && memcmp(g_bone_val[i], b, 48) == 0) { g_bone_now[i] = b; continue; }
        memcpy(g_bone_val[i], b, 48);
        bone_up(i, b);
        g_bone_val_ok[i] = 1;
    }
}
static uint8_t *dyn_alloc(uint32_t n) {
    uint8_t *p = (uint8_t *)(((uint32_t)g_dynp + 15) & ~15u);
    g_why[g_who] += n;
    /* the last part is for menus and text, the one before also for people and scenery: effects are the first to go */
    const uint8_t *end = g_dyn_end - (g_through ? 0 : g_who ? 64 << 10 : 128 << 10);
    if (p + n > end) g_why[6] += n;
    if (p + n > end) { static int told; if (!told) { told = 1; printf("[ge3ds] vertices por cuadro: no caben\n"); } return NULL; }
    g_dynp = p + n;
    S.dynbytes += n;
    return p;
}

static inline uint32_t vertex_sum(const uint32_t *p, uint32_t bytes) {
    const uint32_t n = bytes >> 2, s = (n >> 4) + 1;
    uint32_t v = 0;
    for (uint32_t i = 0; i < n; i += s) v = (v << 7 | v >> 25) ^ p[i];
    return v;
}
/* 1: some number in these vertices could hang the chip */
static uint32_t vertices_bad(const uint8_t *v, uint32_t n, const VF *f) {
    uint32_t b = 0;
    const uint32_t *p = (const uint32_t *)v;
    if (!f->nf) return 0;
    for (uint32_t i = 0; i < n; i++, p += f->stride / 4) for (uint32_t k = 0; k < f->nf; k++) b |= BADF(p[f->fw[k]]);
    return b >> 31;
}
/* The game leaves NaN in vertices it does not mean to show (the end of a blade's trail). Such a vertex goes to where
 * the one before is, which makes its triangles empty. 0: there is not one good vertex. */
static int vertices_clean(uint8_t *v, uint32_t n, const VF *f) {
    if (!vertices_bad(v, n, f)) return 1;
    S.bad++;
    uint32_t *good = NULL, first = 0;
    const uint32_t step = f->stride / 4, po = f->opos / 4;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t *p = (uint32_t *)v + i * step, *q = p + po;
        for (uint32_t k = 0; k < f->nf; k++) if (BADF(p[f->fw[k]]) >> 31 && (f->pos != 3 || f->fw[k] < po)) p[f->fw[k]] = 0;
        if (f->pos != 3) { good = q; continue; }
        if ((BADF(q[0]) | BADF(q[1]) | BADF(q[2])) >> 31) { if (good) memcpy(q, good, 12); else first = i + 1; }
        else { if (!good) for (uint32_t k = 0; k < first; k++) memcpy((uint32_t *)v + k * step + po, q, 12); good = q; }
    }
    return good != NULL;
}
/* Where the GPU finds the group's vertices. Those that change from frame to frame are copied. */
static inline uint32_t copy_vertices_src(const uint8_t *src, uint32_t n, const VF *f) {
    if (g_frame_no < g_safe_until) return 0;
    const uint32_t bytes = n * f->stride;
    uint8_t *p = dyn_alloc(bytes);
    if (!p) return 0;
    memcpy(p, src, bytes);
    if (f->nf && !vertices_clean(p, n, f)) return 0;
    return dyn_pa(p);
}
static uint32_t copy_vertices(uint32_t vaddr, uint32_t n, const VF *f) {
    return copy_vertices_src(gp(vaddr), n, f);
}
static uint32_t whole_sum(const uint32_t *p, uint32_t bytes) {
    uint32_t a = 1, b = 0;
    const uint32_t *e = p + bytes / 4;
    for (; p + 4 <= e; p += 4) { a += p[0]; b += a; a += p[1]; b += a; a += p[2]; b += a; a += p[3]; b += a; }
    for (; p < e; p++) { a += *p; b += a; }
    return a ^ (b << 13 | b >> 19);
}
static uint32_t row_vertices_(uint32_t vaddr, uint32_t n, const VF *f);
static __attribute__((hot, optimize("O3"))) uint32_t group_vertices_(Group *g, const VF *f) {
    const uint32_t src = resolve(g->vaddr), bytes = (uint32_t)g->nv * f->stride;
    if (g->steady > 16 && g->src == src && (g->phase + g_frame_no) & 7) return g->pa;
    if (src - RAM_LO < RAM_SIZE && g->sum != 1) {
        const uint32_t sum = vertex_sum((const uint32_t *)src, bytes) & ~1u;
        const int look = g->steady <= 16 || !((g->phase + g_frame_no) & 63);  /* clothes move only in some places */
        if (g->src == src && g->sum == (sum ? sum : 2) && g->pa && !(look && whole_sum((const uint32_t *)src, bytes) != g->full)) {
            if (g->steady < 255) g->steady++;
            if (g->steady != 1 && g->steady != 4 && g->steady != 16) return g->pa;
            /* looked at again as a whole for some time: the chip only sees what was written back to memory */
            if (!g->copy) {
                if (!vertices_bad((const uint8_t *)src, g->nv, f)) { flush(src, bytes); return g->pa; }
                g->sum = 1;
            } else return g->pa;
        } else {
            g->steady = 0; g->reach = 0;
            if ((g->src == src && g->sum) || vertices_bad((const uint8_t *)src, g->nv, f)) g->sum = 1;  /* same place, other vertices: dynamic from now on */
            else {
                g->src = src; g->sum = sum ? sum : 2; g->full = whole_sum((const uint32_t *)src, bytes);
                g->pa = ram_pa(src, bytes);
                if (g->pa) { flush(src, bytes); return g->pa; }
                /* not in one piece of physical memory: a copy that stays */
                if (g->copy) { gpu_idle(); linearFree(g->copy); }
                if ((g->copy = linearMemAlign(bytes, 16))) {
                    memcpy(g->copy, (const void *)src, bytes);
                    GSPGPU_FlushDataCache(g->copy, bytes);
                    return g->pa = osConvertVirtToPhys(g->copy);
                }
            }
        }
    }
    return row_vertices_(g->vaddr, g->nv, f);  /* (another level may lie at the same place later, and stay still) */
}

/* Short rows of the frame's own list: most are scenery that never changes, some are made anew for each frame. Those whose
 * vertices stayed the same for a while are read by the chip where they are; before, all were copied in every frame, which
 * filled the memory for it in large places (what came last, the floor or the menu, was then missing). */
typedef struct { uint32_t vaddr, key, src, full, few, pa; uint16_t since; uint8_t same, moved;
#ifdef RT_PRX_LOADER
    uint8_t ball; int16_t mid[3]; float reach, area;  /* a ball around it and its surface, once it stays the same */
#endif
} Still;
#ifdef RT_PRX_LOADER
#define NSTILL 8192
/* This game packs its vertices at even addresses, which the chip is not sure to read, and which the caches here passed
 * over. Those that stay the same are kept, once, in memory of our own. */
#define POOL_SIZE (512u << 10)
static uint8_t *g_pool;
static uint32_t g_pool_n, g_pool_frame, g_pool_resets;
static int g_pool_full;
#else
#define NSTILL 4096
#endif
static Still g_still[NSTILL];
#ifdef RT_PRX_LOADER
static uint32_t pool_keep(const uint8_t *src, uint32_t bytes) {
    const uint32_t room = (bytes + 31) & ~31u;  /* whole cache lines: writing one back touches no other */
    if (!g_pool || g_pool_n + room > POOL_SIZE) { g_pool_full = 1; return 0; }
    uint8_t *q = g_pool + g_pool_n;
    g_pool_n += room;
    memcpy(q, src, bytes);
    flush((uint32_t)q, room);
    return osConvertVirtToPhys(q);
}
/* before a frame begins: a full one is begun again, with what this place needs */
static void pool_turn(void) {
    if (!g_pool || !g_pool_full || g_frame_no - g_pool_frame < 300) return;
    gpu_idle();
    memset(g_still, 0, sizeof(g_still));
    g_pool_n = 0; g_pool_full = 0; g_pool_frame = g_frame_no; g_pool_resets++;
}
#endif
static uint32_t g_still_bytes, g_still_last;
static uint32_t row_vertices_(uint32_t vaddr, uint32_t n, const VF *f) {
    const uint32_t src = resolve(vaddr), bytes = n * f->stride, key = n << 16 ^ f->vt;
    const uint8_t *sp = src - RAM_LO < RAM_SIZE ? (const uint8_t *)src : rt_ptr(src);
#ifdef RT_PRX_LOADER
    if (src - RAM_LO >= RAM_SIZE || src & 1 || bytes < 40) return copy_vertices_src(sp, n, f);
    /* what is summed: whole words */
    const uint32_t ws = src & ~3u, wb = (src + bytes + 3 & ~3u) - ws;
#else
    if (src - RAM_LO >= RAM_SIZE || src & 3 || bytes < 256) return copy_vertices_src(sp, n, f);
    const uint32_t ws = src, wb = bytes;
#endif
    Still *t = &g_still[(vaddr >> 4 ^ vaddr >> 16 ^ n * 31) & (NSTILL - 1)];
    const uint16_t now = (uint16_t)g_frame_no;
#ifdef RT_PRX_LOADER
    if (t->vaddr != vaddr || t->key != key) {  /* two places for each */
        Still *o = &g_still[(t - g_still) ^ 1];
        if ((o->vaddr == vaddr && o->key == key) || (t->vaddr && (!o->vaddr || (uint16_t)(now - o->since) > (uint16_t)(now - t->since)))) t = o;
    }
#endif
#ifdef RT_PRX_LOADER
    const uint8_t need_same = 2;
#else
    const uint8_t need_same = 6;
#endif
    if (t->vaddr != vaddr || t->key != key || t->src != src) {
        if (t->vaddr && t->same >= need_same && (uint16_t)(now - t->since) < 30) return copy_vertices_src(sp, n, f);  /* a good one lives here */
        *t = (Still){ .vaddr = vaddr, .key = key, .src = src, .few = vertex_sum((const uint32_t *)ws, wb), .since = now };
        return copy_vertices_src(sp, n, f);
    }
    if (t->since == now && t->same >= need_same) { g_still_bytes += bytes; return t->pa; }
    t->since = now;
    if (t->moved > 3) {
        if (t->moved < 255) t->moved++;
        else { t->moved = 0; t->few = vertex_sum((const uint32_t *)ws, wb); }
        return copy_vertices_src(sp, n, f);
    }
#ifdef RT_PRX_LOADER
    if (t->same >= 8 && ((now + (vaddr >> 6)) & 7)) { g_still_bytes += bytes; return t->pa; }
#endif
    const uint32_t few = vertex_sum((const uint32_t *)ws, wb);
    if (few != t->few) {  /* made anew: only now and then looked at closely again */
        t->few = few; t->same = 0;
#ifdef RT_PRX_LOADER
        t->ball = 0;
#endif
        if (t->moved < 255) t->moved++;
        if (t->moved == 255) t->moved = 0;
        return copy_vertices_src(sp, n, f);
    }
    if (t->same < need_same || !((now + (vaddr >> 6)) & 31)) {
        const uint32_t full = whole_sum((const uint32_t *)ws, wb);
        if (!t->same) { t->full = full; t->same = 1; return copy_vertices_src(sp, n, f); }
#ifdef RT_PRX_LOADER
        if (full != t->full) t->ball = 0;
#endif
        if (full != t->full) { t->same = 0; t->moved++; return copy_vertices_src(sp, n, f); }
        if (t->same < need_same) {
            if (++t->same < need_same) return copy_vertices_src(sp, n, f);
            t->pa = (f->nf && vertices_bad(sp, n, f)) ? 0 : src & 3 ? 0 : ram_pa(src, bytes);
#ifdef RT_PRX_LOADER
            if (!t->pa && !(f->nf && vertices_bad(sp, n, f))) {
                if ((t->pa = pool_keep(sp, bytes))) { g_still_bytes += bytes; return t->pa; }
                t->same--;  /* no room now: asked again */
                return copy_vertices_src(sp, n, f);
            }
#endif
            if (!t->pa) { t->same = 0; t->moved = 4; return copy_vertices_src(sp, n, f); }
            flush(src, bytes);
        }
    }
#ifdef RT_PRX_LOADER
    if (t->same >= need_same && t->same < 8) t->same++;
#endif
    g_still_bytes += bytes;
    return t->pa;
}

static uint32_t row_vertices(uint32_t vaddr, uint32_t n, const VF *f) { T_BEGIN; const uint32_t r = row_vertices_(vaddr, n, f); T_END(0); return r; }
static uint32_t group_vertices(Group *g, const VF *f) { T_BEGIN; const uint32_t r = group_vertices_(g, f); T_END(0); return r; }
static void group_ball(Group *g, const VF *f) {
    const uint8_t *v = (const uint8_t *)g->src + f->opos;
    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
    for (uint32_t i = 0; i < g->nv; i++, v += f->stride)
        for (int k = 0; k < 3; k++) {
            const float x = f->pos == 3 ? ((const float *)v)[k] : f->pos == 2 ? ((const int16_t *)v)[k] : ((const int8_t *)v)[k];
            if (x < lo[k]) lo[k] = x;
            if (x > hi[k]) hi[k] = x;
        }
    float d = 0;
    for (int k = 0; k < 3; k++) { g->mid[k] = (lo[k] + hi[k]) / 2; d += (hi[k] - lo[k]) * (hi[k] - lo[k]); }
    g->reach = sqrtf(d) / 2 + 1e-6f;
}
static float g_pvn[4];  /* the length of each row of g_pv */
static uint32_t g_cull[3], g_cull_last[3];  /* groups looked at, outside the picture, too small to matter */
static void pv_fresh(void) {
    if (!(g_dirty & D_PV) && g_pvn[3] > 0) return;
    set_pv();
    for (int i = 0; i < 4; i++) g_pvn[i] = sqrtf(g_pv[i][0] * g_pv[i][0] + g_pv[i][1] * g_pv[i][1] + g_pv[i][2] * g_pv[i][2]);
    g_dirty = (g_dirty & ~D_PV) | D_WORLD | D_FOG;
}
#ifdef RT_PRX_LOADER
static void row_ball(Still *t, const uint32_t *w, uint32_t n, uint32_t nv, const VF *f) {
    const uint8_t *v = (const uint8_t *)t->src + f->opos;
    int lo[3] = { 32767, 32767, 32767 }, hi[3] = { -32768, -32768, -32768 };
#define AT(i) ((const int16_t *)(v + (i) * f->stride))
    for (uint32_t i = 0; i < nv; i++) for (int k = 0; k < 3; k++) { const int x = AT(i)[k]; if (x < lo[k]) lo[k] = x; if (x > hi[k]) hi[k] = x; }
    float d = 0, area = 0;
    for (int k = 0; k < 3; k++) { t->mid[k] = (int16_t)((lo[k] + hi[k]) / 2); d += (float)(hi[k] - lo[k]) * (float)(hi[k] - lo[k]); }
    uint32_t at = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t cnt = w[i] & 0xFFFF;
        if (w[i] >> 24 != GE_CMD_PRIM) continue;
        if ((w[i] >> 16 & 7) != 4) area = 1e30f;  /* only strips are judged by their size */
        else for (uint32_t k = 2; k < cnt; k++) {
            const int16_t *a = AT(at + k - 2), *b = AT(at + k - 1), *c = AT(at + k);
            const float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2], vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
            const float x = uy * vz - uz * vy, y = uz * vx - ux * vz, z = ux * vy - uy * vx;
            area += sqrtf(x * x + y * y + z * z);
        }
        at += cnt;
    }
#undef AT
    t->reach = sqrtf(d) / 2 / 32768 + 1e-9f;
    t->area = area / 2 / (32768.0f * 32768.0f);
    t->ball = 1;
}
static inline float col_norm(const float *m) {
    float k = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
    const float a = m[3] * m[3] + m[4] * m[4] + m[5] * m[5], b = m[6] * m[6] + m[7] * m[7] + m[8] * m[8];
    if (a > k) k = a;
    return b > k ? b : k;
}
/* 1: this row lies outside the picture, or is so small in it that it is not missed. The people in the back are some
 * eighty pieces each, of a pixel or two: they were most of the work of the scenes with many of them. */
static __attribute__((hot, optimize("O3"))) int row_out(const uint32_t *w, uint32_t n, uint32_t vaddr, uint32_t nv, const VF *f) {
    if (g_detail < 2 || f->pos != 2 || f->nw > 8 || f->vt >> 23 & 1) return 0;
    const uint32_t key = nv << 16 ^ f->vt;
    Still *t = &g_still[(vaddr >> 4 ^ vaddr >> 16 ^ nv * 31) & (NSTILL - 1)];
    if (t->vaddr != vaddr || t->key != key) { t = &g_still[(t - g_still) ^ 1]; if (t->vaddr != vaddr || t->key != key) return 0; }
    if (t->same < 2 || t->src != resolve(vaddr)) return 0;
    const float *b = NULL;
    float bone[12];
    if (f->nw) {
        if (!g_bone_src[0]) return 0;
        for (int i = 0; i < 12; i++) ((uint32_t *)bone)[i] = g_bone_src[0][i] << 8;
        b = bone;
    }
    if (!t->ball) row_ball(t, w, n, nv, f);
    pv_fresh();
    float x = t->mid[0] * (1.0f / 32768), y = t->mid[1] * (1.0f / 32768), z = t->mid[2] * (1.0f / 32768), k = 1, a, c;
    if (b) {
        a = x * b[0] + y * b[3] + z * b[6] + b[9]; c = x * b[1] + y * b[4] + z * b[7] + b[10]; z = x * b[2] + y * b[5] + z * b[8] + b[11];
        x = a; y = c; k = col_norm(b);
    }
    const float *m = ge.world;
    a = x * m[0] + y * m[3] + z * m[6] + m[9]; c = x * m[1] + y * m[4] + z * m[7] + m[10]; z = x * m[2] + y * m[5] + z * m[8] + m[11];
    x = a; y = c; k *= col_norm(m);
    const float far = g_pv[3][0] * x + g_pv[3][1] * y + g_pv[3][2] * z + g_pv[3][3];
    const float r = t->reach * sqrtf(k) * (b ? 4.0f : 1.02f);  /* the other bones take part of it elsewhere */
    int out = 0;
    g_cull[0]++;
    if (far + r * g_pvn[3] < 0) out = 1;
    for (int i = 0; i < 2 && !out; i++) out = fabsf(g_pv[i][0] * x + g_pv[i][1] * y + g_pv[i][2] * z + g_pv[i][3]) - far > r * (g_pvn[i] + g_pvn[3]);
    if (out) g_cull[1]++;
    else if (far > 0 && t->area * k * g_pvn[0] * g_pvn[1] * (120 * 200) < g_lod * far * far) { g_cull[2]++; out = 1; }
    if (out && !((g_frame_no + (vaddr >> 5)) & 15)) row_vertices_(vaddr, nv, f);  /* still the same thing? */
    return out;
}
#endif
/* 1: nothing of this group would be seen, so nothing of its state needs translating */
static int group_hidden(Group *g, const VF *f) {
    if (f->nw || g->nbones || (f->vt >> 23 & 1) || g->steady <= 16 || g->src != resolve(g->vaddr)) return 0;
    if (!(g->reach > 0)) group_ball(g, f);
    pv_fresh();
    const float *w = ge.world, s = f->pos == 3 ? 1 : f->pos == 2 ? 1.0f / 32768 : 1.0f / 128;
    const float a = g->mid[0] * s, b = g->mid[1] * s, c = g->mid[2] * s;
    const float x = a * w[0] + b * w[3] + c * w[6] + w[9], y = a * w[1] + b * w[4] + c * w[7] + w[10], z = a * w[2] + b * w[5] + c * w[8] + w[11];
    float k = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
    const float k1 = w[3] * w[3] + w[4] * w[4] + w[5] * w[5], k2 = w[6] * w[6] + w[7] * w[7] + w[8] * w[8];
    if (k1 > k) k = k1;
    if (k2 > k) k = k2;
    const float r = g->reach * s * sqrtf(k) * 1.01f;
    const float far = g_pv[3][0] * x + g_pv[3][1] * y + g_pv[3][2] * z + g_pv[3][3];
    g_cull[0]++;
    if (far + r * g_pvn[3] < 0) { g_cull[1]++; return 1; }
    for (int i = 0; i < 2; i++)
        if (fabsf(g_pv[i][0] * x + g_pv[i][1] * y + g_pv[i][2] * z + g_pv[i][3]) - far > r * (g_pvn[i] + g_pvn[3])) { g_cull[1]++; return 1; }
    static const float small[3] = { 0.6f, 3.0f, 7.5f };  /* half its size, in pixels */
    if (far > 0 && r * g_pvn[1] * 200 < small[g_detail] * far) { g_cull[2]++; return 1; }
    return 0;
}
/* People: the PSP has eight bones, so the game cuts a person into some seventy pieces of thirty vertices, each with its
 * bones. The chip has room for 24: once the pieces have been still for a while they are put together, the vertices with
 * the numbers of their bones, and drawn in a few goes. */
typedef struct { uint32_t vofs, iofs, n, bones; uint16_t nbones; const VF *f; } Batch;
struct Fat { uint8_t *mem; uint32_t pa, bytes, used; uint16_t nbatch, nlist; Batch *b; uint32_t *list; uint8_t *slot; };
#define FAT_MAX (1536u << 10)
static uint32_t g_fat_bytes, g_fat_n, g_fat_draws, g_fat_draws_last;
int g_no_fat;  /* --no-fat: tests */
static void fat_free(Geo *g) {
    struct Fat *t = g->fat;
    g->fat = NULL;
    if (!t) return;
    if (t->used + 2 >= g_frame_no) gpu_idle();
    g_fat_bytes -= t->bytes; g_fat_n--;
    linearFree(t->mem); free(t->b); free(t->list); free(t->slot); free(t);
}
/* the format of such vertices: four weights, four bone numbers, position, and the rest as it was */
static const VF *vformat_fat(const VF *o) {
    static VF v[16];
    static int nv;
    const uint32_t vt = (o->vt & 0x1FF) | 0x01000000u | (uint32_t)(o->nw > 2) << 25;
    for (int i = 0; i < nv; i++) if (v[i].vt == vt) return &v[i];
    if (nv == 16) return NULL;
    static const uint8_t sz[4] = { 0, 1, 2, 4 }, csz[8] = { 0, 0, 0, 0, 2, 2, 2, 4 }, ptype[4] = { 0, 0, 2, 3 };
    VF *f = &v[nv++];
    memset(f, 0, sizeof(*f));
    f->vt = vt; f->tc = o->tc; f->col = o->col; f->nrm = o->nrm; f->pos = 3; f->nw = 4; f->opos = 12;
    uint32_t p = 24, n = 0, a[6], perm = 0;
#define AT(type, count, reg) do { a[n] = (uint32_t)(type) | ((uint32_t)(count) - 1) << 2; perm |= (uint32_t)(reg) << n * 4; n++; } while (0)
    AT(2, 4, 4); AT(1, 4, 5); AT(3, 3, 0);
#define FLD(off, size, cnt) do { p = (p + (size) - 1) & ~((uint32_t)(size) - 1); (off) = (uint8_t)p; p += (uint32_t)(size) * (cnt); } while (0)
    if (f->tc) { FLD(f->otc, sz[f->tc], 2u); AT(f->tc, 2, 3); }
    if (f->col) { FLD(f->ocol, csz[f->col], 1u); if (f->col == 7) AT(1, 4, 2); else AT(2, 1, 2); }
    if (f->nrm) { FLD(f->onrm, sz[f->nrm], 3u); AT(ptype[f->nrm], 3, 1); }
#undef FLD
#undef AT
    f->stride = (uint8_t)((p + 3) & ~3u);
    for (uint32_t i = 0; i < n; i++) f->fmt_lo |= a[i] << i * 4;
    f->nattr = n;
    f->fmt_hi = ((0xFFFu << n) & 0xFFFu) << 16 | (n - 1) << 28;
    f->cfg1 = 0x76543210u & ((1u << n * 4) - 1);
    f->cfg2 = (uint32_t)f->stride << 16 | n << 28;
    f->perm_lo = perm;
    f->bools = g_bool[B_PAL] | (o->nw > 2 ? g_bool[B_W3] : 0) | (f->tc == 2 ? g_bool[B_TC16] : 0) | (f->col >= 4 && f->col < 7 ? g_bool[B_4444] : 0);
    f->ok = 1;
    return f;
}
/* whether every piece can be put together now; 0 not yet, -1 never */
static int fat_fits(const Geo *geo) {
    uint32_t known = 0;
    for (int i = 0; i < geo->ngroups; i++) {
        const Group *g = &geo->g[i];
        if (!g->f->nw || g->f->nw > 4 || g->f->pos != 3 || g->ntri || !g->nstrip) return -1;
        for (int b = 0; b < g->nbones; b++) known |= 1u << (g_bones[g->bones + (uint32_t)b] >> 28);
        if (~known & ((1u << g->f->nw) - 1)) return -1;  /* a bone from before this list */
    }
    for (int i = 0; i < geo->ngroups; i++) if (geo->g[i].steady <= 16 || geo->g[i].src != resolve(geo->g[i].vaddr)) return 0;
    return 1;
}
static void fat_make(Geo *geo) {
    uint32_t bytes = 0, nidx = 0, nref = 0;
    geo->fat_wait = 255;
    for (int i = 0; i < geo->ngroups; i++) {
        const Group *g = &geo->g[i];
        const VF *f = vformat_fat(g->f);
        if (!f) return;
        bytes += (uint32_t)g->nv * f->stride + 32; nidx += g->nstrip + 3u; nref += 8;
    }
    const uint32_t vbytes = bytes;
    bytes += nidx * 2;
    if (g_fat_bytes + bytes > FAT_MAX)  /* those of places left behind make room */
        for (uint32_t i = 0; i < g_ngeo; i++) if (g_geos[i].fat && g_geos[i].fat->used + 300 < g_frame_no) { g_geos[i].fat_wait = 0; fat_free(&g_geos[i]); }
    if (g_fat_bytes + bytes > FAT_MAX) { geo->fat_wait = 250; return; }
    struct Fat *t = calloc(1, sizeof(*t));
    if (!t) return;
    t->b = malloc((geo->ngroups + 1u) * sizeof(Batch)); t->list = malloc(nref * 4); t->slot = malloc(nref);
    while (!(t->mem = linearMemAlign(bytes, 32))) if (!tex_evict()) break;
    if (!t->b || !t->list || !t->slot || !t->mem) { if (t->mem) linearFree(t->mem); free(t->b); free(t->list); free(t->slot); free(t); return; }
    uint32_t at[24] = { 0 }, now[8] = { 0 }, used = 0, next = 0, vo = 0, io = vbytes;
    Batch *b = NULL;
    uint32_t nv = 0;
    for (int i = 0; i < geo->ngroups; i++) {
        const Group *g = &geo->g[i];
        const VF *f = vformat_fat(g->f);
        for (int k = 0; k < g->nbones; k++) { const uint32_t r = g_bones[g->bones + (uint32_t)k]; now[r >> 28 & 7] = r & 0x0FFFFFFFu; }
        uint8_t sl[4] = { 0 };
        for (;;) {
            const int fresh = !b || b->f != f || nv + g->nv > 0xFFFF || b->n + g->nstrip + 3 > 0xFFFF;
            if (fresh) {
                b = &t->b[t->nbatch++];
                vo = (vo + 31) & ~31u;
                *b = (Batch){ .vofs = vo, .iofs = io, .bones = t->nlist, .f = f };
                nv = 0; used = 0;
            }
            const uint32_t used0 = used;
            const uint16_t nl0 = t->nlist;
            int ok = 1;
            for (int k = 0; k < g->f->nw && ok; k++) {
                int s = -1;
                for (int j = 0; j < 24; j++) if (at[j] == now[k]) s = j;
                if (s < 0) for (int j = 0; j < 24 && s < 0; j++) { const uint32_t q = (next + (uint32_t)j) % 24; if (!(used >> q & 1)) { s = (int)q; next = q + 1; } }
                if (s < 0) { ok = 0; break; }
                at[s] = now[k];
                if (!(used >> s & 1)) { used |= 1u << s; t->list[t->nlist] = now[k]; t->slot[t->nlist++] = (uint8_t)s; }
                sl[k] = (uint8_t)s;
            }
            if (ok) break;
            /* full: undo this piece's, and go on in another go */
            for (int j = 0; j < 24; j++) if ((used & ~used0) >> j & 1) at[j] = 0;
            t->nlist = nl0; b->nbones = (uint16_t)(nl0 - b->bones); b = NULL;
        }
        b->nbones = (uint16_t)(t->nlist - b->bones);
        const uint8_t *p = (const uint8_t *)g->src;
        uint8_t *q = t->mem + vo;
        for (uint32_t j = 0; j < g->nv; j++, p += g->f->stride, q += f->stride) {
            const float *w = (const float *)(p + g->f->owt);
            int16_t *wq = (int16_t *)q;
            memset(q, 0, f->stride);
            for (int k = 0; k < g->f->nw; k++) {
                float x = w[k] * 4096;
                x = x > 32767 ? 32767 : x < -32767 ? -32767 : x;
                wq[k] = (int16_t)(x < 0 ? x - 0.5f : x + 0.5f);
            }
            for (int k = 0; k < 4; k++) q[8 + k] = (uint8_t)(sl[k] * 3);
            memcpy(q + 12, p + g->f->opos, 12);
            static const uint8_t sz[4] = { 0, 1, 2, 4 };
            if (f->tc) memcpy(q + f->otc, p + g->f->otc, sz[f->tc] * 2u);
            if (f->col) memcpy(q + f->ocol, p + g->f->ocol, f->col == 7 ? 4 : 2);
            if (f->nrm) memcpy(q + f->onrm, p + g->f->onrm, sz[f->nrm] * 3u);
        }
        const uint16_t *s = g_idx + g->idx;
        uint16_t *o = (uint16_t *)(t->mem + b->iofs) + b->n, *o0 = o;
        if (b->n) { o[0] = o[-1]; o[1] = (uint16_t)(s[0] + nv); o += 2; if (b->n & 1) *o++ = (uint16_t)(s[0] + nv); }
        for (uint32_t j = 0; j < g->nstrip; j++) *o++ = (uint16_t)(s[j] + nv);
        b->n += (uint32_t)(o - o0); io += (uint32_t)(o - o0) * 2;
        nv += g->nv; vo += (uint32_t)g->nv * f->stride;
    }
    GSPGPU_FlushDataCache(t->mem, bytes);
    t->pa = osConvertVirtToPhys(t->mem); t->bytes = bytes; t->used = g_frame_no;
    g_fat_bytes += bytes; g_fat_n++;
    geo->fat = t; geo->fat_wait = 0;
}
/* 1: drawn whole */
static __attribute__((hot, optimize("O3"))) int fat_draw(Geo *geo) {
    if (g_no_fat) return 0;
    if (!geo->fat) {
        if (geo->fat_wait == 255 || geo->ngroups < 3) return 0;
        if (geo->fat_wait) { geo->fat_wait--; return 0; }
        const int k = fat_fits(geo);
        if (k <= 0) { geo->fat_wait = k ? 255 : 20; return 0; }
        static uint32_t last;  /* one in a frame at most, so that nothing is felt */
        if (last == g_frame_no) return 0;
        last = g_frame_no;
        fat_make(geo);
        if (!geo->fat) return 0;
    }
    struct Fat *t = geo->fat;
    if (t->used != g_frame_no)  /* every piece is looked at each frame: a skirt or a waving part must not
                                 * keep the stale put-together copy for up to seven frames */
        for (int i = 0; i < geo->ngroups; i++) {
            Group *g = &geo->g[i];
            const uint32_t src = resolve(g->vaddr), sum = vertex_sum((const uint32_t *)src, (uint32_t)g->nv * g->f->stride) & ~1u;
            if (src != g->src || (sum ? sum : 2) != g->sum) { g->steady = 0; fat_free(geo); geo->fat_wait = 200; return 0; }
        }
    t->used = g_frame_no;
    for (int i = 0; i < t->nbatch; i++) {
        const Batch *b = &t->b[i];
        if (cp < cp_end) for (uint32_t k = b->bones; k < b->bones + b->nbones; k++) bone_up(t->slot[k], (const uint32_t *)gp(t->list[k]));
        if (!state_ready(b->f)) continue;
        draw(t->pa + b->vofs, t->pa + b->iofs, b->n, 1);
        g_fat_draws++;
    }
    return 1;
}
static __attribute__((hot, optimize("O3"))) void geo_draw(Geo *geo) {
    if (g_bone_dirty) bones_send(8);
    if (fat_draw(geo)) return;
    Group *g = geo->g;
    const uint32_t ipa = osConvertVirtToPhys(g_idx);
    for (int i = 0; i < geo->ngroups; i++, g++) {
        const VF *f = g->f;
        if (group_hidden(g, f)) {
            if ((g->phase + g_frame_no) & 7) continue;
            group_vertices(g, f);  /* whether they are still the same is looked at now and then all the same */
            if (g->reach > 0) continue;
        }
        for (int b = 0; b < g->nbones; b++) {
            const uint32_t r = g_bones[g->bones + (uint32_t)b];
            if (cp < cp_end) bone_up(r >> 28, (const uint32_t *)gp(r & 0x0FFFFFFFu));
        }
        if (!state_ready(f)) continue;
        g_who = 3;
        const uint32_t vpa = group_vertices(g, f);
        if (!vpa) continue;
        if (g->nstrip) draw(vpa, ipa + g->idx * 2, g->nstrip, 1);
        if (g->ntri) draw(vpa, ipa + (g->idx + g->nstrip) * 2, g->ntri, 0);
    }
}

/* --- single primitives (2D, effects) -------------------------------------------------------------- */
typedef struct { float u, v; uint32_t c; float x, y, z; } V2;  /* in the order of VT_2D: a colour read as a depth is a NaN, and hangs the chip */
#define VT_2D 0x0080019Fu  /* through mode, float texture coordinates, 8888, float position */

static void read_2d(const VF *f, const uint8_t *p, V2 *o) {
    const uint8_t *t = p + f->otc, *q = p + f->opos;
    if (f->tc == 1) { o->u = t[0]; o->v = t[1]; }
    else if (f->tc == 2) { o->u = ((const uint16_t *)t)[0]; o->v = ((const uint16_t *)t)[1]; }
    else if (f->tc == 3) memcpy(&o->u, t, 8);
    else o->u = o->v = 0;
    if (f->col >= 4) {
        uint32_t c = f->col == 7 ? *(const uint32_t *)(p + f->ocol) : to8888(*(const uint16_t *)(p + f->ocol), f->col - 4);
        o->c = c;
    } else o->c = (ge.cmd[GE_CMD_MATERIALAMBIENT] & 0xFFFFFF) | ge.cmd[GE_CMD_MATERIALALPHA] << 24;
    if (f->pos == 3) memcpy(&o->x, q, 12);
    else if (f->pos == 2) { o->x = ((const int16_t *)q)[0]; o->y = ((const int16_t *)q)[1]; o->z = ((const uint16_t *)q)[2]; }
    else { o->x = ((const int8_t *)q)[0]; o->y = ((const int8_t *)q)[1]; o->z = q[2]; }
}

static void prim_2d(const VF *f, uint32_t type, uint32_t n, const uint8_t *src, const uint16_t *ix) {
    const uint32_t clr = ge.cmd[GE_CMD_CLEARMODE];
    if (!g_through) { g_through = 1; g_dirty |= D_WORLD | D_LIGHT | D_UV | D_TEV | D_FOG | D_TARGET; }
    if (g_dirty & D_TARGET) { set_target(); g_dirty &= ~D_TARGET; }
    if (g_skip_state == 1) { S.skipped++; return; }
    if (clr & 1 && !g_drawn_any) {
        /* the frame's clear comes first and covers everything: a memory fill does it */
        static uint32_t done_frame;
        V2 v;
        read_2d(f, src, &v);
        if (done_frame != g_frame_no) {
            done_frame = g_frame_no;
            const uint32_t z = (uint32_t)(v.z < 0 ? 0 : v.z > 65535 ? 65535 : v.z);
            g_clear = 1; g_clear_color = __builtin_bswap32(v.c | 0xFF000000u); g_clear_z = z << 8 | z >> 8;
        }
        return;
    }
    if (g_skip_state) { S.skipped++; S.why[g_skip_state]++; return; }  /* before its corners are worked out */
    const uint32_t vmax = type == 6 ? n / 2 * 6 : type == 3 || (type == 4 && n > 2) ? n : type == 5 && n > 2 ? (n - 2) * 3 : 0;
    if (!vmax) return;
    V2 *o = (V2 *)dyn_alloc(vmax * sizeof(V2)), a, b, c;
    if (!o) return;
    uint32_t k = 0;
#define AT(i) (src + (ix ? ix[i] : (i)) * f->stride)
    if (type == 6) {
        for (uint32_t i = 0; i + 1 < n; i += 2) {
            read_2d(f, AT(i), &a); read_2d(f, AT(i + 1), &b);
            if (a.x == b.x || a.y == b.y) continue;  /* no surface: the unused part of a text buffer */
            a.c = b.c; a.z = b.z;
            V2 tr = a, bl = a;
            tr.x = b.x; tr.u = b.u; bl.y = b.y; bl.v = b.v;
            if ((a.x < b.x) != (a.y < b.y)) { tr.u = a.u; tr.v = b.v; bl.u = b.u; bl.v = a.v; }  /* the PSP turns such a sprite */
            o[k++] = a; o[k++] = tr; o[k++] = b; o[k++] = a; o[k++] = b; o[k++] = bl;
        }
    } else if (type != 5) for (; k < (type == 3 ? n / 3 * 3 : n); k++) read_2d(f, AT(k), &o[k]);
    else {
        read_2d(f, AT(0), &a); read_2d(f, AT(1), &b);
        for (uint32_t i = 2; i < n; i++) {
            read_2d(f, AT(i), &c);
            o[k++] = a; o[k++] = b; o[k++] = c;
            b = c;
        }
    }
#undef AT
    const VF *f2 = vformat(VT_2D);
    if (k < vmax) { S.dynbytes -= (vmax - k) * sizeof(V2); g_dynp = (uint8_t *)(o + k); }  /* gives back what was not needed */
    if (!k) return;
    if (!vertices_clean((uint8_t *)o, k, f2)) return;
    if (clr & 1) g_dirty |= D_BLEND | D_DEPTH;
    if (state_ready(f2)) draw(dyn_pa(o), g_seq_pa, k, type == 4);
    if (clr & 1) g_dirty |= D_BLEND | D_DEPTH;
}

static void prim(uint32_t op) {
    const uint32_t vt = ge.cmd[GE_CMD_VERTEXTYPE] & 0xFFFFFF, type = op >> 16 & 7, n = op & 0xFFFF;
    const VF *f = vformat(vt & ~0x1800u);
    const uint32_t vaddr = ge.vaddr;
    const uint8_t *src = gp(vaddr);
    const uint32_t it = vt >> 11 & 3;
    g_who = 4;
    uint16_t *ix = NULL;
    uint32_t hi = 0;
    if (it) {
        const uint8_t *p = gp(ge.iaddr);
        if (n && !g_nodraw && (ix = (uint16_t *)dyn_alloc(n * 2)))
            for (uint32_t i = 0; i < n; i++) { ix[i] = it == 1 ? p[i] : it == 2 ? ((const uint16_t *)p)[i] : (uint16_t)((const uint32_t *)p)[i]; if (ix[i] > hi) hi = ix[i]; }
        ge.iaddr += n << (it - 1);
    } else { ge.vaddr += n * f->stride; hi = n ? n - 1 : 0; }
    if (g_nodraw || !n || (it && !ix)) return;
    if (vt >> 23 & 1) { prim_2d(f, type, n, src, ix); return; }
    if (type == 6 && n >= 2 && n <= 2048 && f->ok && !f->nw) {
        if (!state_ready(f)) return;
        const uint32_t npairs = n >> 1;
        uint8_t *o = dyn_alloc(npairs * 4u * f->stride);
        if (!o || npairs > NQUADS) return;
        for (uint32_t i = 0; i < npairs; i++) {
            const uint8_t *v0 = src + (ix ? ix[i * 2] : i * 2) * f->stride;
            const uint8_t *v1 = src + (ix ? ix[i * 2 + 1] : i * 2 + 1) * f->stride;
            uint8_t *d0 = o + (i * 4 + 0) * f->stride, *d1 = o + (i * 4 + 1) * f->stride;
            uint8_t *d2 = o + (i * 4 + 2) * f->stride, *d3 = o + (i * 4 + 3) * f->stride;
            memcpy(d0, v1, f->stride); memcpy(d1, v1, f->stride); memcpy(d2, v1, f->stride); memcpy(d3, v1, f->stride);
            const uint32_t ps = f->pos == 3 ? 4 : f->pos == 2 ? 2 : 1;
            memcpy(d0 + f->opos, v0 + f->opos, ps * 2);
            memcpy(d1 + f->opos, v1 + f->opos, ps); memcpy(d1 + f->opos + ps, v0 + f->opos + ps, ps);
            memcpy(d2 + f->opos, v0 + f->opos, ps); memcpy(d2 + f->opos + ps, v1 + f->opos + ps, ps);
            if (f->tc) {
                const uint32_t ts = f->tc == 3 ? 4 : f->tc == 2 ? 2 : 1;
                memcpy(d0 + f->otc, v0 + f->otc, ts * 2);
                memcpy(d1 + f->otc, v1 + f->otc, ts); memcpy(d1 + f->otc + ts, v0 + f->otc + ts, ts);
                memcpy(d2 + f->otc, v0 + f->otc, ts); memcpy(d2 + f->otc + ts, v1 + f->otc + ts, ts);
            }
        }
        if (!f->nf || vertices_clean(o, npairs * 4u, f))
            draw(dyn_pa(o), g_quads_pa, npairs * 6u, 0);
        return;
    }
    if (type < 3 || type > 5 || n < 3 || n > 2048 || !f->ok) return;
    if (!state_ready(f)) return;
    const uint32_t v = copy_vertices(vaddr, hi + 1, f);
    if (!v) return;
    if (type == 5) {
        uint16_t *q = (uint16_t *)dyn_alloc((n - 2) * 6);
        if (!q) return;
        for (uint32_t i = 2, k = 0; i < n; i++) { q[k++] = ix ? ix[0] : 0; q[k++] = ix ? ix[i - 1] : (uint16_t)(i - 1); q[k++] = ix ? ix[i] : (uint16_t)i; }
        draw(v, dyn_pa(q), (n - 2) * 3, 0);
    } else draw(v, ix ? dyn_pa(ix) : g_seq_pa, type == 3 ? n / 3 * 3 : n, type == 4);
}

/* A row of PRIMs in a list with state in between: also translated once, as a Geo of one group. Returns the word after
 * it, or NULL when this one has to be drawn piece by piece. */
static __attribute__((hot, optimize("O3"))) const uint32_t *prim_run(const uint32_t *w) {
    const uint32_t vt = ge.cmd[GE_CMD_VERTEXTYPE] & 0xFFFFFF, type0 = w[0] >> 16 & 7;
    if (vt & 0x801800u || type0 < 3 || type0 > 5) return NULL;
    const VF *f = vformat(vt);
    if (w[0] == 0x04040004u && vt == 0x00019Fu) {
        /* particles: strips of four corners, made anew for every frame; one list of triangles for all of them */
        uint32_t n = 1, v;
        while (w[n] == w[0] && n < NQUADS) n++;
        g_who = 0;
        if (!g_nodraw && state_ready(f) && (v = copy_vertices(ge.vaddr, n * 4, f))) {
            if ((g_detail >= 2 && n >= 4) || (g_detail && n >= 8)) draw(v, g_quads_pa + NQUADS * 12, n / 2 * 6, 0);  /* half the rain and sparks */
            else draw(v, g_quads_pa, n * 6, 0);
        }
        ge.vaddr += n * 4 * f->stride;
        return w + n;
    }
    if (!f->ok) return NULL;
#ifdef RT_PRX_LOADER
    if (type0 == 4 && (w[0] & 0xFFFF) <= RUN_COPY && (w[1] >> 24) != GE_CMD_PRIM && (w[1] >> 24) != GE_CMD_NOP) {
        const uint32_t nv = w[0] & 0xFFFF;
        const uint32_t vaddr = ge.vaddr;
        ge.vaddr += nv * f->stride;
        if (!g_nodraw && nv >= 3) {
            uint32_t v;
            g_who = 1;
            if (!row_out(w, 1, vaddr, nv, f) && state_ready(f) && (v = row_vertices(vaddr, nv, f))) draw(v, g_seq_pa, nv, 1);
        }
        return w + 1;
    }
#endif
    uint32_t n = 0, nv = 0, ni = 0, nt = 0, h1 = 0, h2 = 0;
    for (;; n++) {
        const uint32_t c = w[n] >> 24, cnt = w[n] & 0xFFFF, type = w[n] >> 16 & 7;
        if (c == GE_CMD_NOP) continue;
        if (c != GE_CMD_PRIM || type < 3 || type > 5 || nv + cnt > 0xFFFF || n > 0xFFF0) break;
        nv += cnt;
        if (type == 4) ni += cnt + 3; else nt += cnt * 3;
        h1 = h1 * 0x01000193u + w[n]; h2 = ((h2 << 5 | h2 >> 27) ^ w[n]) * 0x9E3779B1u;
    }
    if (ni > 0xFFFF || nt > 0xFFFF) return NULL;
    const uint32_t vaddr = ge.vaddr;
    ge.vaddr += nv * f->stride;
    if (g_nodraw || nv < 3) return w + n;
#ifdef RT_PRX_LOADER
    if (nv <= RUN_COPY && row_out(w, n, vaddr, nv, f)) return w + n;
#endif
    if (ni == nv + 3 && nv <= 8192 && nv <= RUN_COPY) {  /* one strip: its indices are 0 1 2 ... */
        uint32_t v;
        g_who = 1;
        if (state_ready(f) && (v = row_vertices(vaddr, nv, f))) draw(v, g_seq_pa, nv, 1);
        return w + n;
    }
    /* the indices follow from the counts alone; large rows (scenery) also keep track of where their vertices are */
    const int big = nv > RUN_COPY;
    const uint32_t kv = big ? vaddr : 0, kt = big ? vt : 0;
    Run **h = &g_runh[(h1 ^ h1 >> 8 ^ h1 >> 16 ^ kv >> 4) & 255], *g;
    for (g = *h; g && !(g->h1 == h1 && g->h2 == h2 && g->vaddr == kv && g->vt == kt && g->g.nv == nv); g = g->next) {}
    if (!g) {
        if (g_nrun == NRUN || g_nidx + ni + nt > IDX_COUNT) { g_geo_full = 1; ge.vaddr = vaddr; return NULL; }
        g = &g_runs[g_nrun++];
        memset(g, 0, sizeof(*g));
        g->h1 = h1; g->h2 = h2; g->vaddr = kv; g->vt = kt;
        g->next = *h;
        *h = g;
        Group *o = &g->g;
        o->idx = g_nidx;
        IDX_FROM(g_nidx);
        uint16_t *q = g_idx + o->idx, *t = q;
        uint32_t first = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t cnt = w[i] & 0xFFFF;
            if (w[i] >> 24 != GE_CMD_PRIM) continue;
            if ((w[i] >> 16 & 7) == 4 && cnt >= 3) {
                if (q != t) { const uint16_t last = q[-1]; const int odd = (q - t) & 1; *q++ = last; *q++ = (uint16_t)first; if (odd) *q++ = (uint16_t)first; }
                for (uint32_t k = 0; k < cnt; k++) *q++ = (uint16_t)(first + k);
            }
            first += cnt;
        }
        o->nstrip = (uint16_t)(q - t);
        t = q;
        first = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t cnt = w[i] & 0xFFFF, type = w[i] >> 16 & 7;
            if (w[i] >> 24 != GE_CMD_PRIM) continue;
            if (type == 3) for (uint32_t k = 0; k < cnt / 3 * 3; k++) *q++ = (uint16_t)(first + k);
            else if (type == 5) for (uint32_t k = 2; k < cnt; k++) { *q++ = (uint16_t)first; *q++ = (uint16_t)(first + k - 1); *q++ = (uint16_t)(first + k); }
            first += cnt;
        }
        o->ntri = (uint16_t)(q - t);
        g_nidx = (uint32_t)(q - g_idx);
        o->phase = (uint8_t)g_nrun; o->nv = (uint16_t)nv; o->vaddr = vaddr;
        S.geo_new++;
    } else S.geo_hit++;
    if (!big) g_run_last = g;
    if (!state_ready(f)) return w + n;
    g_who = big ? 2 : 1;
    const uint32_t v = big ? group_vertices(&g->g, f) : row_vertices(vaddr, nv, f), ipa = g_idx_pa + g->g.idx * 2;
    if (v && g->g.nstrip) draw(v, ipa, g->g.nstrip, 1);
    if (v && g->g.ntri) draw(v, ipa + g->g.nstrip * 2u, g->g.ntri, 0);
    return w + n;
}

static void transfer(uint32_t op) {
    const uint32_t *c = ge.cmd, bpp = op & 1 ? 4 : 2;
    uint32_t src = (c[GE_CMD_TRANSFERSRC] & 0xFFFFF0) | (c[GE_CMD_TRANSFERSRCW] & 0xFF0000) << 8;
    uint32_t dst = (c[GE_CMD_TRANSFERDST] & 0xFFFFF0) | (c[GE_CMD_TRANSFERDSTW] & 0xFF0000) << 8;
    const uint32_t ss = (c[GE_CMD_TRANSFERSRCW] & 0x7F8) * bpp, ds = (c[GE_CMD_TRANSFERDSTW] & 0x7F8) * bpp;
    const uint32_t w = ((c[GE_CMD_TRANSFERSIZE] & 0x3FF) + 1) * bpp, h = (c[GE_CMD_TRANSFERSIZE] >> 10 & 0x3FF) + 1;
    src += (c[GE_CMD_TRANSFERSRCPOS] >> 10 & 0x3FF) * ss + (c[GE_CMD_TRANSFERSRCPOS] & 0x3FF) * bpp;
    dst += (c[GE_CMD_TRANSFERDSTPOS] >> 10 & 0x3FF) * ds + (c[GE_CMD_TRANSFERDSTPOS] & 0x3FF) * bpp;
    src &= 0x0FFFFFFFu; dst &= 0x0FFFFFFFu;
    const int to_vram = dst - VRAM_LO < 0x00200000u;
    if (to_vram && src - RAM_LO < RAM_SIZE && !(dst & 511) && !(w & 511) && (h == 1 || (ss == w && ds == w))) {
        uint32_t *m = &g_vmap[(dst - VRAM_LO) >> 9];
        for (uint32_t i = 0, n = w * h; i < n && dst + i < VRAM_LO + 0x00200000u; i += 512) *m++ = src + i;
        return;
    }
    if (is_main(src & 0x1FFFF0) && src >> 24 == 4 && g_nmain) return;  /* a copy of the picture: it is not in guest memory */
    static int told;
    if (!told) { told = 1; printf("[ge3ds] transferencia de imagen %08lX -> %08lX, %lu x %lu\n", (unsigned long)src, (unsigned long)dst, (unsigned long)w, (unsigned long)h); }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = gp(src + y * ss);
        if (to_vram) for (uint32_t i = 0; i < w; i += 512) g_vmap[((dst + y * ds + i - VRAM_LO) >> 9) & 4095] = 0;
        memmove(rt_ptr(dst + y * ds), s, w);
    }
}

/* --- list interpreter ------------------------------------------------------------------------------ */
enum { K_STATE, K_NOP, K_JUMP, K_BJUMP, K_CALL, K_RET, K_END, K_ORIGIN, K_OFFSET, K_VADDR, K_IADDR, K_PRIM, K_CLUT, K_XFER, K_MTXN, K_MTX, K_MORPH, K_CLEAR };
static uint8_t g_kind[256];
static void init_kinds(void) {
    for (int i = 0xEF; i < 256; i++) g_kind[i] = K_NOP;
    g_kind[GE_CMD_NOP] = g_kind[GE_CMD_TEXFLUSH] = g_kind[GE_CMD_TEXSYNC] = g_kind[GE_CMD_BEZIER] = g_kind[GE_CMD_SPLINE] = g_kind[GE_CMD_BOUNDINGBOX] = K_NOP;
    g_kind[GE_CMD_JUMP] = K_JUMP; g_kind[GE_CMD_BJUMP] = K_NOP; g_kind[GE_CMD_CALL] = K_CALL; g_kind[GE_CMD_RET] = K_RET; g_kind[GE_CMD_END] = K_END;
    g_kind[GE_CMD_ORIGIN] = K_ORIGIN; g_kind[GE_CMD_OFFSETADDR] = K_OFFSET; g_kind[GE_CMD_VADDR] = K_VADDR; g_kind[GE_CMD_IADDR] = K_IADDR;
    g_kind[GE_CMD_PRIM] = K_PRIM; g_kind[GE_CMD_LOADCLUT] = K_CLUT; g_kind[GE_CMD_TRANSFERSTART] = K_XFER; g_kind[GE_CMD_CLEARMODE] = K_CLEAR;
    static const uint8_t mn[] = { GE_CMD_WORLDMATRIXNUMBER, GE_CMD_VIEWMATRIXNUMBER, GE_CMD_PROJMATRIXNUMBER, GE_CMD_TGENMATRIXNUMBER, GE_CMD_BONEMATRIXNUMBER };
    for (int i = 0; i < 5; i++) { g_kind[mn[i]] = K_MTXN; g_kind[mn[i] + 1] = K_MTX; }
    for (int i = 0; i < 8; i++) g_kind[GE_CMD_MORPHWEIGHT0 + i] = K_MORPH;
}

static void matrix_word(uint32_t c, uint32_t op) {
    switch (c) {
    case GE_CMD_WORLDMATRIXDATA: if (ge.world_n < 12) ge.world[ge.world_n++] = ge_float(op); g_dirty |= D_WORLD; break;
    case GE_CMD_VIEWMATRIXDATA: if (ge.view_n < 12) ge.view[ge.view_n++] = ge_float(op); g_dirty |= D_PV | D_WORLD | D_FOG; break;
    case GE_CMD_PROJMATRIXDATA: if (ge.proj_n < 16) ge.proj[ge.proj_n++] = ge_float(op); g_dirty |= D_PV | D_WORLD | D_FOG; break;
    case GE_CMD_TGENMATRIXDATA: if (ge.tgen_n < 12) ge.tgen[ge.tgen_n++] = ge_float(op); break;
    case GE_CMD_BONEMATRIXDATA:
        if (ge.bone_n < 96) {
            ge.bone[ge.bone_n++] = ge_float(op);
            if (ge.bone_n % 12 == 0 && !g_nodraw && cp < cp_end) {
                uint32_t b[12];
                if (g_bone_dirty) bones_send(8);
                g_bone_src[ge.bone_n / 12 - 1] = NULL;
                for (int i = 0; i < 12; i++) { union { float f; uint32_t u; } v = { ge.bone[ge.bone_n - 12 + (uint32_t)i] }; b[i] = v.u >> 8; }
                g_bone_val_ok[ge.bone_n / 12 - 1] = 0;
                g_bone_now[ge.bone_n / 12 - 1] = NULL;
                bone_up(ge.bone_n / 12 - 1, b);
                g_bone_now[ge.bone_n / 12 - 1] = NULL;
            }
        }
        break;
    }
}
/* w: a matrix's first word; takes all of it at once, returns how many words */
static uint32_t matrix_words(const uint32_t *w) {
    const uint32_t c = w[0] >> 24;
#ifdef RT_PRX_LOADER
    if (c == GE_CMD_BONEMATRIXDATA && (ge.bone_n % 12) == 0 && ge.bone_n < 96 &&
        (w[11] >> 24) == GE_CMD_BONEMATRIXDATA && (w[6] >> 24) == GE_CMD_BONEMATRIXDATA && (w[1] >> 24) == GE_CMD_BONEMATRIXDATA) {
        const uint32_t slot = ge.bone_n / 12;
        ge.bone_n += 12;
        g_bone_src[slot] = w;
        g_bone_dirty |= 1u << slot;
        return 12;
    }
#endif
    float *m = c == GE_CMD_WORLDMATRIXDATA ? ge.world : c == GE_CMD_VIEWMATRIXDATA ? ge.view : c == GE_CMD_PROJMATRIXDATA ? ge.proj : NULL;
    uint32_t *n = c == GE_CMD_WORLDMATRIXDATA ? &ge.world_n : c == GE_CMD_VIEWMATRIXDATA ? &ge.view_n : &ge.proj_n;
    const uint32_t size = c == GE_CMD_PROJMATRIXDATA ? 16 : 12;
    if (!m || *n || w[size - 1] >> 24 != c) { matrix_word(c, w[0]); return 1; }
    uint32_t *o = (uint32_t *)m;
    for (uint32_t i = 0; i < size; i += 4) { o[i] = w[i] << 8; o[i + 1] = w[i + 1] << 8; o[i + 2] = w[i + 2] << 8; o[i + 3] = w[i + 3] << 8; }
    *n = size;
    g_dirty |= c == GE_CMD_WORLDMATRIXDATA ? D_WORLD : D_PV | D_WORLD | D_FOG;
    return size;
}

#ifdef RT_PRX_LOADER
/* Leaves: the lists of this game's models that are called for each piece, some hundred words of state that hardly differ
 * from one to the next and one row of strips; the same few hundred are called again for each person. A leaf is read once
 * and kept as the state it leaves behind. Its content is looked at again at its first call in each frame. The state of
 * pieces that are not drawn waits (g_pend), and most of it is overwritten by what follows. */
typedef struct Leaf {
    struct Leaf *next;
    const uint32_t *w, *row;       /* the list; its PRIMs */
    uint32_t sum, words, seen, vofs, base, vt;
    uint32_t mask[8];              /* the commands it sets */
    uint32_t ops;                  /* where in g_lops */
    uint16_t nops, nrow, nv;
    uint8_t ok, has_base, has_v, clut, base_v;
    uint32_t base_at_v;
    Run *run; uint32_t run_gen;
} Leaf;
static Leaf g_leaf[NLEAF], *g_leafh[512];
static struct { const Leaf *l; uint32_t live[8]; } g_pend[4];
static uint32_t g_npend, g_leaf_calls, g_leaf_last;
#define BIT(m, c) ((m)[(c) >> 5] >> ((c) & 31) & 1)

/* The state that waits, in its order. */
static __attribute__((hot, noinline, optimize("O3"))) void pend_flush(void) {
    uint32_t dirty = 0;
    for (uint32_t i = 0; i < g_npend; i++) {
        const Leaf *l = g_pend[i].l;
        const uint32_t *o = g_lops + l->ops, *e = o + l->nops, *live = g_pend[i].live;
        for (; o < e; o++) {
            const uint32_t op = *o, c = op >> 24;
            if (ge.cmd[c] == op || !BIT(live, c)) continue;
            ge.cmd[c] = op;
            dirty |= g_dtab[c];
        }
        if (l->clut) {
            const uint32_t a = resolve(((ge.cmd[GE_CMD_CLUTADDRUPPER] & 0x0F0000) << 8) | (ge.cmd[GE_CMD_CLUTADDR] & 0xFFFFF0));
            if (a != g_clut_addr) { g_clut_addr = a; dirty |= D_TEX; }
        }
    }
    g_npend = 0;
    g_dirty |= dirty;
}
static inline void pend_add(const Leaf *l) {
    uint32_t k = 0;
    for (uint32_t i = 0; i < g_npend; i++) {  /* what this one sets as well need not be set before; a palette is only loaded by the last */
        uint32_t any = 0;
        for (int j = 0; j < 8; j++) any |= g_pend[i].live[j] &= ~l->mask[j];
        if (any || (g_pend[i].l->clut && !l->clut)) { if (k != i) g_pend[k] = g_pend[i]; k++; }
    }
    g_npend = k;
    if (g_npend == 4) pend_flush();
    g_pend[g_npend].l = l;
    memcpy(g_pend[g_npend].live, l->mask, 32);
    g_npend++;
}
/* A state command of the calling list, while something waits. */
static __attribute__((noinline)) void pend_over(uint32_t c) {
    if (c == GE_CMD_CLUTADDR || c == GE_CMD_CLUTADDRUPPER) { pend_flush(); return; }
    for (uint32_t i = 0; i < g_npend; i++) g_pend[i].live[c >> 5] &= ~(1u << (c & 31));
}
static void leaf_reset(void) { memset(g_leafh, 0, sizeof(g_leafh)); g_nleaf = g_nlops = 0; }
static void leaf_read(Leaf *l) {
    const uint32_t *w = l->w;
    static uint32_t val[256];
    uint32_t n = 0, base = 0, has_base = 0, nv = 0;
    l->ok = 0;
    memset(l->mask, 0, sizeof(l->mask));
    l->has_v = l->clut = l->base_v = l->has_base = 0; l->nrow = 0; l->row = NULL; l->run = NULL; l->nops = 0;
    for (;; n++) {
        if (n == 1023) { l->words = 1; return; }
        const uint32_t op = w[n], c = op >> 24;
        const int k = g_kind[c];
        l->words = n + 1;
        if (c == GE_CMD_RET) break;
        if (c == GE_CMD_PRIM) {
            if (l->nrow || !(op & 0xFFFF)) return;
            l->row = w + n;
            while (w[n] >> 24 == GE_CMD_PRIM) { const uint32_t t = w[n] >> 16 & 7; if (t < 3 || t > 5) { l->words = n + 1; return; } nv += w[n] & 0xFFFF; n++; if (n > 1000) { l->words = 1; return; } }
            l->nrow = (uint16_t)(w + n - l->row);
            n--;
            continue;
        }
        if (k == K_NOP) continue;
        if (l->nrow) return;  /* only the end may follow the row */
        if (c == GE_CMD_BASE) { base = op; has_base = 1; continue; }
        if (k == K_VADDR) { l->has_v = 1; l->vofs = op & 0xFFFFFF; l->base_at_v = base; l->base_v = (uint8_t)has_base; continue; }
        if (k == K_CLUT) { l->clut = 1; continue; }
        if (k != K_STATE) return;
        if (l->clut && (c == GE_CMD_CLUTADDR || c == GE_CMD_CLUTADDRUPPER)) return;
        val[c] = op;
        l->mask[c >> 5] |= 1u << (c & 31);
    }
    l->base = base; l->has_base = (uint8_t)has_base;
    if (l->nrow) {
        if (!l->has_v || !BIT(l->mask, GE_CMD_VERTEXTYPE) || nv < 3 || nv > RUN_COPY) return;
        l->vt = val[GE_CMD_VERTEXTYPE] & 0xFFFFFF;
        const VF *f = vformat(l->vt);
        if (l->vt & 0x801800u || !f->ok || f->pos != 2) return;
        l->nv = (uint16_t)nv;
    }
    if (g_nlops + 256 > NLOPS) return;
    l->ops = g_nlops;
    for (uint32_t c = 0; c < 256; c++) if (BIT(l->mask, c)) g_lops[g_nlops++] = val[c];
    l->nops = (uint16_t)(g_nlops - l->ops);
    l->ok = 1;
}
static __attribute__((hot, optimize("O3"))) Leaf *leaf_get(const uint32_t *w) {
    const uint32_t h = (uint32_t)w >> 4;
    Leaf **b = &g_leafh[(h ^ h >> 9) & 511], *l;
    for (l = *b; l && l->w != w; l = l->next) {}
    if (!l) {
        if (g_nleaf == NLEAF || !g_lops) return NULL;  /* emptied before the next frame */
        l = &g_leaf[g_nleaf++];
        memset(l, 0, sizeof(*l));
        l->w = w; l->next = *b; *b = l;
        leaf_read(l);
        l->sum = whole_sum(w, l->words * 4);
        l->seen = g_frame_no;
    } else if (l->seen != g_frame_no) {
        l->seen = g_frame_no;
        const uint32_t sum = whole_sum(w, l->words * 4);
        if (sum != l->sum) { leaf_read(l); l->sum = whole_sum(w, l->words * 4); }
    }
    return l->ok ? l : NULL;
}
/* 1: the call is done */
static __attribute__((hot, optimize("O3"))) int leaf_call(const uint32_t *w) {
    Leaf *l = leaf_get(w);
    if (!l) return 0;
    g_leaf_calls++;
    if (l->has_v) ge.vaddr = (ge.offset + (((l->base_v ? l->base_at_v : ge.cmd[GE_CMD_BASE]) & 0x0F0000) << 8 | l->vofs)) & 0x0FFFFFFFu;
    if (l->has_base) ge.cmd[GE_CMD_BASE] = l->base;
    pend_add(l);
    if (!l->nrow) return 1;
    const VF *f = vformat(l->vt);
    const uint32_t vaddr = ge.vaddr, nv = l->nv;
    if (row_out(l->row, l->nrow, vaddr, nv, f)) { ge.vaddr = vaddr + nv * f->stride; return 1; }
    pend_flush();
    if (l->run && l->run_gen == g_run_gen) {
        const Run *g = l->run;
        ge.vaddr = vaddr + nv * f->stride;
        if (!state_ready(f)) return 1;
        g_who = 1;
        const uint32_t v = row_vertices(vaddr, nv, f), ipa = g_idx_pa + g->g.idx * 2;
        if (v && g->g.nstrip) draw(v, ipa, g->g.nstrip, 1);
        if (v && g->g.ntri) draw(v, ipa + g->g.nstrip * 2u, g->g.ntri, 0);
        return 1;
    }
    g_run_last = NULL;
    if (!prim_run(l->row)) {
        for (uint32_t i = 0; i < l->nrow; i++) { ge.cmd[GE_CMD_PRIM] = 0; prim(l->row[i]); }
        return 1;
    }
    l->run = g_run_last; l->run_gen = g_run_gen;
    return 1;
}
#endif

#ifdef RT_PRX_LOADER
#include "rt_ge3ds_chars.h"
#endif
static __attribute__((optimize("O3"))) void run(uint32_t list, uint32_t stall) {
#ifdef RT_PRX_LOADER
#define PEND_FLUSH do { if (g_npend) pend_flush(); } while (0)
    g_npend = 0;
#else
#define PEND_FLUSH do {} while (0)
#endif
    struct { const uint32_t *p; uint32_t delta, off; } st[32];
    int sp = 0;
    uint32_t pc = list & 0x0FFFFFFFu;
    const uint32_t *p = (const uint32_t *)gp(pc);
    uint32_t delta = pc - (uint32_t)p;  /* guest address - where it is read */
    const uint32_t *stop = stall ? (const uint32_t *)gp(stall & 0x0FFFFFFFu) : NULL;
    ge.offset = 0;
    for (uint32_t steps = 0; steps < 4000000; steps++) {
        if (p == stop) { PEND_FLUSH; return; }
        const uint32_t op = *p++, c = op >> 24;
#ifdef RT_PRX_LOADER
        if (g_npend && (g_kind[c] == K_STATE || g_kind[c] == K_CLEAR)) pend_over(c);
#endif
        if (ge.cmd[c] == op) continue;  /* state that is set already, and NOP 0; other commands are not kept in ge.cmd */
        const uint32_t d = op & 0xFFFFFF;
        switch (g_kind[c]) {
        case K_STATE: ge.cmd[c] = op; g_dirty |= g_dtab[c]; break;
        case K_NOP: break;
        case K_CLEAR:
            if ((ge.cmd[c] ^ op) & 0x701) g_dirty |= D_BLEND | D_DEPTH | D_TARGET | D_TEV | D_ALPHA;
            ge.cmd[c] = op;
            break;
        case K_JUMP: pc = rel(d & 0xFFFFFC); p = (const uint32_t *)gp(pc); delta = pc - (uint32_t)p; break;
        case K_CALL: {
            pc = rel(d & 0xFFFFFC);
            const uint32_t *q = (const uint32_t *)gp(pc);
            if (q[0] >> 24 == GE_CMD_BONEMATRIXDATA && q[11] >> 24 == GE_CMD_BONEMATRIXDATA && q[12] >> 24 == GE_CMD_RET &&
                ge.bone_n % 12 == 0 && ge.bone_n < 96) {  /* one whole bone matrix */
#ifdef RT_PRX_LOADER
                g_bone_src[ge.bone_n / 12] = q;
                g_bone_dirty |= 1u << (ge.bone_n / 12);
#else
                if (!g_nodraw && cp < cp_end) { g_bone_val_ok[ge.bone_n / 12] = 0; bone_up(ge.bone_n / 12, q); }
#endif
                ge.bone_n += 12;
                break;
            }
#ifdef RT_PRX_LOADER
            if (!g_nodraw && leaf_call(q)) break;
            if (!g_nodraw) { T_BEGIN; const int k = char_call(q); T_END(3); if (k) break; }
#endif
            if (!g_nodraw && (q[0] >> 24 == GE_CMD_OFFSETADDR || q[0] >> 24 == GE_CMD_VERTEXTYPE)) {
                PEND_FLUSH;
                Geo *g = geo_get(q);
                if (g && g->kind) {
                    T_BEGIN; geo_draw(g); T_END(3);
                    ge.cmd[GE_CMD_VERTEXTYPE] = g->vt_end | (uint32_t)GE_CMD_VERTEXTYPE << 24;
                    ge.cmd[GE_CMD_BASE] = g->base_end | (uint32_t)GE_CMD_BASE << 24;
                    ge.vaddr = g->va_end;
                    break;
                }
            }
            if (g_kind[q[0] >> 24] == K_NOP) {
                /* 160 NOPs and RET, called some 50 times a frame (time for the PSP's caches) */
                static const uint32_t *nops;
                static uint32_t seen;
                if (q == nops && seen == g_frame_no) break;
                uint32_t n = 0;
                while (g_kind[q[n] >> 24] == K_NOP && n < 1024) n++;
                if (q[n] >> 24 == GE_CMD_RET) { nops = q; seen = g_frame_no; break; }
            }
            if (sp < 32) { st[sp].p = p; st[sp].delta = delta; st[sp].off = ge.offset; sp++; }
            p = q; delta = pc - (uint32_t)p;
            break;
        }
        case K_RET: if (sp > 0) { sp--; p = st[sp].p; delta = st[sp].delta; ge.offset = st[sp].off; } break;
        case K_END: PEND_FLUSH; return;
        case K_ORIGIN: ge.offset = (uint32_t)(p - 1) + delta; break;
        case K_OFFSET: ge.offset = d << 8; break;
        case K_VADDR: ge.vaddr = rel(d); break;
        case K_IADDR: ge.iaddr = rel(d); break;
        case K_PRIM: {
            if (g_nodraw) break;
            PEND_FLUSH;
            const uint32_t *q = d & 0xFFFF ? prim_run(p - 1) : p;
            if (q) p = q; else prim(op);
            break;
        }
        case K_CLUT: PEND_FLUSH; if (!g_nodraw) { g_clut_addr = resolve(((ge.cmd[GE_CMD_CLUTADDRUPPER] & 0x0F0000) << 8) | (ge.cmd[GE_CMD_CLUTADDR] & 0xFFFFF0)); g_dirty |= D_TEX; } break;
        case K_XFER: PEND_FLUSH; transfer(op); break;
        case K_MTXN:
            if (g_nodraw) break;
            if (c == GE_CMD_WORLDMATRIXNUMBER) ge.world_n = d & 0xF;
            else if (c == GE_CMD_VIEWMATRIXNUMBER) ge.view_n = d & 0xF;
            else if (c == GE_CMD_PROJMATRIXNUMBER) ge.proj_n = d & 0xF;
            else if (c == GE_CMD_TGENMATRIXNUMBER) ge.tgen_n = d & 0xF;
            else ge.bone_n = d & 0x7F;
            break;
        case K_MTX: if (!g_nodraw) p += matrix_words(p - 1) - 1; break;
        case K_MORPH: if (!g_nodraw) ge.morph[c - GE_CMD_MORPHWEIGHT0] = ge_float(op); break;
        }
    }
    printf("[ge3ds] la lista %08lX no termina\n", (unsigned long)list);
}

/* --- interface -------------------------------------------------------------------------------------- */
/* The second core. It belongs to the system, which lends part of its time to one thread of the program. Lists are
 * translated there while the game goes on; sceGeListSync waits for the end of it, as on the PSP. */
static struct { Thread th; LightEvent go, done; uint32_t list, stall; volatile int busy, sub; int nodraw, free; uint64_t waited, waited_all; uint32_t share; } J;
/* All lists are read: the game may go on, and send the next one, while this frame waits for the chip and the screen */
static void j_release(void) {
    if (!J.busy || J.free || !J.th) return;
    J.sub = 1;
    J.free = 1;
    __dmb();
    J.busy = 0;
    LightEvent_Signal(&J.done);
}

static void job(uint32_t list, uint32_t stall) {
    const uint64_t t0 = svcGetSystemTick();
    const int nodraw = g_nodraw;  /* (the game may set the next one's before this ends) */
    g_list = list;
#ifdef RT_PRX_LOADER
    /* On skipped 3D frames (after boot transfers), skip the entire display list walk (0.01 ms vs 28 ms)
     * so Core 2 stays 100% idle and frees all FCRAM memory bandwidth for Core 0. */
    if (nodraw && g_frame_no > 500) {
        chars_idle();
        S.ticks = svcGetSystemTick() - t0;
        const float gpu = S_last.gpu;
        S_last = S;
        S_last.gpu = gpu;
        memset(&S, 0, sizeof(S));
        return;
    }
#endif
    if (!nodraw) frame_open();
    run(list, stall);
    frame_submit();
    S.ticks = svcGetSystemTick() - t0 - S.wait;
    const float gpu = S_last.gpu;
    S_last = S;
    S_last.gpu = gpu;
    memcpy(g_why_last, g_why, sizeof(g_why)); memset(g_why, 0, sizeof(g_why)); g_who = 5;
    g_still_last = g_still_bytes; g_still_bytes = 0;
    g_fat_draws_last = g_fat_draws; g_fat_draws = 0;
#ifdef RT_PRX_LOADER
    g_leaf_last = g_leaf_calls; g_leaf_calls = 0;
    if (!nodraw && S_last.draws) { g_drawn.draws = S_last.draws; g_drawn.thr = S_last.thr; g_drawn.rows = g_ch_rows; g_drawn.ticks = S_last.ticks; }
    { static uint32_t made; const uint32_t n = g_ch_made; if (n != made) { made = n; g_drawn.ticks = 0; } }  /* (a frame that made a model says nothing) */
    g_ch_last[0] = g_ch_n; g_ch_last[1] = g_ch_draws; g_ch_last[2] = g_ch_rows; g_ch_n = g_ch_draws = g_ch_rows = 0;
#endif
    memcpy(g_cull_last, g_cull, sizeof(g_cull)); memset(g_cull, 0, sizeof(g_cull));
    if (g_timed) { memcpy(g_part_last, g_part, sizeof(g_part)); memset(g_part, 0, sizeof(g_part)); }
    g_timed = !(g_frame_no & 63);
    memset(&S, 0, sizeof(S));
}
static void worker(void *arg) {
    (void)arg;
    { extern void rt_3ds_catch(void); rt_3ds_catch(); }
    __asm__ volatile("vmsr fpscr, %0" : : "r"(0x03000000u));  /* as in main() */
    for (;;) {
        LightEvent_Wait(&J.go);
        J.free = 0;
        job(J.list, J.stall);
        __dmb();
        if (!J.free) { J.busy = 0; LightEvent_Signal(&J.done); }
        J.sub = 0;
    }
}
static void worker_start(void) {
    /* Leave ~22% of Core 1 (SYSCORE) for OS services (mcu/ptm/hid/ndsp) so low-battery LED/PMIC polling never stalls input or sync. */
    static const uint8_t share[] = { 80, 78, 75, 70, 60 };
    int32_t prio = 0x30;
    LightEvent_Init(&J.go, RESET_ONESHOT);
    LightEvent_Init(&J.done, RESET_ONESHOT);
    if (g_one_core) { printf("[ge3ds] nucleo 2: no se usa (--one-core)\n"); return; }
    Result res = -1;
    for (uint32_t i = 0; i < sizeof(share) && R_FAILED(res); i++) if (R_SUCCEEDED(res = APT_SetAppCpuTimeLimit(share[i]))) J.share = share[i];
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (J.share) J.th = threadCreate(worker, NULL, 32 << 10, prio - 1, 1, true);
    printf("[ge3ds] nucleo 2: %s (%lu%% del tiempo, %08lX)\n", J.th ? "traduce los graficos" : "no disponible", (unsigned long)J.share, (unsigned long)res);
}
void rt_ge3ds_sync(void) {
    if (!J.busy) return;
    const uint64_t t0 = svcGetSystemTick();
    while (J.busy) LightEvent_Wait(&J.done);
    const uint64_t d = svcGetSystemTick() - t0;
    J.waited += d; J.waited_all += d;
}
/* also until the last frame has gone to the chip */
static void sync_all(void) { rt_ge3ds_sync(); while (J.sub) svcSleepThread(200000); }
int rt_ge3ds_busy(void) { return J.busy; }
void rt_ge3ds_idle(void) { sync_all(); gpu_idle(); }
float rt_ge3ds_waited_ms(void) {  /* the game's wait for the translation, per picture (one call a picture), smoothed */
    static float avg;
    const float d = (float)J.waited_all / 268112.0f;
    J.waited_all = 0;
    return avg += ((d > 60.0f ? 60.0f : d) - avg) * 0.15f;
}
C3D_RenderTarget *rt_ge3ds_target(void) { return g_rt; }
void rt_ge3ds_leave_linear(uint32_t bytes) {
    if (linearSpaceFree() > bytes) linearAlloc(linearSpaceFree() - bytes);
    printf("[ge3ds] prueba: lineal libre %lu KB\n", (unsigned long)linearSpaceFree() / 1024);
}
int rt_ge3ds_make_room(uint32_t bytes) {  /* one free piece of linear memory of this size, at the cost of cached textures */
    void *p;
    rt_ge3ds_idle();
    stage_free();
#ifdef RT_PRX_LOADER
    while (models_evict(0)) {}
#endif
    for (int i = 0; i < NTEX; i++) if (g_tex[i].vram) tex_free(&g_tex[i]);  /* (its pictures need VRAM) */
    while (!(p = linearMemAlign(bytes, 0x1000))) {
        Tex *o = NULL;
        for (int i = 0; i < NTEX; i++) if (g_tex[i].used && (!o || g_tex[i].seen < o->seen)) o = &g_tex[i];
        if (!o) return 0;
        tex_free(o);
    }
    linearFree(p);
    return 1;
}
void rt_ge3ds_restore(void) {  /* after the movie player: citro3d must not keep anything of it */
    rt_ge3ds_idle();
    C3D_BindProgram(&g_prog);
    C3D_SetFrameBuf(&g_rt->frameBuf);
    C3D_TexBind(0, NULL);
}
/* HOME menu and closed lid: nothing may be under way when the system takes the chip */
static void apt_event(APT_HookType type, void *arg) {
    (void)arg;
    extern volatile int rt_home_step;
    if (type == APTHOOK_ONSUSPEND) rt_home_step = 1;
    if (type == APTHOOK_ONSUSPEND || type == APTHOOK_ONSLEEP) { sync_all(); gpu_idle(); }
    { extern void rt_ui_panel_system(int taken); rt_ui_panel_system(type == APTHOOK_ONSUSPEND || type == APTHOOK_ONSLEEP || type == APTHOOK_ONEXIT); }
    if (type == APTHOOK_ONSUSPEND) rt_home_step = 2;
    if (type <= APTHOOK_ONWAKEUP) printf("[ge3ds] sistema: %s\n", type == APTHOOK_ONSUSPEND ? "al menu HOME" : type == APTHOOK_ONRESTORE ? "vuelta del menu" : type == APTHOOK_ONSLEEP ? "tapa cerrada" : "tapa abierta");
}

int rt_ge3ds_init(void) {
    init_tables();
    init_kinds();
#ifdef RT_PRX_LOADER
    char_init();
#endif
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++)
        g_morton[y][x] = (uint8_t)((x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3);
    map_pages();
    if (!C3D_Init(C3DBUF_SIZE)) return 0;
    gspSetEventCallback(GSPGPU_EVENT_VBlank0, on_vblank, NULL, false);  /* (citro3d only counts them, which nothing here uses) */
    aptHook(&g_hook, apt_event, NULL);  /* (called before citro3d's hook) */
    g_rt = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    if (!g_rt) return 0;
    C3D_RenderTargetSetOutput(g_rt, GFX_TOP, GFX_LEFT, GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                              GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    if (C3D_TexInitVRAM(&g_lo_tex, 256, 512, GPU_RGBA8)) g_lo = C3D_RenderTargetCreateFromTex(&g_lo_tex, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH24_STENCIL8);
    if (!g_lo) printf("[ge3ds] sin memoria para la resolucion variable\n");
    g_dvlb = DVLB_ParseFile((u32 *)rt_ge3ds_shbin, rt_ge3ds_shbin_size);
    shaderProgramInit(&g_prog);
    shaderProgramSetVsh(&g_prog, &g_dvlb->DVLE[0]);
    shaderInstance_s *vs = g_prog.vertexShader;
#define U(n) u_##n = shaderInstanceGetUniformLocation(vs, #n)
    U(mvp); U(fogrow); U(tcx); U(k0); U(envu); U(lpos); U(lcol); U(latt); U(bone);
#undef U
    static const char *const bn[B_COUNT] = { "b_skin", "b_w2", "b_w3", "b_w4", "b_w5", "b_w6", "b_w7", "b_w8", "b_tc16", "b_4444", "b_lit", "b_point", "b_env", "b_vdif", "b_pal" };
    for (int i = 0; i < B_COUNT; i++) g_bool[i] = 1u << (shaderInstanceGetUniformLocation(vs, bn[i]) - 0x68);
    g_geos = malloc(NGEO * sizeof(Geo));
    g_groups = malloc(NGROUP * sizeof(Group));
    g_bones = malloc(NBONE * 4);
    g_idx = linearAlloc(IDX_COUNT * 2);
    g_runs = malloc(NRUN * sizeof(Run));
    for (int i = 0; i < 2; i++) { g_dyn[i] = linearAlloc(DYN_SIZE); g_cmd[i] = linearMemAlign(CMDBUF_SIZE, 16); }
    g_zero = linearAlloc(36);
#ifdef RT_PRX_LOADER
    g_pool = linearMemAlign(POOL_SIZE, 32);
    g_lops = malloc(NLOPS * 4);
#endif
    g_stretch_v = linearAlloc(2 * 4 * 24);
    g_seq = linearAlloc(8192 * 2);
    g_quads = linearAlloc(NQUADS * 18);
    uint16_t *white = linearAlloc(128);
    uint8_t *ramp = linearAlloc(64 * 8);
    if (!g_geos || !g_groups || !g_bones || !g_idx || !g_runs || !g_dyn[0] || !g_dyn[1] || !g_cmd[0] || !g_cmd[1] || !g_zero || !g_seq || !g_quads || !white || !ramp) {
        printf("[ge3ds] falta memoria\n");
        return 0;
    }
    for (int i = 0; i < 8192; i++) g_seq[i] = (uint16_t)i;
    for (int i = 0; i < NQUADS; i++) {
        static const uint8_t c[6] = { 0, 1, 2, 2, 1, 3 };
        for (int k = 0; k < 6; k++) g_quads[i * 6 + k] = (uint16_t)(i * 4 + c[k]);
        if (!(i & 1)) for (int k = 0; k < 6; k++) g_quads[NQUADS * 6 + i * 3 + k] = (uint16_t)(i * 4 + c[k]);  /* every second one */
    }
    for (int i = 0; i < 64; i++) white[i] = 0xFFFF;
    memset(g_zero, 0, 36);
    memset(g_cmd[0], 0, CMDBUF_SIZE); memset(g_cmd[1], 0, CMDBUF_SIZE);
    for (int t = 0; t < 8; t++) for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) ramp[t * 64 + g_morton[y][x]] = (uint8_t)((t * 8 + x) * 255 / 63);
    g_white_pa = osConvertVirtToPhys(white);
    g_ramp_pa = osConvertVirtToPhys(ramp);
    g_dyn_pa[0] = osConvertVirtToPhys(g_dyn[0]);
    g_dyn_pa[1] = osConvertVirtToPhys(g_dyn[1]);
    g_seq_pa = osConvertVirtToPhys(g_seq);
    g_idx_pa = osConvertVirtToPhys(g_idx);
    g_quads_pa = osConvertVirtToPhys(g_quads);
    GSPGPU_FlushDataCache(white, 128); GSPGPU_FlushDataCache(g_zero, 36); GSPGPU_FlushDataCache(ramp, 512); GSPGPU_FlushDataCache(g_seq, 8192 * 2); GSPGPU_FlushDataCache(g_quads, NQUADS * 18);
    printf("[ge3ds] listo: lineal libre %lu KB, VRAM libre %lu KB\n", (unsigned long)linearSpaceFree() / 1024, (unsigned long)vramSpaceFree() / 1024);
    worker_start();
    return 1;
}

void rt_ge_run(uint32_t list, uint32_t stall) {
    static int first3d_logged;
    rt_ge3ds_sync();
    if (!first3d_logged && (S_last.draws > 20 || g_ngeo > 0)) {
        extern void rt_watch_mark(const char *phase);
        extern void rt_log_flush_now(void);
        first3d_logged = 1;
        rt_watch_mark("first_3d_frame");
        printf("[trace] primer cuadro 3D: list %08X draws %lu tris %lu geo %lu libre %u KB max %u KB\n",
               list, (unsigned long)S_last.draws, (unsigned long)S_last.tris, (unsigned long)g_ngeo,
               (unsigned)(k_total_free() / 1024), (unsigned)(k_max_free() / 1024));
        rt_log_flush_now();
    }
    g_nodraw = rt_ge_skip_draw;
    if (!J.th) { job(list, stall); return; }
    J.list = list; J.stall = stall;
    J.busy = 1;
    __dmb();
    LightEvent_Signal(&J.go);
}

/* The displayed buffers become known here; the picture itself went to the chip at the end of its list. */
void rt_ge3ds_show(uint32_t addr) {
    if (!addr) return;
    const uint32_t a = addr & 0x1FFFF0;
    for (int i = 0; i < g_nmain; i++) if (g_main[i] == a) return;
    rt_ge3ds_sync();
    if (g_nmain == 4) g_nmain = 0;
    g_main[g_nmain++] = a;
    g_dirty |= D_TARGET;
}
void rt_ge3ds_status(char *s, size_t n) {
    static uint32_t seen;
    const uint32_t frames = g_frame_no - seen ? g_frame_no - seen : 1;
    snprintf(s, n, "traducir %.1f ms, juego espera a la traduccion %.1f, espera al chip %.1f, chip %.1f ms, %lu dibujos, %lu indices, %lu KB comandos, %lu KB vertices, texturas %lu KB (%lu VRAM, %lu fuera), omitidos %lu, geo %lu/%lu/%lu nuevas %lu, arreglados %lu, ancho %d, recorte %d, motivos %lu %lu %lu, reflejos %lu, mezclas %lu, por cuadro: efectos %lu, filas %lu, filas largas %lu, escenario %lu, sueltos %lu, otros %lu, sin sitio %lu KB, quietos %lu KB, de un cuadro: vertices %.1f, estado %.1f (texturas %.1f), objetos %.1f ms, grupos %lu, fuera %lu, minimos %lu, personajes %lu (%lu KB, %lu dibujos)",
             (double)S_last.ticks / 268111.856, (double)J.waited / 268111.856 / frames, (double)S_last.wait / 268111.856, (double)S_last.gpu, (unsigned long)S_last.draws, (unsigned long)S_last.tris, (unsigned long)S_last.cmdbytes / 1024,
             (unsigned long)S_last.dynbytes / 1024, (unsigned long)g_texbytes / 1024, (unsigned long)g_vrambytes / 1024, (unsigned long)g_vram_out, (unsigned long)S_last.skipped, (unsigned long)g_ngeo, (unsigned long)g_ngroup, (unsigned long)g_nrun,
             (unsigned long)S_last.geo_new, (unsigned long)S_last.bad, g_w, g_detail,
             (unsigned long)S_last.why[1], (unsigned long)S_last.why[2], (unsigned long)S_last.why[3], (unsigned long)S_last.why[4], (unsigned long)S_last.why[5],
             (unsigned long)g_why_last[0] / 1024, (unsigned long)g_why_last[1] / 1024, (unsigned long)g_why_last[2] / 1024, (unsigned long)g_why_last[3] / 1024, (unsigned long)g_why_last[4] / 1024, (unsigned long)g_why_last[5] / 1024, (unsigned long)g_why_last[6] / 1024, (unsigned long)g_still_last / 1024,
             (double)g_part_last[0] / 268112, (double)g_part_last[1] / 268112, (double)g_part_last[2] / 268112, (double)g_part_last[3] / 268112,
             (unsigned long)g_cull_last[0], (unsigned long)g_cull_last[1], (unsigned long)g_cull_last[2],
             (unsigned long)g_fat_n, (unsigned long)g_fat_bytes / 1024, (unsigned long)g_fat_draws_last);
    seen = g_frame_no;
    J.waited = 0;
#ifndef RT_PRX_LOADER
    { const size_t l = strlen(s); snprintf(s + l, n - l, ", cada %d de la pantalla: %lu esperan, %lu desiguales", rt_ge3ds_flip, (unsigned long)g_paced, (unsigned long)g_uneven); g_paced = g_uneven = 0; }
#endif
#ifdef RT_PRX_LOADER
    { const size_t l = strlen(s); snprintf(s + l, n - l, ", guardados %lu KB, vaciados %lu, piezas menores de %.1f, bloques %lu (%lu), personajes %lu en %lu dibujos (%lu filas)", (unsigned long)g_pool_n / 1024, (unsigned long)g_pool_resets, (double)g_lod, (unsigned long)g_leaf_last, (unsigned long)g_nleaf, (unsigned long)g_ch_last[0], (unsigned long)g_ch_last[1], (unsigned long)g_ch_last[2]); }
    { const size_t l = strlen(s); snprintf(s + l, n - l, ", modelos %lu hechos, %lu no, lineal libre %lu KB, cada %d de la pantalla: %lu esperan, %lu desiguales", (unsigned long)g_ch_made, (unsigned long)g_ch_failed, (unsigned long)linearSpaceFree() / 1024, rt_ge3ds_flip, (unsigned long)g_paced, (unsigned long)g_uneven); g_paced = g_uneven = 0; }
#endif
}

void rt_ge3ds_hud_info(int *width, int *detail, float *gpu_ms, float *tr_ms, uint32_t *draws, uint32_t *vram_kb) {
    if (width) *width = g_w;
    if (detail) *detail = g_detail;
    if (gpu_ms) *gpu_ms = S_last.gpu;
    if (tr_ms) *tr_ms = (float)((double)S_last.ticks / 268111.856);
    if (draws) *draws = S_last.draws;
    if (vram_kb) *vram_kb = g_vrambytes / 1024;
}

void rt_ge_report(void) { char s[1400]; rt_ge3ds_status(s, sizeof(s)); printf("[ge3ds] %s\n", s); }
void rt_ge_set_renderer(int soft, int gpu) { (void)soft; (void)gpu; }
void ge_memory_changed(void) {}
void rt_ge_cpu_wrote(uint32_t addr, uint32_t pitch, int w, int h, int bpp) { (void)addr; (void)pitch; (void)w; (void)h; (void)bpp; }

/* --ge-replay FILE FRAMES: draws a list recorded on the PC (RT_GE_DUMP) and saves the picture */
int rt_ge3ds_replay(const char *path, int frames) {
    FILE *f = fopen(path, "rb");
    uint32_t h[8];
    if (!f || fread(h, 4, 8, f) != 8 || h[0] != 0x504D4447 || h[4] != sizeof(ge) || h[5] != RT_ARENA_SIZE) { printf("[replay] no se puede leer %s\n", path); return 0; }
    static Ge ge0;
    fread(&ge0, 1, sizeof(ge0), f);
    for (uint32_t i = 0; i < RT_ARENA_SIZE; i += 1u << 20) fread(rt_mem + i, 1, RT_ARENA_SIZE - i < 1u << 20 ? RT_ARENA_SIZE - i : 1u << 20, f);
    fclose(f);
    gfxSetDoubleBuffering(GFX_TOP, false);
    rt_ge3ds_show(0x04000000); rt_ge3ds_show(0x0408C000);
    char s[1400];
    for (int i = 0; i < frames; i++) {
        ge = ge0;
        for (int k = 0; k < 256; k++) if (g_kind[k] != K_STATE && g_kind[k] != K_CLEAR) ge.cmd[k] = 0;  /* as run() leaves them */
        g_dirty = D_ALL;
        rt_ge_run(h[2], h[3]);
        sync_all();
        if (i < 3 || i == frames - 1) { rt_ge3ds_status(s, sizeof(s)); printf("[replay] %d: %s\n", i, s); }
    }
    rt_ge3ds_shot(RT_SD_DIR "/shot.ppm");
    return 1;
}
void rt_ge3ds_shot(const char *path) {
    sync_all();
    gpu_idle();
    for (int i = 0; i < 4; i++) gspWaitForVBlank();
    const u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    GSPGPU_InvalidateDataCache(fb, 400 * 240 * 3);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6 400 240 255\n");
    static u8 row[1200];
    for (int y = 0; y < 240; y++) {
        for (int x = 0; x < 400; x++) { const u8 *p = fb + (x * 240 + 239 - y) * 3; row[x * 3] = p[2]; row[x * 3 + 1] = p[1]; row[x * 3 + 2] = p[0]; }
        fwrite(row, 1, sizeof(row), f);
    }
    fclose(f);
}
#endif
