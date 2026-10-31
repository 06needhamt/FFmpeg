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
 *
 * Both walk the units in order, six (RGB) or eight (YUY2) groups of four
 * bytes to a unit.  An inter frame applies them to the previous frame.  A
 * keyframe predicts each group from the group before it in its plane block,
 * the first one from where the unit before left off.
 */

#include <string.h>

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
    size_t frame_bytes;     ///< bytes of one frame's units
    uint8_t *buf[2];        ///< frames' units, the last one decoded in buf[ref]
    int ref;                ///< index into buf of the last frame, or -1
} AMV2Context;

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
    return 0;

fail:
    av_freep(&s->buf[0]);
    av_freep(&s->buf[1]);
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

static int amv2_decode_frame(AVCodecContext *avctx, AVFrame *frame,
                             int *got_frame, AVPacket *avpkt)
{
    AMV2Context *s = avctx->priv_data;
    const uint8_t *data = avpkt->data;
    size_t size, len;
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

    /* what follows the record is mode C's auxiliary block */
    if (avpkt->size > size)
        return AVERROR_PATCHWELCOME;

    /* a raw frame says which layout the stream has */
    if (s->profile == AMV2_PROFILE_UNKNOWN && key) {
        for (int p = AMV2_PROFILE_RGB; p <= AMV2_PROFILE_YUY2; p++) {
            size_t raw_bytes = amv2_frame_bytes(p, avctx->width, avctx->height);

            if (len == raw_bytes || len == raw_bytes + AMV2_TRAILER) {
                if ((ret = amv2_set_profile(avctx, p)) < 0)
                    return ret;
                break;
            }
        }
    }
    raw = key && s->profile != AMV2_PROFILE_UNKNOWN &&
          (len == s->frame_bytes || len == s->frame_bytes + AMV2_TRAILER);

    if (!raw && (s->profile == AMV2_PROFILE_UNKNOWN ||
                 s->mode == AMV2_MODE_UNKNOWN)) {
        if ((ret = amv2_detect(avctx, key, data, len)) < 0)
            return ret;
    }

    cur = s->buf[s->ref == 0];
    if (raw) {
        memcpy(cur, data, s->frame_bytes);
    } else {
        if (s->ref < 0)
            amv2_neutral_frame(s, cur);
        else if (!key)
            memcpy(cur, s->buf[s->ref], s->frame_bytes);
        if ((ret = amv2_walk(s, s->mode, key, data, len, cur)) < 0)
            return ret;
    }
    s->ref = s->ref == 0;

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;

    if (s->profile == AMV2_PROFILE_RGB)
        amv2_rgb_to_picture(cur, frame->data[0], frame->linesize[0],
                            avctx->width, avctx->height);
    else
        amv2_yuy2_to_picture(cur, frame->data[0], frame->linesize[0],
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

    s->ref = -1;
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
    FF_CODEC_DECODE_CB(amv2_decode_frame),
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};
