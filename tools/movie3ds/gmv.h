/* GMV: movies for the Old 3DS. The graphics chip does the work of the decoder: a picture is made of 8 x 8 blocks that
 * are copied from the picture before (moved, brightened or darkened) or drawn new from an ETC1 texture. The processor
 * only turns the block list into rectangles.
 *
 * File: GmvHeader, then one packet per picture. All numbers are little-endian. A packet is
 *   GmvPacket, etc1[(full * 4 + quarter) * 8], modes[nmodes], params[nparams], audio[tracks][audio bytes],
 * padded to a multiple of 8 bytes. Blocks go row by row. Modes, one byte each:
 *   0x80 | n         n + 1 blocks copied from the same place (n <= 127)
 *   0x00 | mask      moved copy (dx, dy: 2 signed bytes); the quarters in mask (1 left top, 2 right top, 4 left bottom,
 *                    8 right bottom) are drawn over it from the next 4 x 4 ETC1 blocks
 *   0x10             new: the next group of four ETC1 blocks
 *   0x11             new, half resolution: one 4 x 4 ETC1 block drawn 8 x 8
 *   0x12, 0x13       moved copy (dx, dy) plus / minus a colour (r, g, b)
 * The ETC1 blocks of whole groups come first, then the single ones; both in block order. Their bytes are in the
 * chip's order.
 * Audio: IMA ADPCM, per track: left state, right state (int16 sample, uint8 index, uint8 0), then bytes with the left
 * sample in the low half and the right one in the high half. */
#pragma once
#include <stdint.h>

#define GMV_MAGIC 0x31564D47u /* GMV1 */
#define GMV_BW 50
#define GMV_BH 28
#define GMV_W (GMV_BW * 8)
#define GMV_H (GMV_BH * 8)
#define GMV_MAX_TRACKS 5
#define GMV_MAX_PACKET 65536
typedef struct {
    uint32_t magic, pictures, rate_num, rate_den;   /* pictures per second = num / den */
    uint32_t audio_rate, tracks, max_packet, max_audio;  /* max_audio: samples per picture */
    uint8_t track_id[8];                            /* audio channel of the PSMF stream */
    uint32_t reserved[6];
} GmvHeader;
typedef struct {
    uint32_t bytes;               /* of the whole packet */
    uint16_t full, quarter;       /* ETC1: groups of four blocks, single blocks */
    uint16_t nmodes, nparams;
    uint16_t samples, reserved;   /* of sound, per side */
} GmvPacket;
