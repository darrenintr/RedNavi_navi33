// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#if __has_include(<Metal/MTLIOCommandQueue.h>)
#include <compression.h>
#include <sys/stat.h>

NS_ASSUME_NONNULL_BEGIN

API_AVAILABLE(macos(13.0))
static NSError *rn_io_error(MTLIOError code, NSString *message, int cause) {
    NSMutableDictionary *info = [@{NSLocalizedDescriptionKey: message} mutableCopy];
    if (cause) info[NSUnderlyingErrorKey] = [NSError errorWithDomain:NSPOSIXErrorDomain code:cause userInfo:nil];
    return [NSError errorWithDomain:MTLIOErrorDomain code:code userInfo:info];
}

static int rn_io_pread(int fd, void *dst, size_t bytes, uint64_t offset) {
    uint8_t *p = dst;
    while (bytes) {
        ssize_t n = pread(fd, p, MIN(bytes, (size_t)INT_MAX), (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n == 0 ? EIO : errno;
        p += n;
        bytes -= (size_t)n;
        offset += (uint64_t)n;
    }
    return 0;
}

// The output of the public Metal compression API is a little-endian header
// followed by a table of chunk entries. The final chunk may be short.
typedef struct { uint64_t magic, chunkSize, chunkCount; } RNIOHeader;
// MTLIOCreateCompressionContext writes a one-byte flag and leaves the
// alignment padding unspecified. Only the flag participates in validation.
typedef struct { uint8_t compressed, padding[7]; uint64_t offset, bytes; } RNIOChunk;
_Static_assert(sizeof(RNIOChunk) == 24 && offsetof(RNIOChunk, offset) == 8, "Metal I/O chunk layout");

enum { RN_IO_CHUNK_CACHE_SLOTS = 4 };
typedef struct {
    uint64_t index;
    uint64_t tick;
    uint8_t *plain;
    size_t actual;
    size_t cap;
    BOOL valid;
} RNIOChunkCacheSlot;

API_AVAILABLE(macos(13.0))
@interface RedNaviMTLIOFile : NSObject <MTLIOFileHandle> {
@public
    id<MTLDevice> device;
}
@property (atomic, copy, nullable) NSString *label;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)dev URL:(NSURL *)url
                   compression:(NSInteger)method error:(NSError * _Nullable * _Nullable)error;
- (int)read:(void *)destination bytes:(size_t)bytes offset:(uint64_t)offset;
@end

@implementation RedNaviMTLIOFile {
    int _fd;
    uint64_t _fileBytes, _dataStart;
    RNIOHeader _header;
    compression_algorithm _algorithm;
    RNIOChunk *_chunks;
    os_unfair_lock _cacheLock;
    RNIOChunkCacheSlot _cache[RN_IO_CHUNK_CACHE_SLOTS];
    uint64_t _cacheTick;
}
- (nullable instancetype)initWithDevice:(id<MTLDevice>)dev URL:(NSURL *)url
                   compression:(NSInteger)method error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!(self = [super init])) return nil;
    _fd = -1;
    _cacheLock = OS_UNFAIR_LOCK_INIT;
    device = dev;
    static const compression_algorithm algorithms[] = {
        [MTLIOCompressionMethodZlib] = COMPRESSION_ZLIB,
        [MTLIOCompressionMethodLZFSE] = COMPRESSION_LZFSE,
        [MTLIOCompressionMethodLZ4] = COMPRESSION_LZ4_RAW,
        [MTLIOCompressionMethodLZMA] = COMPRESSION_LZMA,
        [MTLIOCompressionMethodLZBitmap] = COMPRESSION_LZBITMAP,
    };
    if (method < -1 || method >= (NSInteger)(sizeof(algorithms) / sizeof(algorithms[0]))) {
        if (error) *error = rn_io_error(MTLIOErrorInternal, @"Unknown Metal I/O compression method", EINVAL);
        return nil;
    }
    const char *path = [url isKindOfClass:[NSURL class]] && url.isFileURL ? url.fileSystemRepresentation : NULL;
    if (path) _fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    int cause = !path ? EINVAL : _fd < 0 ? errno : fstat(_fd, &st) < 0 ? errno :
                !S_ISREG(st.st_mode) || st.st_size < 0 ? EINVAL : 0;
    if (cause) {
        if (error) *error = rn_io_error(MTLIOErrorURLInvalid, @"Metal I/O requires a readable regular file", cause);
        return nil;
    }
    _fileBytes = (uint64_t)st.st_size;
    if (method == -1) return self;
    _algorithm = algorithms[method];
    uint64_t tableBytes;
    if (rn_io_pread(_fd, &_header, sizeof(_header), 0) || _header.magic != UINT64_C(0xbadc0fee) ||
        !_header.chunkSize || _header.chunkSize > (64u << 20) ||
        _header.chunkCount > UINT64_MAX / _header.chunkSize ||
        __builtin_mul_overflow(_header.chunkCount, sizeof(RNIOChunk), &tableBytes) ||
        __builtin_add_overflow(sizeof(_header), tableBytes, &_dataStart) || _dataStart > _fileBytes) {
        if (error) *error = rn_io_error(MTLIOErrorInternal, @"Invalid Metal I/O compressed file header", EINVAL);
        return nil;
    }
    if (tableBytes && tableBytes <= (16u << 20)) {
        RNIOChunk *table = malloc((size_t)tableBytes);
        if (table) {
            if (rn_io_pread(_fd, table, (size_t)tableBytes, sizeof(_header)) == 0) _chunks = table;
            else free(table);
        }
    }
    return self;
}
- (void)dealloc {
    free(_chunks);
    for (unsigned i = 0; i < RN_IO_CHUNK_CACHE_SLOTS; i++) free(_cache[i].plain);
    if (_fd >= 0) close(_fd);
}
- (int)read:(void *)destination bytes:(size_t)bytes offset:(uint64_t)offset {
    if (!bytes) return 0;
    const uint64_t limit = _algorithm ? _header.chunkSize * _header.chunkCount : _fileBytes;
    if (offset > limit || bytes > limit - offset) return EINVAL;
    if (!_algorithm) return rn_io_pread(_fd, destination, bytes, offset);

    const BOOL cacheable = _header.chunkSize <= (4u << 20);
    uint8_t *dst = destination;
    while (bytes) {
        const uint64_t index = offset / _header.chunkSize;
        const size_t inChunk = (size_t)(offset % _header.chunkSize);
        const size_t take = MIN(bytes, (size_t)_header.chunkSize - inChunk);
        const BOOL last = index == _header.chunkCount - 1;
        if (cacheable) {
            int hitRc = -1;
            os_unfair_lock_lock(&_cacheLock);
            for (unsigned i = 0; i < RN_IO_CHUNK_CACHE_SLOTS; i++) {
                if (!_cache[i].valid || _cache[i].index != index) continue;
                if (inChunk > _cache[i].actual || take > _cache[i].actual - inChunk) {
                    hitRc = EINVAL;
                } else {
                    memcpy(dst, _cache[i].plain + inChunk, take);
                    _cache[i].tick = ++_cacheTick;
                    hitRc = 0;
                }
                break;
            }
            os_unfair_lock_unlock(&_cacheLock);
            if (hitRc >= 0) {
                if (hitRc) return hitRc;
                dst += take;
                offset += take;
                bytes -= take;
                continue;
            }
        }
        RNIOChunk entry;
        int rc = 0;
        if (_chunks) {
            entry = _chunks[index];
        } else {
            rc = rn_io_pread(_fd, &entry, sizeof(entry), sizeof(_header) + index * sizeof(entry));
            if (rc) return rc;
        }
        if (entry.compressed > 1 || entry.offset < _dataStart || entry.offset > _fileBytes ||
            !entry.bytes || entry.bytes > _header.chunkSize || entry.bytes > _fileBytes - entry.offset) return EINVAL;
        if (!entry.compressed) {
            if ((!last && entry.bytes != _header.chunkSize) ||
                inChunk > entry.bytes || take > entry.bytes - inChunk) return EINVAL;
            rc = rn_io_pread(_fd, dst, take, entry.offset + inChunk);
            if (rc) return rc;
        } else {
            const size_t capacity = (size_t)_header.chunkSize + 1;
            uint8_t *packed = malloc((size_t)entry.bytes);
            uint8_t *plain = malloc(capacity);
            size_t actual = 0;
            if (!packed || !plain) rc = ENOMEM;
            if (!rc) rc = rn_io_pread(_fd, packed, (size_t)entry.bytes, entry.offset);
            if (!rc) {
                actual = compression_decode_buffer(plain, capacity, packed, (size_t)entry.bytes,
                                                   NULL, _algorithm);
                if (!actual || actual > _header.chunkSize || (!last && actual != _header.chunkSize) ||
                    inChunk > actual || take > actual - inChunk) rc = EINVAL;
                else memcpy(dst, plain + inChunk, take);
            }
            free(packed);
            if (!rc && cacheable) {
                uint8_t *evicted = NULL;
                os_unfair_lock_lock(&_cacheLock);
                int victim = -1;
                uint64_t oldest = UINT64_MAX;
                for (unsigned i = 0; i < RN_IO_CHUNK_CACHE_SLOTS; i++) {
                    if (_cache[i].valid && _cache[i].index == index) { victim = (int)i; break; }
                    if (!_cache[i].valid) { victim = (int)i; break; }
                    if (_cache[i].tick < oldest) { oldest = _cache[i].tick; victim = (int)i; }
                }
                if (victim >= 0) {
                    evicted = _cache[victim].plain;
                    _cache[victim] = (RNIOChunkCacheSlot){
                        .index = index, .tick = ++_cacheTick, .plain = plain,
                        .actual = actual, .cap = capacity, .valid = YES
                    };
                    plain = NULL;
                }
                os_unfair_lock_unlock(&_cacheLock);
                free(evicted);
            }
            free(plain);
            if (rc) return rc;
        }
        dst += take;
        offset += take;
        bytes -= take;
    }
    return 0;
}
@end

@class RedNaviMTLIOBuffer;
API_AVAILABLE(macos(13.0))
@interface RedNaviMTLIOQueue : NSObject <MTLIOCommandQueue> {
@public
    id<MTLDevice> device;
    id<MTLIOScratchBufferAllocator> allocator;
    RedNaviMTLCommandQueue *blitQueue;
}
@property (atomic, copy, nullable) NSString *label;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)dev descriptor:(MTLIOCommandQueueDescriptor *)descriptor;
- (void)submit:(RedNaviMTLIOBuffer *)buffer commit:(BOOL)commit;
- (nullable RedNaviMTLBuffer *)acquireArena:(NSUInteger)minBytes;
- (void)releaseArena:(nullable RedNaviMTLBuffer *)arena;
@end

enum {
    RN_IO_OP_LOAD_BYTES = 0,
    RN_IO_OP_LOAD_BUFFER = 1,
    RN_IO_OP_LOAD_TEXTURE = 2,
    RN_IO_OP_WAIT_EVENT = 3,
    RN_IO_OP_SIGNAL_EVENT = 4,
    RN_IO_OP_BARRIER = 5,
    RN_IO_ARENA_DEFAULT_BYTES = 4u << 20,
    RN_IO_ARENA_MAX_POOL_BYTES = 32u << 20,
    RN_IO_ARENA_POOL_CAP = 4,
};

API_AVAILABLE(macos(13.0))
@interface RNIOOp : NSObject {
@public
    int kind;
    RedNaviMTLIOFile *keepFile;
    __weak RedNaviMTLIOFile *weakFile;
    RedNaviMTLBuffer *keepBuffer;
    __weak RedNaviMTLBuffer *weakBuffer;
    RedNaviMTLTexture *keepTexture;
    __weak RedNaviMTLTexture *weakTexture;
    RedNaviMTLSharedEvent *keepEvent;
    __weak RedNaviMTLSharedEvent *weakEvent;
    void *pointer;
    NSUInteger offset, size, sourceOffset;
    NSUInteger slice, level, rowPitch, imagePitch;
    MTLSize texSize;
    MTLOrigin origin;
    uint64_t eventValue;
}
@end
@implementation RNIOOp
@end

API_AVAILABLE(macos(13.0))
@interface RNIOStatusWrite : NSObject {
@public
    RedNaviMTLBuffer *keepBuffer;
    __weak RedNaviMTLBuffer *weakBuffer;
    NSUInteger offset;
}
@end
@implementation RNIOStatusWrite
@end

API_AVAILABLE(macos(13.0))
@interface RedNaviMTLIOBuffer : NSObject <MTLIOCommandBuffer> {
@public
    // Enqueue and commit are serialized by the queue's monitor.
    BOOL enqueued, committed;
}
@property (atomic, copy, nullable) NSString *label;
- (instancetype)initWithQueue:(RedNaviMTLIOQueue *)queue retained:(BOOL)retained;
- (NSArray<MTLIOCommandBufferHandler> *)execute;
@end

@implementation RedNaviMTLIOQueue {
    NSMutableArray *_pending;
    dispatch_queue_t _workers;
    NSUInteger _inFlight, _maxInFlight;
    os_unfair_lock _arenaLock;
    NSMutableArray<RedNaviMTLBuffer *> *_arenaPool;
}
- (nullable instancetype)initWithDevice:(id<MTLDevice>)dev descriptor:(MTLIOCommandQueueDescriptor *)desc {
    if ((self = [super init])) {
        device = dev;
        allocator = desc.scratchBufferAllocator;
        blitQueue = [[RedNaviMTLCommandQueue alloc] initWithDevice:dev];
        _pending = [NSMutableArray new];
        _arenaLock = OS_UNFAIR_LOCK_INIT;
        _arenaPool = [NSMutableArray arrayWithCapacity:RN_IO_ARENA_POOL_CAP];
        const NSUInteger cap = desc.maxCommandBufferCount ?: 4;
        _maxInFlight = desc.type == MTLIOCommandQueueTypeSerial ? 1 :
            MIN(cap, desc.maxCommandsInFlight ?: cap);
        const qos_class_t qos = desc.priority == MTLIOPriorityHigh ? QOS_CLASS_USER_INITIATED :
            desc.priority == MTLIOPriorityLow ? QOS_CLASS_UTILITY : QOS_CLASS_DEFAULT;
        _workers = dispatch_queue_create("org.rednavi.metal.io",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, qos, 0));
    }
    return self;
}
- (nullable RedNaviMTLBuffer *)acquireArena:(NSUInteger)minBytes {
    const NSUInteger want = MAX(minBytes, (NSUInteger)RN_IO_ARENA_DEFAULT_BYTES);
    RedNaviMTLBuffer *hit = nil;
    os_unfair_lock_lock(&_arenaLock);
    NSUInteger bestIdx = NSNotFound;
    NSUInteger bestLen = NSUIntegerMax;
    for (NSUInteger i = 0; i < _arenaPool.count; i++) {
        RedNaviMTLBuffer *cand = _arenaPool[i];
        if (cand->len >= minBytes && cand->len < bestLen) {
            bestIdx = i;
            bestLen = cand->len;
        }
    }
    if (bestIdx != NSNotFound) {
        hit = _arenaPool[bestIdx];
        [_arenaPool removeObjectAtIndex:bestIdx];
    }
    os_unfair_lock_unlock(&_arenaLock);
    if (hit) return hit;
    return [[RedNaviMTLBuffer alloc] initWithDevice:device length:want options:MTLResourceStorageModeShared];
}
- (void)releaseArena:(nullable RedNaviMTLBuffer *)arena {
    if (!arena || arena->len > RN_IO_ARENA_MAX_POOL_BYTES) return;
    os_unfair_lock_lock(&_arenaLock);
    if (_arenaPool.count < RN_IO_ARENA_POOL_CAP) [_arenaPool addObject:arena];
    os_unfair_lock_unlock(&_arenaLock);
}
- (id<MTLIOCommandBuffer>)commandBuffer {
    return [[RedNaviMTLIOBuffer alloc] initWithQueue:self retained:YES];
}
- (id<MTLIOCommandBuffer>)commandBufferWithUnretainedReferences {
    return [[RedNaviMTLIOBuffer alloc] initWithQueue:self retained:NO];
}
// Called with the queue locked. Reserved but uncommitted buffers keep their
// enqueue position. Barriers retire only after all earlier buffers finish.
- (void)schedule {
    while (_pending.count && _inFlight < _maxInFlight) {
        id entry = _pending.firstObject;
        if (entry == [NSNull null]) {
            if (_inFlight) return;
            [_pending removeObjectAtIndex:0];
            continue;
        }
        RedNaviMTLIOBuffer *buffer = entry;
        if (!buffer->committed) return;
        [_pending removeObjectAtIndex:0];
        _inFlight++;
        dispatch_async(_workers, ^{
            @autoreleasepool {
                NSArray<MTLIOCommandBufferHandler> *handlers = [buffer execute];
                @synchronized (self) {
                    self->_inFlight--;
                    [self schedule];
                }
                for (MTLIOCommandBufferHandler handler in handlers) handler(buffer);
            }
        });
    }
}
- (void)submit:(RedNaviMTLIOBuffer *)buffer commit:(BOOL)commit {
    @synchronized (self) {
        if (!buffer->enqueued) {
            buffer->enqueued = YES;
            [_pending addObject:buffer];
        }
        if (commit) buffer->committed = YES;
        [self schedule];
    }
}
- (void)enqueueBarrier {
    @synchronized (self) {
        [_pending addObject:[NSNull null]];
        [self schedule];
    }
}
@end

API_AVAILABLE(macos(13.0))
static MTLIOStatus rn_io_failed(NSError * _Nullable * _Nullable error, NSString *message, int cause) {
    if (error) *error = rn_io_error(MTLIOErrorInternal, message, cause);
    return MTLIOStatusError;
}

@implementation RedNaviMTLIOBuffer {
    RedNaviMTLIOQueue *_queue;
    BOOL _retained, _sealed, _cancelled, _groupEntered;
    MTLIOStatus _status;
    NSError *_error;
    dispatch_group_t _finished;
    NSMutableArray<RNIOOp *> *_operations;
    NSMutableArray<MTLIOCommandBufferHandler> *_handlers;
    NSMutableArray<RNIOStatusWrite *> *_statusWrites;
    NSMutableArray<NSString *> *_debugGroups;
}
- (instancetype)initWithQueue:(RedNaviMTLIOQueue *)queue retained:(BOOL)retained {
    if ((self = [super init])) {
        _queue = queue;
        _retained = retained;
        _finished = dispatch_group_create();
        dispatch_group_enter(_finished);
        _groupEntered = YES;
        _operations = [NSMutableArray new];
        _handlers = [NSMutableArray new];
        _statusWrites = [NSMutableArray new];
    }
    return self;
}
- (void)dealloc {
    if (_finished && _groupEntered) {
        _groupEntered = NO;
        dispatch_group_leave(_finished);
    }
}
- (MTLIOStatus)status { @synchronized (self) { return _status; } }
- (nullable NSError *)error { @synchronized (self) { return _error; } }
- (void)enqueue { [_queue submit:self commit:NO]; }
- (void)commit {
    @synchronized (self) {
        if (_sealed) return;
        _sealed = YES;
    }
    [_queue submit:self commit:YES];
}
- (void)waitUntilCompleted { dispatch_group_wait(_finished, DISPATCH_TIME_FOREVER); }
- (void)tryCancel { @synchronized (self) { _cancelled = YES; } }
- (BOOL)isCancelled { @synchronized (self) { return _cancelled; } }
- (void)addCompletedHandler:(MTLIOCommandBufferHandler)block {
    if (!block) return;
    @synchronized (self) {
        if (_status == MTLIOStatusPending) {
            [_handlers addObject:[block copy]];
            return;
        }
    }
    block(self);
}
- (void)addOp:(RNIOOp *)op {
    @synchronized (self) {
        if (!_sealed) [_operations addObject:op];
    }
}
- (void)addBarrier {
    RNIOOp *op = [RNIOOp new];
    op->kind = RN_IO_OP_BARRIER;
    [self addOp:op];
}
- (void)pushDebugGroup:(NSString *)string {
    @synchronized (self) {
        if (_sealed || !string) return;
        if (!_debugGroups) _debugGroups = [NSMutableArray new];
        [_debugGroups addObject:[string copy]];
    }
}
- (void)popDebugGroup {
    @synchronized (self) { if (!_sealed) [_debugGroups removeLastObject]; }
}
- (BOOL)ownsFile:(RedNaviMTLIOFile *)file {
    return [file isKindOfClass:[RedNaviMTLIOFile class]] && file->device == _queue->device;
}
- (BOOL)ownsBuffer:(RedNaviMTLBuffer *)buffer offset:(NSUInteger)offset bytes:(NSUInteger)bytes {
    return [buffer isKindOfClass:[RedNaviMTLBuffer class]] && buffer->dev == _queue->device &&
           buffer->b && !buffer->aliasable && !buffer->userGone &&
           offset <= buffer->len && bytes <= buffer->len - offset;
}
- (void)loadBytes:(void *)pointer size:(NSUInteger)size sourceHandle:(id<MTLIOFileHandle>)handle
   sourceHandleOffset:(NSUInteger)offset {
    RNIOOp *op = [RNIOOp new];
    op->kind = RN_IO_OP_LOAD_BYTES;
    op->keepFile = _retained ? (id)handle : nil;
    op->weakFile = (id)handle;
    op->pointer = pointer;
    op->size = size;
    op->sourceOffset = offset;
    [self addOp:op];
}
- (void)loadBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset size:(NSUInteger)size
      sourceHandle:(id<MTLIOFileHandle>)handle sourceHandleOffset:(NSUInteger)sourceOffset {
    RNIOOp *op = [RNIOOp new];
    op->kind = RN_IO_OP_LOAD_BUFFER;
    op->keepFile = _retained ? (id)handle : nil;
    op->weakFile = (id)handle;
    op->keepBuffer = _retained ? (id)buffer : nil;
    op->weakBuffer = (id)buffer;
    op->offset = offset;
    op->size = size;
    op->sourceOffset = sourceOffset;
    [self addOp:op];
}
- (void)loadTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level size:(MTLSize)size
       sourceBytesPerRow:(NSUInteger)rowPitch sourceBytesPerImage:(NSUInteger)imagePitch
       destinationOrigin:(MTLOrigin)origin sourceHandle:(id<MTLIOFileHandle>)handle
       sourceHandleOffset:(NSUInteger)sourceOffset {
    RNIOOp *op = [RNIOOp new];
    op->kind = RN_IO_OP_LOAD_TEXTURE;
    op->keepFile = _retained ? (id)handle : nil;
    op->weakFile = (id)handle;
    op->keepTexture = _retained ? (id)texture : nil;
    op->weakTexture = (id)texture;
    op->slice = slice;
    op->level = level;
    op->texSize = size;
    op->rowPitch = rowPitch;
    op->imagePitch = imagePitch;
    op->origin = origin;
    op->sourceOffset = sourceOffset;
    [self addOp:op];
}
- (void)copyStatusToBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset {
    RNIOStatusWrite *w = [RNIOStatusWrite new];
    w->keepBuffer = _retained ? (id)buffer : nil;
    w->weakBuffer = (id)buffer;
    w->offset = offset;
    @synchronized (self) {
        if (!_sealed) [_statusWrites addObject:w];
    }
}
- (void)waitForEvent:(id<MTLSharedEvent>)event value:(uint64_t)value {
    RNIOOp *op = [RNIOOp new];
    op->kind = RN_IO_OP_WAIT_EVENT;
    op->keepEvent = _retained ? (id)event : nil;
    op->weakEvent = (id)event;
    op->eventValue = value;
    [self addOp:op];
}
- (void)signalEvent:(id<MTLSharedEvent>)event value:(uint64_t)value {
    RNIOOp *op = [RNIOOp new];
    op->kind = RN_IO_OP_SIGNAL_EVENT;
    op->keepEvent = _retained ? (id)event : nil;
    op->weakEvent = (id)event;
    op->eventValue = value;
    [self addOp:op];
}
- (NSArray<MTLIOCommandBufferHandler> *)execute {
    MTLIOStatus status = [self isCancelled] ? MTLIOStatusCancelled : MTLIOStatusComplete;
    NSError *error = nil;
    RedNaviMTLIOQueue *queue = _queue;

    __block id<MTLCommandBuffer> batchCmd = nil;
    __block id<MTLBlitCommandEncoder> batchBlit = nil;
    __block NSMutableArray<RedNaviMTLBuffer *> *batchArenas = nil;
    __block NSMutableArray<id<MTLIOScratchBuffer>> *batchScratches = nil;
    __block RedNaviMTLBuffer *curArena = nil;
    __block uint8_t *curArenaPtr = NULL;
    __block NSUInteger curArenaPos = 0, curArenaCap = 0, batchBytes = 0;

    void (^recycleArenas)(void) = ^{
        for (RedNaviMTLBuffer *a in batchArenas) [queue releaseArena:a];
        [batchArenas removeAllObjects];
        [batchScratches removeAllObjects];
        curArena = nil;
        curArenaPtr = NULL;
        curArenaPos = 0;
        curArenaCap = 0;
        batchBytes = 0;
    };
    BOOL (^flushBatch)(NSError **outErr, NSString *failMsg) = ^BOOL(NSError **outErr, NSString *failMsg) {
        if (!batchCmd) return YES;
        [batchBlit endEncoding];
        batchBlit = nil;
        [batchCmd commit];
        [batchCmd waitUntilCompleted];
        const BOOL ok = batchCmd.status == MTLCommandBufferStatusCompleted;
        if (!ok && outErr) *outErr = batchCmd.error ?: rn_io_error(MTLIOErrorInternal, failMsg, 0);
        batchCmd = nil;
        recycleArenas();
        return ok;
    };
    void (^discardBatch)(void) = ^{
        if (batchBlit) { [batchBlit endEncoding]; batchBlit = nil; }
        batchCmd = nil;
        recycleArenas();
    };
    BOOL (^ensureBlit)(void) = ^BOOL(void) {
        if (!batchCmd) {
            batchCmd = [queue->blitQueue commandBuffer];
            batchBlit = [batchCmd blitCommandEncoder];
        }
        return batchCmd != nil && batchBlit != nil;
    };
    BOOL (^allocArenaSlice)(NSUInteger need, RedNaviMTLBuffer **outBuf, NSUInteger *outOff, void **outPtr, NSError **outErr) =
        ^BOOL(NSUInteger need, RedNaviMTLBuffer **outBuf, NSUInteger *outOff, void **outPtr, NSError **outErr) {
        NSUInteger aligned = (curArenaPos + 255u) & ~(NSUInteger)255u;
        if (!curArena || aligned > curArenaCap || need > curArenaCap - aligned) {
            if (batchCmd && batchBytes >= RN_IO_ARENA_MAX_POOL_BYTES) {
                if (!flushBatch(outErr, @"Metal I/O upload failed")) return NO;
            }
            RedNaviMTLBuffer *fresh = [queue acquireArena:need];
            uint8_t *ptr = fresh ? [fresh contents] : NULL;
            if (!fresh || !ptr) {
                if (outErr) *outErr = rn_io_error(MTLIOErrorInternal, @"Metal I/O staging allocation failed", ENOMEM);
                return NO;
            }
            if (!batchArenas) batchArenas = [NSMutableArray arrayWithCapacity:2];
            [batchArenas addObject:fresh];
            curArena = fresh;
            curArenaPtr = ptr;
            curArenaCap = fresh->len;
            aligned = 0;
        }
        *outBuf = curArena;
        *outOff = aligned;
        *outPtr = curArenaPtr + aligned;
        curArenaPos = aligned + need;
        batchBytes += need;
        return YES;
    };

    for (RNIOOp *op in _operations) {
        if (status != MTLIOStatusComplete) break;
        if ([self isCancelled]) { status = MTLIOStatusCancelled; break; }
        switch (op->kind) {
        case RN_IO_OP_BARRIER:
            if (!flushBatch(&error, @"Metal I/O upload failed")) status = MTLIOStatusError;
            break;
        case RN_IO_OP_WAIT_EVENT:
        case RN_IO_OP_SIGNAL_EVENT: {
            RedNaviMTLSharedEvent *shared = op->keepEvent ?: op->weakEvent;
            if (![shared isKindOfClass:[RedNaviMTLSharedEvent class]] || shared->dev != queue->device) {
                status = rn_io_failed(&error, @"Invalid Metal I/O shared event", EINVAL);
                break;
            }
            if (!flushBatch(&error, @"Metal I/O upload failed")) { status = MTLIOStatusError; break; }
            if (op->kind == RN_IO_OP_WAIT_EVENT) {
                BOOL signaled = NO;
                uint64_t waitedMS = 0;
                const uint64_t kMaxEventWaitMS = 10000;
                while (![self isCancelled] && waitedMS < kMaxEventWaitMS) {
                    if ([shared waitFor:op->eventValue timeoutMS:25]) { signaled = YES; break; }
                    waitedMS += 25;
                }
                if (!signaled) {
                    if ([self isCancelled]) status = MTLIOStatusCancelled;
                    else status = rn_io_failed(&error, @"Timed out waiting for Metal I/O shared event", ETIMEDOUT);
                }
            } else {
                [shared signalValueAtLeast:op->eventValue];
            }
            break;
        }
        case RN_IO_OP_LOAD_BYTES: {
            RedNaviMTLIOFile *file = op->keepFile ?: op->weakFile;
            if (![self ownsFile:file] || (!op->pointer && op->size)) {
                status = rn_io_failed(&error, @"Invalid Metal I/O file or destination pointer", EINVAL);
                break;
            }
            const int rc = [file read:op->pointer bytes:op->size offset:op->sourceOffset];
            if (rc) status = rn_io_failed(&error, @"Metal I/O file read failed", rc);
            break;
        }
        case RN_IO_OP_LOAD_BUFFER: {
            RedNaviMTLIOFile *file = op->keepFile ?: op->weakFile;
            RedNaviMTLBuffer *dest = op->keepBuffer ?: op->weakBuffer;
            if (![self ownsFile:file] || ![self ownsBuffer:dest offset:op->offset bytes:op->size]) {
                status = rn_io_failed(&error, @"Invalid Metal I/O file or buffer range", EINVAL);
                break;
            }
            if (!op->size) break;
            RedNaviMTLBuffer *stage = nil;
            NSUInteger stageOff = 0;
            void *contents = NULL;
            if (!allocArenaSlice(op->size, &stage, &stageOff, &contents, &error)) { status = MTLIOStatusError; break; }
            const int rc = [file read:contents bytes:op->size offset:op->sourceOffset];
            if (rc) { status = rn_io_failed(&error, @"Metal I/O file read failed", rc); break; }
            if (!ensureBlit()) { status = rn_io_failed(&error, @"Metal I/O buffer upload failed", 0); break; }
            [batchBlit copyFromBuffer:(id)stage sourceOffset:stageOff toBuffer:(id)dest destinationOffset:op->offset size:op->size];
            break;
        }
        case RN_IO_OP_LOAD_TEXTURE: {
            RedNaviMTLIOFile *file = op->keepFile ?: op->weakFile;
            RedNaviMTLTexture *dest = op->keepTexture ?: op->weakTexture;
            if (![self ownsFile:file] || ![dest isKindOfClass:[RedNaviMTLTexture class]] ||
                dest->dev != queue->device || [dest isAliasable] || dest->samples != 1 || !dest->texel ||
                op->level >= dest->levels || op->slice >= rn_texture_slice_count((id)dest)) {
                status = rn_io_failed(&error, @"Invalid Metal I/O texture or subresource", EINVAL);
                break;
            }
            const MTLSize size = op->texSize;
            if (!size.width || !size.height || !size.depth) break;
            const MTLSize extent = rn_copy_mip_extent((id)dest, op->level);
            const NSUInteger block = MAX(dest->blockDim, 1u);
            if (!rn_texture_region_fits(op->origin, size, extent) || op->origin.x % block || op->origin.y % block ||
                (size.width % block && size.width != extent.width - op->origin.x) ||
                (size.height % block && size.height != extent.height - op->origin.y)) {
                status = rn_io_failed(&error, @"Invalid Metal I/O texture region", EINVAL);
                break;
            }
            const NSUInteger rowBytes = ((size.width + block - 1) / block) * dest->texel;
            const NSUInteger rows = (size.height + block - 1) / block;
            NSUInteger imageSpan, depthSpan, bytes;
            if (op->rowPitch < rowBytes || __builtin_mul_overflow(rows - 1, op->rowPitch, &imageSpan) ||
                __builtin_add_overflow(imageSpan, rowBytes, &imageSpan) ||
                (size.depth > 1 && op->imagePitch < imageSpan) ||
                __builtin_mul_overflow(size.depth - 1, op->imagePitch, &depthSpan) ||
                __builtin_add_overflow(depthSpan, imageSpan, &bytes)) {
                status = rn_io_failed(&error, @"Invalid Metal I/O texture source pitch", EINVAL);
                break;
            }
            RedNaviMTLBuffer *stage = nil;
            NSUInteger stageOff = 0;
            void *contents = NULL;
            if (queue->allocator) {
                id<MTLIOScratchBuffer> scratch = [queue->allocator newScratchBufferWithMinimumSize:bytes];
                if (!scratch && batchScratches.count) {
                    if (!flushBatch(&error, @"Metal I/O texture upload failed")) { status = MTLIOStatusError; break; }
                    scratch = [queue->allocator newScratchBufferWithMinimumSize:bytes];
                }
                stage = (id)scratch.buffer;
                contents = [self ownsBuffer:stage offset:0 bytes:bytes] && !stage->userPtr ? [stage contents] : NULL;
                if (!contents) { status = MTLIOStatusCancelled; break; }
                if (!batchScratches) batchScratches = [NSMutableArray arrayWithCapacity:4];
                [batchScratches addObject:scratch];
            } else {
                if (!allocArenaSlice(bytes, &stage, &stageOff, &contents, &error)) { status = MTLIOStatusError; break; }
            }
            const int rc = [file read:contents bytes:bytes offset:op->sourceOffset];
            if (rc) { status = rn_io_failed(&error, @"Metal I/O texture read failed", rc); break; }
            if (!ensureBlit()) { status = rn_io_failed(&error, @"Metal I/O texture upload failed", 0); break; }
            [batchBlit copyFromBuffer:(id)stage sourceOffset:stageOff sourceBytesPerRow:op->rowPitch sourceBytesPerImage:op->imagePitch
                           sourceSize:size toTexture:(id)dest destinationSlice:op->slice destinationLevel:op->level destinationOrigin:op->origin];
            break;
        }
        }
    }
    if (status == MTLIOStatusComplete) {
        if ([self isCancelled]) {
            discardBatch();
            status = MTLIOStatusCancelled;
        } else if (!flushBatch(&error, @"Metal I/O upload failed")) {
            status = MTLIOStatusError;
        }
    } else {
        discardBatch();
    }

    if (_statusWrites.count) {
        NSError *writeError = nil;
        for (RNIOStatusWrite *w in _statusWrites) {
            RedNaviMTLBuffer *dest = w->keepBuffer ?: w->weakBuffer;
            if (w->offset % sizeof(uint32_t) || ![self ownsBuffer:dest offset:w->offset bytes:sizeof(uint32_t)]) {
                if (!writeError) (void)rn_io_failed(&writeError, @"Invalid Metal I/O status destination", EINVAL);
                continue;
            }
            RedNaviMTLBuffer *stage = nil;
            NSUInteger stageOff = 0;
            void *ptr = NULL;
            if (!allocArenaSlice(sizeof(uint32_t), &stage, &stageOff, &ptr, &writeError)) continue;
            *(uint32_t *)ptr = (uint32_t)status;
            if (ensureBlit())
                [batchBlit copyFromBuffer:(id)stage sourceOffset:stageOff toBuffer:(id)dest destinationOffset:w->offset size:sizeof(uint32_t)];
            else if (!writeError)
                (void)rn_io_failed(&writeError, @"Metal I/O status blit failed", 0);
        }
        if (batchCmd && !flushBatch(&writeError, @"Metal I/O status upload failed")) {
            // error captured in writeError
        } else {
            recycleArenas();
        }
        if (writeError && !error) {
            error = writeError;
            status = MTLIOStatusError;
        }
    }
    @synchronized (self) {
        _status = status;
        _error = error;
        NSArray *handlers = [_handlers copy];
        _handlers = nil;
        _operations = nil;
        _statusWrites = nil;
        if (_groupEntered) {
            _groupEntered = NO;
            dispatch_group_leave(_finished);
        }
        return handlers;
    }
}
@end

API_AVAILABLE(macos(13.0))
static void rn_mtl3_install_io(Class cls, Class parent) {
    SEL queue = @selector(newIOCommandQueueWithDescriptor:error:);
    Method queueMethod = class_getInstanceMethod(parent, queue);
    typedef uintptr_t (*RNIOFactory)(id, SEL, id, NSError **);
    RNIOFactory nativeQueue = queueMethod ? (RNIOFactory)method_getImplementation(queueMethod) : NULL;
    class_addMethod(cls, queue, imp_implementationWithBlock(^uintptr_t(id self, MTLIOCommandQueueDescriptor *descriptor, NSError **error) {
        if (!rn_gate()) return nativeQueue ? nativeQueue(self, queue, descriptor, error) : 0;
        if (error) *error = nil;
        if (!descriptor || descriptor.type < MTLIOCommandQueueTypeConcurrent || descriptor.type > MTLIOCommandQueueTypeSerial ||
            descriptor.priority < MTLIOPriorityHigh || descriptor.priority > MTLIOPriorityLow) {
            if (error) *error = rn_io_error(MTLIOErrorInternal, @"Invalid Metal I/O queue descriptor", EINVAL);
            return 0;
        }
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLIOQueue alloc] initWithDevice:self descriptor:descriptor]);
    }), queueMethod ? method_getTypeEncoding(queueMethod) : "@32@0:8@16^@24");

    const char *raw[] = {"newIOFileHandleWithURL:error:", "newIOHandleWithURL:error:"};
    const char *packed[] = {"newIOFileHandleWithURL:compressionMethod:error:", "newIOHandleWithURL:compressionMethod:error:"};
    typedef uintptr_t (*RNIOCompressedFactory)(id, SEL, NSURL *, MTLIOCompressionMethod, NSError **);
    for (unsigned i = 0; i < sizeof(raw) / sizeof(raw[0]); i++) {
        SEL file = sel_registerName(raw[i]);
        Method fileMethod = class_getInstanceMethod(parent, file);
        RNIOFactory nativeFile = fileMethod ? (RNIOFactory)method_getImplementation(fileMethod) : NULL;
        class_addMethod(cls, file, imp_implementationWithBlock(^uintptr_t(id self, NSURL *url, NSError **error) {
            if (!rn_gate()) return nativeFile ? nativeFile(self, file, url, error) : 0;
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLIOFile alloc] initWithDevice:self URL:url compression:-1 error:error]);
        }), fileMethod ? method_getTypeEncoding(fileMethod) : "@32@0:8@16^@24");

        SEL compressed = sel_registerName(packed[i]);
        Method compressedMethod = class_getInstanceMethod(parent, compressed);
        RNIOCompressedFactory nativeCompressed = compressedMethod ? (RNIOCompressedFactory)method_getImplementation(compressedMethod) : NULL;
        class_addMethod(cls, compressed, imp_implementationWithBlock(^uintptr_t(id self, NSURL *url, MTLIOCompressionMethod method, NSError * _Nullable * _Nullable error) {
            if (!rn_gate()) return nativeCompressed ? nativeCompressed(self, compressed, url, method, error) : 0;
            if (method < 0) {
                if (error) *error = rn_io_error(MTLIOErrorInternal, @"Unknown Metal I/O compression method", EINVAL);
                return 0;
            }
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLIOFile alloc] initWithDevice:self URL:url compression:method error:error]);
        }), compressedMethod ? method_getTypeEncoding(compressedMethod) : "@40@0:8@16q24^@32");
    }
}

NS_ASSUME_NONNULL_END
#endif
