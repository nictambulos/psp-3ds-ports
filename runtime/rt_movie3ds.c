/* Plays the game's movies on the 3DS, converted beforehand (tools/movie3ds, format in gmv.h). The game stands still
 * meanwhile: the movie runs from sceMpegQueryStreamOffset, and to the game its own stream ends at once.
 *  - A thread reads the file ahead (the card now and then stops for a moment).
 *  - Every picture is put together from the one before and new ETC1 blocks.
 *  - Subtitles (tools/movie3ds/subs.py) are ready-made bitmaps, read from their own file when they are due.
 *  - Sound (IMA ADPCM) is decoded some pictures ahead and played by the DSP; the pictures follow the clock. */
#ifdef RT_GE3DS
#include <3ds.h>
#include <citro3d.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../tools/movie3ds/gmv.h"
#include "rt_sd.h"
#include "rt_ge3ds.h"
#include "rt_movie3ds.h"

#define RING (1u << 20)
#define CHUNK (32u << 10)
#define NWAVE 16
#define TW 512  /* textures */
#define TH 256

/* --- reading ahead --- */
static struct {
    FILE *f, *f2;               /* the movie; a movie may go on in a second file (.gm2) */
    uint8_t *p;
    volatile uint32_t in, out;  /* bytes put in and taken out so far */
    volatile int end, stop;
    uint32_t (*seg)[2], nseg, seg_at;  /* the movie lies in the game image, in these pieces (offset, bytes) */
    LightEvent room, data;
    Thread th;
} R;
static void reader(void *arg) {
    (void)arg;
    while (!R.stop && !R.end) {
        if (R.in - R.out > RING - CHUNK) { LightEvent_Wait(&R.room); continue; }
        uint32_t want = CHUNK;
        if (R.nseg) {
            if (R.seg_at == R.seg[0][1]) {
                if (--R.nseg) { R.seg++; R.seg_at = 0; fseek(R.f, (long)R.seg[0][0], SEEK_SET); continue; }
                R.end = 1; LightEvent_Signal(&R.data); return;
            }
            if (R.seg[0][1] - R.seg_at < want) want = R.seg[0][1] - R.seg_at;
        }
        uint32_t n = (uint32_t)fread(R.p + (R.in & (RING - 1)), 1, want, R.f);
        R.seg_at += n;
        if (!n && R.f2) { fclose(R.f); R.f = R.f2; R.f2 = NULL; continue; }  /* (the first one ends after a whole chunk) */
        __dmb();
        R.in += n;
        if (n != CHUNK) R.end = 1;
        LightEvent_Signal(&R.data);
    }
}
static int have(uint32_t at, uint32_t n) { return (int32_t)(R.in - at) >= (int32_t)n; }
/* waits until n bytes from position at on are there; 0: the file ends before */
static int need(uint32_t at, uint32_t n) {
    while (!have(at, n)) { if (R.end) { __dmb(); return have(at, n); } LightEvent_Wait(&R.data); }
    return 1;
}
static void get(uint32_t at, void *dst, uint32_t n) {
    const uint32_t a = at & (RING - 1), k = n < RING - a ? n : RING - a;
    memcpy(dst, R.p + a, k);
    if (n > k) memcpy((uint8_t *)dst + k, R.p, n - k);
}

/* --- sound --- */
static struct { int on, track, next; uint32_t at, picture; ndspWaveBuf buf[NWAVE]; int16_t *pcm; uint8_t *in; uint32_t per; } A;
static const int16_t ima_step[89] = { 7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371,
    408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
static const int8_t ima_adj[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
static void ima_decode(const uint8_t *s, int shift, int16_t *o, uint32_t n) {  /* one side */
    const uint8_t *h = s + (shift ? 4 : 0);
    int p = (int16_t)(h[0] | h[1] << 8), i = h[2] > 88 ? 88 : h[2];
    s += 8;
    for (uint32_t k = 0; k < n; k++) {
        const int c = s[k] >> shift & 15, st = ima_step[i];
        int e = st >> 3;
        if (c & 4) e += st;
        if (c & 2) e += st >> 1;
        if (c & 1) e += st >> 2;
        p += c & 8 ? -e : e;
        p = p < -32768 ? -32768 : p > 32767 ? 32767 : p;
        i += ima_adj[c & 7];
        i = i < 0 ? 0 : i > 88 ? 88 : i;
        o[k * 2] = (int16_t)p;
    }
}
/* queues the sound of the pictures to come as far as there is room and data */
static void sound(uint32_t pictures) {
    while (A.on && A.picture < pictures) {
        ndspWaveBuf *b = &A.buf[A.next];
        GmvPacket h;
        if (b->status == NDSP_WBUF_QUEUED || b->status == NDSP_WBUF_PLAYING || !have(A.at, sizeof(h))) return;
        get(A.at, &h, sizeof(h));
        if (!have(A.at, h.bytes)) return;
        const uint32_t n = h.samples < A.per ? h.samples : A.per;
        get(A.at + sizeof(h) + (h.full * 4u + h.quarter) * 8u + h.nmodes + h.nparams + (uint32_t)A.track * (8u + h.samples), A.in, 8 + n);
        int16_t *o = A.pcm + (uint32_t)A.next * A.per * 2;
        ima_decode(A.in, 0, o, n);
        ima_decode(A.in, 4, o + 1, n);
        DSP_FlushDataCache(o, n * 4);
        memset(b, 0, sizeof(*b));
        b->data_vaddr = o;
        b->nsamples = n;
        ndspChnWaveBufAdd(0, b);
        A.next = (A.next + 1) % NWAVE;
        A.at += h.bytes;
        A.picture++;
    }
}
static void sound_from(uint32_t at, uint32_t picture) {  /* after a stop: again from the picture that is due */
    if (!A.on) return;
    ndspChnWaveBufClear(0);
    memset(A.buf, 0, sizeof(A.buf));
    A.next = 0; A.at = at; A.picture = picture;
}

/* --- subtitles --- */
typedef struct { uint32_t from, to, at; uint16_t w, h; uint8_t r, g, b, top; } Sub;
static struct { FILE *f; Sub *e; uint32_t n; int off; C3D_Tex tex[2]; int now[2]; } U;  /* one at the bottom, one at the top */
static void subs_open(const char *movie, int channel) {
    char path[96];
    uint32_t h[2], e[4], base = 0;
    const char *name = strrchr(movie, '/') + 1;
    memset(&U, 0, sizeof(U));
    U.now[0] = U.now[1] = -1;
    snprintf(path, sizeof(path), "%.*ssubs.bin", (int)(name - movie), movie);
    if (!(U.f = fopen(path, "rb")) || fread(h, 8, 1, U.f) != 1 || h[0] != 0x41534D47) return;
    for (uint32_t i = 0; i < h[1] && !base; i++)  /* the movie's name in two numbers, language, place */
        if (fread(e, 16, 1, U.f) == 1 && e[0] == strtoul(name, NULL, 16) && e[1] == strtoul(name + 9, NULL, 16) && e[2] == (uint32_t)(channel < 0 ? 0 : channel)) base = e[3];
    if (!base || fseek(U.f, (long)base, SEEK_SET)) return;
    if (fread(h, 8, 1, U.f) != 1 || h[0] != 0x31534D47 || h[1] > 256 || !(U.e = malloc(h[1] * sizeof(Sub)))) return;
    if (fread(U.e, sizeof(Sub), h[1], U.f) != h[1]) return;
    for (int i = 0; i < 2; i++) { if (!C3D_TexInit(&U.tex[i], TW, 64, GPU_LA4)) return; C3D_TexSetFilter(&U.tex[i], GPU_NEAREST, GPU_NEAREST); }
    setvbuf(U.f, NULL, _IONBF, 0);
    for (uint32_t i = 0; i < h[1]; i++) U.e[i].at += base;
    U.n = h[1];
}
static void subs_close(void) {
    for (int i = 0; i < 2; i++) if (U.tex[i].data) C3D_TexDelete(&U.tex[i]);
    if (U.f) fclose(U.f);
    free(U.e);
}
/* reads the bitmaps due with this picture */
static void subs_update(uint32_t picture) {
    int due[2] = { -1, -1 };
    if (!U.off) for (uint32_t i = 0; i < U.n; i++) if (picture >= U.e[i].from && picture < U.e[i].to) due[U.e[i].top != 0] = (int)i;
    for (int s = 0; s < 2; s++) {
        if (due[s] == U.now[s]) continue;
        U.now[s] = -1;
        if (due[s] < 0) continue;
        const Sub *e = &U.e[due[s]];
        if (e->h <= 64 && !fseek(U.f, (long)e->at, SEEK_SET) && fread(U.tex[s].data, TW, e->h, U.f) == e->h) U.now[s] = due[s];
    }
}

/* --- pictures --- */
/* Put together by the processor, which has nothing else to do meanwhile (a console stopped for good at the first
 * picture when the graphics chip did it). Kept as the screen wants them: column by column from the bottom, B G R. */
#define ROW 240
/* A block that stays the same twice in a row already lies in both pictures, and is not touched; of the picture only the
 * columns (of blocks) that changed since a frame buffer was last written go there. */
static struct { uint8_t *pic[2], *packet; int cur; uint8_t same[GMV_BW * GMV_BH]; uint8_t *fb[2]; uint64_t dirty[2]; } G;
static inline uint8_t *px(uint8_t *b, int x, int y) { return b + (x * ROW + 231 - y) * 3; }  /* (8 black rows above) */
static void block_copy(uint8_t *d, const uint8_t *s, int x, int y, int sx, int sy) {
    sx = sx < 0 ? 0 : sx > GMV_W - 8 ? GMV_W - 8 : sx;
    sy = sy < 0 ? 0 : sy > GMV_H - 8 ? GMV_H - 8 : sy;
    d = px(d, x, y + 7); s = px((uint8_t *)s, sx, sy + 7);
    for (int i = 0; i < 8; i++, d += ROW * 3, s += ROW * 3) memcpy(d, s, 24);
}
static inline uint8_t clip8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static void block_etc(uint8_t *b, int x, int y, const uint8_t *e, int big) {  /* 4 x 4, or drawn 8 x 8 */
    static const uint8_t mod[8][2] = { { 2, 8 }, { 5, 17 }, { 9, 29 }, { 13, 42 }, { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };
    uint32_t lo, hi;
    memcpy(&lo, e, 4); memcpy(&hi, e + 4, 4);
    int c[2][3];  /* b, g, r */
    for (int k = 0; k < 3; k++) {
        const int v = (int)(hi >> (8 + k * 8) & 255);
        if (hi & 2) {
            const int m = v >> 3, n = (m + ((v & 7) ^ 4) - 4) & 31;
            c[0][k] = m << 3 | m >> 2; c[1][k] = n << 3 | n >> 2;
        } else { c[0][k] = (v >> 4) * 17; c[1][k] = (v & 15) * 17; }
    }
    uint8_t pal[2][4][3];
    for (int h = 0; h < 2; h++) for (int q = 0; q < 4; q++) {
        const int m = mod[hi >> (h ? 2 : 5) & 7][q & 1], a = q & 2 ? -m : m;
        for (int k = 0; k < 3; k++) pal[h][q][k] = clip8(c[h][k] + a);
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
        const int t = i * 4 + j;
        const uint8_t *q = pal[(hi & 1 ? j : i) >> 1][(lo >> t & 1) | (lo >> (t + 16) & 1) << 1];
        if (!big) { uint8_t *d = px(b, x + i, y + j); d[0] = q[0]; d[1] = q[1]; d[2] = q[2]; }
        else {
            uint8_t *d = px(b, x + i * 2, y + j * 2 + 1);
            for (int w = 0; w < 2; w++, d += ROW * 3) { d[0] = d[3] = q[0]; d[1] = d[4] = q[1]; d[2] = d[5] = q[2]; }
        }
    }
}
static uint64_t g_wrote;   /* columns of blocks the last picture changed */
static int build(const uint8_t *pk, uint8_t *d, const uint8_t *s) {  /* 0: broken packet */
    const GmvPacket *h = (const GmvPacket *)pk;
    const uint8_t *etc = pk + sizeof(*h), *m = etc + (h->full * 4u + h->quarter) * 8u, *me = m + h->nmodes, *p = me, *pe = p + h->nparams;
    const uint32_t all = h->full * 4u + h->quarter;
    uint32_t full = 0, one = h->full * 4u;
    int bx = 0, by = 0;
    if (pe > pk + h->bytes) return 0;
    for (; m < me; m++) {
        int n = *m & 0x80 ? (*m & 0x7F) + 1 : 1;
        for (; n > 0 && by < GMV_BH; n--) {
            const int x = bx * 8, y = by * 8;
            uint8_t *same = &G.same[by * GMV_BW + bx];
            if (!(*m & 0x80)) { *same = 0; g_wrote |= 1ull << bx; G.dirty[0] |= 1ull << bx; G.dirty[1] |= 1ull << bx; }
            if (*m & 0x80) { if (!*same) { block_copy(d, s, x, y, x, y); *same = 1; g_wrote |= 1ull << bx; } }
            else if (*m < 0x10) {
                if (p + 2 > pe) return 0;
                block_copy(d, s, x, y, x + (int8_t)p[0], y + (int8_t)p[1]);
                p += 2;
                for (int i = 0; i < 4; i++) if (*m >> i & 1) {
                    if (one >= all) return 0;
                    block_etc(d, x + (i & 1) * 4, y + (i >> 1) * 4, etc + one++ * 8, 0);
                }
            } else if (*m == 0x10) {
                if (full >= h->full) return 0;
                for (int i = 0; i < 4; i++) block_etc(d, x + (i & 1) * 4, y + (i >> 1) * 4, etc + (full * 4 + (uint32_t)i) * 8, 0);
                full++;
            } else if (*m == 0x11) {
                if (one >= all) return 0;
                block_etc(d, x, y, etc + one++ * 8, 1);
            } else {
                if (p + 5 > pe) return 0;
                block_copy(d, s, x, y, x + (int8_t)p[0], y + (int8_t)p[1]);
                uint8_t *q = px(d, x, y + 7);
                const int sg = *m == 0x12 ? 1 : -1, cb = sg * p[4], cg = sg * p[3], cr = sg * p[2];
                for (int i = 0; i < 8; i++, q += ROW * 3) for (int k = 0; k < 24; k += 3) { q[k] = clip8(q[k] + cb); q[k + 1] = clip8(q[k + 1] + cg); q[k + 2] = clip8(q[k + 2] + cr); }
                p += 5;
            }
            if (++bx == GMV_BW) { bx = 0; by++; }
        }
    }
    return 1;
}
static void subtitle(uint8_t *fb, int s) {
    const Sub *e = &U.e[U.now[s]];
    const uint8_t *t = (const uint8_t *)U.tex[s].data;
    const int y0 = s ? 8 : GMV_H - 2 - e->h, w = e->w < GMV_W ? e->w : GMV_W, c[3] = { e->b, e->g, e->r };
    for (int y = 0; y < e->h; y++) for (int x = 0; x < w; x++) {
        const uint8_t v = t[(y >> 3) * TW * 8 + (x >> 3) * 64 + ((x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3)];
        const int a = v & 15, l = v >> 4;
        if (!a) continue;
        uint8_t *d = px(fb, x, y0 + y);
        for (int k = 0; k < 3; k++) d[k] = (uint8_t)((c[k] * l / 15 * a + d[k] * (15 - a)) / 15);
    }
}
static uint64_t g_part[4];
/* Without subtitles on the screen pictures are built straight in the two screen buffers: the one behind holds the
 * picture before the last, the one shown is the reference. Subtitles would spoil that, so with them pictures are built
 * in G.pic and copied. */
static int g_direct, g_clean, g_ndirect;
static void columns(uint64_t todo, uint8_t *fb, const uint8_t *from, int flush) {
    for (int x = 0; x < GMV_BW;) {
        if (!(todo >> x & 1)) { x++; continue; }
        int n = 1;
        while (x + n < GMV_BW && (todo >> (x + n) & 1)) n++;
        if (from) memcpy(fb + x * 8 * ROW * 3, from + x * 8 * ROW * 3, (size_t)n * 8 * ROW * 3);
        if (flush) GSPGPU_FlushDataCache(fb + x * 8 * ROW * 3, (u32)n * 8 * ROW * 3);
        x += n;
    }
}
static void draw(const uint8_t *pk, uint32_t picture, int hidden) {  /* hidden: too late to be shown */
    const uint64_t p0 = svcGetSystemTick();
    subs_update(picture);
    const int subs = U.now[0] >= 0 || U.now[1] >= 0;
    uint8_t *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    int k = fb == G.fb[0] ? 0 : fb == G.fb[1] ? 1 : !G.fb[0] ? 0 : 1;
    if (g_direct && (subs || fb != G.fb[k])) {  /* back to building apart */
        memcpy(G.pic[G.cur], G.fb[k ^ 1], GMV_W * ROW * 3);
        memcpy(G.pic[G.cur ^ 1], G.fb[k], GMV_W * ROW * 3);
        g_direct = g_clean = 0;
    } else if (!g_direct && !subs && g_clean >= 2 && fb == G.fb[k]) g_direct = 1;
    const int i = G.cur ^= 1;
    g_wrote = 0;
    if (!build(pk, g_direct ? fb : G.pic[i], g_direct ? G.fb[k ^ 1] : G.pic[i ^ 1])) { static int told; if (!told++) printf("[video] cuadro %lu roto\n", (unsigned long)picture); }
    const uint64_t p1 = svcGetSystemTick();
    g_part[0] += p1 - p0;
    if (g_direct) {  /* (a late one is shown too: it costs nothing more) */
        columns(g_wrote, fb, NULL, 1);
        G.dirty[0] = G.dirty[1] = 0;
        g_ndirect++;
    } else {
        if (hidden) { g_clean = 0; return; }
        if (fb != G.fb[k]) { G.fb[k] = fb; G.dirty[k] = ~0ull; g_clean = 0; }
        columns(G.dirty[k], fb, G.pic[i], !subs);
        G.dirty[k] = subs ? ~0ull : 0;
        for (int s = 0; s < 2; s++) if (U.now[s] >= 0) subtitle(fb, s);
        if (subs) GSPGPU_FlushDataCache(fb, GMV_W * ROW * 3);
        g_clean = subs ? 0 : g_clean + 1;
    }
    gfxScreenSwapBuffers(GFX_TOP, false);
    g_part[1] += svcGetSystemTick() - p1;
    if (!picture) printf("[video] primer cuadro en pantalla\n");
}

static int setup(const GmvHeader *h, int channel) {
    memset(&G, 0, sizeof(G));
    g_direct = g_clean = g_ndirect = 0;
    G.packet = malloc(GMV_MAX_PACKET);
    for (int i = 0; i < 2; i++) if (!(G.pic[i] = linearAlloc(GMV_W * ROW * 3))) return 0; else memset(G.pic[i], 0, GMV_W * ROW * 3);
    if (!G.packet || gfxGetScreenFormat(GFX_TOP) != GSP_BGR8_OES) return 0;
    memset(&A, 0, sizeof(A));
    if (!h->tracks) return 1;
    for (uint32_t i = 0; i < h->tracks && i < 8; i++) if (h->track_id[i] == channel) A.track = (int)i;
    A.per = h->max_audio;
    A.pcm = linearAlloc(NWAVE * A.per * 4);
    A.in = malloc(8 + A.per);
    const Result res = A.pcm && A.in ? ndspInit() : -1;
    if (R_FAILED(res)) { printf("[video] sin sonido (%08lX)\n", (unsigned long)res); return 1; }
    A.on = 1;
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, (float)h->audio_rate);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    float mix[12] = { 1, 1 };
    ndspChnSetMix(0, mix);
    return 1;
}
static void cleanup(void) {
    if (A.on) { ndspChnWaveBufClear(0); ndspExit(); }
    linearFree(A.pcm);
    free(A.in);
    memset(&A, 0, sizeof(A));
    rt_ge3ds_restore();
    for (int i = 0; i < 2; i++) linearFree(G.pic[i]);
    subs_close();
    free(G.packet);
}

/* Movies in the game image (tools/movie3ds/iso_put.py), over the PSP's own. 1: this one is there, and R.f stands at it */
#define ISO_TABLE (0xBD980u * 2048 + (1u << 20))
static int from_image(const char *name) {
    static uint32_t t[512] __attribute__((aligned(32)));
    const uint32_t a = strtoul(name, NULL, 16), b = strtoul(name + 9, NULL, 16);
    if (!(R.f = fopen(rt_active_disc_path[0] ? rt_active_disc_path : RT_SD_DIR "/" RT_DISC_NAME, "rb"))) return 0;
    setvbuf(R.f, NULL, _IONBF, 0);
    if (!fseek(R.f, (long)ISO_TABLE, SEEK_SET) && fread(t, 1, sizeof(t), R.f) == sizeof(t) && t[0] == 0x44564D47 && t[1] <= 50)
        for (uint32_t i = 0; i < t[1]; i++) {
            const uint32_t *m = t + 2 + i * 5;
            if (m[0] != a || m[1] != b || m[3] + m[4] > 128 || !m[4]) continue;
            R.seg = (uint32_t (*)[2])(t + 256) + m[3];
            R.nseg = m[4];
            if (!fseek(R.f, (long)R.seg[0][0], SEEK_SET)) return 1;
        }
    fclose(R.f);
    R.f = NULL; R.seg = NULL; R.nseg = 0;
    return 0;
}

int rt_movie3ds_play(const char *path, int channel, uint32_t stop_at) {
    static GmvHeader h __attribute__((aligned(32)));
    rt_ge3ds_idle();
    memset(&R, 0, sizeof(R));
    if (from_image(strrchr(path, '/') + 1)) {
        if (fread(&h, 1, sizeof(h), R.f) == sizeof(h) && h.magic == GMV_MAGIC) { R.seg_at = sizeof(h); goto found; }
        printf("[video] en la imagen no vale: %08lX\n", (unsigned long)h.magic);
        fclose(R.f); R.seg = NULL; R.nseg = 0;
    }
    if (!(R.f = fopen(path, "rb"))) { printf("[video] no esta %s\n", path); return 0; }
    setvbuf(R.f, NULL, _IONBF, 0);
    char second[96];
    snprintf(second, sizeof(second), "%.*sgm2", (int)strlen(path) - 3, path);
    if ((R.f2 = fopen(second, "rb"))) setvbuf(R.f2, NULL, _IONBF, 0);
    for (int t = 0; t < 5; t++) {  /* (it failed once on a console with a bad card) */
        memset(&h, 0, sizeof(h));
        errno = 0;
        rewind(R.f);
        const size_t n = fread(&h, 1, sizeof(h), R.f);
        if (n == sizeof(h) && h.magic == GMV_MAGIC) break;
        printf("[video] cabecera, intento %d: %u bytes, %08lX, error %d\n", t + 1, (unsigned)n, (unsigned long)h.magic, errno);
        fclose(R.f);
        svcSleepThread(50000000);
        if (!(R.f = fopen(path, "rb"))) { printf("[video] no se puede abrir otra vez\n"); if (R.f2) fclose(R.f2); return 0; }
        setvbuf(R.f, NULL, _IONBF, 0);
    }
found:
    if (h.magic != GMV_MAGIC || h.max_packet > GMV_MAX_PACKET || h.max_audio > 8192 || !h.rate_num) { printf("[video] %s no vale\n", path); fclose(R.f); if (R.f2) fclose(R.f2); return 0; }
    int32_t prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    LightEvent_Init(&R.room, RESET_ONESHOT);
    LightEvent_Init(&R.data, RESET_ONESHOT);
    int done = 0;
    rt_ge3ds_make_room(RING + 2 * GMV_W * ROW * 3 + NWAVE * h.max_audio * 4 + 2 * TW * 64 + 0x8000);
    subs_open(path, channel);
    if ((R.p = linearMemAlign(RING, 0x1000)) && setup(&h, channel) && (R.th = threadCreate(reader, NULL, 16 << 10, prio - 1, -2, false))) {
        const uint64_t per = 268111856ull * h.rate_den / h.rate_num;
        uint64_t t0 = 0, busy = 0;
        uint32_t at = 0, i = 0, late = 0, stops = 0;
        printf("[video] %s: %lu cuadros, sonido %s (canal %d), %lu subtitulos\n", path, (unsigned long)h.pictures, A.on ? "si" : "no", h.tracks ? h.track_id[A.track] : -1, (unsigned long)U.n);
        done = 1;
        for (; i < h.pictures; i++) {
            GmvPacket pk;
            if (!i || !have(at, sizeof(pk)) || (get(at, &pk, sizeof(pk)), !have(at, pk.bytes))) {
                /* the beginning, or the card stopped for longer than what was read ahead: fill up first */
                need(at, i ? RING / 2 : RING * 3 / 4);
                if (!need(at, sizeof(pk)) || (get(at, &pk, sizeof(pk)), !need(at, pk.bytes))) break;
                if (i) stops++;
                sound_from(at, i);
                sound(h.pictures);
                t0 = svcGetSystemTick() - i * per;
            }
            if (pk.bytes > GMV_MAX_PACKET || pk.bytes < sizeof(pk)) break;
            const uint64_t t1 = svcGetSystemTick();
            get(at, G.packet, pk.bytes);
            draw(G.packet, i, i && (int64_t)(t1 - t0 - (i + 1) * per) > 0);
            at += pk.bytes;
            __dmb();
            R.out = at;
            LightEvent_Signal(&R.room);
            const uint64_t t2 = svcGetSystemTick();
            sound(h.pictures);
            g_part[2] += svcGetSystemTick() - t2;
            busy += svcGetSystemTick() - t1;
            if (!aptMainLoop() || (stop_at && i + 1 == stop_at)) { i++; break; }
            hidScanInput();
            if (hidKeysDown() & KEY_SELECT) U.off ^= 1;
            if (i >= 15 && hidKeysDown() & (KEY_A | KEY_START)) { i++; break; }  /* (not the press that began it) */
            const int64_t left = (int64_t)(t0 + (i + 1) * per - svcGetSystemTick());
            if (left > 0) svcSleepThread(left * 1000 / 268);
            else if (left < -80000000) {  /* 0.3 s: HOME menu or closed lid */
                sound_from(at, i + 1);
                sound(h.pictures);
                t0 = svcGetSystemTick() - (i + 1) * per;
            } else if (left < -(int64_t)per) late++;
        }
        printf("[video] fin en el cuadro %lu: %.1f ms por cuadro, %lu tarde, %lu paradas de la tarjeta\n", (unsigned long)i, i ? (double)busy / 268111.856 / i : 0.0, (unsigned long)late, (unsigned long)stops);
        if (i) printf("[video] reparto: bloques %.1f, pantalla %.1f, sonido %.1f ms, %d sin copia\n", (double)g_part[0] / 268112 / i, (double)g_part[1] / 268112 / i, (double)g_part[2] / 268112 / i, g_ndirect);
        memset(g_part, 0, sizeof(g_part));
    } else printf("[video] falta memoria (lineal libre %lu KB)\n", (unsigned long)linearSpaceFree() / 1024);
    if (R.th) { R.stop = 1; R.out = R.in; LightEvent_Signal(&R.room); threadJoin(R.th, U64_MAX); threadFree(R.th); }
    fclose(R.f);
    if (R.f2) fclose(R.f2);
    if (!stop_at) cleanup();
    linearFree(R.p);
    /* the press that ended it is not for the game */
    for (int k = 0; k < 60 && aptMainLoop() && (hidScanInput(), hidKeysHeld() & (KEY_A | KEY_START)); k++) svcSleepThread(16000000);
    return done;
}
#endif
