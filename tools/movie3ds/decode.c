/* decode MOVIE.PMF OUT [CHANNEL]: a PSP movie's pictures and sound, by the runtime's own player (runtime/rt_mpeg.c, rt_mpeg_test)
 * and nothing else of the runtime, which the .exe's compiler for Windows does not take. OUT "-": only the pictures, to the
 * standard output, for encode.c; "+FILE.wav": only the sound. What follows is what the player asks of a game, never used here. */
#include <stdio.h>
#include <stdlib.h>
#include "rt_frames.h"
#include "rt_ge.h"
#include "rt_host.h"
#include "rt_kernel.h"

uint8_t *rt_mem;
void k_eat(uint64_t us) { (void)us; }
int32_t k_wait(int type, int id, uint64_t timeout_us) { (void)type; (void)id; (void)timeout_us; return 0; }
uint32_t rt_call_guest(RtCtx *c, uint32_t addr, int nargs, const uint32_t *args) { (void)c; (void)addr; (void)nargs; (void)args; return 0; }
int rt_frames_write_png_rgba(const char *path, const uint8_t *rgba) { (void)path; (void)rgba; return 0; }
void rt_ge_cpu_wrote(uint32_t addr, uint32_t pitch, int w, int h, int bpp) { (void)addr; (void)pitch; (void)w; (void)h; (void)bpp; }
void rt_log(const char *fmt, ...) { (void)fmt; }
void rt_host_movie_playing(int on) { (void)on; }
int rt_host_take_movie_skip(void) { return 0; }
uint8_t *rt_read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc(n > 0 ? (size_t)n : 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    *size = (size_t)n;
    return buf;
}
int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "decode MOVIE.PMF OUT [CHANNEL]\n"); return 2; }
    return rt_mpeg_test(argv[1], argv[2], argc > 3 ? atoi(argv[3]) : 0);
}
