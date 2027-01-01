// SPDX-License-Identifier: BSD-3-Clause
// Optional Linux CPU reference test. Feed the real send/receive API and dump
// 8-bit 4:2:0 pictures before the backend's Vulkan-only receive check.
#include "rn_vk_video.c"
#include <libavformat/avformat.h>
#ifdef NDEBUG
#error Pixel tests require assertions
#endif
#include <assert.h>
#ifndef RN_PACKET_BASELINE
#include "rn_cm_video_packet.h"
#endif

static int sent, received, released, missing, mismatched;
static int64_t last_pts = AV_NOPTS_VALUE;

static void done(void *token) {
    ++released;
    free(token);
}

static int read_frames(AVCodecContext *codec, AVFrame *picture) {
    int rc;
    while (!(rc = avcodec_receive_frame(codec, picture))) {
        assert(picture->format == AV_PIX_FMT_YUV420P);
        assert(picture->pts > last_pts);
        last_pts = picture->pts;
        if (!picture->opaque_ref) ++missing;
        else {
            rn_opaque_box_t *box = (rn_opaque_box_t *)picture->opaque_ref->data;
            if (*(int64_t *)box->frame_opaque != picture->pts) ++mismatched;
        }
        for (int plane = 0; plane < 3; ++plane) {
            int width = picture->width >> !!plane;
            int height = picture->height >> !!plane;
            for (int y = 0; y < height; ++y)
                assert(fwrite(picture->data[plane] + y * picture->linesize[plane], width, 1, stdout) == 1);
        }
        ++received;
        av_frame_unref(picture);
    }
    return rc;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    AVFormatContext *fmt = NULL;
    assert(!avformat_open_input(&fmt, argv[1], NULL, NULL));
    assert(!avformat_find_stream_info(fmt, NULL));
    const AVCodec *codec;
    int track = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    assert(track >= 0);
    rn_vk_video_ctx_t ctx = { .ff = {
        .loaded = 1, .av_buffer_create = av_buffer_create, .av_buffer_unref = av_buffer_unref,
#ifndef RN_PACKET_BASELINE
        .av_buffer_alloc = av_buffer_alloc,
#endif
        .av_packet_unref = av_packet_unref, .av_packet_free = av_packet_free,
        .avcodec_send_packet = avcodec_send_packet, .avcodec_receive_frame = read_frames,
        .avcodec_flush_buffers = avcodec_flush_buffers, .avcodec_free_context = avcodec_free_context,
        .av_frame_unref = av_frame_unref, .av_frame_free = av_frame_free
    }};
    rn_vk_video_session_t *s = calloc(1, sizeof(*s));
    assert(s);
    s->ctx = &ctx;
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_init(&s->xfer_lock, NULL);
    s->pkt = av_packet_alloc();
    s->hw_frame = av_frame_alloc();
    s->avctx = avcodec_alloc_context3(codec);
    assert(s->pkt && s->hw_frame && s->avctx);
    assert(!avcodec_parameters_to_context(s->avctx, fmt->streams[track]->codecpar));
    s->avctx->flags |= AV_CODEC_FLAG_COPY_OPAQUE;
    s->avctx->thread_count = 1;
    assert(!avcodec_open2(s->avctx, codec, NULL));
    AVPacket *p = av_packet_alloc();
    assert(p);
    int rc;
    while (!(rc = av_read_frame(fmt, p))) {
        if (p->stream_index == track) {
            bool key = p->flags & AV_PKT_FLAG_KEY;
            int64_t *token = malloc(sizeof(*token));
            assert(token);
            *token = p->pts;
#ifdef RN_PACKET_BASELINE
            rc = rn_vk_video_decode_submit_timed(s, p->data, p->size, key, p->pts, p->dts, token, done, NULL, NULL);
#else
            size_t n = p->size;
            TestBlock b = {p->data, p->data + n / 2, n / 2, n, 0};
            rn_vk_video_packet_t *buf;
            assert(!rn_cm_video_packet(&ctx, &b, n, &buf, NULL));
            assert(!av_packet_make_writable(p));
            memset(p->data, 0xa5, n);
            rc = rn_vk_video_decode_submit_packet(s, buf, key, p->pts, p->dts, token, done, NULL, NULL);
            rn_vk_video_packet_release(&ctx, buf);
#endif
            assert(!rc);
            ++sent;
        }
        av_packet_unref(p);
    }
    assert(rc == AVERROR_EOF && !rn_vk_video_decode_flush(s, NULL, NULL));
    av_packet_free(&p);
    rn_vk_video_session_destroy(s);
    avformat_close_input(&fmt);
    fprintf(stderr, "%s sent=%d received=%d released=%d missing=%d mismatched=%d\n",
            codec->name, sent, received, released, missing, mismatched);
    return sent != 120 || received != sent || released != sent || missing || mismatched || fflush(stdout);
}
