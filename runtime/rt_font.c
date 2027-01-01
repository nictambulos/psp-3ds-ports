/* Minimal sceLibFont HLE using a compact embedded 4-bit anti-aliased Latin-1 atlas.
 * Follows PPSSPP's Core/HLE/sceFont.cpp struct layouts for FontInfo, CharInfo, and GlyphImage. */
#include <string.h>
#ifdef __3DS__
#include <3ds.h>
#endif

#include "rt_font_data.h"
#include "rt_kernel.h"

static uint16_t g_alt_char = '?';
volatile uint32_t rt_font_dirty_gen = 1;
volatile uint32_t rt_font_buf_lo = 0xFFFFFFFFu, rt_font_buf_hi = 0;
volatile uint32_t rt_font_addrs[8];

static void font_register_addr(uint32_t a) {
    a &= 0x1FFFFFFFu;
    if (a < 0x04000000u || a >= 0x0A000000u) return;
    for (int i = 0; i < 8; i++) if (rt_font_addrs[i] == a) return;
    for (int i = 0; i < 8; i++) if (!rt_font_addrs[i]) { rt_font_addrs[i] = a; return; }
    rt_font_addrs[7] = a;
}

static const RtGlyph *glyph_for(uint32_t code) {
    if (code >= 0x20 && code <= 0xFF) return &rt_font_glyphs[code - 0x20];
    if (code == 0x2019 || code == 0x2018) return &rt_font_glyphs['\'' - 0x20];
    if (code == 0x201C || code == 0x201D) return &rt_font_glyphs['"' - 0x20];
    if (code == 0x2013 || code == 0x2014) return &rt_font_glyphs['-' - 0x20];
    if (code == 0x2026) return &rt_font_glyphs['.' - 0x20];
    if (g_alt_char >= 0x20 && g_alt_char <= 0xFF) return &rt_font_glyphs[g_alt_char - 0x20];
    return &rt_font_glyphs['?' - 0x20];
}

static void write_f32(uint32_t addr, float v) {
    uint32_t u;
    memcpy(&u, &v, 4);
    rt_w32(addr, u);
}

static void hle_FontNewLib(RtCtx *c) {
    if (A1) rt_w32(A1, 0);
    RET(1);
}
static void hle_FontDoneLib(RtCtx *c) { RET(0); }
static void hle_FontSetAltCharacterCode(RtCtx *c) { g_alt_char = (uint16_t)A1; RET(0); }
static void hle_FontFindOptimumFont(RtCtx *c) { if (A2) rt_w32(A2, 0); RET(0); }
static void hle_FontOpen(RtCtx *c) { if (A3) rt_w32(A3, 0); RET(1); }
static void hle_FontClose(RtCtx *c) { RET(0); }

static void hle_FontGetFontInfo(RtCtx *c) {
    if (!A1) RET(0x80460002u);
    uint32_t p = A1;
    memset(rt_ptr(p), 0, 148);
    /* Fixed-point 26.6 metrics */
    rt_w32(p + 0, (uint32_t)RT_FONT_MAX_W << 6);    /* maxGlyphWidthI */
    rt_w32(p + 4, (uint32_t)RT_FONT_HEIGHT << 6);   /* maxGlyphHeightI */
    rt_w32(p + 8, (uint32_t)RT_FONT_ASCENT << 6);   /* maxGlyphAscenderI */
    rt_w32(p + 12, (uint32_t)(-(int32_t)RT_FONT_DESCENT) << 6); /* maxGlyphDescenderI */
    rt_w32(p + 16, 0);                              /* maxGlyphLeftXI */
    rt_w32(p + 20, (uint32_t)RT_FONT_ASCENT << 6);  /* maxGlyphBaseYI */
    rt_w32(p + 24, 0);                              /* minGlyphCenterXI */
    rt_w32(p + 28, (uint32_t)RT_FONT_ASCENT << 6);  /* maxGlyphTopYI */
    rt_w32(p + 32, (uint32_t)RT_FONT_MAX_W << 6);   /* maxGlyphAdvanceXI */
    rt_w32(p + 36, (uint32_t)RT_FONT_HEIGHT << 6);  /* maxGlyphAdvanceYI */
    /* Float metrics */
    write_f32(p + 40, (float)RT_FONT_MAX_W);
    write_f32(p + 44, (float)RT_FONT_HEIGHT);
    write_f32(p + 48, (float)RT_FONT_ASCENT);
    write_f32(p + 52, -(float)RT_FONT_DESCENT);
    write_f32(p + 56, 0.0f);
    write_f32(p + 60, (float)RT_FONT_ASCENT);
    write_f32(p + 64, 0.0f);
    write_f32(p + 68, (float)RT_FONT_ASCENT);
    write_f32(p + 72, (float)RT_FONT_MAX_W);
    write_f32(p + 76, (float)RT_FONT_HEIGHT);
    /* Integer summary */
    rt_w16(p + 80, RT_FONT_MAX_W);
    rt_w16(p + 82, RT_FONT_HEIGHT);
    rt_w32(p + 84, 224);
    rt_w32(p + 88, 0);
    RET(0);
}

static void hle_FontGetCharInfo(RtCtx *c) {
    if (!A2) RET(0x80460002u);
    const RtGlyph *g = glyph_for(A1);
#if defined(RT_PRX_LOADER) && !defined(__3DS__)
    { static int ns; if (ns < 150) { ns++; printf("[fontdiag] char %u (%c) w=%u h=%u left=%d top=%d adv=%u\n", A1, A1 >= 32 && A1 < 127 ? (int)A1 : '?', g->w, g->h, (int)g->left, (int)g->top, g->adv); } }
#endif
    uint32_t p = A2;
    memset(rt_ptr(p), 0, 60);
    rt_w32(p + 0, g->w);                            /* bitmapWidth */
    rt_w32(p + 4, g->h);                            /* bitmapHeight */
    rt_w32(p + 8, (uint32_t)(int32_t)g->left);      /* bitmapLeft */
    rt_w32(p + 12, (uint32_t)(int32_t)g->top);      /* bitmapTop */
    rt_w32(p + 16, (uint32_t)g->w << 6);            /* sfp26Width */
    rt_w32(p + 20, (uint32_t)g->h << 6);            /* sfp26Height */
    rt_w32(p + 24, (uint32_t)RT_FONT_ASCENT << 6);  /* sfp26Ascender */
    rt_w32(p + 28, (uint32_t)(-(int32_t)RT_FONT_DESCENT) << 6); /* sfp26Descender */
    rt_w32(p + 32, (uint32_t)(int32_t)g->left << 6);/* sfp26BearingHX */
    rt_w32(p + 36, (uint32_t)(int32_t)g->top << 6); /* sfp26BearingHY */
    rt_w32(p + 40, 0);                              /* sfp26BearingVX */
    rt_w32(p + 44, 0);                              /* sfp26BearingVY */
    rt_w32(p + 48, (uint32_t)g->adv << 6);          /* sfp26AdvanceH */
    rt_w32(p + 52, (uint32_t)RT_FONT_HEIGHT << 6);  /* sfp26AdvanceV */
    RET(0);
}

static void draw_glyph(uint32_t code, uint32_t gi_ptr, int use_clip, int cx, int cy, int cw, int ch) {
    if (!gi_ptr) return;
    const RtGlyph *g = glyph_for(code);
    uint32_t fmt = rt_r32(gi_ptr + 0);
    int32_t x_pos = (int32_t)rt_r32(gi_ptr + 4) >> 6;
    int32_t y_pos = (int32_t)rt_r32(gi_ptr + 8) >> 6;
    int bw = (int)rt_r16(gi_ptr + 12);
    int bh = (int)rt_r16(gi_ptr + 14);
    int bpl = (int)rt_r16(gi_ptr + 16);
    uint32_t buf_addr = rt_r32(gi_ptr + 20);
#if defined(RT_PRX_LOADER) && !defined(__3DS__)
    { static int ns; if (ns < 60) { ns++; printf("[fontdiag] glyph '%c' fmt=%lu x=%d y=%d bw=%d bh=%d bpl=%d buf=%08x\n", code >= 32 && code < 127 ? (int)code : '?', (unsigned long)fmt, x_pos, y_pos, bw, bh, bpl, buf_addr); } }
#endif
    if (!buf_addr || !g->w || !g->h || bw <= 0 || bh <= 0) return;
    uint32_t buf_phys = buf_addr & 0x1FFFFFFFu;
    uint32_t buf_end = buf_phys + (uint32_t)bpl * (uint32_t)bh;
    if (buf_phys < rt_font_buf_lo) rt_font_buf_lo = buf_phys;
    if (buf_end > rt_font_buf_hi) rt_font_buf_hi = buf_end;
    font_register_addr(buf_phys);
    if (!use_clip) {
        /* Peace Walker (code_040.c) passes gi_ptr = FontMgr + 0x18C and CPU-swizzles the glyph
         * into the main 512-wide 4bpp font atlas stored at *(uint32_t *)(FontMgr + 4536) = gi_ptr + 4140. */
        uint32_t gi_phys = gi_ptr & 0x1FFFFFFFu;
        if (gi_phys >= 0x08400000u && gi_phys + 4144u < 0x0A000000u) {
            uint32_t atlas = rt_r32(gi_phys + 4140u);
            if ((atlas & 0x1FFFFFFFu) >= 0x04000000u && (atlas & 0x1FFFFFFFu) < 0x0A000000u)
                font_register_addr(atlas);
        }
    }

    uint8_t *dst = rt_ptr(buf_addr);
    int src_bpl = (g->w + 1) / 2;
    int x_min = use_clip ? (cx > 0 ? cx : 0) : 0;
    int y_min = use_clip ? (cy > 0 ? cy : 0) : 0;
    int x_max = use_clip ? ((cx + cw < bw) ? cx + cw : bw) : bw;
    int y_max = use_clip ? ((cy + ch < bh) ? cy + ch : bh) : bh;

    for (int gy = 0; gy < g->h; gy++) {
        int dy = y_pos + gy;
        if (dy < y_min || dy >= y_max) continue;
        const uint8_t *srow = rt_font_pixels + g->off + gy * src_bpl;
        uint8_t *drow = dst + dy * bpl;
        for (int gx = 0; gx < g->w; gx++) {
            int dx = x_pos + gx;
            if (dx < x_min || dx >= x_max) continue;
            uint8_t a4 = (srow[gx >> 1] >> ((gx & 1) * 4)) & 0xFu;
            if (!a4) continue;
            uint8_t a8 = (uint8_t)(a4 * 17u);
            switch (fmt) {
            case 0: { /* 4bpp low nibble first */
                uint8_t *b = &drow[dx >> 1];
                if (dx & 1) *b = (uint8_t)((*b & 0x0Fu) | (a4 << 4));
                else *b = (uint8_t)((*b & 0xF0u) | a4);
                break;
            }
            case 1: { /* 4bpp high nibble first */
                uint8_t *b = &drow[dx >> 1];
                if (dx & 1) *b = (uint8_t)((*b & 0xF0u) | a4);
                else *b = (uint8_t)((*b & 0x0Fu) | (a4 << 4));
                break;
            }
            case 2: /* 8bpp */
                drow[dx] = a8;
                break;
            case 3: /* 24bpp */
                drow[dx * 3 + 0] = drow[dx * 3 + 1] = drow[dx * 3 + 2] = a8;
                break;
            case 4: /* 32bpp */
                drow[dx * 4 + 0] = drow[dx * 4 + 1] = drow[dx * 4 + 2] = 0xFF;
                drow[dx * 4 + 3] = a8;
                break;
            default:
                break;
            }
        }
    }
#ifdef __3DS__
    __dmb();
#endif
    rt_font_dirty_gen++;
}

static void hle_FontGetCharGlyphImage(RtCtx *c) {
    draw_glyph(A1, A2, 0, 0, 0, 0, 0);
    RET(0);
}
static void hle_FontGetCharGlyphImage_Clip(RtCtx *c) {
    draw_glyph(A1, A2, 1, (int32_t)A3, (int32_t)T0, (int32_t)T1, (int32_t)T2);
    RET(0);
}

const HleEntry rt_hle_font[] = {
    {"sceFontNewLib", hle_FontNewLib},
    {"sceFontDoneLib", hle_FontDoneLib},
    {"sceFontSetAltCharacterCode", hle_FontSetAltCharacterCode},
    {"sceFontFindOptimumFont", hle_FontFindOptimumFont},
    {"sceFontOpen", hle_FontOpen},
    {"sceFontClose", hle_FontClose},
    {"sceFontGetFontInfo", hle_FontGetFontInfo},
    {"sceFontGetCharInfo", hle_FontGetCharInfo},
    {"sceFontGetCharGlyphImage", hle_FontGetCharGlyphImage},
    {"sceFontGetCharGlyphImage_Clip", hle_FontGetCharGlyphImage_Clip},
    {NULL, NULL},
};
