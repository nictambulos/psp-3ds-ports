/* Makes GMV movies (gmv.h) from the pictures and sound rt --movie-test writes.
 * encode VIDEO.yuv OUT.gmv LAMBDA TRACKID=SOUND.wav ... [--check PREFIX]
 * encode MOVIE.gmv OUT.gmv sound TRACKID=SOUND.wav ...    the same pictures with other sound
 * VIDEO.yuv: I420, 480 x 272, may be a pipe. LAMBDA: how much squared error one byte is worth (larger: smaller file). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <immintrin.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include "gmv.h"

#define SW 480
#define SH 272
enum { WR = 3, WG = 6, WB = 1 };  /* weights of the colours in the error, sum 10 */

typedef struct { uint8_t r[GMV_H][GMV_W + 32], g[GMV_H][GMV_W + 32], b[GMV_H][GMV_W + 32], y[GMV_H][GMV_W + 32]; } Pic;
static Pic *cur, *old, *ref, *out;

/* --- input --- */
static uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static float fr[SH][SW][4], tmp[GMV_H][SW][4];
static void kernel(int n, double scale, double off, int *first, float (*w)[8]) {  /* Lanczos 2, for a reduction by scale */
    for (int i = 0; i < n; i++) {
        const double c = (i + 0.5) * scale - 0.5 + off;
        first[i] = (int)floor(c) - 3;
        double s = 0, v[8];
        for (int k = 0; k < 8; k++) {
            const double x = (first[i] + k - c) / scale, px = M_PI * x;
            v[k] = fabs(x) >= 2 ? 0 : fabs(x) < 1e-6 ? 1 : 2 * sin(px) * sin(px / 2) / (px * px);
            s += v[k];
        }
        for (int k = 0; k < 8; k++) w[i][k] = (float)(v[k] / s);
    }
}
static int read_picture(FILE *f, Pic *p) {
    static uint8_t yuv[SW * SH * 3 / 2];
    if (fread(yuv, 1, sizeof(yuv), f) != sizeof(yuv)) return 0;
    const uint8_t *u = yuv + SW * SH, *v = u + SW * SH / 4;
    for (int y = 0; y < SH; y++) {
        int cy = y >> 1, c2 = y & 1 ? cy + 1 : cy - 1;
        c2 = c2 < 0 ? 0 : c2 >= SH / 2 ? SH / 2 - 1 : c2;
        const uint8_t *u0 = u + cy * SW / 2, *u1 = u + c2 * SW / 2, *v0 = v + cy * SW / 2, *v1 = v + c2 * SW / 2;
        for (int x = 0; x < SW; x++) {
            const int cx = x >> 1, d2 = x & 1 && cx + 1 < SW / 2 ? cx + 1 : cx;
            const float cu = (float)(3 * u0[cx] + u1[cx] + 3 * u0[d2] + u1[d2]) / 8 - 128, cv = (float)(3 * v0[cx] + v1[cx] + 3 * v0[d2] + v1[d2]) / 8 - 128;
            const float c = (float)(yuv[y * SW + x] - 16) * 1.16438f;
            fr[y][x][0] = c + 1.59603f * cv; fr[y][x][1] = c - 0.39176f * cu - 0.81297f * cv; fr[y][x][2] = c + 2.01723f * cu; fr[y][x][3] = 0;
        }
    }
    static int fx[GMV_W], fy[GMV_H], have;
    static float wx[GMV_W][8], wy[GMV_H][8];
    if (!have) { have = 1; kernel(GMV_W, 1.2, 0, fx, wx); kernel(GMV_H, 1.2, 1.6, fy, wy); }
    for (int y = 0; y < GMV_H; y++) for (int x = 0; x < SW; x++) {
        __m128 s = _mm_setzero_ps();
        for (int k = 0; k < 8; k++) { int q = fy[y] + k; q = q < 0 ? 0 : q >= SH ? SH - 1 : q; s = _mm_add_ps(s, _mm_mul_ps(_mm_set1_ps(wy[y][k]), _mm_loadu_ps(fr[q][x]))); }
        _mm_storeu_ps(tmp[y][x], s);
    }
    for (int y = 0; y < GMV_H; y++) for (int x = 0; x < GMV_W; x++) {
        __m128 s = _mm_setzero_ps();
        for (int k = 0; k < 8; k++) { int q = fx[x] + k; q = q < 0 ? 0 : q >= SW ? SW - 1 : q; s = _mm_add_ps(s, _mm_mul_ps(_mm_set1_ps(wx[x][k]), _mm_loadu_ps(tmp[y][q]))); }
        float o[4]; _mm_storeu_ps(o, s);
        const int r = clamp8((int)lrintf(o[0])), g = clamp8((int)lrintf(o[1])), b = clamp8((int)lrintf(o[2]));
        p->r[y][x] = (uint8_t)r; p->g[y][x] = (uint8_t)g; p->b[y][x] = (uint8_t)b; p->y[y][x] = (uint8_t)((r * WR + g * WG + b * WB) / 10);
    }
    return 1;
}

/* --- ETC1 --- */
static const int etc_mod[8][2] = { { 2, 8 }, { 5, 17 }, { 9, 29 }, { 13, 42 }, { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };
typedef struct { int16_t c[16][3]; } Px;  /* 4 x 4, [y * 4 + x] */
typedef struct { uint8_t c[16][3]; uint64_t bits; int err; } Etc;

/* the best table and selectors for the 8 pixels of a half with base colour b */
static int half(const Px *p, const uint8_t *ix, const int b[3], int limit, int *table, uint8_t sel[8]) {
    int best = limit;
    for (int t = 0; t < 8; t++) {
        int col[4][3];
        for (int s = 0; s < 4; s++) { const int m = s & 1 ? etc_mod[t][1] : etc_mod[t][0]; for (int k = 0; k < 3; k++) col[s][k] = clamp8(b[k] + (s & 2 ? -m : m)); }
        int e = 0;
        uint8_t q[8] = { 0 };
        for (int i = 0; i < 8 && e < best; i++) {
            const int16_t *c = p->c[ix[i]];
            int be = 1 << 30, bs = 0;
            for (int s = 0; s < 4; s++) {
                const int dr = c[0] - col[s][0], dg = c[1] - col[s][1], db = c[2] - col[s][2], d = WR * dr * dr + WG * dg * dg + WB * db * db;
                if (d < be) { be = d; bs = s; }
            }
            e += be; q[i] = (uint8_t)bs;
        }
        if (e < best) { best = e; *table = t; memcpy(sel, q, 8); }
    }
    return best;
}
static const uint8_t halves[2][2][8] = { { { 0, 1, 4, 5, 8, 9, 12, 13 }, { 2, 3, 6, 7, 10, 11, 14, 15 } }, { { 0, 1, 2, 3, 4, 5, 6, 7 }, { 8, 9, 10, 11, 12, 13, 14, 15 } } };

static void etc_encode(const Px *p, Etc *o) {
    o->err = 1 << 30;
    for (int flip = 0; flip < 2; flip++) {
        float av[2][3];
        for (int h = 0; h < 2; h++) for (int k = 0; k < 3; k++) { int s = 0; for (int i = 0; i < 8; i++) s += p->c[halves[flip][h][i]][k]; av[h][k] = (float)s / 8; }
        for (int diff = 0; diff < 2; diff++) {
            const int max = diff ? 31 : 15;
            int q[2][3] = { { 0 } }, bt[2] = { 0, 0 }, err = 0;
            uint8_t bs[2][8] = { { 0 } };
            for (int h = 0; h < 2; h++) {
                /* the average and its neighbours along the grey axis and one colour at a time */
                static const int8_t step[9][3] = { { 0, 0, 0 }, { 1, 1, 1 }, { -1, -1, -1 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
                int be = 1 << 29, c0[3];
                for (int k = 0; k < 3; k++) c0[k] = (int)lrintf(av[h][k] * (float)max / 255);
                for (int s = 0; s < 9; s++) {
                    int c[3], b[3], ok = 1;
                    for (int k = 0; k < 3; k++) {
                        c[k] = c0[k] + step[s][k];
                        if (c[k] < 0 || c[k] > max) ok = 0;
                        if (diff && h && ok && (c[k] - q[0][k] < -4 || c[k] - q[0][k] > 3)) { if (s) ok = 0; else c[k] = c[k] < q[0][k] ? q[0][k] - 4 : q[0][k] + 3; }
                        b[k] = diff ? c[k] << 3 | c[k] >> 2 : c[k] * 17;
                    }
                    if (!ok) continue;
                    int t = 0; uint8_t sel[8] = { 0 };
                    const int e = half(p, halves[flip][h], b, be, &t, sel);
                    if (e < be) { be = e; bt[h] = t; memcpy(bs[h], sel, 8); memcpy(q[h], c, sizeof(c)); }
                }
                err += be;
                if (err >= o->err) break;
            }
            if (err >= o->err) continue;
            o->err = err;
            uint64_t w = 0;
            if (diff) for (int k = 0; k < 3; k++) w |= (uint64_t)((uint32_t)q[0][k] << 3 | (uint32_t)((q[1][k] - q[0][k]) & 7)) << (56 - 8 * k);
            else for (int k = 0; k < 3; k++) w |= (uint64_t)((uint32_t)q[0][k] << 4 | (uint32_t)q[1][k]) << (56 - 8 * k);
            w |= (uint64_t)((uint32_t)bt[0] << 5 | (uint32_t)bt[1] << 2 | (uint32_t)diff << 1 | (uint32_t)flip) << 32;
            for (int h = 0; h < 2; h++) {
                int b[3];
                for (int k = 0; k < 3; k++) b[k] = diff ? q[h][k] << 3 | q[h][k] >> 2 : q[h][k] * 17;
                for (int i = 0; i < 8; i++) {
                    const int at = halves[flip][h][i], n = (at & 3) * 4 + (at >> 2), s = bs[h][i], m = s & 1 ? etc_mod[bt[h]][1] : etc_mod[bt[h]][0];
                    w |= (uint64_t)(s & 1) << n | (uint64_t)(s >> 1) << (n + 16);
                    for (int k = 0; k < 3; k++) o->c[at][k] = clamp8(b[k] + (s & 2 ? -m : m));
                }
            }
            o->bits = w;
        }
    }
}

/* --- blocks --- */
static int err_rect(int x, int y, int sx, int sy, int n) {  /* squared error of a copy from (sx, sy) of ref */
    int e = 0;
    for (int j = 0; j < n; j++) {
        const uint8_t *a = &cur->r[y + j][x], *b = &ref->r[sy + j][sx], *c = &cur->g[y + j][x], *d = &ref->g[sy + j][sx], *f = &cur->b[y + j][x], *g = &ref->b[sy + j][sx];
        for (int i = 0; i < n; i++) { const int r = a[i] - b[i], h = c[i] - d[i], k = f[i] - g[i]; e += WR * r * r + WG * h * h + WB * k * k; }
    }
    return e;
}
static inline uint32_t sad8(const uint8_t *a, const uint8_t *b) {  /* 8 x 8 */
    const int s = GMV_W + 32;
    uint32_t e = 0;
    for (int j = 0; j < 8; j += 2) {
        const __m128i p = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)(a + j * s)), _mm_loadl_epi64((const __m128i *)(a + (j + 1) * s)));
        const __m128i q = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)(b + j * s)), _mm_loadl_epi64((const __m128i *)(b + (j + 1) * s)));
        const __m128i d = _mm_sad_epu8(p, q);
        e += (uint32_t)_mm_cvtsi128_si32(d) + (uint32_t)_mm_extract_epi16(d, 4);
    }
    return e;
}
static void take(int x, int y, Px *p, int step) {
    for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {
        int s[3] = { 0, 0, 0 };
        for (int v = 0; v < step; v++) for (int u = 0; u < step; u++) { s[0] += cur->r[y + j * step + v][x + i * step + u]; s[1] += cur->g[y + j * step + v][x + i * step + u]; s[2] += cur->b[y + j * step + v][x + i * step + u]; }
        const int n = step * step;
        for (int k = 0; k < 3; k++) p->c[j * 4 + i][k] = (int16_t)((s[k] + n / 2) / n);
    }
}
static void put_copy(int x, int y, int dx, int dy, const int *add) {
    for (int j = 0; j < 8; j++) for (int i = 0; i < 8; i++) {
        out->r[y + j][x + i] = clamp8(ref->r[y + dy + j][x + dx + i] + (add ? add[0] : 0));
        out->g[y + j][x + i] = clamp8(ref->g[y + dy + j][x + dx + i] + (add ? add[1] : 0));
        out->b[y + j][x + i] = clamp8(ref->b[y + dy + j][x + dx + i] + (add ? add[2] : 0));
    }
}
static void put_etc(int x, int y, const Etc *e, int step) {
    for (int j = 0; j < 4 * step; j++) for (int i = 0; i < 4 * step; i++) {
        const uint8_t *c = e->c[j / step * 4 + i / step];
        out->r[y + j][x + i] = c[0]; out->g[y + j][x + i] = c[1]; out->b[y + j][x + i] = c[2];
    }
}

static uint64_t etc_full[GMV_BW * GMV_BH * 4], etc_one[GMV_BW * GMV_BH * 4];
static uint8_t modes[4096], params[GMV_BW * GMV_BH * 5 + 64];
static int nfull, none, nmodes, nparams, skips;
static long count[6];
static void end_skips(void) { while (skips) { const int n = skips > 128 ? 128 : skips; modes[nmodes++] = (uint8_t)(0x80 | (n - 1)); skips -= n; } }

/* the shift of ref that looks most like the block at (x, y) */
static void search(int bx, int by, double l, int8_t mvs[GMV_BH][GMV_BW][2], int *mx, int *my) {
    const int x = bx * 8, y = by * 8;
    const int x0 = x < 32 ? -x : -32, x1 = GMV_W - 8 - x < 32 ? GMV_W - 8 - x : 32, y0 = y < 20 ? -y : -20, y1 = GMV_H - 8 - y < 20 ? GMV_H - 8 - y : 20;
    const uint32_t per = (uint32_t)(sqrt(l) * 3.6) + 16;
    uint32_t bs = sad8(&cur->y[y][x], &ref->y[y][x]) * 10;
#define TRY(dx, dy) do { const int dx_ = (dx), dy_ = (dy); if (dx_ >= x0 && dx_ <= x1 && dy_ >= y0 && dy_ <= y1) { \
        const uint32_t s = sad8(&cur->y[y][x], &ref->y[y + dy_][x + dx_]) * 10 + per + (uint32_t)(abs(dx_) + abs(dy_)); if (s < bs) { bs = s; *mx = dx_; *my = dy_; } } } while (0)
    if (bx) TRY(mvs[by][bx - 1][0], mvs[by][bx - 1][1]);
    if (by) TRY(mvs[by - 1][bx][0], mvs[by - 1][bx][1]);
    if (by && bx + 1 < GMV_BW) TRY(mvs[by - 1][bx + 1][0], mvs[by - 1][bx + 1][1]);
    TRY(mvs[by][bx][0], mvs[by][bx][1]);
    for (int dy = y0; dy <= y1; dy++) for (int dx = x0; dx <= x1; dx++) TRY(dx, dy);
#undef TRY
}

static void encode_picture(double lambda, int first) {
    static int8_t mvs[GMV_BH][GMV_BW][2];
    nfull = none = nmodes = nparams = skips = 0;
    for (int by = 0; by < GMV_BH; by++) for (int bx = 0; bx < GMV_BW; bx++) {
        const int x = bx * 8, y = by * 8;
        int still = 0;
        if (!first) for (int j = 0; j < 8; j++) for (int i = 0; i < 8; i++) { const int d = cur->y[y + j][x + i] - old->y[y + j][x + i]; still += d * d; }
        /* what stands still is worth more bytes: it stays on the screen */
        const double l = first ? lambda * 0.5 : still < 64 * 2 ? lambda * 0.2 : still < 64 * 6 ? lambda * 0.5 : lambda;
        const int dskip = first ? 1 << 29 : err_rect(x, y, x, y, 8);
        double best = dskip + l * 0.3;
        int mode = 0, mx = 0, my = 0, add[3] = { 0, 0, 0 }, mask = 0;
        Etc q[4], hq;
        if (!first && dskip > l * 2) search(bx, by, l, mvs, &mx, &my);
        mvs[by][bx][0] = (int8_t)mx; mvs[by][bx][1] = (int8_t)my;
        int dq[4], dm = 0;
        for (int i = 0; i < 4; i++) {
            dq[i] = first ? 1 << 28 : err_rect(x + (i & 1) * 4, y + (i >> 1) * 4, x + mx + (i & 1) * 4, y + my + (i >> 1) * 4, 4);
            if (!first) dm += dq[i];
        }
        if (!first && (mx || my) && dm + l * 3 < best) { best = dm + l * 3; mode = 1; }
        if (dskip > l * 2 || first) {
            if (!first) {
                /* the copy, brighter or darker */
                int s[3] = { 0, 0, 0 };
                for (int j = 0; j < 8; j++) for (int i = 0; i < 8; i++) {
                    s[0] += cur->r[y + j][x + i] - ref->r[y + my + j][x + mx + i]; s[1] += cur->g[y + j][x + i] - ref->g[y + my + j][x + mx + i]; s[2] += cur->b[y + j][x + i] - ref->b[y + my + j][x + mx + i];
                }
                int a[3], pos = 0, neg = 0;
                for (int k = 0; k < 3; k++) { a[k] = (int)lrint(s[k] / 64.0); if (a[k] > 0) pos += a[k]; else neg -= a[k]; }
                if (pos || neg) {
                    for (int k = 0; k < 3; k++) if (pos >= neg ? a[k] < 0 : a[k] > 0) a[k] = 0;
                    int e = 0;
                    for (int j = 0; j < 8; j++) for (int i = 0; i < 8; i++) {
                        const int r = cur->r[y + j][x + i] - clamp8(ref->r[y + my + j][x + mx + i] + a[0]), g = cur->g[y + j][x + i] - clamp8(ref->g[y + my + j][x + mx + i] + a[1]),
                                  b = cur->b[y + j][x + i] - clamp8(ref->b[y + my + j][x + mx + i] + a[2]);
                        e += WR * r * r + WG * g * g + WB * b * b;
                    }
                    if (e + l * 6 < best) { best = e + l * 6; mode = pos >= neg ? 2 : 3; memcpy(add, a, sizeof(a)); }
                }
            }
            /* new quarters over the copy */
            double jq = l * 3;
            int m = 0, all = 0, have_all = 1;
            for (int i = 0; i < 4; i++) {
                if (dq[i] <= l * 8) { jq += dq[i]; have_all = 0; continue; }
                Px p; take(x + (i & 1) * 4, y + (i >> 1) * 4, &p, 1);
                etc_encode(&p, &q[i]);
                all += q[i].err;
                if (q[i].err + l * 8 < dq[i]) { m |= 1 << i; jq += q[i].err + l * 8; } else jq += dq[i];
            }
            if (m && jq < best) { best = jq; mode = 4; mask = m; }
            if (have_all && all + l * 33 <= best) { best = all + l * 33; mode = 5; }
            Px p; take(x, y, &p, 2);
            etc_encode(&p, &hq);
            int e = 0;
            for (int j = 0; j < 8; j++) for (int i = 0; i < 8; i++) {
                const uint8_t *c = hq.c[j / 2 * 4 + i / 2];
                const int r = cur->r[y + j][x + i] - c[0], g = cur->g[y + j][x + i] - c[1], b = cur->b[y + j][x + i] - c[2];
                e += WR * r * r + WG * g * g + WB * b * b;
            }
            if (e + l * 9 < best) { best = e + l * 9; mode = 6; }
        }
        if (mode == 0) { put_copy(x, y, 0, 0, NULL); skips++; count[0]++; continue; }
        end_skips();
        if (mode == 1 || mode == 4) {
            modes[nmodes++] = (uint8_t)(mode == 4 ? mask : 0);
            params[nparams++] = (uint8_t)mx; params[nparams++] = (uint8_t)my;
            put_copy(x, y, mx, my, NULL);
            if (mode == 4) for (int i = 0; i < 4; i++) if (mask >> i & 1) { put_etc(x + (i & 1) * 4, y + (i >> 1) * 4, &q[i], 1); etc_one[none++] = q[i].bits; }
        } else if (mode == 2 || mode == 3) {
            modes[nmodes++] = (uint8_t)(0x10 + mode);
            params[nparams++] = (uint8_t)mx; params[nparams++] = (uint8_t)my;
            for (int k = 0; k < 3; k++) params[nparams++] = (uint8_t)abs(add[k]);
            put_copy(x, y, mx, my, add);
        } else if (mode == 5) {
            modes[nmodes++] = 0x10;
            for (int i = 0; i < 4; i++) { put_etc(x + (i & 1) * 4, y + (i >> 1) * 4, &q[i], 1); etc_full[nfull * 4 + i] = q[i].bits; }
            nfull++;
        } else { modes[nmodes++] = 0x11; put_etc(x, y, &hq, 2); etc_one[none++] = hq.bits; }
        count[mode < 4 ? mode == 3 ? 2 : mode : mode == 4 ? 3 : mode == 5 ? 4 : 5]++;
    }
    end_skips();
    for (int y = 0; y < GMV_H; y++) for (int x = 0; x < GMV_W; x++) out->y[y][x] = (uint8_t)((out->r[y][x] * WR + out->g[y][x] * WG + out->b[y][x] * WB) / 10);
}

/* --- sound: 44.1 kHz stereo to 32 kHz, IMA ADPCM --- */
#define ARATE 32000
typedef struct { int16_t *s; long n; int id; int pred[2], idx[2]; } Track;
static const int ima_step[89] = { 7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371,
    408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
static const int ima_adj[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
static int ima(Track *t, int c, int v) {
    const int st = ima_step[t->idx[c]];
    int d = v - t->pred[c], n = 0, e = st >> 3;
    if (d < 0) { n = 8; d = -d; }
    if (d >= st) { n |= 4; d -= st; e += st; }
    if (d >= st >> 1) { n |= 2; d -= st >> 1; e += st >> 1; }
    if (d >= st >> 2) { n |= 1; e += st >> 2; }
    const int p = t->pred[c] + (n & 8 ? -e : e);
    t->pred[c] = p < -32768 ? -32768 : p > 32767 ? 32767 : p;
    const int i = t->idx[c] + ima_adj[n & 7];
    t->idx[c] = i < 0 ? 0 : i > 88 ? 88 : i;
    return n;
}
static void load_track(Track *t, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END);
    const long n = (ftell(f) - 44) / 4;
    int16_t *in = malloc((size_t)(n + 1) * 4);
    fseek(f, 44, SEEK_SET);
    if (n <= 0 || fread(in, 4, (size_t)n, f) != (size_t)n) { fprintf(stderr, "%s: no sound\n", path); exit(1); }
    fclose(f);
    t->n = (long)((double)n * ARATE / 44100);
    t->s = malloc((size_t)(t->n + 1) * 4);
    const double r = 44100.0 / ARATE, cut = 0.94 / r;
    for (long i = 0; i < t->n; i++) {
        const double c = (double)i * r;
        const long a = (long)floor(c) - 15;
        double s[2] = { 0, 0 }, w = 0;
        for (int k = 0; k < 32; k++) {
            const double x = (double)(a + k) - c, px = M_PI * x * cut, h = (fabs(px) < 1e-9 ? 1 : sin(px) / px) * (0.5 + 0.5 * cos(M_PI * x / 16.5));
            const long at = a + k < 0 ? 0 : a + k >= n ? n - 1 : a + k;
            w += h; s[0] += h * in[at * 2]; s[1] += h * in[at * 2 + 1];
        }
        for (int k = 0; k < 2; k++) { const double v = s[k] / w; t->s[i * 2 + k] = (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : lrint(v)); }
    }
    free(in);
}

/* the sound of one picture (samples apos..aend) of every track, padded; returns the packet's new length */
static uint32_t put_sound(uint8_t *pk, uint32_t n, Track *tr, int nt, long apos, long aend) {
    for (int t = 0; t < nt; t++) {
        for (int c = 0; c < 2; c++) { const int16_t v = (int16_t)tr[t].pred[c]; memcpy(pk + n, &v, 2); pk[n + 2] = (uint8_t)tr[t].idx[c]; pk[n + 3] = 0; n += 4; }
        for (long i = apos; i < aend; i++) { const int a = i < tr[t].n ? tr[t].s[i * 2] : 0, b = i < tr[t].n ? tr[t].s[i * 2 + 1] : 0; const int q = ima(&tr[t], 0, a); pk[n++] = (uint8_t)(q | ima(&tr[t], 1, b) << 4); }
    }
    while (n & 7) pk[n++] = 0;
    return n;
}
static int other_sound(FILE *in, FILE *of, Track *tr, int nt, const char *name) {
    static uint8_t pk[GMV_MAX_PACKET * 2];
    GmvHeader h;
    long apos = 0;
    if (fread(&h, sizeof(h), 1, in) != 1 || h.magic != GMV_MAGIC || h.audio_rate != ARATE) { fprintf(stderr, "%s: not a movie\n", name); return 1; }
    h.tracks = (uint32_t)nt;
    h.max_packet = 0;
    for (int i = 0; i < 8; i++) h.track_id[i] = i < nt ? (uint8_t)tr[i].id : 0;
    fwrite(&h, sizeof(h), 1, of);
    for (uint32_t i = 0; i < h.pictures; i++) {
        GmvPacket p;
        if (fread(&p, sizeof(p), 1, in) != 1 || p.bytes > GMV_MAX_PACKET || fread(pk + sizeof(p), 1, p.bytes - sizeof(p), in) != p.bytes - sizeof(p)) { fprintf(stderr, "%s: broken\n", name); return 1; }
        p.bytes = put_sound(pk, (uint32_t)sizeof(p) + (p.full * 4u + p.quarter) * 8u + p.nmodes + p.nparams, tr, nt, apos, apos + p.samples);
        apos += p.samples;
        memcpy(pk, &p, sizeof(p));
        fwrite(pk, 1, p.bytes, of);
        if (p.bytes > h.max_packet) h.max_packet = p.bytes;
    }
    fseek(of, 0, SEEK_SET);
    fwrite(&h, sizeof(h), 1, of);
    if (fclose(of)) { perror(name); return 1; }
    printf("%s: %u pictures, %d tracks\n", name, h.pictures, nt);
    return 0;
}

int main(int argc, char **argv) {
    Track tr[GMV_MAX_TRACKS];
    int nt = 0;
    const char *check = NULL;
    memset(tr, 0, sizeof(tr));
    if (argc < 4) { fprintf(stderr, "encode VIDEO.yuv OUT.gmv LAMBDA ID=SOUND.wav ... [--check PREFIX]\n"); return 1; }
    const double lambda = atof(argv[3]);
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--check") && i + 1 < argc) { check = argv[++i]; continue; }
        if (nt == GMV_MAX_TRACKS || !strchr(argv[i], '=')) return 1;
        tr[nt].id = atoi(argv[i]);
        load_track(&tr[nt++], strchr(argv[i], '=') + 1);
    }
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    FILE *in = strcmp(argv[1], "-") ? fopen(argv[1], "rb") : stdin, *of = fopen(argv[2], "wb");
    if (!in || !of) { perror("encode"); return 1; }
    if (!strcmp(argv[3], "sound")) return other_sound(in, of, tr, nt, argv[2]);
    cur = calloc(1, sizeof(Pic)); old = calloc(1, sizeof(Pic)); ref = calloc(1, sizeof(Pic)); out = calloc(1, sizeof(Pic));
    GmvHeader h = { GMV_MAGIC, 0, 30000, 1001, ARATE, (uint32_t)nt, 0, 0, { 0 }, { 0 } };
    for (int i = 0; i < nt; i++) h.track_id[i] = (uint8_t)tr[i].id;
    fwrite(&h, sizeof(h), 1, of);
    static uint8_t pk[GMV_MAX_PACKET * 2];
    double se = 0, worst = 1e9, full = 0, l = lambda;
    long total = 0, apos = 0;
    while (read_picture(in, cur)) {
        encode_picture(l, h.pictures == 0);
        const long aend = (long)((double)(h.pictures + 1) * ARATE * 1001 / 30000);
        GmvPacket p = { 0, (uint16_t)nfull, (uint16_t)none, (uint16_t)nmodes, (uint16_t)nparams, (uint16_t)(aend - apos), 0 };
        uint32_t n = sizeof(p);
        memcpy(pk + n, etc_full, (size_t)nfull * 32); n += (uint32_t)nfull * 32;
        memcpy(pk + n, etc_one, (size_t)none * 8); n += (uint32_t)none * 8;
        memcpy(pk + n, modes, (size_t)nmodes); n += (uint32_t)nmodes;
        memcpy(pk + n, params, (size_t)nparams); n += (uint32_t)nparams;
        n = put_sound(pk, n, tr, nt, apos, aend);
        p.bytes = n;
        memcpy(pk, &p, sizeof(p));
        fwrite(pk, 1, n, of);
        if (n > h.max_packet) h.max_packet = n;
        if (p.samples > h.max_audio) h.max_audio = p.samples;
        apos = aend;
        total += n;
        double e = 0;
        for (int y = 0; y < GMV_H; y++) for (int x = 0; x < GMV_W; x++) { const int r = cur->r[y][x] - out->r[y][x], g = cur->g[y][x] - out->g[y][x], b = cur->b[y][x] - out->b[y][x]; e += WR * r * r + WG * g * g + WB * b * b; }
        e /= 10.0 * GMV_W * GMV_H;
        se += e;
        if (10 * log10(65025 / (e + 1e-3)) < worst) worst = 10 * log10(65025 / (e + 1e-3));
        /* the card delivers so much per picture, and what is read ahead is limited: dear stretches get fewer bytes */
        full += n - 26000.0; if (full < 0) full = 0;
        l = lambda * (1 + full / 150000);
        if (check && h.pictures % 90 == 60) {
            char path[512];
            snprintf(path, sizeof(path), "%s_%05u.ppm", check, h.pictures);
            FILE *f = fopen(path, "wb");
            if (!f) { perror(path); return 1; }
            fprintf(f, "P6 %d %d 255\n", GMV_W, GMV_H * 2);
            for (int k = 0; k < 2; k++) { const Pic *q = k ? cur : out; for (int y = 0; y < GMV_H; y++) for (int x = 0; x < GMV_W; x++) { fputc(q->r[y][x], f); fputc(q->g[y][x], f); fputc(q->b[y][x], f); } }
            fclose(f);
        }
        h.pictures++;
        Pic *t = ref; ref = out; out = t;
        t = old; old = cur; cur = t;
    }
    fseek(of, 0, SEEK_SET);
    fwrite(&h, sizeof(h), 1, of);
    if (fclose(of)) { perror(argv[2]); return 1; }
    if (!h.pictures) { fprintf(stderr, "%s: no pictures\n", argv[1]); return 1; }
    const double b = (double)(count[0] + count[1] + count[2] + count[3] + count[4] + count[5]) / 100;
    printf("%s: %u pictures, %.1f MB, %.0f KB/s, largest packet %u, PSNR %.1f dB (worst %.1f); blocks: same %.0f%%, moved %.0f%%, lit %.0f%%, quarters %.0f%%, new %.0f%%, coarse %.0f%%\n", argv[2], h.pictures, (double)total / 1e6,
           (double)total / 1024 / h.pictures * 29.97, h.max_packet, 10 * log10(65025 / (se / h.pictures + 1e-3)), worst, count[0] / b, count[1] / b, count[2] / b, count[3] / b, count[4] / b, count[5] / b);
    return 0;
}
