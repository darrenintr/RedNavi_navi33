// SPDX-License-Identifier: BSD-3-Clause
// Host only. Exercise the production submission code with real FFmpeg packet
// operations, replacing the codec/device with a delayed packet receiver.
#pragma once
#ifdef NDEBUG
#error Packet tests require assertions
#endif
#include <assert.h>
#include "rn_vk_video.c"

typedef struct {
    AVPacket *held;
    int fail_send, fail_receive;
    unsigned sends, copies, flushes;
} PacketReceiver;

static int receive_packet(AVCodecContext *avctx, const AVPacket *pkt) {
    PacketReceiver *r = avctx->opaque;
    if (!pkt) return 0;
    ++r->sends;
    if (r->fail_send) {
        int rc = r->fail_send;
        r->fail_send = 0;
        return rc;
    }
    av_packet_unref(r->held);
    int rc = av_packet_ref(r->held, pkt); // first ownership step in avcodec_send_packet
    if (!rc && r->held->data != pkt->data) ++r->copies;
    return rc;
}

static int no_frame(AVCodecContext *avctx, AVFrame *frame) {
    (void)frame;
    PacketReceiver *r = avctx->opaque;
    return r->fail_receive ? r->fail_receive : AVERROR(EAGAIN);
}

static void reset_receiver(AVCodecContext *avctx) {
    PacketReceiver *r = avctx->opaque;
    ++r->flushes;
    av_packet_unref(r->held);
}

static void free_receiver(AVCodecContext **avctx) {
    PacketReceiver *r = (*avctx)->opaque;
    av_packet_free(&r->held);
    avcodec_free_context(avctx);
}

static rn_vk_video_ctx_t device = { .ff = {
    .loaded = 1,
#ifndef RN_PACKET_BASELINE
    .av_buffer_alloc = av_buffer_alloc,
#endif
    .av_buffer_create = av_buffer_create, .av_buffer_ref = av_buffer_ref,
    .av_buffer_unref = av_buffer_unref, .av_packet_unref = av_packet_unref,
    .av_packet_free = av_packet_free, .av_frame_unref = av_frame_unref, .av_frame_free = av_frame_free,
    .avcodec_send_packet = receive_packet, .avcodec_receive_frame = no_frame,
    .avcodec_flush_buffers = reset_receiver, .avcodec_free_context = free_receiver,
} };

static rn_vk_video_session_t *new_session(PacketReceiver *receiver) {
    rn_vk_video_session_t *s = calloc(1, sizeof(*s));
    assert(s);
    s->ctx = &device;
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_init(&s->xfer_lock, NULL);
    s->pkt = av_packet_alloc();
    s->hw_frame = av_frame_alloc();
    s->avctx = avcodec_alloc_context3(NULL);
    receiver->held = av_packet_alloc();
    assert(s->pkt && s->hw_frame && s->avctx && receiver->held);
    s->avctx->opaque = receiver;
    return s;
}
