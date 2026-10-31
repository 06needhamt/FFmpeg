/*
 * AMAREC AMV2 decoder
 * Copyright (c) 2026 Tom Needham
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/**
 * @file
 * AMAREC AMV2 video decoder.
 *
 * AMV2 is the first generation of the capture codec AmaRecTV writes; it is
 * not the RIFF/MJPEG "Actions Media Video" decoded by the amv decoder.
 *
 * A packet is one record, optionally followed by an auxiliary block:
 *
 *   uint8  tag[4]      "AMDB" (keyframe) or "AMDC" (inter frame)
 *   uint32 size        record size including these 8 bytes
 *   uint8  payload[size - 8]
 *   uint8  aux[...]    mode C only; begins with its own uint32 length
 *
 * Pictures are kept as a stream of coding units.  Two layouts exist, both
 * 8 pixels wide at a time and bottom-up in the vendor's output buffer:
 *
 *   RGB   a 24 byte unit covers 4x2 pixels as B, G and R planes of 8 bytes
 *   YUY2  a 32 byte unit covers 8x2 pixels as 16 luma, 8 Cb and 8 Cr bytes
 *
 * The decoder outputs the units as they are: RGB24 for the RGB layout and
 * YUYV422 for the YUY2 one.
 *
 * A frame is raw (a keyframe holding its units) or coded in one of three
 * modes, told apart by the stream format's shift (0: A, 1: B, 2: C) or, in
 * a bare stream, by which one parses:
 *
 *   A  a presence bit per group, then 4 byte literals
 *   B  a two bit code per group: unchanged, literal, 1 byte or 2 byte deltas
 *   C  lossy: an auxiliary map gives each 8 byte chunk of a frame two 4 byte
 *      halves with a class each, and the payload holds what the classes
 *      consume, unit by unit
 *
 * Both walk the units in order, six (RGB) or eight (YUY2) groups of four
 * bytes to a unit.  An inter frame applies them to the previous frame.  A
 * keyframe predicts each group from the group before it in its plane block,
 * the first one from where the unit before left off.
 *
 * Mode C keeps its state as the RGB layout's Y, Pb and Pr (the YUY2 layout's
 * units are its own state), every add wrapping modulo 256, and shows a
 * picture in which each half that was coded is clamped to 0..255 instead.
 * The next frame predicts from the state, never from the picture.
 */

#include <string.h>

#include "libavutil/common.h"
#include "libavutil/imgutils.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"

#define AMV2_TAG_KEY   MKTAG('A', 'M', 'D', 'B')
#define AMV2_TAG_INTER MKTAG('A', 'M', 'D', 'C')

/** Largest side the codec takes. */
#define AMV2_MAX_SIDE  4096

/** A raw frame may be followed by this many zero bytes. */
#define AMV2_TRAILER   8

enum AMV2Profile {
    AMV2_PROFILE_UNKNOWN = -1,
    AMV2_PROFILE_RGB,       ///< 24 byte units, 4x2 pixels, RGB24 out
    AMV2_PROFILE_YUY2,      ///< 32 byte units, 8x2 pixels, YUYV422 out
};

enum AMV2Mode {
    AMV2_MODE_UNKNOWN = -1,
    AMV2_MODE_A,
    AMV2_MODE_B,
    AMV2_NB_AB_MODES,
};

/** Token layout of modes A and B. */
typedef struct AMV2Token {
    uint8_t token_bytes;    ///< bytes of the unit's token
    uint8_t code_bits;      ///< bits of each group's code in it
    uint8_t cost[4];        ///< payload bytes each code consumes
} AMV2Token;

static const AMV2Token amv2_modes[AMV2_NB_AB_MODES] = {
    [AMV2_MODE_A] = { 1, 1, { 0, 4, 0, 0 } },   ///< 1 = literal
    [AMV2_MODE_B] = { 2, 2, { 0, 4, 1, 2 } },   ///< 1 = literal, 2 = 1, 3 = 2 bytes
};

/** The plane block each group of a unit belongs to, and the block's groups. */
static const struct {
    uint8_t lane[8];
    uint8_t begin[3], end[3];
} amv2_lanes[2] = {
    [AMV2_PROFILE_RGB]  = { { 0, 0, 1, 1, 2, 2 },
                            { 0, 2, 4 }, { 2, 4, 6 } },
    [AMV2_PROFILE_YUY2] = { { 0, 0, 0, 0, 1, 1, 2, 2 },
                            { 0, 4, 6 }, { 4, 6, 8 } },
};

/** The order the two-byte form spreads its four nibbles over the lanes. */
static const uint8_t amv2_nibble_order[4] = { 0, 2, 1, 3 };

/** Mode C: one map segment per chain, in all of a frame's chunks. */
#define AMV2_SEGMENTS 3
/** Mode C: bytes of a chunk, two halves of four. */
#define AMV2_CHUNK    8

/** How a profile's units divide into 8 byte chunks, chains and map segments. */
static const struct {
    uint8_t blocks;         ///< chunks to a unit
    uint8_t seg_of[4];      ///< map segment each chunk of a unit is listed in
    uint8_t chain_of[4];    ///< chain each chunk threads
    uint8_t prev_off[4];    ///< chunks back to the previous one of the chain
} amv2_cgeom[2] = {
    [AMV2_PROFILE_RGB]  = { 3, { 0, 1, 2, 0 }, { 0, 1, 2, 0 }, { 3, 3, 3, 0 } },
    [AMV2_PROFILE_YUY2] = { 4, { 0, 0, 1, 2 }, { 0, 0, 1, 2 }, { 3, 1, 4, 4 } },
};

/** Keyframe payload bytes per class, and the bits per lane of a class's code. */
static const uint8_t amv2_intra_cost[8] = { 0, 4, 1, 2, 3, 1, 2, 0 };
static const uint8_t amv2_intra_bits[8] = { 0, 0, 2, 4, 6, 2, 4, 0 };
/** Inter payload bytes per class, bits per lane, and delta scale as a shift. */
static const uint8_t amv2_inter_cost[8]  = { 0, 4, 1, 2, 1, 1, 2, 0 };
static const uint8_t amv2_inter_bits[8]  = { 0, 0, 2, 4, 2, 2, 4, 0 };
static const uint8_t amv2_inter_shift[8] = { 0, 0, 0, 3, 2, 1, 3, 0 };

/** Lane orders a class's fields take. */
static const uint8_t amv2_perm_id[4]  = { 0, 1, 2, 3 };
static const uint8_t amv2_perm_col[4] = { 0, 2, 1, 3 };   ///< an involution
static const uint8_t amv2_perm_rev[4] = { 3, 2, 1, 0 };
static const uint8_t *const amv2_intra_perm[8] = {
    amv2_perm_id, amv2_perm_id, amv2_perm_id, amv2_perm_col,
    amv2_perm_rev, amv2_perm_id, amv2_perm_col, amv2_perm_id,
};
static const uint8_t *const amv2_inter_perm[8] = {
    amv2_perm_id, amv2_perm_id, amv2_perm_id, amv2_perm_col,
    amv2_perm_id, amv2_perm_id, amv2_perm_col, amv2_perm_id,
};

/** One map segment's cursor, walked in step with the chunks it lists. */
typedef struct AMV2Cursor {
    const uint8_t *p, *end;
    size_t left;            ///< chunks still owed by the current byte
    uint8_t cls[2];         ///< its two classes
} AMV2Cursor;

typedef struct AMV2Context {
    AVClass *class;
    int interlace_opt;      ///< user option: -1 from the stream format

    int profile;            ///< enum AMV2Profile
    int mode;               ///< enum AMV2Mode, or unknown
    int interlace;          ///< swap rows 1 and 2 of every four

    int groups;             ///< groups of four bytes to a unit
    int unit_bytes;
    int units_per_row;      ///< units across the picture
    int n_rows;             ///< unit rows down it
    int blocks;             ///< chunks to a unit (mode C)
    size_t frame_bytes;     ///< bytes of one frame's units
    uint8_t *buf[2];        ///< frames' units, the last one decoded in buf[ref]
    int ref;                ///< index into buf of the last frame, or -1
    uint8_t *mstate;        ///< mode C: the wrapped state its next frame predicts from
    uint8_t *display;       ///< mode C: the clamped picture, as units
    uint8_t *scratch;       ///< mode C: RGB state primed from units
    int have_mstate;        ///< mstate follows from the last frame
} AMV2Context;

static av_cold int amv2_decode_close(AVCodecContext *avctx);

/** Frame bytes of a profile at the given size. */
static size_t amv2_frame_bytes(int profile, int width, int height)
{
    return (size_t)width * height * (profile == AMV2_PROFILE_RGB ? 3 : 2);
}

/** Fill in the geometry of a profile at the stream's size. */
static void amv2_geometry(AMV2Context *s, int profile, int width, int height)
{
    s->profile       = profile;
    s->groups        = profile == AMV2_PROFILE_RGB ? 6 : 8;
    s->unit_bytes    = 4 * s->groups;
    s->units_per_row = width / (profile == AMV2_PROFILE_RGB ? 4 : 8);
    s->n_rows        = height / 2;
    s->blocks        = amv2_cgeom[profile].blocks;
    s->frame_bytes   = amv2_frame_bytes(profile, width, height);
}

/**
 * Pin the profile: allocate its buffers and set the output format.
 */
static int amv2_set_profile(AVCodecContext *avctx, int profile)
{
    AMV2Context *s = avctx->priv_data;

    amv2_geometry(s, profile, avctx->width, avctx->height);
    avctx->pix_fmt = profile == AMV2_PROFILE_RGB ? AV_PIX_FMT_RGB24
                                                 : AV_PIX_FMT_YUYV422;

    for (int i = 0; i < 2; i++) {
        s->buf[i] = av_mallocz(s->frame_bytes);
        if (!s->buf[i])
            goto fail;
    }
    s->mstate  = av_mallocz(s->frame_bytes);
    s->display = av_mallocz(s->frame_bytes);
    if (profile == AMV2_PROFILE_RGB)
        s->scratch = av_mallocz(s->frame_bytes);
    if (!s->mstate || !s->display || (profile == AMV2_PROFILE_RGB && !s->scratch))
        goto fail;
    return 0;
fail:
     amv2_decode_close(avctx);
     s->profile = AMV2_PROFILE_UNKNOWN;
     avctx->pix_fmt = AV_PIX_FMT_NONE;
     return AVERROR(ENOMEM);
}

static av_cold int amv2_decode_init(AVCodecContext *avctx)
{
    AMV2Context *s = avctx->priv_data;
    int ret;

    if (avctx->width  < 8 || avctx->width  % 8 ||
        avctx->height < 4 || avctx->height % 4 ||
        avctx->width > AMV2_MAX_SIDE || avctx->height > AMV2_MAX_SIDE) {
        av_log(avctx, AV_LOG_ERROR, "Unsupported size %dx%d\n",
               avctx->width, avctx->height);
        return AVERROR_PATCHWELCOME;
    }
    if ((ret = av_image_check_size(avctx->width, avctx->height, 0, avctx)) < 0)
        return ret;

    s->profile   = AMV2_PROFILE_UNKNOWN;
    s->mode      = AMV2_MODE_UNKNOWN;
    s->ref       = -1;
    s->interlace = s->interlace_opt > 0;

    /* The stream format an AVI carries after its BITMAPINFOHEADER:
     * version, shift, input and coded fourcc, flags. */
    if (avctx->extradata_size >= 20) {
        const uint8_t *ed = avctx->extradata;
        const uint32_t coded = AV_RL32(ed + 12);
        const uint32_t shift = AV_RL32(ed + 4);
        const uint32_t flags = AV_RL32(ed + 16);

        if (coded == MKTAG('Y', '4', '2', '2'))
            ret = amv2_set_profile(avctx, AMV2_PROFILE_YUY2);
        else if (coded == MKTAG('R', 'G', '3', '2') ||
                 coded == MKTAG('Y', '4', '4', '4'))
            ret = amv2_set_profile(avctx, AMV2_PROFILE_RGB);
        else
            ret = 0;
        if (ret < 0)
            return ret;
        /* shifts 0-2 and 3-5 code modes A, B and C of the two layouts */
        if (shift < 6 && shift % 3 < AMV2_NB_AB_MODES)
            s->mode = shift % 3;
        if (s->interlace_opt < 0)
            s->interlace = !!(flags & 2);
    }

    return 0;
}

static av_cold int amv2_decode_close(AVCodecContext *avctx)
{
    AMV2Context *s = avctx->priv_data;

    av_freep(&s->buf[0]);
    av_freep(&s->buf[1]);
    av_freep(&s->mstate);
    av_freep(&s->display);
    av_freep(&s->scratch);
    return 0;
}

/**
 * RGB units to a picture: a permutation, no arithmetic.
 *
 * A pair of 24 byte units carries a 4x2 pixel area as B, G and R planes of
 * 8 bytes, each holding two 2x2 blocks side by side.  The unit rows run
 * bottom-up.
 */
static void amv2_rgb_to_picture(const uint8_t *units, uint8_t *dst,
                                ptrdiff_t linesize, int width, int height)
{
    for (int br = 0; br < height; br++) {
        const uint8_t *row = units + (size_t)(br >> 1) * (width / 4) * 24 +
                             2 * (br & 1);
        uint8_t *out = dst + (ptrdiff_t)(height - 1 - br) * linesize;

        for (int pc = 0; pc < width / 4; pc++) {
            const uint8_t *pair = row + (size_t)pc * 24;

            for (int q = 0; q < 2; q++) {
                for (int k = 0; k < 2; k++) {
                    const uint8_t *src = pair + 4 * q + k;

                    *out++ = src[16];   /* R */
                    *out++ = src[8];    /* G */
                    *out++ = src[0];    /* B */
                }
            }
        }
    }
}

/**
 * YUY2 units to a picture: unit row r covers the picture's rows 2r and
 * 2r + 1, top-down.  Byte 2i + j of a unit's luma is column i of line j,
 * and its chroma sits on the same lines, one sample per pixel pair.
 */
static void amv2_yuy2_to_picture(const uint8_t *units, uint8_t *dst,
                                 ptrdiff_t linesize, int width, int height)
{
    const int upr = width / 8;

    for (int ur = 0; ur < height / 2; ur++) {
        for (int j = 0; j < 2; j++) {
            const uint8_t *row = units + (size_t)ur * upr * 32;
            uint8_t *out = dst + (ptrdiff_t)(2 * ur + j) * linesize;

            for (int uc = 0; uc < upr; uc++) {
                const uint8_t *u = row + (size_t)uc * 32;

                for (int i = 0; i < 4; i++) {
                    *out++ = u[2 * (2 * i)     + j];
                    *out++ = u[16 + 2 * i      + j];
                    *out++ = u[2 * (2 * i + 1) + j];
                    *out++ = u[24 + 2 * i      + j];
                }
            }
        }
    }
}

/** Swap rows 1 and 2 of every four. */
static void amv2_interlace(uint8_t *dst, ptrdiff_t linesize, int row_bytes,
                           int height)
{
    for (int y = 1; y + 1 < height; y += 4) {
        uint8_t *a = dst + (ptrdiff_t)y * linesize;
        uint8_t *b = a + linesize;

        for (int x = 0; x < row_bytes; x++)
            FFSWAP(uint8_t, a[x], b[x]);
    }
}

/** Turn the bytes a code consumed into its group's four bytes. */
static void amv2_expand(const uint8_t *src, int cost, const uint8_t pred[4],
                        uint8_t dst[4])
{
    uint8_t v[4];

    switch (cost) {
    case 0:
        memcpy(v, pred, 4);
        break;
    case 4:
        memcpy(v, src, 4);
        break;
    case 1:
        /* four 2 bit deltas, -2..+1, lane i in bits 2i and 2i + 1 */
        for (int i = 0; i < 4; i++) {
            int d = (src[0] >> (2 * i)) & 3;

            v[i] = pred[i] + (d >= 2 ? d - 4 : d);
        }
        break;
    default: {
        /* four 4 bit deltas, -8..+7, in the order 0, 2, 1, 3 */
        const unsigned w = AV_RL16(src);

        for (int i = 0; i < 4; i++) {
            int d = (w >> (4 * amv2_nibble_order[i])) & 15;

            v[i] = pred[i] + (d >= 8 ? d - 16 : d);
        }
        break;
    }
    }
    memcpy(dst, v, 4);
}

/**
 * Walk the units of a mode A or B payload.
 *
 * Adds wrap modulo 256.  A keyframe predicts from its own previous groups,
 * its three predictor slots starting at zero once per frame and running on
 * from one unit row into the next.  Every group of an inter frame is a delta
 * on, or a literal over, the group `out` already holds.
 *
 * @param out  the frame's units, holding the previous frame for an inter
 *             frame, or NULL to only check that the payload parses
 * @return 0 if the payload is made of whole units and no byte is left over
 */
static int amv2_walk(const AMV2Context *s, int mode, int intra,
                     const uint8_t *payload, size_t len, uint8_t *out)
{
    const AMV2Token *m = &amv2_modes[mode];
    const uint8_t *lane = amv2_lanes[s->profile].lane;
    const unsigned mask = (1u << m->code_bits) - 1;
    const unsigned used = m->code_bits * s->groups;
    uint8_t pred[3][4] = { { 0 } };
    uint8_t codes[8];
    const uint8_t *src[8];
    size_t pos = 0;

    for (int u = 0; u < s->units_per_row * s->n_rows; u++) {
        uint32_t token = 0;

        if ((size_t)m->token_bytes > len - pos)
            return AVERROR_INVALIDDATA;
        for (int b = 0; b < m->token_bytes; b++)
            token |= (uint32_t)payload[pos + b] << (8 * b);
        pos += m->token_bytes;
        if (token >> used)
            return AVERROR_INVALIDDATA;     /* bits above the last group */

        /* group 0 is in the token's low bits */
        for (int g = 0; g < s->groups; g++) {
            const int code = (token >> (m->code_bits * g)) & mask;
            const int cost = m->cost[code];

            if ((size_t)cost > len - pos)
                return AVERROR_INVALIDDATA;
            codes[g] = code;
            src[g]   = payload + pos;
            pos     += cost;
        }
        if (!out)
            continue;

        if (!intra) {
            uint8_t *unit = out + (size_t)u * s->unit_bytes;

            for (int g = 0; g < s->groups; g++)
                if (codes[g])
                    amv2_expand(src[g], m->cost[codes[g]], unit + 4 * g,
                                unit + 4 * g);
        } else {
            uint8_t *unit = out + (size_t)u * s->unit_bytes;

            for (int g = 0; g < s->groups; g++) {
                const int l = lane[g];
                uint8_t *grp = unit + 4 * g;
                const uint8_t *base = g == amv2_lanes[s->profile].begin[l]
                                      ? pred[l] : grp - 4;

                amv2_expand(src[g], m->cost[codes[g]], base, grp);
                if (g + 1 == amv2_lanes[s->profile].end[l])
                    memcpy(pred[l], grp, 4);
            }
        }
    }
    return pos == len ? 0 : AVERROR_INVALIDDATA;
}

/** Black luma and grey chroma: what an inter frame without a reference adds to. */
static void amv2_neutral_frame(const AMV2Context *s, uint8_t *out)
{
    if (s->profile == AMV2_PROFILE_RGB) {
        memset(out, 0, s->frame_bytes);
        return;
    }
    for (int u = 0; u < s->units_per_row * s->n_rows; u++) {
        memset(out + (size_t)u * 32,      0x00, 16);
        memset(out + (size_t)u * 32 + 16, 0x80, 16);
    }
}

/**
 * Tell the layout and the mode from a payload that is neither raw nor mode C:
 * the first layout and mode, RGB before YUY2 and A before B, that it parses
 * as.  A layout and a mode already known are not asked again.
 */
static int amv2_detect(AVCodecContext *avctx, int intra,
                       const uint8_t *payload, size_t len)
{
    AMV2Context *s = avctx->priv_data;
    const int pinned = s->profile;
    int ret;

    for (int p = AMV2_PROFILE_RGB; p <= AMV2_PROFILE_YUY2; p++) {
        if (pinned != AMV2_PROFILE_UNKNOWN && pinned != p)
            continue;
        amv2_geometry(s, p, avctx->width, avctx->height);
        for (int mode = 0; mode < AMV2_NB_AB_MODES; mode++) {
            if (s->mode != AMV2_MODE_UNKNOWN && s->mode != mode)
                continue;
            if (amv2_walk(s, mode, intra, payload, len, NULL) < 0)
                continue;
            if (!s->buf[0] && (ret = amv2_set_profile(avctx, p)) < 0)
                return ret;
            s->mode = mode;
            return 0;
        }
    }
    s->profile = pinned;
    return AVERROR_INVALIDDATA;
}

/**
 * Decode one byte of mode C's map.
 *
 * A byte with the top bit set is a run of 1 to 64 chunks of class 1 (or class
 * 3 with the next bit also set), 0x40 | n a skip of n chunks of class 0, and
 * anything else one chunk with its two halves' classes in the low and next
 * three bits.  A count of 0 is 64.
 *
 * @return chunks the byte covers
 */
static size_t amv2_map_token(uint8_t b, uint8_t cls[2])
{
    if (b & 0x80) {
        cls[0] = cls[1] = (b & 0x40) ? 3 : 1;
        return (b & 0x3F) ? (b & 0x3F) : 64;
    }
    if (b & 0x40) {
        cls[0] = cls[1] = 0;
        return (b & 0x3F) ? (b & 0x3F) : 64;
    }
    cls[0] = b & 7;
    cls[1] = (b >> 3) & 7;
    return 1;
}

/**
 * The map's bytes: without its self-length prefix and without trailing zero
 * bytes, which are padding and not descriptors.
 */
static const uint8_t *amv2_map_body(const uint8_t *aux, size_t aux_len,
                                    const uint8_t **end)
{
    const uint8_t *p = aux, *e = aux + aux_len;

    if (aux_len >= 4 && AV_RL32(aux) == aux_len)
        p += 4;
    while (e > p && e[-1] == 0)
        e--;
    *end = e;
    return p;
}

/**
 * Tally a map, and position a cursor at the start of each segment.
 *
 * @param seg_start  first chunk of each segment, or NULL for the tally alone
 * @param chunks     receives the chunks the map covers
 * @param intra      receives the payload bytes of a keyframe it implies
 * @param inter      receives the payload bytes of an inter frame
 */
static void amv2_map_scan(const uint8_t *body, const uint8_t *end,
                          const size_t seg_start[AMV2_SEGMENTS],
                          uint64_t *chunks, uint64_t *intra, uint64_t *inter,
                          AMV2Cursor cur[AMV2_SEGMENTS])
{
    *chunks = *intra = *inter = 0;
    if (seg_start)
        for (int i = 0; i < AMV2_SEGMENTS; i++)
            cur[i] = (AMV2Cursor){ .p = end, .end = end };

    for (const uint8_t *p = body; p < end; p++) {
        uint8_t cls[2];
        const size_t n   = amv2_map_token(*p, cls);
        const uint64_t pos = *chunks;

        *chunks += n;
        *intra  += n * (amv2_intra_cost[cls[0]] + amv2_intra_cost[cls[1]]);
        *inter  += n * (amv2_inter_cost[cls[0]] + amv2_inter_cost[cls[1]]);
        if (!seg_start)
            continue;
        for (int i = 0; i < AMV2_SEGMENTS; i++) {
            if (seg_start[i] >= pos && seg_start[i] < pos + n)
                cur[i] = (AMV2Cursor){ .p = p + 1, .end = end,
                                       .left = pos + n - seg_start[i],
                                       .cls = { cls[0], cls[1] } };
        }
    }
}

/** The next chunk's classes: 0 once the map runs out, which a checked map never does. */
static void amv2_cursor_next(AMV2Cursor *c, uint8_t cls[2])
{
    while (!c->left) {
        if (c->p >= c->end) {
            cls[0] = cls[1] = 0;
            return;
        }
        c->left = amv2_map_token(*c->p++, c->cls);
    }
    c->left--;
    cls[0] = c->cls[0];
    cls[1] = c->cls[1];
}

/**
 * Split a code word into four signed, scaled, permuted lane deltas: field i
 * is bits `bits * i` of the little-endian word, and lane i takes field perm[i].
 */
static void amv2_deltas(const uint8_t *src, int nbytes, int bits, int shift,
                        const uint8_t perm[4], int d[4])
{
    const unsigned mask = (1u << bits) - 1;
    const unsigned sign = 1u << (bits - 1);
    unsigned w = 0;
    int f[4];

    for (int k = 0; k < nbytes; k++)
        w |= (unsigned)src[k] << (8 * k);
    for (int i = 0; i < 4; i++) {
        const unsigned v = (w >> (bits * i)) & mask;

        f[i] = (int)(v & (sign - 1)) - (int)(v & sign);
    }
    for (int i = 0; i < 4; i++)
        d[i] = f[perm[i]] * (1 << shift);
}

/**
 * Add four deltas to a base: the sum wraps into dst, and is clamped to
 * 0..255 into shown, which may be NULL.
 */
static void amv2_add_both(uint8_t dst[4], uint8_t *shown,
                          const uint8_t base[4], const int d[4])
{
    for (int i = 0; i < 4; i++) {
        const int v = base[i] + d[i];

        if (shown)
            shown[i] = av_clip_uint8(v);
        dst[i] = v;
    }
}

/**
 * Decode a keyframe's chunks.  Each half is a ladder of classes over one of
 * four chain bytes per segment, or over the half a unit row above.
 */
static void amv2_decode_intra(const AMV2Context *s, AMV2Cursor cur[AMV2_SEGMENTS],
                              const uint8_t *payload)
{
    static const uint8_t zero[AMV2_CHUNK];
    const size_t above = (size_t)s->units_per_row * s->blocks;
    const size_t units = (size_t)s->units_per_row * s->n_rows;
    const uint8_t *seg_of = amv2_cgeom[s->profile].seg_of;
    const uint8_t *chain_of = amv2_cgeom[s->profile].chain_of;
    uint8_t chain[AMV2_SEGMENTS][4] = { { 0 } };
    uint8_t *state = s->mstate, *display = s->display;
    size_t q = 0, b = 0;

    for (size_t u = 0; u < units; u++) {
        for (int j = 0; j < s->blocks; j++, b++) {
            uint8_t *blk = state + b * AMV2_CHUNK;
            const uint8_t *ab = b >= above ? state + (b - above) * AMV2_CHUNK : zero;
            uint8_t *ch = chain[chain_of[j]];
            uint8_t cls[2];

            amv2_cursor_next(&cur[seg_of[j]], cls);
            for (int h = 0; h < 2; h++) {
                const int c = cls[h];
                uint8_t *dst   = blk + 4 * h;
                uint8_t *shown = display + b * AMV2_CHUNK + 4 * h;
                const uint8_t *up = ab + 4 * h;
                int d[4];

                switch (c) {
                case 0:
                    memcpy(dst, ch, 4);
                    break;
                case 7:
                    memcpy(dst, up, 4);
                    break;
                case 1:
                    memcpy(dst, payload + q, 4);
                    break;
                default:
                    amv2_deltas(payload + q, amv2_intra_cost[c],
                                amv2_intra_bits[c], 0, amv2_intra_perm[c], d);
                    amv2_add_both(dst, shown, c <= 4 ? ch : up, d);
                    shown = NULL;
                    break;
                }
                if (shown)
                    memcpy(shown, dst, 4);
                q += amv2_intra_cost[c];
                memcpy(ch, dst, 4);
            }
        }
    }
}

/**
 * Decode an inter frame over the previous state, in place.
 *
 * The chain byte of a half is lane 0 of the half before it in chain order, as
 * decoded this frame, and before the first chunk of a chain it is 0.
 */
static void amv2_decode_inter(const AMV2Context *s, AMV2Cursor cur[AMV2_SEGMENTS],
                              const uint8_t *payload)
{
    const size_t units = (size_t)s->units_per_row * s->n_rows;
    const uint8_t *seg_of = amv2_cgeom[s->profile].seg_of;
    const uint8_t *prev_off = amv2_cgeom[s->profile].prev_off;
    uint8_t *state = s->mstate, *display = s->display;
    size_t q = 0, b = 0;

    for (size_t u = 0; u < units; u++) {
        for (int j = 0; j < s->blocks; j++, b++) {
            uint8_t *blk = state + b * AMV2_CHUNK;
            const int first = b < prev_off[j];
            const size_t pb = first ? 0 : b - prev_off[j];
            uint8_t cls[2];

            amv2_cursor_next(&cur[seg_of[j]], cls);
            for (int h = 0; h < 2; h++) {
                const int c = cls[h];
                uint8_t *dst   = blk + 4 * h;
                uint8_t *shown = display + b * AMV2_CHUNK + 4 * h;
                uint8_t cb;
                int d[4];

                if (!c)
                    continue;
                cb = h ? blk[0] : first ? 0 : state[pb * AMV2_CHUNK + 4];
                switch (c) {
                case 7:
                    memset(dst, cb, 4);
                    break;
                case 1:
                    memcpy(dst, payload + q, 4);
                    break;
                default: {
                    const uint8_t chain4[4] = { cb, cb, cb, cb };

                    amv2_deltas(payload + q, amv2_inter_cost[c],
                                amv2_inter_bits[c], amv2_inter_shift[c],
                                amv2_inter_perm[c], d);
                    amv2_add_both(dst, shown, c == 6 ? chain4 : dst, d);
                    shown = NULL;
                    break;
                }
                }
                if (shown)
                    memcpy(shown, dst, 4);
                q += amv2_inter_cost[c];
            }
        }
    }
}

/**
 * YPbPr to RGB as the vendor's decoder does it.  Green's two chroma terms
 * each round before they are summed.
 */
static void amv2_ypbpr_to_bgr(uint8_t y, uint8_t pb, uint8_t pr, uint8_t bgr[3])
{
    const int y64 = y * 64;
    const int b_t = (int)((pb * 58032u) >> 9) - 14508;
    const int r_t = (int)((pr * 45947u) >> 9) - 11487;
    const int gb  = (int)((pb * 11325u) >> 9) - 2831;
    const int gr  = (int)((pr * 23413u) >> 9) - 5853;

    bgr[0] = av_clip_uint8((y64 + b_t) >> 6);
    bgr[1] = av_clip_uint8((y64 - gb - gr) >> 6);
    bgr[2] = av_clip_uint8((y64 + r_t) >> 6);
}

static int amv2_term(uint8_t v, unsigned coef)
{
    return (v * coef) >> 9;
}

/** RGB to YPbPr as the vendor's encoder does it. */
static void amv2_bgr_to_ypbpr(uint8_t b, uint8_t g, uint8_t r, uint8_t ypbpr[3])
{
    const int y  = (amv2_term(r, 19589) + amv2_term(g, 38443) + amv2_term(b, 7504)) >> 7;
    const int pb = amv2_term(b, 32768) - amv2_term(g, 21706) - amv2_term(r, 11056) + 16384;
    const int pr = amv2_term(r, 32768) - amv2_term(g, 27414) - amv2_term(b, 5348) + 16384;

    ypbpr[0] = y;
    ypbpr[1] = ((unsigned)pb & 0xFFFF) >> 7;
    ypbpr[2] = ((unsigned)pr & 0xFFFF) >> 7;
}

/**
 * The RGB layout's state is three 8 byte blocks per unit of Pb, Pr and Y, its
 * units three of B, G and R; each block holds a left and a right 2x2 pixel
 * area, whose lanes the unit has in column order and the state in row order.
 */
static void amv2_state_to_units(const AMV2Context *s, const uint8_t *state,
                                uint8_t *units)
{
    for (size_t u = 0; u < (size_t)s->units_per_row * s->n_rows; u++) {
        uint8_t in[24];
        uint8_t *o = units + u * 24;

        memcpy(in, state + u * 24, 24);
        for (int h = 0; h < 2; h++) {
            for (int c = 0; c < 4; c++) {
                const int i = 4 * h + c, l = 4 * h + amv2_perm_col[c];
                uint8_t bgr[3];

                amv2_ypbpr_to_bgr(in[16 + i], in[i], in[8 + i], bgr);
                o[l]      = bgr[0];
                o[8 + l]  = bgr[1];
                o[16 + l] = bgr[2];
            }
        }
    }
}

static void amv2_state_from_units(const AMV2Context *s, const uint8_t *units,
                                  uint8_t *state)
{
    for (size_t u = 0; u < (size_t)s->units_per_row * s->n_rows; u++) {
        uint8_t in[24];
        uint8_t *o = state + u * 24;

        memcpy(in, units + u * 24, 24);
        for (int h = 0; h < 2; h++) {
            for (int c = 0; c < 4; c++) {
                const int i = 4 * h + c, l = 4 * h + amv2_perm_col[c];
                uint8_t ypbpr[3];

                amv2_bgr_to_ypbpr(in[l], in[8 + l], in[16 + l], ypbpr);
                o[i]      = ypbpr[1];
                o[8 + i]  = ypbpr[2];
                o[16 + i] = ypbpr[0];
            }
        }
    }
}

/**
 * The chunks of a frame in a layout: what a map has to add up to.
 */
static size_t amv2_chunks(int profile, int width, int height)
{
    return (size_t)width * height * (profile == AMV2_PROFILE_RGB ? 3 : 4) /
           (profile == AMV2_PROFILE_RGB ? 8 : 16);
}

/**
 * Decode a mode C record.
 *
 * Nothing is changed unless the map and the payload fit the frame exactly.
 *
 * @param cur    receives the frame's units, which the next frame's other
 *               modes predict from
 * @param shown  receives the units of the picture to show
 */
static int amv2_decode_c(AMV2Context *s, int key,
                         const uint8_t *payload, size_t len,
                         const uint8_t *aux, size_t aux_len,
                         uint8_t *cur, const uint8_t **shown)
{
    const size_t n = (size_t)s->units_per_row * s->n_rows;
    const size_t seg_start[AMV2_SEGMENTS] = {
        0,
        s->profile == AMV2_PROFILE_RGB ? n : 2 * n,
        s->profile == AMV2_PROFILE_RGB ? 2 * n : 3 * n,
    };
    AMV2Cursor cur_seg[AMV2_SEGMENTS];
    const uint8_t *end, *body = amv2_map_body(aux, aux_len, &end);
    uint64_t chunks, intra, inter;

    amv2_map_scan(body, end, seg_start, &chunks, &intra, &inter, cur_seg);
    if (chunks != n * s->blocks || (key ? intra : inter) != len)
        return AVERROR_INVALIDDATA;

    if (key) {
        amv2_decode_intra(s, cur_seg, payload);
    } else {
        if (!s->have_mstate) {
            /* the first inter frame after a raw or A/B one: the RGB layout
             * primes its state from the units, the YUY2 one cannot */
            if (s->profile != AMV2_PROFILE_RGB || s->ref < 0)
                return AVERROR_INVALIDDATA;
            amv2_state_from_units(s, s->buf[s->ref], s->mstate);
        }
        memcpy(s->display, s->mstate, s->frame_bytes);
        amv2_decode_inter(s, cur_seg, payload);
    }

    if (s->profile == AMV2_PROFILE_RGB) {
        amv2_state_to_units(s, s->mstate, cur);
        amv2_state_to_units(s, s->display, s->display);
    } else {
        memcpy(cur, s->mstate, s->frame_bytes);
    }
    s->have_mstate = 1;
    *shown = s->display;
    return 0;
}

/** Tell the layout from the chunks a mode C map adds up to. */
static int amv2_detect_c(AVCodecContext *avctx, int key, size_t len, const uint8_t *aux, size_t aux_len)
{
    const uint8_t *end, *body = amv2_map_body(aux, aux_len, &end);
    uint64_t chunks, intra, inter;

    amv2_map_scan(body, end, NULL, &chunks, &intra, &inter, NULL);
    if ((key ? intra : inter) != len)
        return AVERROR_INVALIDDATA;
    for (int p = AMV2_PROFILE_RGB; p <= AMV2_PROFILE_YUY2; p++)
        if (chunks == amv2_chunks(p, avctx->width, avctx->height))
            return amv2_set_profile(avctx, p);
    return AVERROR_INVALIDDATA;
}

static int amv2_decode_frame(AVCodecContext *avctx, AVFrame *frame,
                             int *got_frame, AVPacket *avpkt)
{
    AMV2Context *s = avctx->priv_data;
    const uint8_t *data = avpkt->data, *aux = NULL, *shown;
    size_t size, len, aux_len = 0;
    uint32_t tag;
    uint8_t *cur;
    int key, raw, ret;

    if (avpkt->size < 8)
        return AVERROR_INVALIDDATA;
    tag = AV_RL32(data);
    if (tag != AMV2_TAG_KEY && tag != AMV2_TAG_INTER)
        return AVERROR_INVALIDDATA;
    key  = tag == AMV2_TAG_KEY;
    size = AV_RL32(data + 4);
    if (size < 8 || size > (size_t)avpkt->size)
        return AVERROR_INVALIDDATA;
    len  = size - 8;
    data += 8;

    /* whatever follows the record is mode C's auxiliary block, which opens
     * with its own length */
    if (avpkt->size > size) {
        const size_t rem = avpkt->size - size;
        const uint32_t decl = rem >= 4 ? AV_RL32(avpkt->data + size) : 0;

        aux     = avpkt->data + size;
        aux_len = decl >= 4 && decl <= rem ? decl : rem;
    }

    /* a raw frame says which layout the stream has */
    if (s->profile == AMV2_PROFILE_UNKNOWN && key && !aux_len) {
        for (int p = AMV2_PROFILE_RGB; p <= AMV2_PROFILE_YUY2; p++) {
            size_t raw_bytes = amv2_frame_bytes(p, avctx->width, avctx->height);

            if (len == raw_bytes || len == raw_bytes + AMV2_TRAILER) {
                if ((ret = amv2_set_profile(avctx, p)) < 0)
                    return ret;
                break;
            }
        }
    }
    raw = !aux_len && key && s->profile != AMV2_PROFILE_UNKNOWN &&
          (len == s->frame_bytes || len == s->frame_bytes + AMV2_TRAILER);

    if (aux_len) {
	if (!key && !s->have_mstate && s->ref < 0)
            return AVERROR_INVALIDDATA;
        if (s->profile == AMV2_PROFILE_UNKNOWN &&
            (ret = amv2_detect_c(avctx, key, len, aux, aux_len)) < 0)
            return ret;
    } else if (!raw && (s->profile == AMV2_PROFILE_UNKNOWN ||
                        s->mode == AMV2_MODE_UNKNOWN)) {
        if ((ret = amv2_detect(avctx, key, data, len)) < 0)
            return ret;
    }

    cur   = s->buf[s->ref == 0];
    shown = cur;
    if (raw) {
        memcpy(cur, data, s->frame_bytes);
    } else if (!aux_len) {
        if (s->ref < 0)
            amv2_neutral_frame(s, cur);
        else if (!key)
            memcpy(cur, s->buf[s->ref], s->frame_bytes);
        if ((ret = amv2_walk(s, s->mode, key, data, len, cur)) < 0)
            return ret;
    } else {
        /* an inter frame needs the state of the frame before it, or units
         * the RGB layout can make one from */
        if (!key && !s->have_mstate &&
            (s->profile != AMV2_PROFILE_RGB || s->ref < 0))
            return AVERROR_INVALIDDATA;
        if ((ret = amv2_decode_c(s, key, data, len, aux, aux_len, cur, &shown)) < 0)
            return ret;
    }
    if (!aux_len)
        s->have_mstate = 0;     /* the state no longer follows the frames */
    s->ref = s->ref == 0;

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;

    if (s->profile == AMV2_PROFILE_RGB)
        amv2_rgb_to_picture(shown, frame->data[0], frame->linesize[0],
                            avctx->width, avctx->height);
    else
        amv2_yuy2_to_picture(shown, frame->data[0], frame->linesize[0],
                             avctx->width, avctx->height);
    if (s->interlace)
        amv2_interlace(frame->data[0], frame->linesize[0],
                       avctx->width * (s->profile == AMV2_PROFILE_RGB ? 3 : 2),
                       avctx->height);

    if (key) {
        frame->flags     |= AV_FRAME_FLAG_KEY;
        frame->pict_type  = AV_PICTURE_TYPE_I;
    } else {
        frame->pict_type  = AV_PICTURE_TYPE_P;
    }
    *got_frame = 1;
    return avpkt->size;
}

static av_cold void amv2_decode_flush(AVCodecContext *avctx)
{
    AMV2Context *s = avctx->priv_data;

    s->ref         = -1;
    s->have_mstate = 0;
}

#define OFFSET(x) offsetof(AMV2Context, x)
#define VD AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_DECODING_PARAM
static const AVOption amv2_options[] = {
    { "interlace", "swap rows 1 and 2 of every four (-1: from the stream format)",
      OFFSET(interlace_opt), AV_OPT_TYPE_BOOL, { .i64 = -1 }, -1, 1, VD },
    { NULL }
};

static const AVClass amv2_class = {
    .class_name = "amarec_amv2",
    .item_name  = av_default_item_name,
    .option     = amv2_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_amarec_amv2_decoder = {
    .p.name         = "amarec_amv2",
    CODEC_LONG_NAME("AMAREC AMV2"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_AMAREC_AMV2,
    .p.capabilities = AV_CODEC_CAP_DR1,
    .p.priv_class   = &amv2_class,
    .priv_data_size = sizeof(AMV2Context),
    .init           = amv2_decode_init,
    .flush          = amv2_decode_flush,
    .close          = amv2_decode_close,
    .flush          = amv2_decode_flush,
    FF_CODEC_DECODE_CB(amv2_decode_frame),
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};
