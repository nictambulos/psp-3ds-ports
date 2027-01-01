#include "rt_h264dec.h"
#include <stdlib.h>

struct RtH264Dec { int unused; };
RtH264Dec *rt_h264dec_open(void) { return NULL; }
void rt_h264dec_close(RtH264Dec *d) { free(d); }
int rt_h264dec_decode(RtH264Dec *d, const uint8_t *au, int size, RtH264Pic *pic) {
    (void)d; (void)au; (void)size; (void)pic; return -1;
}
