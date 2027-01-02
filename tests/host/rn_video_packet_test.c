// SPDX-License-Identifier: BSD-3-Clause
#include "../video/rn_packet_fixture.h"
#include "rn_cm_video_packet.h"

static void count_release(void *opaque) {
    ++*(unsigned *)opaque;
}

static AVBufferRef *fail_alloc(size_t size) {
    (void)size;
    return NULL;
}

static AVBufferRef *fail_create(uint8_t *data, size_t size, void (*release)(void *, uint8_t *),
                                void *opaque, int flags) {
    (void)data; (void)size; (void)release; (void)opaque; (void)flags;
    return NULL;
}

static void check_failures(void) {
    PacketReceiver r = {0};
    rn_vk_video_session_t *s = new_session(&r);
    uint8_t bytes[] = {0, 0, 0, 1, 0x65};
    TestBlock block = {bytes, NULL, sizeof(bytes), sizeof(bytes), 0};
    rn_vk_video_packet_t *buf;
    assert(rn_cm_video_packet(&device, &block, 0, &buf, NULL) == -EINVAL && !buf);
    assert(rn_cm_video_packet(&device, &block, SIZE_MAX, &buf, NULL) == -EINVAL && !buf);
    assert(rn_cm_video_packet(&device, &block, INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE, &buf, NULL) == -EINVAL);
    device.ff.av_buffer_alloc = fail_alloc;
    assert(rn_cm_video_packet(&device, &block, sizeof(bytes), &buf, NULL) == -ENOMEM && !buf);
    device.ff.av_buffer_alloc = av_buffer_alloc;
    assert(!block.reads);
    assert(rn_cm_video_packet(&device, &block, 4, &buf, NULL) == -EIO && !buf);
    assert(!rn_cm_video_packet(&device, &block, sizeof(bytes), &buf, NULL));

    unsigned releases = 0;
    assert(rn_vk_video_decode_submit_packet(NULL, buf, 0, 0, 0, &releases, count_release, NULL, NULL) == -EINVAL);
    r.fail_send = AVERROR(ENOMEM);
    assert(rn_vk_video_decode_submit_packet(s, buf, 0, 0, 0, &releases, count_release, NULL, NULL) == -ENOMEM);
    device.ff.av_buffer_create = fail_create;
    assert(rn_vk_video_decode_submit_packet(s, buf, 0, 0, 0, &releases, count_release, NULL, NULL) == -ENOMEM);
    device.ff.av_buffer_create = av_buffer_create;
    assert(r.sends == 1 && releases == 3 && av_buffer_get_ref_count(buf) == 1);
    r.fail_send = -EINVAL;
    assert(rn_vk_video_decode_submit_packet(s, buf, 1, 0, 0, &releases, count_release, NULL, NULL) == -EINVAL);
    assert(releases == 4 && av_buffer_get_ref_count(buf) == 1);
    r.fail_send = AVERROR(EAGAIN);
    r.fail_receive = -EIO;
    assert(rn_vk_video_decode_submit_packet(s, buf, 1, 0, 0, &releases, count_release, NULL, NULL) == -EIO);
    assert(releases == 5 && av_buffer_get_ref_count(buf) == 1);
    r.fail_receive = 0;
    r.fail_send = AVERROR(EAGAIN);
    assert(!rn_vk_video_decode_submit_packet(s, buf, 1, -3, INT64_MIN, &releases, count_release, NULL, NULL));
    assert(r.sends == 5 && r.held->data == buf->data && r.held->pts == -3 && r.held->dts == AV_NOPTS_VALUE);
    assert(r.held->flags & AV_PKT_FLAG_KEY);
    assert(releases == 5 && av_buffer_get_ref_count(buf) == 2);
    assert(!rn_vk_video_decode_flush(s, NULL, NULL));
    assert(releases == 6 && av_buffer_get_ref_count(buf) == 1);
    // Non-sync resume after a drain replays the payload without its callback.
    assert(!rn_vk_video_decode_submit_packet(s, buf, 1, -3, INT64_MIN, NULL, NULL, NULL, NULL));
    assert(!r.held->opaque_ref && r.held->data == buf->data);
    rn_vk_video_packet_release(&device, buf);
    assert(!memcmp(r.held->data, bytes, sizeof(bytes)));
    assert(!rn_vk_video_decode_submit(s, bytes, sizeof(bytes), false, 7, &releases, count_release, NULL, NULL));
    bytes[4] = 0;
    assert(r.held->data[4] == 0x65 && !r.held->flags && r.held->dts == AV_NOPTS_VALUE && !r.copies);
    // A receive error can follow a successful send. Destroy the decoder with
    // its reference pending, then dispose of the independent queue owner.
    assert(!rn_cm_video_packet(&device, &block, sizeof(bytes), &buf, NULL));
    r.fail_receive = -EIO;
    assert(rn_vk_video_decode_submit_packet(s, buf, 1, 0, 0, &releases, count_release, NULL, NULL) == -EIO);
    assert(releases == 7 && av_buffer_get_ref_count(buf) == 2);
    rn_vk_video_session_destroy(s);
    assert(releases == 8 && !r.held && av_buffer_get_ref_count(buf) == 1);
    rn_vk_video_packet_release(&device, buf);
}

static void *playback(void *arg) {
    PacketReceiver r = {0};
    rn_vk_video_session_t *s = new_session(&r);
    unsigned releases = 0;
    for (int i = 0; i < 30000; ++i) {
        uint8_t header[] = {0, 0, 0, 3}, body[] = {(uint8_t)(uintptr_t)arg, (uint8_t)(i >> 8), (uint8_t)i};
        TestBlock block = {header, body, 4, 7, 0};
        rn_vk_video_packet_t *buf;
        const uint8_t *data = NULL;
        assert(!rn_cm_video_packet(&device, &block, block.size, &buf, &data));
        memset(header, 0xff, sizeof(header));
        memset(body, 0xff, sizeof(body));
        assert(block.reads == 1 && data == buf->data && (uintptr_t)data % 16 == 0);
        bool seek = i % 97 == 0;
        if (seek) assert(!rn_vk_video_decode_flush(s, NULL, NULL));
        assert(!rn_vk_video_decode_submit_packet(s, buf, seek, i, i - 2, &releases, count_release, NULL, NULL));
        rn_vk_video_packet_release(&device, buf);
        assert(r.held->buf && r.held->data == data && r.held->size == 7 && r.held->opaque_ref);
        assert(r.held->pts == i && r.held->dts == i - 2 && !!(r.held->flags & AV_PKT_FLAG_KEY) == seek);
        assert(data[3] == 3 && data[4] == (uintptr_t)arg && data[5] * 256 + data[6] == i);
        for (unsigned j = 0; j < AV_INPUT_BUFFER_PADDING_SIZE; ++j) assert(data[7 + j] == 0);
        assert(!s->pkt->buf && !s->pkt->opaque_ref && releases == (unsigned)i);
    }
    rn_vk_video_session_destroy(s);
    assert(r.sends == 30000 && r.flushes == 310 && !r.copies && releases == r.sends);
    return NULL;
}

int main(void) {
    check_failures();
    pthread_t threads[4];
    for (uintptr_t i = 0; i < 4; ++i) assert(!pthread_create(&threads[i], NULL, playback, (void *)(i + 1)));
    for (unsigned i = 0; i < 4; ++i) assert(!pthread_join(threads[i], NULL));
    puts("rn_video_packet_test: 120000 submissions, 4 sessions, lifetime, padding, retry and replay passed");
    return 0;
}
