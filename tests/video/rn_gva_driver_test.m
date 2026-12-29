// SPDX-License-Identifier: BSD-3-Clause
// Offscreen client of the staged vendor ABI. The only lookups in the test
// binary are the bundle's two AVD exports.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <unistd.h>
#include "rn_vk_video_encode.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) do { int64_t rc_ = (x); if (rc_) { fprintf(stderr, "FAIL line %d: %s returned %lld\n", __LINE__, #x, (long long)rc_); exit(1); } } while (0)

enum { width = 1920, height = 1080, frames = 4, ringCapacity = 8 << 20 };
enum { encode = 0x20, avc = 0x800, analysis = 0x40, interactive = 0x80, hevc = 0x1000 };
enum { createDriver = 0, deleteDriver = 1, createContexts = 2, deleteContexts = 3,
       bitstreamInfo = 4, allocatePool = 5, releasePool = 6,
       pixelInfo = 7, allocatePixels = 8, releasePixels = 9, schedule = 10, query = 11, driverInfo = 15 };
enum { completed = 1 };

typedef uint64_t (*Entry)(uint64_t, uint64_t, uint64_t);
typedef struct { void *opaque; Entry entries[16]; } DispatchTable;
typedef int (*CreateAccelerator)(void **, const void *, void *);
typedef int (*DestroyAccelerator)(void *);

typedef struct { uint32_t fourcc, reserved; } Format;
typedef struct {
    uint32_t function, reserved0;
    uint64_t subID;
    uint32_t engine, reserved1;
    uint64_t reserved2[2];
    uint32_t inputCount;
    Format input[64];
    uint32_t outputCount;
    Format output[64];
    const void *next;
} Capability;
typedef struct {
    uint32_t engineCount, reserved0;
    const void *engines;
    uint32_t functionCount, reserved1;
    const Capability *functions;
} Capabilities;
typedef struct {
    uint32_t renderer, reserved0;
    const Capabilities *capabilities;
    uint64_t reserved1;
    uint32_t reserved2;
    char name[16];
} Identity;

typedef struct {
    uint32_t function, reserved0;
    uint64_t subID;
    uint32_t engine, reserved1, pixelRate, reserved2, width, height;
    Format input, output;
    const void *next;
} FunctionInfo;
typedef struct { uint32_t count, reserved; FunctionInfo **functions; void **contexts; } ContextInfo;
typedef struct { ContextInfo *info; const Capabilities *capabilities; } ContextInit;
typedef struct { uint32_t count, reserved; void **contexts; } ContextDelete;
typedef struct {
    uint32_t function, subID, engine, reserved, capacity;
    Format format;
    uint32_t alignments[6];
} BitstreamRequirement;
typedef struct {
    uint32_t kind, reserved, capacity;
    Format format;
    uint32_t count;
    uint64_t *addresses;
} BitstreamPool;
typedef struct {
    uint32_t function, subID, reserved0[2], width, height, fourcc, reserved1, planeCount, reserved2;
    uint32_t *widths, *heights, *pitches, *alignments;
} PixelRequirement;
typedef struct { Format format; uint64_t reserved[5]; uint64_t *address; } PixelRecord;
typedef struct {
    uint32_t kind, reserved0, pitch, height, count, reserved1;
    PixelRecord *records;
} PixelPool;
typedef struct {
    uint32_t function, reserved;
    uint64_t subID, reserved1;
    void *context, *parameters, *reserved2, *output;
} Command;
typedef struct { uint32_t count, reserved; Command **commands; } CommandList;
typedef struct { uint32_t count, reserved; void **tokens; } TokenList;
typedef struct { void *token; uint32_t reserved, detail, status, padding; } CommandStatus;
typedef struct { uint32_t count, reserved; CommandStatus *statuses; } StatusList;
typedef struct { uint32_t key, reserved; void *value; } DriverParameter;
typedef struct { uint32_t count, reserved; DriverParameter *parameters; } DriverParameterList;
typedef struct { uint32_t function, subID, engine, budget; } FunctionAvailable;

_Static_assert(sizeof(DispatchTable) == 0x88, "vendor entry table");
_Static_assert(sizeof(Identity) == 0x30, "accelerator identity");
_Static_assert(sizeof(Capability) == 0x438, "capability stride");
_Static_assert(offsetof(Capability, output) == 0x230, "capability output formats");
_Static_assert(sizeof(FunctionInfo) == 0x40, "context function descriptor");
_Static_assert(sizeof(BitstreamRequirement) == 0x34, "bitstream requirements");
_Static_assert(offsetof(BitstreamPool, addresses) == 0x18, "bitstream pool addresses");
_Static_assert(offsetof(PixelRequirement, widths) == 0x28, "pixel requirement planes");
_Static_assert(sizeof(PixelRecord) == 0x38 && offsetof(PixelPool, records) == 0x18, "pixel pool records");
_Static_assert(sizeof(Command) == 0x38, "command stride");
_Static_assert(sizeof(CommandStatus) == 0x18, "command query stride");

typedef struct {
    DispatchTable *table;
    void *driver;
    void *contexts[2];
    ContextDelete contextDelete;
    BitstreamPool pool;
    uint64_t ringAddress;
} Driver;

static uint64_t invoke(DispatchTable *table, unsigned slot, void *a0, void *a1, void *a2) {
    CHECK(table->entries[slot]);
    return table->entries[slot]((uintptr_t)a0, (uintptr_t)a1, (uintptr_t)a2);
}

static void checkCapabilities(const Capabilities *caps, BOOL withHEVC) {
    CHECK(caps && caps->engines && caps->engineCount > 0 && caps->functions && caps->functionCount <= 32);
    const uint32_t subIDs[] = {avc, analysis, interactive, hevc};
    for (size_t i = 0; i < sizeof(subIDs) / sizeof(subIDs[0]); i++) {
        BOOL found = NO;
        for (uint32_t j = 0; j < caps->functionCount; j++) {
            const Capability *cap = &caps->functions[j];
            if (cap->function == encode && cap->subID == subIDs[i]) found = YES;
        }
        CHECK(found == (subIDs[i] != hevc || withHEVC));
    }
}

static void checkDriverParameters(const Driver *d, uint32_t subID, const Capabilities *caps) {
    FunctionAvailable available = {.function = encode, .subID = subID, .engine = 4};
    uint32_t budget = 0;
    DriverParameter records[] = {{.key = 0x0e}, {.key = 9, .value = &available}, {.key = 0x0c, .value = &budget}};
    DriverParameterList list = {.count = sizeof(records) / sizeof(records[0]), .parameters = records};
    OK(invoke(d->table, driverInfo, d->driver, &list, NULL));
    CHECK(records[0].value == caps && available.budget >= width * height * 60 && budget >= width * height * 60);
}

static void checkPoolRequirements(const Driver *d, uint32_t subID) {
    BitstreamRequirement bitstream = {
        .function = encode, .subID = subID, .engine = 4, .capacity = ringCapacity, .format = {.fourcc = 'rawb'},
    };
    OK(invoke(d->table, bitstreamInfo, d->driver, &bitstream, NULL));
    for (size_t i = 0; i < sizeof(bitstream.alignments) / sizeof(bitstream.alignments[0]); i++)
        CHECK(bitstream.alignments[i] == 8);

    uint32_t widths[2] = {0}, heights[2] = {0}, pitches[2] = {0}, alignments[2] = {0};
    PixelRequirement input = {
        .function = encode, .subID = subID, .width = width, .height = height,
        .fourcc = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, .planeCount = 2,
        .widths = widths, .heights = heights, .pitches = pitches, .alignments = alignments,
    };
    OK(invoke(d->table, pixelInfo, d->driver, &input, NULL));
    CHECK(input.planeCount == 2 && widths[0] == width && heights[0] == height && heights[1] == height / 2);
    CHECK(widths[1] > 0 && pitches[0] >= width && pitches[1] >= width && alignments[0] > 0 && alignments[1] > 0);

    uint64_t address = 0;
    PixelRecord record = {.format = {.fourcc = input.fourcc}, .address = &address};
    PixelPool pool = {.kind = 0x10, .pitch = pitches[0], .height = height, .count = 1, .records = &record};
    OK(invoke(d->table, allocatePixels, d->driver, &pool, NULL));
    CHECK(address);
    OK(invoke(d->table, releasePixels, d->driver, (void *)(uintptr_t)pool.kind, NULL));
}

static void openDriver(Driver *d, DispatchTable *table, uint32_t subID) {
    d->table = table;
    OK(invoke(table, createDriver, &d->driver, NULL, NULL));
    CHECK(d->driver);
    FunctionInfo main = {
        .function = encode, .subID = subID, .engine = 4, .pixelRate = width * height * 60,
        .width = width, .height = height, .input = {.fourcc = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange},
        .output = {.fourcc = 'rawb'},
    };
    FunctionInfo analyze = main;
    analyze.subID = analysis;
    FunctionInfo *functions[2] = {&main, &analyze};
    uint32_t count = subID == interactive ? 2 : 1;
    ContextInfo info = {.count = count, .functions = functions, .contexts = d->contexts};
    ContextInit init = {.info = &info};
    OK(invoke(table, createContexts, d->driver, &init, NULL));
    for (uint32_t i = 0; i < count; i++) CHECK(d->contexts[i]);
    checkDriverParameters(d, subID, init.capabilities);
    checkPoolRequirements(d, subID);
    d->contextDelete = (ContextDelete){.count = count, .contexts = d->contexts};
    d->pool = (BitstreamPool){
        .capacity = ringCapacity, .format = {.fourcc = 'rawb'}, .count = 1, .addresses = &d->ringAddress,
    };

    if (subID == avc) {
        uint64_t rejectedAddresses[33] = {0};
        BitstreamPool invalid = d->pool;
        invalid.addresses = rejectedAddresses;
        invalid.count = 0;
        CHECK(invoke(table, allocatePool, d->driver, &invalid, NULL) != 0);
        invalid.count = 33;
        CHECK(invoke(table, allocatePool, d->driver, &invalid, NULL) != 0);
        CHECK(rejectedAddresses[0] == 0);
    }
    OK(invoke(table, allocatePool, d->driver, &d->pool, NULL));
    CHECK(d->ringAddress);
}

static void closeDriver(Driver *d) {
    OK(invoke(d->table, releasePool, d->driver, (void *)(uintptr_t)d->pool.kind, NULL));
    OK(invoke(d->table, deleteContexts, d->driver, &d->contextDelete, NULL));
    OK(invoke(d->table, deleteDriver, d->driver, NULL, NULL));
}

static uint64_t submit(const Driver *d, Command *command, uint32_t tokenCount, void **token) {
    CommandList commands = {.count = 1, .commands = &command};
    TokenList tokens = {.count = tokenCount, .tokens = token};
    return invoke(d->table, schedule, d->driver, &commands, &tokens);
}

static void waitForCommand(const Driver *d, void *token) {
    CHECK(token);
    CommandStatus status = {.token = token, .detail = 1, .padding = UINT32_MAX};
    StatusList list = {.count = 1, .statuses = &status};
    OK(invoke(d->table, query, d->driver, &list, NULL));
    CHECK(status.status == completed && status.padding == 0);
}

static void store32(void *record, unsigned offset, uint32_t value) {
    memcpy((uint8_t *)record + offset, &value, sizeof(value));
}

static uint32_t load32(const void *record, unsigned offset) {
    uint32_t value;
    memcpy(&value, (const uint8_t *)record + offset, sizeof(value));
    return value;
}

static void storePointer(void *record, unsigned offset, const void *ptr) {
    memcpy((uint8_t *)record + offset, &ptr, sizeof(ptr));
}

static size_t encodeAVC(const Driver *d, IOSurfaceRef surface, unsigned frame, BOOL keyframe,
                        BOOL lowLatency, uint32_t *start) {
    uint64_t params[0xe00 / 8] = {0}, sps[0x100 / 8] = {0}, pps[0x100 / 8] = {0};
    uint64_t nal[2] = {0}, slice[0x40 / 8] = {0}, rate[0x30 / 8] = {0}, length[0x70 / 8] = {0};
    const void *slices[] = {slice};
    store32(nal, 0x08, 3);
    store32(nal, 0x0c, keyframe ? 5 : 1);
    store32(slice, 0x20, 2 * frame);
    void *token = NULL;
    if (lowLatency) {
        Command analyze = {.function = encode, .subID = analysis, .context = d->contexts[1], .parameters = params};
        OK(submit(d, &analyze, 1, &token));
        storePointer(params, 0x40, surface);
        storePointer(params, 0x458, sps);
        storePointer(params, 0x460, pps);
        store32(params, 0x468, 1);
        storePointer(params, 0x470, nal);
        storePointer(params, 0x478, slices);
        storePointer(params, 0x488, length);
        Command final = {.function = encode, .subID = interactive, .context = d->contexts[0], .parameters = params};
        token = NULL;
        OK(submit(d, &final, 1, &token));
        *start = 0;
        return load32(length, 0);
    }

    // Put the first access unit across the boundary of the driver-owned ring.
    *start = frame == 0 ? ringCapacity - 8 : 0;
    store32(params, 0x08, ringCapacity);
    store32(params, 0x0c, *start);
    storePointer(params, 0x20, surface);
    storePointer(params, 0x2f0, sps);
    storePointer(params, 0x2f8, pps);
    store32(params, 0x308, 1);
    storePointer(params, 0x310, nal);
    storePointer(params, 0x318, slices);
    store32(rate, 0x10, 26);
    store32(rate, 0x24, 60);
    store32(rate, 0x28, 1);
    storePointer(params, 0x328, rate);
    storePointer(params, 0x330, length);
    Command normal = {.function = encode, .subID = avc, .context = d->contexts[0], .parameters = params};
    if (frame == 0) {
        CHECK(submit(d, &normal, 0, &token) != 0 && !token);
        store32(params, 0x04, d->pool.count);
        CHECK(submit(d, &normal, 1, &token) != 0 && !token);
        store32(params, 0x04, 0);
    }
    OK(submit(d, &normal, 1, &token));
    waitForCommand(d, token);
    uint32_t bits = load32(length, 0x6c);
    CHECK(bits && bits % 8 == 0 && load32(length, 0x3c) == bits);
    uint32_t bytes = bits / 8;
    CHECK(load32(params, 0x10) == (*start + bytes) % ringCapacity);
    if (frame == 0) CHECK(bytes > ringCapacity - *start);
    return bytes;
}

static size_t encodeHEVC(const Driver *d, IOSurfaceRef surface, unsigned frame, BOOL keyframe, uint32_t *start) {
    uint64_t params[0x430 / 8] = {0};
    store32(params, 0x004, frame);
    storePointer(params, 0x010, surface);
    store32(params, 0x33c, keyframe ? 19 : 1);
    store32(params, 0x3cc, 3);
    store32(params, 0x3d8, 26);
    store32(params, 0x42c, 0x0101);
    Command command = {.function = encode, .subID = hevc, .context = d->contexts[0], .parameters = params};
    void *token = NULL;
    OK(submit(d, &command, 1, &token));
    waitForCommand(d, token);
    *start = load32(params, 0x3a0);
    uint32_t end = load32(params, 0x3a8);
    CHECK(*start == 0 && end > *start && end <= ringCapacity);
    return end - *start;
}

static void fillFrame(CVPixelBufferRef buffer, unsigned frame) {
    OK(CVPixelBufferLockBaseAddress(buffer, 0));
    size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(buffer, 0);
    uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(buffer, 0);
    for (int row = 0; row < height; row++) {
        memset(luma + row * pitch, 48, width);
        memset(luma + row * pitch + 384 * frame, 200, 256);
    }
    memset(CVPixelBufferGetBaseAddressOfPlane(buffer, 1), 128,
           CVPixelBufferGetBytesPerRowOfPlane(buffer, 1) * (height / 2));
    OK(CVPixelBufferUnlockBaseAddress(buffer, 0));
}

static void decoded(void *context, void *source, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image,
                    CMTime pts, CMTime duration) {
    (void)duration;
    OK(status);
    unsigned frame = (unsigned)(uintptr_t)source - 1;
    CHECK(frame < frames && image && !(flags & kVTDecodeInfo_FrameDropped));
    CHECK(!CMTimeCompare(pts, CMTimeMake(frame, 60)));
    CHECK(CVPixelBufferGetWidth(image) == width && CVPixelBufferGetHeight(image) == height);
    CHECK(CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    OK(CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
    const uint8_t *row = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 0) +
                         512 * CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    for (unsigned i = 0; i < frames; i++)
        CHECK(abs(row[128 + 384 * i] - (frame == i ? 200 : 48)) < 12);
    OK(CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
    unsigned previous = __atomic_fetch_or((unsigned *)context, 1u << frame, __ATOMIC_RELAXED);
    CHECK(!(previous & (1u << frame)));
}

static CMVideoFormatDescriptionRef makeFormat(rn_vk_venc_codec_t codec, const uint8_t *au, size_t count) {
    const uint8_t *sets[4];
    size_t lengths[4];
    int n = rn_vk_venc_extract_param_sets(codec, au, count, sets, lengths, 4);
    CMVideoFormatDescriptionRef format = NULL;
    if (codec == RN_VENC_H264) {
        CHECK(n == 2);
        OK(CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, n, sets, lengths, 4, &format));
    } else {
        CHECK(n == 3);
        OK(CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, n, sets, lengths, 4, NULL, &format));
    }
    return format;
}

static void checkSlices(rn_vk_venc_codec_t codec, const uint8_t *sample, size_t size, BOOL keyframe) {
    BOOL h264 = codec == RN_VENC_H264;
    BOOL sawSlice = NO;
    for (size_t offset = 0; offset < size;) {
        CHECK(size - offset > 4);
        const uint8_t *prefix = sample + offset;
        size_t length = (size_t)prefix[0] << 24 | (size_t)prefix[1] << 16 | (size_t)prefix[2] << 8 | prefix[3];
        CHECK(length > 0 && length <= size - offset - 4);
        unsigned type = h264 ? prefix[4] & 0x1f : (prefix[4] >> 1) & 0x3f;
        if (h264 ? type >= 1 && type <= 5 : type <= 31) {
            BOOL outputKeyframe = h264 ? type == 5 : type >= 16 && type <= 21;
            CHECK(outputKeyframe == keyframe);
            sawSlice = YES;
        }
        offset += 4 + length;
    }
    CHECK(sawSlice);
}

static void roundTrip(DispatchTable *table, uint32_t subID, const char *label) {
    Driver driver = {0};
    openDriver(&driver, table, subID);
    rn_vk_venc_codec_t codec = subID == hevc ? RN_VENC_HEVC : RN_VENC_H264;
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    CVPixelBufferRef input = NULL;
    OK(CVPixelBufferCreate(NULL, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                           (__bridge CFDictionaryRef)attrs, &input));
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(input);
    CHECK(surface);
    uint8_t *au = malloc(ringCapacity), *vcl = malloc(ringCapacity);
    CHECK(au && vcl);
    const uint8_t *ring = (const uint8_t *)(uintptr_t)driver.ringAddress;
    unsigned seen = 0;
    CMVideoFormatDescriptionRef format = NULL;
    VTDecompressionSessionRef decoder = NULL;
    for (unsigned frame = 0; frame < frames; frame++) {
        fillFrame(input, frame);
        BOOL keyframe = frame == 0 || frame == 2;
        uint32_t start = 0;
        size_t count = codec == RN_VENC_HEVC ? encodeHEVC(&driver, surface, frame, keyframe, &start)
                                            : encodeAVC(&driver, surface, frame, keyframe, subID == interactive, &start);
        CHECK(count > 4 && count <= ringCapacity && start < ringCapacity);
        size_t first = MIN(count, ringCapacity - start);
        memcpy(au, ring + start, first);
        if (first < count) memcpy(au + first, ring, count - first);
        if (keyframe) {
            CMVideoFormatDescriptionRef nextFormat = makeFormat(codec, au, count);
            if (!format) {
                format = nextFormat;
                VTDecompressionOutputCallbackRecord callback = {decoded, &seen};
                NSDictionary *spec = @{
                    (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO,
                };
                OK(VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)spec,
                                                (__bridge CFDictionaryRef)attrs, &callback, &decoder));
            } else {
                CHECK(CMFormatDescriptionEqual(format, nextFormat));
                CFRelease(nextFormat);
            }
        }
        int n = rn_vk_venc_annexb_to_length_prefixed_vcl(au, count, codec, vcl, ringCapacity, NULL);
        CHECK(n > 4 && decoder);
        size_t length = (size_t)n;
        checkSlices(codec, vcl, length, keyframe);
        CMBlockBufferRef block = NULL;
        OK(CMBlockBufferCreateWithMemoryBlock(NULL, NULL, length, NULL, NULL, 0, length, 0, &block));
        OK(CMBlockBufferReplaceDataBytes(vcl, block, 0, length));
        CMSampleTimingInfo timing = {CMTimeMake(1, 60), CMTimeMake(frame, 60), kCMTimeInvalid};
        CMSampleBufferRef sample = NULL;
        OK(CMSampleBufferCreateReady(NULL, block, format, 1, 1, &timing, 1, &length, &sample));
        OK(VTDecompressionSessionDecodeFrame(decoder, sample, 0, (void *)(uintptr_t)(frame + 1), NULL));
        CFRelease(sample);
        CFRelease(block);
        printf("%s frame %u: %zu bytes%s\n", label, frame, count, first < count ? " (ring wrapped)" : "");
    }
    OK(VTDecompressionSessionFinishDelayedFrames(decoder));
    OK(VTDecompressionSessionWaitForAsynchronousFrames(decoder));
    CHECK(__atomic_load_n(&seen, __ATOMIC_RELAXED) == (1u << frames) - 1);
    VTDecompressionSessionInvalidate(decoder);
    CFRelease(decoder);
    CFRelease(format);
    CVPixelBufferRelease(input);
    free(vcl);
    free(au);
    closeDriver(&driver);
    printf("PASS %s: %d NV12 frames encoded and software-decoded\n", label, frames);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        BOOL withHEVC = argc == 3 && !strcmp(argv[2], "--test-hevc");
        if ((argc != 2 && !withHEVC) || argv[1][0] != '/') {
            fprintf(stderr, "usage: rn_gva_driver_test /absolute/path/to/vendor-bundle-executable [--test-hevc]\n");
            return 2;
        }
        alarm(60);
        setbuf(stdout, NULL);
        void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!bundle) {
            fprintf(stderr, "dlopen %s: %s\n", argv[1], dlerror());
            return 1;
        }
        CreateAccelerator create = (CreateAccelerator)dlsym(bundle, "AVD_CreateAVDAccelerator");
        DestroyAccelerator destroy = (DestroyAccelerator)dlsym(bundle, "AVD_DestroyAVDAccelerator");
        CHECK(create && destroy);
        uint64_t parameters[8] = {0};
        Identity identity = {0};
        void *entryTable = NULL;
        CHECK(create(NULL, parameters, &identity) != 0);
        OK(create(&entryTable, parameters, &identity));
        DispatchTable *table = entryTable;
        CHECK(table && identity.renderer == 0x01020000);
        checkCapabilities(identity.capabilities, withHEVC);
        roundTrip(table, avc, "H.264");
        roundTrip(table, interactive, "H.264 low latency");
        if (withHEVC) roundTrip(table, hevc, "HEVC");
        OK(destroy(table));
        return 0;
    }
}
