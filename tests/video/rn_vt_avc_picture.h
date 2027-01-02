// SPDX-License-Identifier: BSD-3-Clause
// Check the narrow AVC syntax emitted by the staged VCN IP encoder. Read the
// slice header itself so an echoed option or sample attachment cannot pass.
typedef struct {
    uint8_t bytes[64];
    size_t size, bit;
} AVCBits;

static AVCBits avcRBSP(const uint8_t *src, size_t length) {
    AVCBits b = {0};
    for (size_t i = 0; i < length && b.size < sizeof(b.bytes); ++i) {
        if (i >= 2 && !src[i - 2] && !src[i - 1] && src[i] == 3) continue;
        b.bytes[b.size++] = src[i];
    }
    return b;
}

static unsigned avcRead(AVCBits *b, unsigned count) {
    CHECK(count <= 32 && b->bit + count <= 8 * b->size);
    unsigned value = 0;
    for (unsigned i = 0; i < count; ++i) {
        size_t pos = b->bit++;
        value = (value << 1) | ((b->bytes[pos / 8] >> (7 - pos % 8)) & 1);
    }
    return value;
}

static unsigned avcUE(AVCBits *b) {
    unsigned zeros = 0;
    while (!avcRead(b, 1)) CHECK(++zeros <= 16);
    return (1u << zeros) - 1 + avcRead(b, zeros);
}

static int avcSE(AVCBits *b) {
    int value = (int)avcUE(b);
    return value & 1 ? (value + 1) / 2 : -value / 2;
}

static int expectedQP(int index) {
    static const int qps[frames] = {27, 30, 26, 27, 30, 26, 22, 18, 16};
    return qps[index];
}

static void checkAVCPicture(CMSampleBufferRef sample, int index, BOOL sync, BOOL nonref) {
    CMVideoFormatDescriptionRef desc = CMSampleBufferGetFormatDescription(sample);
    const uint8_t *bytes = NULL;
    size_t length = 0;
    int prefix = 0;
    OK(CMVideoFormatDescriptionGetH264ParameterSetAtIndex(desc, 0, &bytes, &length, NULL, &prefix));
    CHECK(bytes && length > 4 && prefix == 4 && (bytes[0] & 31) == 7 && bytes[1] == 100 && bytes[3] == 42);
    AVCBits s = avcRBSP(bytes + 4, length - 4);
    CHECK(avcUE(&s) == 0 && avcUE(&s) == 1 && !avcUE(&s) && !avcUE(&s) && !avcRead(&s, 2));
    CHECK(avcUE(&s) == 4 && !avcUE(&s) && avcUE(&s) == 4); // 8-bit frame_num and POC
    OK(CMVideoFormatDescriptionGetH264ParameterSetAtIndex(desc, 1, &bytes, &length, NULL, NULL));
    CHECK(bytes && length > 1 && (bytes[0] & 31) == 8);
    AVCBits p = avcRBSP(bytes + 1, length - 1);
    CHECK(!avcUE(&p) && !avcUE(&p) && avcRead(&p, 2) == 2); // CABAC, progressive
    CHECK(!avcUE(&p) && !avcUE(&p) && !avcUE(&p) && !avcRead(&p, 3));
    int initialQP = 26 + avcSE(&p);

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    CHECK(block);
    uint8_t header[64];
    size_t size = CMBlockBufferGetDataLength(block);
    CHECK(size > 5);
    OK(CMBlockBufferCopyDataBytes(block, 0, MIN(sizeof(header), size), header));
    uint32_t n;
    memcpy(&n, header, sizeof(n));
    size_t nal = CFSwapInt32BigToHost(n);
    CHECK(nal > 1 && nal == size - 4 && (header[4] & 31) == (sync ? 5 : 1));
    AVCBits b = avcRBSP(header + 5, MIN(nal - 1, sizeof(header) - 5));
    CHECK(!avcUE(&b) && avcUE(&b) % 5 == (sync ? 2u : 0u) && !avcUE(&b));
    avcRead(&b, 8);
    if (sync) avcUE(&b);
    avcRead(&b, 8);
    if (!sync) {
        if (avcRead(&b, 1)) CHECK(!avcUE(&b));
        CHECK(!avcRead(&b, 1)); // no reference list modification
    }
    CHECK(!!(header[4] & 0x60) == !nonref);
    if (sync) avcRead(&b, 2);
    else {
        if (!nonref) CHECK(!avcRead(&b, 1)); // sliding window
        avcUE(&b); // cabac_init_idc
    }
    CHECK(initialQP + avcSE(&b) == expectedQP(index));
}
