/* GIM1: the disc's music made cheap to decode (tools/music3ds). Every 560-byte ATRAC3+ packet of 2048 stereo samples at
 * 44.1 kHz is replaced, in place, by 1024 mono samples at 22.05 kHz in IMA ADPCM and the loudness of both sides
 * at 16 points. Packets stand alone, so the game may start, loop and seek as before.
 *  0 "GIM1", 4 first value s16, 6 step index, 7 unused, 8 loudness left/right u8 x 16 (128 = 1), 40 512 bytes of samples */
#pragma once
#include <stdint.h>
#include <string.h>
#define GIM_MAGIC 0x314D4947u
#define GIM_BYTES 552
static const int16_t gim_step[89] = { 7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371,
    408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
static const int8_t gim_adj[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
static inline int gim_next(int *p, int *i, int c) {
    const int st = gim_step[*i];
    int e = st >> 3, v = *p, k;
    if (c & 4) e += st;
    if (c & 2) e += st >> 1;
    if (c & 1) e += st >> 2;
    v += c & 8 ? -e : e;
    *p = v = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
    k = *i + gim_adj[c & 7];
    *i = k < 0 ? 0 : k > 88 ? 88 : k;
    return v;
}
static inline int gim_clip(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }
/* 2048 frames of ch channels: every sample twice */
static inline void gim_decode(const uint8_t *s, int16_t *o, int ch) {
    int16_t first; memcpy(&first, s + 4, 2);
    int p = first, i = s[6] > 88 ? 88 : s[6], l = s[8] << 6, r = s[9] << 6;
    const uint8_t *d = s + 40;
    if (ch == 2) {
        for (int g = 0; g < 16; g++) {
            const int n = g < 15 ? g + 1 : 15;
            const int nl = s[8 + n * 2] << 6, nr = s[9 + n * 2] << 6;
            const int dl = (nl - l) >> 6, dr = (nr - r) >> 6;
            for (int k = 0; k < 32; k++) {
                const uint8_t b0 = *d++;
                int v = gim_next(&p, &i, b0 & 15);
                int a = gim_clip((v * (l >> 3)) >> 10), b = gim_clip((v * (r >> 3)) >> 10);
                o[0] = o[2] = (int16_t)a; o[1] = o[3] = (int16_t)b;
                l += dl; r += dr;
                v = gim_next(&p, &i, b0 >> 4);
                a = gim_clip((v * (l >> 3)) >> 10); b = gim_clip((v * (r >> 3)) >> 10);
                o[4] = o[6] = (int16_t)a; o[5] = o[7] = (int16_t)b;
                o += 8;
                l += dl; r += dr;
            }
            l = nl; r = nr;
        }
    } else {
        for (int g = 0; g < 16; g++) {
            for (int k = 0; k < 32; k++) {
                const uint8_t b0 = *d++;
                o[0] = o[1] = (int16_t)gim_next(&p, &i, b0 & 15);
                o[2] = o[3] = (int16_t)gim_next(&p, &i, b0 >> 4);
                o += 4;
            }
        }
    }
}
