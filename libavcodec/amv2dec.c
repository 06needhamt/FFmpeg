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
 */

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

typedef struct AMV2Context {
    AVClass *class;
    int interlace_opt;      ///< user option: -1 from the stream format

    int profile;            ///< enum AMV2Profile
    int interlace;          ///< swap rows 1 and 2 of every four

    size_t frame_bytes;     ///< bytes of one frame's units
    uint8_t *units;         ///< the frame's units: the last decoded frame
} AMV2Context;

/** Frame bytes of a profile at the given size. */
static size_t amv2_frame_bytes(int profile, int width, int height)
{
    return (size_t)width * height * (profile == AMV2_PROFILE_RGB ? 3 : 2);
}

/**
 * Pin the profile: allocate its buffers and set the output format.
 */
static int amv2_set_profile(AVCodecContext *avctx, int profile)
{
    AMV2Context *s = avctx->priv_data;

    s->profile     = profile;
    s->frame_bytes = amv2_frame_bytes(profile, avctx->width, avctx->height);
    avctx->pix_fmt = profile == AMV2_PROFILE_RGB ? AV_PIX_FMT_RGB24
                                                 : AV_PIX_FMT_YUYV422;

    s->units = av_mallocz(s->frame_bytes);
    if (!s->units)
        return AVERROR(ENOMEM);
    return 0;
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
    s->interlace = s->interlace_opt > 0;

    /* The stream format an AVI carries after its BITMAPINFOHEADER:
     * version, shift, input and coded fourcc, flags. */
    if (avctx->extradata_size >= 20) {
        const uint8_t *ed = avctx->extradata;
        const uint32_t coded = AV_RL32(ed + 12);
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
        if (s->interlace_opt < 0)
            s->interlace = !!(flags & 2);
    }

    return 0;
}

static av_cold int amv2_decode_close(AVCodecContext *avctx)
{
    AMV2Context *s = avctx->priv_data;

    av_freep(&s->units);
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

static int amv2_decode_frame(AVCodecContext *avctx, AVFrame *frame,
                             int *got_frame, AVPacket *avpkt)
{
    AMV2Context *s = avctx->priv_data;
    const uint8_t *data = avpkt->data;
    size_t size, len, raw_bytes;
    uint32_t tag;
    int key, ret;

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

    if (s->profile == AMV2_PROFILE_UNKNOWN) {
        /* a raw frame says which layout the stream has */
        for (int p = AMV2_PROFILE_RGB; p <= AMV2_PROFILE_YUY2; p++) {
            raw_bytes = amv2_frame_bytes(p, avctx->width, avctx->height);
            if (key && (len == raw_bytes || len == raw_bytes + AMV2_TRAILER)) {
                if ((ret = amv2_set_profile(avctx, p)) < 0)
                    return ret;
                break;
            }
        }
        if (s->profile == AMV2_PROFILE_UNKNOWN)
            return AVERROR_INVALIDDATA;
    }

    if (!key || (len != s->frame_bytes && len != s->frame_bytes + AMV2_TRAILER))
        return AVERROR_PATCHWELCOME;
    memcpy(s->units, data, s->frame_bytes);

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;

    if (s->profile == AMV2_PROFILE_RGB)
        amv2_rgb_to_picture(s->units, frame->data[0], frame->linesize[0],
                            avctx->width, avctx->height);
    else
        amv2_yuy2_to_picture(s->units, frame->data[0], frame->linesize[0],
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
    .close          = amv2_decode_close,
    FF_CODEC_DECODE_CB(amv2_decode_frame),
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};
