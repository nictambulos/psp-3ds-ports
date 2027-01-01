/* convert ISO: replaces the packets of every stereo ATRAC3+ file named on standard input ("sector size" per line) by GIM1
 * packets (runtime/rt_gim.h), in place. Files already converted are left alone. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include "rt_at3dec.h"
#include "rt_gim.h"
typedef std::vector<float> V;
int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "r+b");
    unsigned long lba, size, files = 0; double sig = 0, err = 0;
    float h[63]; double sum = 0;
    for (int i = 0; i < 63; i++) { const double x = i - 31, w = 0.42 + 0.5 * cos(M_PI * x / 32) + 0.08 * cos(2 * M_PI * x / 32); h[i] = (float)(w * (x ? sin(M_PI * 0.46 * x) / (M_PI * x) : 0.46)); sum += h[i]; }
    for (float &x : h) x /= (float)sum;
    while (f && scanf("%lu %lu", &lba, &size) == 2) {
        std::vector<uint8_t> d(size);
        fseek(f, (long)lba * 2048, SEEK_SET);
        if (fread(d.data(), 1, size, f) != size) return 1;
        size_t i = 12, data = 0, len = 0; int ch = 0, block = 0;
        while (i + 8 < size) {
            uint32_t n; memcpy(&n, &d[i + 4], 4);
            if (!memcmp(&d[i], "fmt ", 4)) { ch = d[i + 10]; block = d[i + 20] | d[i + 21] << 8; }
            if (!memcmp(&d[i], "data", 4)) { data = i + 8; len = n < size - data ? n : size - data; break; }
            i += 8 + n + (n & 1);
        }
        if (block < GIM_BYTES || ch != 2 || !data || !memcmp(&d[data], "GIM1", 4)) { printf("%lu: se deja\n", lba); continue; }
        const size_t np = len / (size_t)block, N = np * 2048;
        std::vector<int16_t> pcm(N * 2 + 8192);
        RtAt3Dec *dec = rt_at3dec_open(1, 2, block);
        int bad = 0;
        for (size_t p = 0; p < np; p++) { int got = 0; if (rt_at3dec_decode(dec, &d[data + p * (size_t)block], &pcm[p * 4096], 2, &got) < 0) bad++; }
        rt_at3dec_close(dec);
        /* 22.05 kHz, both sides */
        V l(N / 2 + 64), r(N / 2 + 64), m(N / 2 + 64);
        for (size_t k = 0; k < N / 2; k++) {
            float a = 0, b = 0;
            for (int j = 0; j < 63; j++) { const long q = (long)k * 2 + j - 31; if (q >= 0 && q < (long)N) { a += h[j] * pcm[(size_t)q * 2]; b += h[j] * pcm[(size_t)q * 2 + 1]; } }
            l[k] = a; r[k] = b; m[k] = (a + b) / 2;
        }
        int idx = 20;
        for (size_t p = 0; p < np; p++) {
            uint8_t *o = &d[data + p * (size_t)block];
            memset(o, 0, (size_t)block);
            memcpy(o, "GIM1", 4);
            for (int g = 0; g < 16; g++) {
                const long c = (long)(p * 1024) + g * 64; double el = 1, er = 1, em = 1;
                for (long q = c - 64; q < c + 64; q++) if (q >= 0 && q < (long)(N / 2)) { el += l[q] * l[q]; er += r[q] * r[q]; em += m[q] * m[q]; }
                const double a = sqrt(el / em) * 128, b = sqrt(er / em) * 128;
                o[8 + g * 2] = (uint8_t)(a > 255 ? 255 : a + 0.5); o[9 + g * 2] = (uint8_t)(b > 255 ? 255 : b + 0.5);
            }
            const float *s = &m[p * 1024];
            int v = gim_clip((int)lrintf(s[0]));
            const int16_t first = (int16_t)v;
            memcpy(o + 4, &first, 2);
            o[6] = (uint8_t)idx;
            for (int k = 0; k < 1024; k++) {
                const int want = (int)lrintf(s[k]), e = want - v, st = gim_step[idx];
                int c = 0, best = abs(e) * 8 / st; c = best >> 1; if (c > 7) c = 7; if (e < 0) c |= 8;
                gim_next(&v, &idx, c);
                o[40 + k / 2] |= (uint8_t)(c << (k & 1) * 4);
                sig += (double)want * want; err += (double)(want - v) * (want - v);
            }
        }
        fseek(f, (long)(lba * 2048 + data), SEEK_SET);
        if (fwrite(&d[data], 1, np * (size_t)block, f) != np * (size_t)block) return 1;
        files++;
        if (bad) printf("%lu: %d paquetes malos\n", lba, bad);
    }
    if (f) fclose(f);
    printf("%lu ficheros, %.1f dB\n", files, 10 * log10(sig / (err + 1)));
}
