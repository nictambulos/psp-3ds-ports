/* Native C HLE acceleration for Peace Walker's zlibdec.prx (standard zlib 1.2.3).
 * Replaces the slow MIPS-interpreted inflate() loop with native ARM11/x86 libz,
 * cutting ~135M interpreted instructions (~86% of boot time) down to <1 ms. */
#ifdef RT_PRX_LOADER
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>

#include "rt_kernel.h"

#define MAX_ZSTREAMS 16
#define Z_MAGIC_BASE 0x5A4C4900u

typedef struct {
    int used;
    uint32_t guest_strm;
    z_stream z;
} ZSlot;

static ZSlot g_zslots[MAX_ZSTREAMS];
static uint64_t g_zlib_calls, g_zlib_bytes_out;

static ZSlot *zslot_find(uint32_t guest_strm) {
    for (int i = 0; i < MAX_ZSTREAMS; i++)
        if (g_zslots[i].used && g_zslots[i].guest_strm == guest_strm) return &g_zslots[i];
    return NULL;
}

static ZSlot *zslot_alloc(uint32_t guest_strm) {
    ZSlot *s = zslot_find(guest_strm);
    if (s) {
        inflateEnd(&s->z);
        memset(&s->z, 0, sizeof(s->z));
        return s;
    }
    for (int i = 0; i < MAX_ZSTREAMS; i++) {
        if (!g_zslots[i].used) {
            memset(&g_zslots[i], 0, sizeof(g_zslots[i]));
            g_zslots[i].used = 1;
            g_zslots[i].guest_strm = guest_strm;
            return &g_zslots[i];
        }
    }
    return NULL;
}

static void sync_in(z_stream *z, uint32_t gs) {
    uint32_t ni = rt_r32(gs + 0x00), ai = rt_r32(gs + 0x04);
    uint32_t no = rt_r32(gs + 0x0C), ao = rt_r32(gs + 0x10);
    z->next_in = (ai && ni) ? (Bytef *)rt_ptr(ni) : Z_NULL;
    z->avail_in = ai;
    z->total_in = rt_r32(gs + 0x08);
    z->next_out = (ao && no) ? (Bytef *)rt_ptr(no) : Z_NULL;
    z->avail_out = ao;
    z->total_out = rt_r32(gs + 0x14);
}

static void sync_out(const z_stream *z, uint32_t gs, uint32_t orig_ni, uint32_t orig_ai,
                     uint32_t orig_no, uint32_t orig_ao) {
    uint32_t used_in = orig_ai - z->avail_in;
    uint32_t used_out = orig_ao - z->avail_out;
    if (orig_ni) rt_w32(gs + 0x00, orig_ni + used_in);
    rt_w32(gs + 0x04, z->avail_in);
    rt_w32(gs + 0x08, (uint32_t)z->total_in);
    if (orig_no) rt_w32(gs + 0x0C, orig_no + used_out);
    rt_w32(gs + 0x10, z->avail_out);
    rt_w32(gs + 0x14, (uint32_t)z->total_out);
    rt_w32(gs + 0x30, (uint32_t)z->adler);
    g_zlib_bytes_out += used_out;
}

static void z_inflate_init2(RtCtx *c, int wbits) {
    uint32_t gs = A0;
    if (!gs) RET((uint32_t)Z_STREAM_ERROR);
    ZSlot *s = zslot_alloc(gs);
    if (!s) RET((uint32_t)Z_MEM_ERROR);
    sync_in(&s->z, gs);
    int r = inflateInit2(&s->z, wbits);
    if (r == Z_OK) {
        rt_w32(gs + 0x18, 0);
        rt_w32(gs + 0x1C, Z_MAGIC_BASE | (uint32_t)(s - g_zslots));
        rt_w32(gs + 0x08, 0);
        rt_w32(gs + 0x14, 0);
    } else {
        s->used = 0;
        rt_w32(gs + 0x1C, 0);
    }
    g_zlib_calls++;
    RET((uint32_t)r);
}

static void hle_zlib_inflateInit_(RtCtx *c)  { z_inflate_init2(c, MAX_WBITS); }
static void hle_zlib_inflateInit2_(RtCtx *c) { z_inflate_init2(c, (int32_t)A1); }

static void hle_zlib_inflate(RtCtx *c) {
    uint32_t gs = A0;
    int flush = (int32_t)A1;
    if (!gs) RET((uint32_t)Z_STREAM_ERROR);
    ZSlot *s = zslot_find(gs);
    if (!s) RET((uint32_t)Z_STREAM_ERROR);
    uint32_t ni = rt_r32(gs + 0x00), ai = rt_r32(gs + 0x04);
    uint32_t no = rt_r32(gs + 0x0C), ao = rt_r32(gs + 0x10);
    sync_in(&s->z, gs);
    int r = inflate(&s->z, flush);
    sync_out(&s->z, gs, ni, ai, no, ao);
    if (r == Z_STREAM_END || r == Z_OK) rt_w32(gs + 0x18, 0);
    g_zlib_calls++;
    RET((uint32_t)r);
}

static void hle_zlib_inflateEnd(RtCtx *c) {
    uint32_t gs = A0;
    if (!gs) RET((uint32_t)Z_STREAM_ERROR);
    ZSlot *s = zslot_find(gs);
    if (!s) RET((uint32_t)Z_STREAM_ERROR);
    int r = inflateEnd(&s->z);
    s->used = 0;
    rt_w32(gs + 0x1C, 0);
    g_zlib_calls++;
    RET((uint32_t)r);
}

static void hle_zlib_uncompress(RtCtx *c) {
    uint32_t dest_a = A0, destlen_a = A1, src_a = A2, srclen = A3;
    if (!dest_a || !destlen_a || !src_a) RET((uint32_t)Z_STREAM_ERROR);
    uLongf dlen = (uLongf)rt_r32(destlen_a);
    int r = uncompress((Bytef *)rt_ptr(dest_a), &dlen, (const Bytef *)rt_ptr(src_a), (uLong)srclen);
    rt_w32(destlen_a, (uint32_t)dlen);
    g_zlib_calls++;
    g_zlib_bytes_out += (uint64_t)dlen;
    RET((uint32_t)r);
}

HleFn rt_zlib_hle_lookup(const char *lib, uint32_t nid) {
    if (!lib || strcmp(lib, "zlibdec") != 0) return NULL;
    switch (nid) {
    case 0x18CB51ABu: return hle_zlib_inflateInit_;
    case 0x68A48E69u: return hle_zlib_inflateInit2_;
    case 0x216D1BF1u: return hle_zlib_inflate;
    case 0x461C7724u: return hle_zlib_inflateEnd;
    case 0x85C2B45Du: return hle_zlib_uncompress;
    default: return NULL;
    }
}
#endif
