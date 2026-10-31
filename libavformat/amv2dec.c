/*
 * AMAREC AMV2 raw stream demuxer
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
 * Demuxer for the headerless AMAREC AMV2 record stream: back to back
 *
 *   uint8  tag[4]      "AMDB" (keyframe) or "AMDC" (inter frame)
 *   uint32 size        record size including these 8 bytes
 *   uint8  payload[size - 8]
 *   uint8  aux[...]    mode C only, begins with its own uint32 length
 *
 * The stream records neither a size nor a frame rate, so both are options.
 * A packet is a record with its auxiliary block, as the decoder takes it.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/parseutils.h"

#include "avformat.h"
#include "avio_internal.h"
#include "demux.h"
#include "internal.h"

#define AMV2_TAG_KEY   MKTAG('A', 'M', 'D', 'B')
#define AMV2_TAG_INTER MKTAG('A', 'M', 'D', 'C')

/** An auxiliary block is a small map: refuse a length beyond this. */
#define AMV2_MAX_AUX   (1 << 26)
#define AMV2_MAX_RECORD (1 << 26)

typedef struct AMV2DemuxContext {
    const AVClass *class;
    int width, height;
    AVRational framerate;
} AMV2DemuxContext;

static int amv2_is_tag(uint32_t tag)
{
    return tag == AMV2_TAG_KEY || tag == AMV2_TAG_INTER;
}

static int amv2_probe(const AVProbeData *p)
{
    const uint8_t *b = p->buf;
    const int n = p->buf_size;
    uint32_t size;

    if (n < 8 || AV_RL32(b) != AMV2_TAG_KEY)
        return 0;
    size = AV_RL32(b + 4);
    if (size < 8 || size > AMV2_MAX_AUX)
        return 0;
    /* the first record is a whole frame, usually longer than the buffer */
    if (size + 8 > n)
        return AVPROBE_SCORE_MAX / 4;
    if (amv2_is_tag(AV_RL32(b + size)))
        return AVPROBE_SCORE_MAX / 2;
    /* an auxiliary block is length-prefixed, and a record follows it */
    if (size + 12 <= n) {
        uint32_t aux = AV_RL32(b + size);

        if (aux >= 4 && aux <= AMV2_MAX_AUX && size + aux + 4 <= n &&
            amv2_is_tag(AV_RL32(b + size + aux)))
            return AVPROBE_SCORE_MAX / 2;
    }
    return AVPROBE_SCORE_MAX / 4;
}

static int amv2_read_header(AVFormatContext *s)
{
    AMV2DemuxContext *c = s->priv_data;
    AVStream *st = avformat_new_stream(s, NULL);

    if (!st)
        return AVERROR(ENOMEM);

    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id   = AV_CODEC_ID_AMAREC_AMV2;
    st->codecpar->width      = c->width;
    st->codecpar->height     = c->height;
    st->avg_frame_rate       = c->framerate;
    avpriv_set_pts_info(st, 64, c->framerate.den, c->framerate.num);
    return 0;
}

/**
 * Look at the next four bytes of the stream without consuming them.
 * @return how many there were: 0 at the end of the stream
 */
static int amv2_peek(AVFormatContext *s, uint8_t head[4])
{
    int ret = ffio_ensure_seekback(s->pb, 4);

    if (ret < 0)
        return ret;
    ret = avio_read(s->pb, head, 4);
    if (ret > 0)
        avio_seek(s->pb, -ret, SEEK_CUR);
    return ret == AVERROR_EOF ? 0 : ret;
}

/**
 * Append the auxiliary block that follows a record, if there is one.
 *
 * AMV2's block opens with its own length, which is believed when a record or
 * the end of the stream follows it.  Failing that the block runs to the next
 * record tag, and a tail too short to hold one is auxiliary data too.
 *
 * @return 0 or a negative error code
 */
static int amv2_read_aux(AVFormatContext *s, AVPacket *pkt)
{
    uint8_t head[4];
    int n = amv2_peek(s, head);
    const int record_size = pkt->size;

    if (n <= 0 || (n == 4 && amv2_is_tag(AV_RL32(head))))
        return n < 0 ? n : 0;

    if (n == 4) {
        uint32_t aux = AV_RL32(head);

        if (aux >= 4 && aux <= AMV2_MAX_AUX) {
            int ret = av_append_packet(s->pb, pkt, aux);

            if (ret < 0)
                return ret == AVERROR_EOF ? 0 : ret;
            if (ret < aux)
                return 0;
            n = amv2_peek(s, head);
            if (n <= 0 || (n == 4 && amv2_is_tag(AV_RL32(head))))
                return n < 0 ? n : 0;
        }
    }

    for (;;) {
        int ret;

        if (pkt->size - record_size >= AMV2_MAX_AUX)
            return AVERROR_INVALIDDATA;
        ret = av_append_packet(s->pb, pkt, 1);

        if (ret < 0)
            return ret == AVERROR_EOF ? 0 : ret;
        n = amv2_peek(s, head);
        if (n <= 0 || (n == 4 && amv2_is_tag(AV_RL32(head))))
            return n < 0 ? n : 0;
    }
}

static int amv2_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    uint32_t tag, size;
    int ret;

    ret = av_get_packet(s->pb, pkt, 8);
    if (ret < 0)
        return ret;
    if (ret < 8)
        return AVERROR_INVALIDDATA;

    tag  = AV_RL32(pkt->data);
    size = AV_RL32(pkt->data + 4);
    if (!amv2_is_tag(tag) || size < 8 || size > AMV2_MAX_RECORD) {
        av_log(s, AV_LOG_ERROR, "Invalid record size: %u\n", size);
	return AVERROR_INVALIDDATA;
    }
    if (size > 8) {
        ret = av_append_packet(s->pb, pkt, size - 8);
        if (ret < 0)
            return ret;
        if (ret < size - 8)
            return AVERROR_INVALIDDATA;
    }

    ret = amv2_read_aux(s, pkt);
    if (ret < 0)
        return ret;

    if (tag == AMV2_TAG_KEY)
        pkt->flags |= AV_PKT_FLAG_KEY;
    pkt->stream_index = 0;
    pkt->pts = pkt->dts = AV_NOPTS_VALUE;
    pkt->duration = 1;
    return 0;
}

#define OFFSET(x) offsetof(AMV2DemuxContext, x)
#define DEC AV_OPT_FLAG_DECODING_PARAM
static const AVOption amv2_options[] = {
    { "video_size", "set frame size", OFFSET(width), AV_OPT_TYPE_IMAGE_SIZE,
      { .str = "320x240" }, 0, 0, DEC },
    { "framerate", "set frame rate", OFFSET(framerate), AV_OPT_TYPE_VIDEO_RATE,
      { .str = "30" }, 0, INT_MAX, DEC },
    { NULL },
};

static const AVClass amv2_demuxer_class = {
    .class_name = "amv2 demuxer",
    .item_name  = av_default_item_name,
    .option     = amv2_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_amv2_demuxer = {
    .p.name         = "amv2",
    .p.long_name    = NULL_IF_CONFIG_SMALL("AMAREC AMV2 raw video"),
    .p.extensions   = "amv2",
    .p.flags        = AVFMT_GENERIC_INDEX,
    .p.priv_class   = &amv2_demuxer_class,
    .priv_data_size = sizeof(AMV2DemuxContext),
    .read_probe     = amv2_probe,
    .read_header    = amv2_read_header,
    .read_packet    = amv2_read_packet,
};
