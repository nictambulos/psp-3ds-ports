#ifdef RT_GE3DS
#include <3ds.h>
#include <dirent.h>
#include <math.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "rt_ge3ds.h"
#include "rt_audio.h"
#include "rt_host.h"
#include "rt_sd.h"
#include "rt_internal.h"
#include "rt_kernel.h"
#include "rt_ui3ds.h"

#define W 400
#define H 240
const char *rt_ui_keys;
static uint8_t *g_c;   /* the picture, as the screen wants it: columns from the bottom, B G R */
static int g_font, g_es = 1;
#define T(es, en) (g_es ? (es) : (en))

/* --- drawing --- */
static inline void dot(int x, int y, uint32_t rgb, int a) {  /* a: 0..15 */
    if ((unsigned)x >= W || (unsigned)y >= H) return;
    uint8_t *p = g_c + (x * H + H - 1 - y) * 3;
    p[0] = (uint8_t)((p[0] * (15 - a) + (rgb & 255) * a) / 15);
    p[1] = (uint8_t)((p[1] * (15 - a) + (rgb >> 8 & 255) * a) / 15);
    p[2] = (uint8_t)((p[2] * (15 - a) + (rgb >> 16 & 255) * a) / 15);
}
static void box(int x, int y, int w, int h, uint32_t rgb, int a) { for (int i = x; i < x + w; i++) for (int j = y; j < y + h; j++) dot(i, j, rgb, a); }
/* Two looks, black and white, chosen with SELECT and kept in tema.txt. */
static int g_light;
static struct { uint32_t ink, soft, faint, line, bar, shade; } C;
static void theme_set(int light) {
    g_light = light;
    if (light) { C.ink = 0x1A1D24; C.soft = 0x4A515E; C.faint = 0x8A919E; C.line = 0x30343C; C.bar = 0xFFFFFF; C.shade = 0xB8BEC8; }
    else { C.ink = 0xFFFFFF; C.soft = 0xB8BEC8; C.faint = 0x788090; C.line = 0xFFFFFF; C.bar = 0x000000; C.shade = 0x000000; }
}
#define THEME RT_SD_DIR "/tema.txt"
static void theme_read(void) {
    char c = 'n';
    FILE *f = fopen(THEME, "rb");
    if (f) { if (fread(&c, 1, 1, f) != 1) c = 'n'; fclose(f); }
    theme_set(c == 'b');
}
static void theme_write(void) {
    FILE *f = fopen(THEME, "r+b");
    if (!f) f = fopen(THEME, "wb");
    if (f) { fwrite(g_light ? "blanco\n" : "negro \n", 1, 7, f); fclose(f); }
}
static inline float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
/* how much of the pixel at distance d (inside: negative) of an edge is covered */
static inline float cover(float d) { return clamp01(0.5f - d); }
static void blend(int x, int y, uint32_t rgb, float a) {
    if (a <= 0 || (unsigned)x >= W || (unsigned)y >= H) return;
    uint8_t *p = g_c + (x * H + H - 1 - y) * 3;
    for (int k = 0; k < 3; k++) { const float v = (float)(rgb >> (k * 8) & 255); p[k] = (uint8_t)((float)p[k] + (v - (float)p[k]) * a + 0.5f); }
}
static float round_box(float px, float py, float cx, float cy, float hw, float hh, float r) {
    const float dx = fabsf(px - cx) - hw + r, dy = fabsf(py - cy) - hh + r;
    const float ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0, in = dx > dy ? dx : dy;
    return sqrtf(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
}
static void panel(int x, int y, int w, int h, float r, uint32_t rgb, float a) {
    for (int i = x - 1; i <= x + w; i++) for (int j = y - 1; j <= y + h; j++)
        blend(i, j, rgb, a * cover(round_box((float)i + 0.5f, (float)j + 0.5f, (float)x + (float)w / 2, (float)y + (float)h / 2, (float)w / 2, (float)h / 2, r)));
}
/* a smooth outline, with a glow of g pixels around it */
static void outline(int x, int y, int w, int h, float r, uint32_t rgb, float a, int g) {
    for (int i = x - g - 1; i <= x + w + g; i++) for (int j = y - g - 1; j <= y + h + g; j++) {
        const float d = round_box((float)i + 0.5f, (float)j + 0.5f, (float)x + (float)w / 2, (float)y + (float)h / 2, (float)w / 2, (float)h / 2, r);
        if (d < -2) { j += h > 12 && j > y + 4 && j < y + h - 8 && i > x + 4 && i < x + w - 5 ? h - 12 - (j - y) > 0 ? h - 12 - (j - y) : 0 : 0; continue; }
        float v = cover(fabsf(d - 0.2f) - 0.7f);
        if (g && d > 0) { const float q = 1 - d / (float)g; if (q > 0 && q * q * 0.35f > v) v = q * q * 0.35f; }
        blend(i, j, rgb, a * v);
    }
}
/* a soft background and three thin, clean waves. Neighbouring shades are mixed point by point, so no steps show. */
static void background(void) {
    static const uint8_t bayer[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    const float top = g_light ? 250 : 10, low = g_light ? 214 : 44, sheet = g_light ? -7 : 7, edge = g_light ? -46 : 80;
    for (int x = 0; x < W; x++) {
        const float u = (float)x / W;
        const float w[3] = { 176 + 22 * sinf(u * 4.0f + 0.5f), 190 + 18 * sinf(u * 4.9f + 2.2f), 168 + 30 * sinf(u * 2.9f + 3.7f) };
        uint8_t *p = g_c + (x * H + H - 1) * 3;
        for (int y = 0; y < H; y++, p -= 3) {
            const float t = (float)y / H;
            float v = top + (low - top) * t * t, l = 0;
            for (int k = 0; k < 3; k++) {
                const float d = (float)y + 0.5f - w[k];
                v += sheet * clamp01(d + 0.5f);
                const float e = clamp01(1.1f - fabsf(d)) * (0.35f + 0.65f * u * (1.6f - u));
                if (e > l) l = e;
            }
            v += edge * l;
            const float q = ((float)bayer[y & 3][x & 3] + 0.5f) / 16;
            for (int k = 0; k < 3; k++) { const float c = v + (k == 0 ? (g_light ? 3 : 5) : 0) + q; p[k] = (uint8_t)(c < 0 ? 0 : c > 255 ? 255 : c); }
        }
    }
}
static int texel(const TGLP_s *t, int sheet, int x, int y) {
    if (x < 0 || y < 0 || x >= t->sheetWidth || y >= t->sheetHeight) return 0;
    const uint32_t m = (uint32_t)((x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3);
    const uint32_t i = (uint32_t)((y >> 3) * (t->sheetWidth >> 3) + (x >> 3)) * 64 + m;
    const uint8_t b = ((const uint8_t *)fontGetGlyphSheetTex(NULL, sheet))[i >> 1];
    return i & 1 ? b >> 4 : b & 15;
}
/* one line, at most w wide; returns its width. size: height in pixels */
static int text(int x, int y, int w, float size, uint32_t rgb, const char *s) {
    if (!g_font) return 0;
    const TGLP_s *t = fontGetGlyphInfo(NULL);
    const float k = size / t->cellHeight;
    float at = (float)x;
    for (const uint8_t *p = (const uint8_t *)s; *p && *p != '\n';) {
        uint32_t code;
        const ssize_t n = decode_utf8(&code, p);
        if (n <= 0) { p++; continue; }
        p += n;
        fontGlyphPos_s g;
        fontCalcGlyphPos(&g, NULL, fontGlyphIndexFromCodePoint(NULL, code), 0, k, k);
        if (at + g.xAdvance > x + w) break;
        const float u0 = g.texcoord.left * t->sheetWidth, v0 = (1 - g.texcoord.top) * t->sheetHeight;
        const int gw = (int)(g.width + 1);
        for (int i = 0; i < gw; i++) for (int j = 0; j < (int)size; j++) {
            /* mean of 2 x 2 points inside the pixel */
            int a = 0;
            for (int q = 0; q < 4; q++) a += texel(t, g.sheetIndex, (int)(u0 + ((float)i + 0.25f + 0.5f * (q & 1)) / k), (int)(v0 + ((float)j + 0.25f + 0.5f * (q >> 1)) / k));
            a = (a + 2) / 4;
            if (a) dot((int)(at + g.xOffset + 0.5f) + i, y + j, rgb, a);
        }
        at += g.xAdvance;
    }
    return (int)at - x;
}
/* the same, smaller if it would not fit */
static void text_fit(int x, int y, int w, float size, uint32_t rgb, const char *s) {
    if (!g_font) return;
    float all = 0;
    const float k = size / fontGetGlyphInfo(NULL)->cellHeight;
    for (const uint8_t *p = (const uint8_t *)s; *p && *p != '\n';) {
        uint32_t code;
        const ssize_t n = decode_utf8(&code, p);
        if (n <= 0) { p++; continue; }
        p += n;
        fontGlyphPos_s g;
        fontCalcGlyphPos(&g, NULL, fontGlyphIndexFromCodePoint(NULL, code), 0, k, k);
        all += g.xAdvance;
    }
    if (all > w - 1) size = size * (float)(w - 2) / all < 11 ? 11 : size * (float)(w - 2) / all;
    text(x, y, w, size, rgb, s);
}
/* a PNG scaled down to fit w x h */
static void picture(int x, int y, int w, int h, const uint8_t *png, uint32_t size) {
    png_image im;
    memset(&im, 0, sizeof(im));
    im.version = PNG_IMAGE_VERSION;
    uint8_t *px = NULL;
    if (png && size && png_image_begin_read_from_memory(&im, png, size)) {
        im.format = PNG_FORMAT_RGBA;
        if (im.width <= 512 && im.height <= 512 && (px = malloc(PNG_IMAGE_SIZE(im))) && !png_image_finish_read(&im, NULL, px, 0, NULL)) { free(px); px = NULL; }
    }
    if (!px) { panel(x, y, w, h, 3, C.shade, 0.45f); png_image_free(&im); return; }
    for (int i = 0; i < w; i++) for (int j = 0; j < h; j++) {
        const uint8_t *q = px + ((uint32_t)j * im.height / (uint32_t)h * im.width + (uint32_t)i * im.width / (uint32_t)w) * 4;
        dot(x + i, y + j, (uint32_t)q[0] << 16 | (uint32_t)q[1] << 8 | q[2], q[3] >> 4);
    }
    free(px);
}
static int begin(void) {
    u8 l = CFG_LANGUAGE_EN;
    if (R_SUCCEEDED(cfguInit())) { CFGU_GetSystemLanguage(&l); cfguExit(); }
    g_es = l == CFG_LANGUAGE_ES || l == CFG_LANGUAGE_PT;
    if (rt_language == 3) g_es = 1;
    if (!g_font) g_font = R_SUCCEEDED(fontEnsureMapped());
    if (gfxGetScreenFormat(GFX_TOP) != GSP_BGR8_OES) return 0;
    theme_read();
    return (g_c = malloc(W * H * 3)) != NULL;
}
static void end(void) { free(g_c); g_c = NULL; }
static void show(void) {
    uint8_t *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    memcpy(fb, g_c, W * H * 3);
    GSPGPU_FlushDataCache(fb, W * H * 3);
    gfxScreenSwapBuffers(GFX_TOP, false);
    gspWaitForVBlank();
}
static void save_picture(void) {
    static int n;
    char path[64];
    snprintf(path, sizeof(path), RT_SD_DIR "/ui_%02d.ppm", n++);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6 400 240 255\n");
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { const uint8_t *p = g_c + (x * H + H - 1 - y) * 3; const uint8_t c[3] = { p[2], p[1], p[0] }; fwrite(c, 1, 3, f); }
    fclose(f);
}
/* waits for a button; 0: the program is to end */
static uint32_t button(void) {
    if (rt_ui_keys) {
        save_picture();
        const char c = *rt_ui_keys ? *rt_ui_keys++ : 'A';
        svcSleepThread(100000000);
        return c == 'U' ? KEY_DUP : c == 'D' ? KEY_DDOWN : c == 'B' ? KEY_B : c == 'S' ? KEY_SELECT : KEY_A;
    }
    hidSetRepeatParameters(20, 6);
    while (aptMainLoop()) {
        hidScanInput();
        const uint32_t d = hidKeysDown(), r = hidKeysDownRepeat() & (KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT);
        if (d | r) return d | r;
        gspWaitForVBlank();
    }
    return 0;
}
static void release(void) { for (int i = 0; i < 60 && aptMainLoop() && (hidScanInput(), hidKeysHeld()); i++) gspWaitForVBlank(); }
static void footer(const char *s) { text(12, 221, W - 24, 15, C.soft, s); }
static void header(const char *s) { text(12, 5, 250, 18, C.ink, s); }

/* --- the games on the card --- */
typedef struct { char path[256], id[16], title[96]; uint8_t *icon; uint32_t icon_size; uint32_t mb; int plays; } Game;
#define MAX_GAMES 32
static int iso_find(FILE *f, uint32_t lba, uint32_t size, const char *name, uint32_t *flba, uint32_t *fsize) {
    static uint8_t s[2048];
    for (uint32_t at = 0; at < size && at < 65536; at += 2048) {
        if (fseek(f, (long)((lba + at / 2048) * 2048u), SEEK_SET) || fread(s, 1, 2048, f) != 2048) return 0;
        for (uint32_t i = 0; i < 2048 && s[i] >= 34 && i + s[i] <= 2048; i += s[i]) {
            const uint32_t n = s[i + 32];
            if (n < strlen(name) || strncasecmp((const char *)s + i + 33, name, strlen(name)) || (n > strlen(name) && s[i + 33 + strlen(name)] != ';')) continue;
            memcpy(flba, s + i + 2, 4); memcpy(fsize, s + i + 10, 4);
            return 1;
        }
    }
    return 0;
}
static uint8_t *iso_load(FILE *f, uint32_t dl, uint32_t ds, const char *name, uint32_t max, uint32_t *size) {
    uint32_t l, n;
    uint8_t *b;
    if (!iso_find(f, dl, ds, name, &l, &n) || !n || n > max || !(b = malloc(n + 1))) return NULL;
    if (fseek(f, (long)(l * 2048u), SEEK_SET) || fread(b, 1, n, f) != n) { free(b); return NULL; }
    b[n] = 0;
    *size = n;
    return b;
}
static void sfo_text(const uint8_t *b, uint32_t n, const char *key, char *out, size_t max) {
    uint32_t h[5];
    if (n < 20) return;
    memcpy(h, b, 20);
    for (uint32_t i = 0; i < h[4] && 20 + i * 16 + 16 <= n; i++) {
        uint16_t k; uint32_t d;
        memcpy(&k, b + 20 + i * 16, 2); memcpy(&d, b + 32 + i * 16, 4);
        if (h[2] + k >= n || h[3] + d >= n || strcmp((const char *)b + h[2] + k, key)) continue;
        snprintf(out, max, "%s", (const char *)b + h[3] + d);
        for (char *c = out; *c; c++) if (*c == '\n') *c = ' ';
    }
}
static int game_read(Game *g, const char *path) {
    memset(g, 0, sizeof(*g));
    FILE *f = fopen(path, "rb");
    uint8_t s[190];
    if (!f) return 0;
    snprintf(g->path, sizeof(g->path), "%s", path);
    const char *n = strrchr(path, '/');
    snprintf(g->title, sizeof(g->title), "%s", n ? n + 1 : path);
    if (!fseek(f, 0, SEEK_END)) g->mb = (uint32_t)ftell(f) >> 20;
    uint32_t rl, rs, dl, ds, z;
    if (!fseek(f, 16 * 2048, SEEK_SET) && fread(s, 1, sizeof(s), f) == sizeof(s) && !memcmp(s + 1, "CD001", 5)) {
        memcpy(&rl, s + 158, 4); memcpy(&rs, s + 166, 4);
        if (iso_find(f, rl, rs, "PSP_GAME", &dl, &ds)) {
            uint8_t *b = iso_load(f, dl, ds, "PARAM.SFO", 65536, &z);
            if (b) { sfo_text(b, z, "TITLE", g->title, sizeof(g->title)); sfo_text(b, z, "DISC_ID", g->id, sizeof(g->id)); free(b); }
            g->icon = iso_load(f, dl, ds, "ICON0.PNG", 512 << 10, &g->icon_size);
        }
    }
    fclose(f);
#ifdef RT_MULTI_GAME
    g->plays = !strcmp(g->id, "UCES01401") || !strcmp(g->id, "ULES01372");
#else
    g->plays = !strcmp(g->id, RT_COMPAT_ID);
#endif
    return 1;
}
static int by_title(const void *a, const void *b) {
    const Game *x = a, *y = b;
    return x->plays != y->plays ? y->plays - x->plays : strcasecmp(x->title, y->title);
}
/* The mark of the games: a pad, drawn from round shapes with smooth edges */
static float circle(float x, float y, float cx, float cy, float r) { return sqrtf((x - cx) * (x - cx) + (y - cy) * (y - cy)) - r; }
static float meld(float a, float b, float k) { const float h = clamp01(0.5f + 0.5f * (b - a) / k); return b + (a - b) * h - k * h * (1 - h); }
static void pad_icon(int cx, int cy, float s) {  /* s: half the width */
    const int k = (int)s + 8;
    for (int i = -k; i <= k; i++) for (int j = -k; j <= k; j++) {
        const float x = ((float)i + 0.5f) / s, y = ((float)j + 0.5f) / s, m = fabsf(x);
        float d = round_box(x, y, 0, -0.12f, 0.62f, 0.30f, 0.26f);
        d = meld(d, circle(m, y, 0.60f, -0.02f, 0.36f), 0.10f);
        /* the handles lean outwards */
        const float t = clamp01(((m - 0.62f) * 0.16f + (y - 0.05f) * 0.44f) / (0.16f * 0.16f + 0.44f * 0.44f));
        d = meld(d, sqrtf((m - 0.62f - 0.16f * t) * (m - 0.62f - 0.16f * t) + (y - 0.05f - 0.44f * t) * (y - 0.05f - 0.44f * t)) - (0.25f - 0.06f * t), 0.08f);
        /* holes: cross, four buttons, two sticks, the middle */
        float o = fminf(round_box(x, y, -0.55f, -0.12f, 0.19f, 0.058f, 0.02f), round_box(x, y, -0.55f, -0.12f, 0.058f, 0.19f, 0.02f));
        o = fminf(o, fminf(fminf(circle(x, y, 0.55f, -0.26f, 0.066f), circle(x, y, 0.55f, 0.02f, 0.066f)), fminf(circle(x, y, 0.41f, -0.12f, 0.066f), circle(x, y, 0.69f, -0.12f, 0.066f))));
        o = fminf(o, fabsf(circle(m, y, 0.25f, 0.10f, 0.105f)) - 0.022f);
        o = fminf(o, round_box(m, y, 0.10f, -0.20f, 0.05f, 0.022f, 0.02f));
        const float a = cover(d * s) * (1 - cover(o * s));
        const float glow = d > 0 ? clamp01(1 - d * s / 7) : 0;
        if (glow > 0) blend(cx + i, cy + j, g_light ? 0xFFFFFF : 0x9FB4D8, glow * glow * 0.30f);
        blend(cx + i, cy + j, C.ink, a);
    }
}
static void clock_and_battery(void) {
    char t[48];
    const time_t now = time(NULL);
    const struct tm *tm = localtime(&now);
    if (tm) { strftime(t, sizeof(t), g_es ? "%d/%m   %H:%M" : "%m/%d   %H:%M", tm); text(272, 6, 92, 15, C.ink, t); }
    static u8 level = 5;
    if (R_SUCCEEDED(ptmuInit())) { PTMU_GetBatteryLevel(&level); ptmuExit(); }
    outline(367, 9, 22, 11, 2.5f, C.ink, 1, 0);
    panel(390, 12, 2, 5, 1, C.ink, 1);
    if (level) panel(369, 11, level * 18 / 5, 7, 1, level > 1 ? C.ink : 0xE05040, 1);
}
static void category_row(void) {
    pad_icon(92, 42, 25);
    text(74, 66, 80, 14, C.ink, T("Juego", "Game"));
}
static char g_selected_game_id[16] = RT_COMPAT_ID;
const char *rt_ui_game_id(void) { return g_selected_game_id; }
const char *rt_ui_pick_game(void) {
    static const char *const dirs[] = { RT_SD_DIR, "sdmc:/3ds/pw-psp", "sdmc:/psp", "sdmc:/psp/iso", "sdmc:/iso", "sdmc:/roms/psp", "sdmc:" };
    static char path[256];
    if (!begin()) { snprintf(g_selected_game_id, sizeof(g_selected_game_id), "%s", RT_COMPAT_ID); return RT_SD_DIR "/" RT_DISC_NAME; }
    Game *g = calloc(MAX_GAMES, sizeof(Game));
    int n = 0, at = 0;
    const char *r = NULL;
    background(); category_row(); clock_and_battery(); show();
    for (size_t d = 0; g && d < sizeof(dirs) / sizeof(*dirs); d++) {
        char dir[64];
        snprintf(dir, sizeof(dir), "%s/", dirs[d]);
        DIR *o = opendir(dir);
        struct dirent *e;
        while (o && n < MAX_GAMES && (e = readdir(o))) {
            const size_t l = strlen(e->d_name);
            char p[256];
            if (l < 5 || strcasecmp(e->d_name + l - 4, ".iso") || (size_t)snprintf(p, sizeof(p), "%s%s", dir, e->d_name) >= sizeof(p)) continue;
            n += game_read(&g[n], p);
        }
        if (o) closedir(o);
    }
    if (n) qsort(g, (size_t)n, sizeof(Game), by_title);
    printf("[menu] %d imagenes de juego\n", n);
    for (;;) {
        char t[160];
        background();
        category_row();
        if (!n) {
            text(60, 110, 330, 18, C.ink, T("No hay juegos.", "There are no games."));
            text(60, 134, 330, 15, C.soft, T("Pon la ISO en la carpeta  " RT_SD_DIR "/", "Put the ISO into  /3ds/gow-psp/"));
        }
        for (int i = at - 1; i <= at + 2; i++) {  /* the one before stands above the row, those that follow below */
            if (i < 0 || i >= n) continue;
            const int on = i == at, w = on ? 108 : 72, h = on ? 60 : 40, x = 92 - w / 2, y = on ? 86 : i < at ? -12 : 156 + (i - at - 1) * 46;
            if (on) outline(x - 2, y - 2, w + 4, h + 4, 3, C.line, 1, 6);
            picture(x, y, w, h, g[i].icon, g[i].icon_size);
            if (on) {
                text_fit(160, 92, 230, 19, C.ink, g[i].title);
                for (int q = 0; q < 230; q++) blend(160 + q, 115, C.line, 0.75f * clamp01((float)(230 - q) / 90));
                snprintf(t, sizeof(t), "%s   %lu MB", g[i].id, (unsigned long)g[i].mb);
                text(160, 121, 230, 15, C.soft, t);
                if (!g[i].plays) text(160, 137, 230, 14, g_light ? 0xB05A10 : 0xFFC070, T("No compatible", "Not supported"));
            } else if (i > at) text_fit(142, y + (i == at + 2 ? 1 : 11), 200, 16, C.faint, g[i].title);
        }
        clock_and_battery();
        text(n ? 190 : 232, 222, 206, 14, C.soft, n ? T("A Iniciar    B Salir    SELECT Tema", "A Start    B Leave    SELECT Theme") : T("B Salir    SELECT Tema", "B Leave    SELECT Theme"));
        show();
        const uint32_t k = button();
        if (!k || k & KEY_B) break;
        if (k & KEY_SELECT) { theme_set(!g_light); theme_write(); continue; }
        if (k & KEY_DUP && at > 0) at--;
        if (k & KEY_DDOWN && at + 1 < n) at++;
        if (k & (KEY_A | KEY_START) && n) {
            if (g[at].plays) { snprintf(path, sizeof(path), "%s", g[at].path); snprintf(g_selected_game_id, sizeof(g_selected_game_id), "%s", g[at].id); r = path; break; }
            panel(20, 80, 360, 84, 6, g_light ? 0xF6F7F9 : 0x14171E, 0.97f); outline(20, 80, 360, 84, 6, C.line, 0.8f, 5);
            text(32, 88, 340, 17, C.ink, T("Este juego no funciona aquí", "This game does not work here"));
            text_fit(32, 110, 340, 15, C.soft, "Juego incluido: " RT_GAME_NAME " (" RT_COMPAT_ID ")");
            text(32, 144, 340, 15, C.ink, "A OK");
            show();
            if (!button()) break;
        }
    }
    if (r) { memset(g_c, 0, W * H * 3); text(150, 108, 240, 20, C.ink, T("Cargando...", "Loading...")); show(); }
    for (int i = 0; g && i < n; i++) free(g[i].icon);
    free(g);
    end();
    release();
    return r;
}

/* --- the PSP's list of saves --- */
int rt_ui_pick_slot(int save, UiSlot *s, int n, int at) {
    if (n < 1) return -1;
    rt_ge3ds_idle();
    if (!begin()) return at;
    int r = -1;
    for (;;) {
        char t[96];
        background();
        header(save ? T("Guardar partida", "Save") : T("Cargar partida", "Load"));
        for (int i = at - 1; i <= at + 1; i++) {
            if (i < 0 || i >= n) continue;
            const int on = i == at, w = on ? 144 : 90, h = on ? 80 : 50, x = on ? 12 : 39, y = on ? 81 : i < at ? 28 : 164;
            if (s[i].used) picture(x, y, w, h, s[i].icon, s[i].icon_size);
            else { panel(x, y, w, h, 3, C.shade, 0.35f); text(x + w / 2 - (on ? 28 : 20), y + h / 2 - 9, w, on ? 17 : 13, C.faint, T("Vacía", "Empty")); }
            outline(x - 2, y - 2, w + 4, h + 4, 3, C.line, on ? 1 : 0.3f, on ? 6 : 0);
        }
        snprintf(t, sizeof(t), T("Casilla %d de %d", "Slot %d of %d"), at + 1, n);
        text(170, 32, 220, 16, C.soft, t);
        const UiSlot *e = &s[at];
        if (e->used) {
            text_fit(170, 56, 222, 20, C.ink, e->title);
            text(170, 80, 222, 15, C.soft, e->date);
            for (int q = 0; q < 222; q++) blend(170 + q, 98, C.line, 0.75f * clamp01((float)(222 - q) / 90));
            int y = 104;
            for (const char *p = e->detail; p && *p && y < 200; y += 18) { text_fit(170, y, 224, 16, C.ink, p); p = strchr(p, '\n'); if (p) p++; }
        } else text(170, 90, 222, 19, C.ink, T("Casilla libre", "Free slot"));
        footer(save ? T("A: guardar aquí    Cruceta: elegir    B: cancelar", "A: save here    D-Pad: choose    B: cancel")
                    : T("A: cargar    Cruceta: elegir    B: cancelar", "A: load    D-Pad: choose    B: cancel"));
        show();
        const uint32_t k = button();
        if (!k || k & KEY_B) break;
        if (k & KEY_DUP) at = (at + n - 1) % n;
        if (k & KEY_DDOWN) at = (at + 1) % n;
        if (k & KEY_A) {
            if (!save && !e->used) continue;
            if (save && e->used) {
                panel(50, 85, 300, 70, 6, g_light ? 0xF6F7F9 : 0x14171E, 0.97f); outline(50, 85, 300, 70, 6, C.line, 0.8f, 5);
                text(64, 94, 276, 17, C.ink, T("Ya hay una partida en esta casilla.", "This slot holds a save."));
                text(64, 113, 276, 17, C.ink, T("¿Sobrescribirla?", "Overwrite it?"));
                text(64, 134, 276, 15, C.soft, T("A: sí      B: no", "A: yes      B: no"));
                show();
                const uint32_t q = button();
                if (!q) break;
                if (!(q & KEY_A)) continue;
            }
            r = at;
            panel(110, 100, 180, 40, 6, g_light ? 0xF6F7F9 : 0x14171E, 0.97f); outline(110, 100, 180, 40, 6, C.line, 0.8f, 5);
            text(134, 110, 150, 19, C.ink, save ? T("Guardando...", "Saving...") : T("Cargando...", "Loading..."));
            show();
            break;
        }
    }
    end();
    release();
    return r;
}
void rt_ui_note(const char *title, const char *txt) {
    rt_ge3ds_idle();
    if (!begin()) return;
    background();
    panel(20, 70, 360, 90, 6, g_light ? 0xF6F7F9 : 0x14171E, 0.97f); outline(20, 70, 360, 90, 6, C.line, 0.8f, 5);
    text(34, 80, 336, 20, C.ink, title);
    int y = 106;
    for (const char *p = txt; p && *p && y < 150; y += 18) { text(34, y, 336, 15, C.soft, p); p = strchr(p, '\n'); if (p) p++; }
    footer("A: OK");
    show();
    button();
    end();
    release();
}
/* --- lower-screen live dashboard (320x240, zero heap, ~1 Hz update) --- */
#define BW 320
#define BH 240
static int g_perf_mode;   /* 0: Auto, 1: Fluido (320x240 max FPS), 2: Nitido (400x240) */
/* While a game runs the bottom screen is black and its light off, and nothing is drawn there. A tap shows the panel until
 * PANEL_MS after the last one. */
#define PANEL_MS 6000
static volatile int g_hidden = 1;
static int g_lcd;                  /* the service that switches the light is there */
static volatile int g_backlight = 1;   /* as last switched */
static volatile int g_light_hold;  /* the system has the screens (HOME menu), or the game is over */
static u64 g_panel_until;
static void panel_light(int on) {
    if (!g_lcd || (g_light_hold && !on)) return;
    /* The service is held only for the call: the HOME menu wants it too, and with it held here (from 2026-12-31 02:06
     * on) going to the menu stood still for ever. */
    if (R_FAILED(gspLcdInit())) return;
    if (R_SUCCEEDED(on ? GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM) : GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM))) g_backlight = on;
    gspLcdExit();
}
static int g_panel_dirty;
static int g_touch_idle = 20;
static uint64_t g_panel_frame;
static uint32_t g_panel_btns = 0xFFFFFFFFu;
static u8 g_bat_lvl = 5, g_bat_chg = 0;
static u64 g_bat_t;

static inline uint16_t rgb565(uint32_t rgb) {
    return (uint16_t)(((rgb >> 19) & 31u) << 11 | ((rgb >> 10) & 63u) << 5 | ((rgb >> 3) & 31u));
}

static inline void b_put(uint8_t *fb, int fmt565, int x, int y, uint32_t rgb) {
    if ((unsigned)x >= BW || (unsigned)y >= BH) return;
    const int idx = x * BH + (BH - 1 - y);
    if (fmt565) ((uint16_t *)fb)[idx] = rgb565(rgb);
    else {
        uint8_t *p = fb + idx * 3;
        p[0] = (uint8_t)(rgb & 255); p[1] = (uint8_t)((rgb >> 8) & 255); p[2] = (uint8_t)((rgb >> 16) & 255);
    }
}

static void b_rect(uint8_t *fb, int fmt565, int x, int y, int w, int h, uint32_t rgb) {
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > BW ? BW : x + w, y1 = y + h > BH ? BH : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    if (fmt565) {
        const uint16_t c = rgb565(rgb);
        for (int i = x0; i < x1; i++) {
            uint16_t *col = (uint16_t *)fb + i * BH + (BH - 1 - y0);
            for (int j = y0; j < y1; j++, col--) *col = c;
        }
    } else {
        const uint8_t b = (uint8_t)(rgb & 255), g = (uint8_t)((rgb >> 8) & 255), r = (uint8_t)((rgb >> 16) & 255);
        for (int i = x0; i < x1; i++) {
            uint8_t *col = fb + (i * BH + (BH - 1 - y0)) * 3;
            for (int j = y0; j < y1; j++, col -= 3) { col[0] = b; col[1] = g; col[2] = r; }
        }
    }
}

static void b_border(uint8_t *fb, int fmt565, int x, int y, int w, int h, uint32_t rgb) {
    b_rect(fb, fmt565, x, y, w, 1, rgb);
    b_rect(fb, fmt565, x, y + h - 1, w, 1, rgb);
    b_rect(fb, fmt565, x, y, 1, h, rgb);
    b_rect(fb, fmt565, x + w - 1, y, 1, h, rgb);
}

static int b_text(uint8_t *fb, int fmt565, int x, int y, int w, float size, uint32_t fg, uint32_t bg, const char *s) {
    if (!g_font) return 0;
    const TGLP_s *t = fontGetGlyphInfo(NULL);
    const float k = size / t->cellHeight, inv_k = 1.0f / k;
    const int fg_r = (int)((fg >> 16) & 255), fg_g = (int)((fg >> 8) & 255), fg_b = (int)(fg & 255);
    const int bg_r = (int)((bg >> 16) & 255), bg_g = (int)((bg >> 8) & 255), bg_b = (int)(bg & 255);
    uint32_t lut[16];
    for (int a = 1; a < 16; a++) {
        const uint32_t r = (uint32_t)((bg_r * (15 - a) + fg_r * a) / 15);
        const uint32_t g = (uint32_t)((bg_g * (15 - a) + fg_g * a) / 15);
        const uint32_t b = (uint32_t)((bg_b * (15 - a) + fg_b * a) / 15);
        lut[a] = (r << 16) | (g << 8) | b;
    }
    float at = (float)x;
    const int ih = (int)size;
    for (const uint8_t *p = (const uint8_t *)s; *p && *p != '\n';) {
        uint32_t code;
        const ssize_t n = decode_utf8(&code, p);
        if (n <= 0) { p++; continue; }
        p += n;
        fontGlyphPos_s g;
        fontCalcGlyphPos(&g, NULL, fontGlyphIndexFromCodePoint(NULL, code), 0, k, k);
        if (at + g.xAdvance > x + w) break;
        const float u0 = g.texcoord.left * t->sheetWidth, v0 = (1.0f - g.texcoord.top) * t->sheetHeight;
        const int gw = (int)(g.width + 1), xbase = (int)(at + g.xOffset + 0.5f);
        for (int i = 0; i < gw; i++) {
            const int tx = (int)(u0 + ((float)i + 0.5f) * inv_k);
            for (int j = 0; j < ih; j++) {
                const int a = texel(t, g.sheetIndex, tx, (int)(v0 + ((float)j + 0.5f) * inv_k));
                if (a) b_put(fb, fmt565, xbase + i, y + j, lut[a]);
            }
        }
        at += g.xAdvance;
    }
    return (int)at - x;
}

static void panel_poll_battery(void) {
    const u64 now = osGetTime();
    if (g_bat_t && now - g_bat_t < 20000) return;
    g_bat_t = now;
    if (R_SUCCEEDED(ptmuInit())) {
        PTMU_GetBatteryLevel(&g_bat_lvl);
        PTMU_GetBatteryChargeState(&g_bat_chg);
        ptmuExit();
    }
}

static void panel_apply_perf(void) {
#ifdef RT_PRX_LOADER
    { extern float g_lod_min; g_lod_min = g_perf_mode == 1 ? 4.0f : 0; }
#endif
    if (g_perf_mode == 0) { g_width_fixed = 0; g_detail_fixed = -1; }
#ifdef RT_PRX_LOADER
    /* never fewer columns: they only blur the letters, the chip has time to spare; small pieces go instead */
    else if (g_perf_mode == 1) { g_width_fixed = 400; g_detail_fixed = 2; }
#else
    else if (g_perf_mode == 1) { g_width_fixed = 320; g_detail_fixed = 2; }
#endif
    else { g_width_fixed = 400; g_detail_fixed = 0; }
}

static void panel_black(void) {  /* both buffers */
    for (int i = 0; i < 2; i++) {
        uint8_t *fb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL);
        if (!fb) return;
        const uint32_t bytes = BW * BH * (gfxGetScreenFormat(GFX_BOTTOM) == GSP_RGB565_OES ? 2u : 3u);
        memset(fb, 0, bytes);
        GSPGPU_FlushDataCache(fb, bytes);
        gfxScreenSwapBuffers(GFX_BOTTOM, false);
        svcSleepThread(20000000);
    }
}
static void panel_draw(float fps, float frame_ms, uint32_t play_sec, uint32_t buttons) {
    uint8_t *fb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL);
    if (!fb) return;
    const GSPGPU_FramebufferFormat fmt = gfxGetScreenFormat(GFX_BOTTOM);
    const int fmt565 = (fmt == GSP_RGB565_OES);
    const uint32_t bytes = BW * BH * (fmt565 ? 2u : 3u);
    panel_poll_battery();

    char buf[96];
    const uint32_t bat_col = g_bat_chg ? 0x38BDF8 : g_bat_lvl <= 1 ? 0xEF4444 : g_bat_lvl == 2 ? 0xF59E0B : 0x22C55E;

    const uint32_t BG = 0x0B0F17, CARD = 0x131A26, LINE = 0x243044, INK = 0xF1F5F9, SOFT = 0x94A3B8;
    b_rect(fb, fmt565, 0, 0, BW, BH, BG);

    /* 1. Top status bar: game title, real clock, battery indicator */
    b_rect(fb, fmt565, 0, 0, BW, 27, 0x101722);
    b_rect(fb, fmt565, 0, 27, BW, 1, LINE);
    const int is_pw = !strcmp(g_selected_game_id, "ULES01372");
    b_text(fb, fmt565, 8, 6, 168, 14, 0xE2E8F0, 0x101722, is_pw ? "MGS: PEACE WALKER" : "GOD OF WAR: GHOST OF SPARTA");

    const time_t now = time(NULL);
    const struct tm *tm = localtime(&now);
    if (tm) {
        strftime(buf, sizeof(buf), "%H:%M", tm);
        b_text(fb, fmt565, 184, 6, 44, 14, SOFT, 0x101722, buf);
    }
    if (g_bat_lvl <= 1 && !g_bat_chg) {
        b_rect(fb, fmt565, 228, 4, 86, 19, 0x451218);
        b_border(fb, fmt565, 228, 4, 86, 19, 0xEF4444);
        b_text(fb, fmt565, 234, 6, 78, 13, 0xFCA5A5, 0x451218, "¡BAT. BAJA!");
    } else {
        b_text(fb, fmt565, 230, 7, 36, 12, g_bat_chg ? 0x38BDF8 : SOFT, 0x101722, g_bat_chg ? "CARG" : "BAT");
        b_border(fb, fmt565, 266, 7, 42, 13, SOFT);
        b_rect(fb, fmt565, 308, 10, 3, 7, SOFT);
        for (int b = 0; b < 5; b++)
            b_rect(fb, fmt565, 269 + b * 7, 9, 5, 9, b < g_bat_lvl ? bat_col : 0x1E293B);
    }

    /* 2. Live FPS & GPU performance card */
    b_rect(fb, fmt565, 8, 34, 304, 72, CARD);
    b_border(fb, fmt565, 8, 34, 304, 72, LINE);
    const uint32_t fps_col = fps >= 26.5f ? 0x22C55E : fps >= 21.0f ? 0xEAB308 : 0xF97316;
    snprintf(buf, sizeof(buf), "%.1f FPS", (double)(fps > 60.0f ? 60.0f : fps));
    b_text(fb, fmt565, 16, 40, 100, 18, fps_col, CARD, buf);
    snprintf(buf, sizeof(buf), "%.1f ms/cuadro", (double)frame_ms);
    b_text(fb, fmt565, 110, 43, 105, 13, SOFT, CARD, buf);
    snprintf(buf, sizeof(buf), "%02lu:%02lu", (unsigned long)(play_sec / 60), (unsigned long)(play_sec % 60));
    b_text(fb, fmt565, 262, 43, 44, 13, INK, CARD, buf);

    /* FPS smoothness bar (0..30 FPS) */
    b_rect(fb, fmt565, 16, 62, 288, 7, 0x0B0F17);
    int bar_w = (int)(fps * 288.0f / 30.0f + 0.5f);
    if (bar_w < 2) bar_w = 2;
    if (bar_w > 288) bar_w = 288;
    b_rect(fb, fmt565, 16, 62, bar_w, 7, fps_col);

    int gw = 400, gdet = 0;
    float gpu_ms = 0, tr_ms = 0;
    uint32_t draws = 0, vram_kb = 0;
    rt_ge3ds_hud_info(&gw, &gdet, &gpu_ms, &tr_ms, &draws, &vram_kb);
    snprintf(buf, sizeof(buf), "Res %dx240  |  Chip %.1f ms  |  Núcleo2 %.1f ms", gw, (double)gpu_ms, (double)tr_ms);
    b_text(fb, fmt565, 16, 73, 290, 12, INK, CARD, buf);
    snprintf(buf, sizeof(buf), "Dibujos: %lu  |  VRAM tex: %lu KB  |  Detalle: %s",
             (unsigned long)draws, (unsigned long)vram_kb, gdet == 0 ? "Alto" : gdet == 1 ? "Medio" : "Rápido");
    b_text(fb, fmt565, 16, 88, 290, 12, SOFT, CARD, buf);

    /* 3. Physical controls monitor (confirms zero phantom inputs) */
    b_rect(fb, fmt565, 8, 111, 304, 28, CARD);
    b_border(fb, fmt565, 8, 111, 304, 28, LINE);
    b_text(fb, fmt565, 14, 118, 66, 12, SOFT, CARD, "Mando 3DS:");
    static const struct { uint32_t bit; const char *lbl; int x, w; } k_ind[] = {
        { PSP_LTRIGGER, "L", 82, 16 }, { PSP_RTRIGGER, "R", 101, 16 },
        { PSP_UP, "ARR", 120, 28 }, { PSP_DOWN, "ABA", 150, 28 },
        { PSP_LEFT, "IZQ", 180, 26 }, { PSP_RIGHT, "DER", 208, 28 },
        { PSP_SQUARE, "Y", 239, 15 }, { PSP_TRIANGLE, "X", 256, 15 },
#ifdef RT_PRX_LOADER
        { PSP_CROSS, "B", 273, 15 }, { PSP_CIRCLE, "A", 290, 15 },
#else
        { PSP_CIRCLE, "B", 273, 15 }, { PSP_CROSS, "A", 290, 15 },
#endif
    };
    for (size_t i = 0; i < sizeof(k_ind) / sizeof(k_ind[0]); i++) {
        const int on = (buttons & k_ind[i].bit) != 0;
        const uint32_t cbg = on ? 0x1D4ED8 : 0x0B0F17;
        b_rect(fb, fmt565, k_ind[i].x, 116, k_ind[i].w, 18, cbg);
        b_text(fb, fmt565, k_ind[i].x + 3, 118, k_ind[i].w - 2, 12, on ? 0xFFFFFF : 0x475569, cbg, k_ind[i].lbl);
    }

    /* 4. Three safe debounced utility buttons (never send PSP game inputs) */
    /* Button 1: Performance mode */
    const uint32_t p_bg = g_perf_mode == 1 ? 0x143828 : g_perf_mode == 2 ? 0x172B4D : CARD;
    const uint32_t p_bd = g_perf_mode == 1 ? 0x22C55E : g_perf_mode == 2 ? 0x38BDF8 : LINE;
    b_rect(fb, fmt565, 8, 145, 102, 50, p_bg);
    b_border(fb, fmt565, 8, 145, 102, 50, p_bd);
    b_text(fb, fmt565, 15, 151, 90, 12, SOFT, p_bg, "RENDIMIENTO");
    b_text(fb, fmt565, 15, 169, 90, 15, INK, p_bg, g_perf_mode == 0 ? "AUTO" : g_perf_mode == 1 ? "MÁX. FPS" : "NÍTIDO");

    /* Button 2: Audio mute toggle */
    const uint32_t a_bg = rt_audio_silent ? 0x3B181E : CARD;
    const uint32_t a_bd = rt_audio_silent ? 0xF43F5E : LINE;
    b_rect(fb, fmt565, 115, 145, 94, 50, a_bg);
    b_border(fb, fmt565, 115, 145, 94, 50, a_bd);
    b_text(fb, fmt565, 123, 151, 80, 12, SOFT, a_bg, "SONIDO");
    b_text(fb, fmt565, 123, 169, 80, 15, rt_audio_silent ? 0xFDA4AF : 0x4ADE80, a_bg, rt_audio_silent ? "SILENCIO" : "ACTIVO");

    /* Button 3: Battery-saver dark bottom screen */
    b_rect(fb, fmt565, 214, 145, 98, 50, CARD);
    b_border(fb, fmt565, 214, 145, 98, 50, LINE);
    b_text(fb, fmt565, 222, 151, 84, 12, SOFT, CARD, "PANEL");
    b_text(fb, fmt565, 222, 169, 84, 15, 0xFBBF24, CARD, "OCULTAR");

    /* 5. Quick physical controls reference */
    b_rect(fb, fmt565, 0, 202, BW, 38, 0x090D14);
    b_rect(fb, fmt565, 0, 202, BW, 1, LINE);
    if (is_pw) {
        b_text(fb, fmt565, 10, 207, 300, 12, SOFT, 0x090D14, "Deslizante: mover  |  X B Y A: cámara  |  L: apuntar");
        b_text(fb, fmt565, 10, 222, 300, 12, 0x64748B, 0x090D14, "Menús: B acepta, A vuelve  |  R: CQC / armas  |  HOME: salir");
    } else {
        b_text(fb, fmt565, 10, 207, 300, 12, SOFT, 0x090D14, "Cruceta: Magias | R: Ira de Thera | L+R: Esquivar");
        b_text(fb, fmt565, 10, 222, 300, 12, 0x64748B, 0x090D14, "Táctil de juego desactivado (sin toques fantasma)");
    }

    GSPGPU_FlushDataCache(fb, bytes);
    gfxScreenSwapBuffers(GFX_BOTTOM, false);
}

void rt_ui_panel_end(void);
void rt_ui_panel(void) {
    if (!g_font) g_font = R_SUCCEEDED(fontEnsureMapped());
    gfxSetDoubleBuffering(GFX_BOTTOM, true);
    g_touch_idle = 20;
    g_panel_frame = 0;
    g_panel_dirty = 1;
    panel_apply_perf();
    g_hidden = 1;
    g_light_hold = 0;
    /* The Old 2DS is one panel behind two windows, with one light, the bottom's: without it both would be dark */
    extern int rt_3ds_model(void);
    const int one_light = rt_3ds_model() == 3;
    if (!g_lcd && !one_light && R_SUCCEEDED(gspLcdInit())) { g_lcd = 1; gspLcdExit(); }
    if (g_lcd) { static int once; if (!once) { once = 1; atexit(rt_ui_panel_end); } }  /* (never left dark, whatever way it ends) */
    printf("[ui] pantalla de abajo negra, luz %s\n", g_lcd ? "apagada" : one_light ? "encendida (Old 2DS: es la misma que la de arriba)" : "sin control");
}
static struct { Thread th; LightEvent go; volatile int busy; float fps, ms; uint32_t sec, btns; int tried; } PT;
/* the system takes the screens (1) or gives them back (0) */
void rt_ui_panel_system(int taken) {
    if (!g_lcd) return;
    if (taken) {  /* nothing of the panel's may be under way when the screens change hands */
        g_light_hold = 1;
        for (int i = 0; i < 100 && PT.busy; i++) svcSleepThread(2000000);
        panel_light(1);
    }
    else { g_light_hold = 0; g_backlight = 1; g_panel_dirty = 1; }  /* (the light may be on again) */
}

void rt_ui_panel_touch(int held, int tx, int ty) {
    if (!held) {
        if (g_touch_idle < 100) g_touch_idle++;
        return;
    }
    /* Require 12 consecutive frames of zero touch before accepting a tap: prevents resistive
     * digitizer drift, stuck touches, or shell flex from repeating or misfiring. */
    const int prev_idle = g_touch_idle;
    g_touch_idle = 0;
    if (prev_idle < 12) return;
    if (tx < 12 || tx >= BW - 12 || ty < 12 || ty >= BH - 12) return;

    g_panel_until = osGetTime() + PANEL_MS;
    if (g_hidden) { g_hidden = 0; g_panel_dirty = 1; return; }  /* this tap only wakes it */
    if (ty >= 145 && ty <= 195) {
        if (tx >= 8 && tx <= 110) {
            g_perf_mode = (g_perf_mode + 1) % 3;
            panel_apply_perf();
            g_panel_dirty = 1;
        } else if (tx >= 115 && tx <= 209) {
            rt_audio_silent = !rt_audio_silent;
            rt_audio_pause(rt_audio_silent);
            g_panel_dirty = 1;
        } else if (tx >= 214 && tx <= 312) {
            g_hidden = 1;
            g_panel_dirty = 1;
        }
    }
}

/* Drawing the panel takes 25 to 30 ms, most of a picture's time: on the console every 60th one came late for it, seen as
 * a jerk every 3 seconds. A thread of the second core does it, in what the list translator and the voices leave free. */
static void panel_update(float fps, float ms, uint32_t sec, uint32_t btns) {
    if (g_hidden) { panel_light(0); panel_black(); }
    else { panel_draw(fps, ms, sec, btns); if (!g_backlight) { svcSleepThread(20000000); panel_light(1); } }
}
static void panel_thread(void *arg) {
    (void)arg;
    for (;;) {
        LightEvent_Wait(&PT.go);
        panel_update(PT.fps, PT.ms, PT.sec, PT.btns);
        __dmb();
        PT.busy = 0;
    }
}
void rt_ui_panel_tick(uint64_t frame, float fps, float frame_ms, uint32_t play_sec, uint32_t buttons) {
    /* Refresh once every ~2 seconds (60 frames) or immediately on utility touch, saving Core 0 CPU. */
    if (!g_hidden && osGetTime() > g_panel_until) { g_hidden = 1; g_panel_dirty = 1; }
    if (!g_panel_dirty && (g_hidden || frame - g_panel_frame < 60)) return;
    if (!PT.tried) {
        int32_t prio = 0x30;
        PT.tried = 1;
        LightEvent_Init(&PT.go, RESET_ONESHOT);
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        PT.th = threadCreate(panel_thread, NULL, 16 << 10, prio + 4 > 0x3F ? 0x3F : prio + 4, 1, true);
        printf("[ui] panel: %s\n", PT.th ? "en el nucleo 2" : "en el del juego");
    }
    if (PT.th && PT.busy) return;
    g_panel_dirty = 0;
    g_panel_frame = frame;
    g_panel_btns = buttons;
    if (!PT.th) { panel_update(fps, frame_ms, play_sec, buttons); return; }
    PT.fps = fps; PT.ms = frame_ms; PT.sec = play_sec; PT.btns = buttons;
    PT.busy = 1;
    __dmb();
    LightEvent_Signal(&PT.go);
}
void rt_ui_panel_end(void) {
    g_light_hold = 1;
    for (int i = 0; i < 200 && PT.busy; i++) svcSleepThread(2000000);
    if (g_lcd) { panel_light(1); g_lcd = 0; }
}
#endif
