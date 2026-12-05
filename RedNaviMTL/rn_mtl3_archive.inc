// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

NS_ASSUME_NONNULL_BEGIN

enum { RN_ARCHIVE_VERSION = 1, RN_ARCHIVE_MAX_BYTES = 64 * 1024 * 1024, RN_ARCHIVE_MAX_ENTRIES = 16384 };

static NSError *rn_archive_error(MTLBinaryArchiveError code, NSString *reason) {
    return [NSError errorWithDomain:MTLBinaryArchiveDomain code:code
                           userInfo:@{NSLocalizedDescriptionKey: reason}];
}

static NSData *rn_archive_digest(NSData *key, uint8_t tag) {
    NSMutableData *data = [NSMutableData dataWithBytes:&tag length:1];
    [data appendData:key];
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    return [NSData dataWithBytes:digest length:sizeof(digest)];
}

static NSData *rn_archive_blob_digest(NSData *binary) {
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(binary.bytes, (CC_LONG)binary.length, digest);
    return [NSData dataWithBytes:digest length:sizeof(digest)];
}

static BOOL rn_archive_prime(RedNaviMTLComputePipelineState *pipeline) {
    if (!pipeline || !pipeline->c) return NO;
    const MTLSize required = pipeline->requiredThreads_;
    const uint32_t local[] = {
        required.width ? (uint32_t)required.width : MAX(1u, pipeline->localSize[0]),
        required.height ? (uint32_t)required.height : MAX(1u, pipeline->localSize[1]),
        required.depth ? (uint32_t)required.depth : MAX(1u, pipeline->localSize[2]),
    };
    return rn_vk_archive_prime_compute(rn_vk_shared(), pipeline->c, local) != 0;
}

static MTLSize rn_archive_required_threads(MTLComputePipelineDescriptor *desc) {
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (@available(macOS 26.0, *)) return desc.requiredThreadsPerThreadgroup;
#endif
    return MTLSizeMake(0, 0, 0);
}

static NSData * _Nullable rn_archive_compute_key(id<MTLDevice> device, MTLComputePipelineDescriptor *desc) {
    if (!desc || rn_has_link_requests(desc.linkedFunctions) || desc.preloadedLibraries.count ||
        desc.supportAddingBinaryFunctions) return nil;
    RedNaviMTLFunction *function = rn_ensure_function(device, desc.computeFunction);
    if (!function || !function->bitcode.length || function->type != MTLFunctionTypeKernel ||
        function->libraryDependencies.count || function->dependencyNames.count) return nil;
    return rn_archive_digest(rn_compute_pso_cache_key(nil, NULL, function, nil, desc.maxTotalThreadsPerThreadgroup,
        rn_archive_required_threads(desc), NO, desc.supportIndirectCommandBuffers), 1);
}

static NSData * _Nullable rn_archive_render_key(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc) {
    if (!desc || rn_has_link_requests(desc.vertexLinkedFunctions) || rn_has_link_requests(desc.fragmentLinkedFunctions) ||
        desc.vertexPreloadedLibraries.count || desc.fragmentPreloadedLibraries.count ||
        desc.supportAddingVertexBinaryFunctions || desc.supportAddingFragmentBinaryFunctions) return nil;
    RedNaviMTLFunction *vertex = rn_ensure_function(device, desc.vertexFunction);
    RedNaviMTLFunction *fragment = rn_ensure_function(device, desc.fragmentFunction);
    if (!vertex || !vertex->bitcode.length || vertex->libraryDependencies.count || vertex->dependencyNames.count ||
        (desc.fragmentFunction && (!fragment || !fragment->bitcode.length || fragment->libraryDependencies.count ||
                                   fragment->dependencyNames.count))) return nil;
    MTLRenderPipelineDescriptor *keyDescriptor = [desc copy];
    keyDescriptor.label = @"";
    return rn_archive_digest(rn_render_pso_cache_key(nil, NULL, keyDescriptor, vertex, fragment), 2);
}

@interface RedNaviMTLBinaryArchive : NSObject {
@public
    rn_vk_archive_cache *cache;
    NSMutableSet<NSData *> *entries;
}
@property (readonly) id<MTLDevice> device;
@property (atomic, copy, nullable) NSString *label;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError * _Nullable * _Nullable)error;
@end

@implementation RedNaviMTLBinaryArchive {
    rn_vk *_vk;
    uint64_t _compiler;
}
+ (void)load { class_addProtocol(self, @protocol(MTLBinaryArchive)); }
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!(self = [super init])) return nil;
    _device = device;
    _vk = rn_vk_shared();
    _compiler = _vk ? rn_air_binary_stamp(NULL) : 0;
    if (!_compiler || !descriptor) {
        if (error) *error = rn_archive_error(MTLBinaryArchiveErrorCompilationFailure, @"A compatible Vulkan device and AIR compiler are required");
        return nil;
    }
    entries = [NSMutableSet new];
    NSData *binary = nil;
    if (descriptor.url) {
        NSData *file = rn_read_pipeline_file(descriptor.url, RN_ARCHIVE_MAX_BYTES, error);
        if (!file.length || file.length > RN_ARCHIVE_MAX_BYTES) {
            if (error && !*error) *error = rn_archive_error(MTLBinaryArchiveErrorInvalidFile, @"Invalid binary archive file size or URL");
            return nil;
        }
        id plist = [NSPropertyListSerialization propertyListWithData:file options:NSPropertyListImmutable format:NULL error:error];
        NSDictionary *header = [plist isKindOfClass:[NSDictionary class]] ? plist : nil;
        id version = header[@"version"], stamp = header[@"compiler"], list = header[@"entries"];
        binary = header[@"pipelineCache"];
        if (![version isEqual:@(RN_ARCHIVE_VERSION)] || ![stamp isEqual:@(_compiler)] ||
            ![list isKindOfClass:[NSArray class]] || [list count] > RN_ARCHIVE_MAX_ENTRIES ||
            ![binary isKindOfClass:[NSData class]] || !binary.length ||
            ![header[@"pipelineCacheDigest"] isEqual:rn_archive_blob_digest(binary)]) {
            if (error) *error = rn_archive_error(MTLBinaryArchiveErrorInvalidFile, @"Invalid archive format or incompatible AIR compiler");
            return nil;
        }
        for (id key in list) {
            if (![key isKindOfClass:[NSData class]] || [key length] != CC_SHA256_DIGEST_LENGTH) {
                if (error) *error = rn_archive_error(MTLBinaryArchiveErrorInvalidFile, @"Invalid pipeline digest in archive");
                return nil;
            }
            [entries addObject:key];
        }
    }
    cache = rn_vk_archive_cache_open(_vk, binary.bytes, binary.length);
    if (!cache) {
        if (error) *error = rn_archive_error(descriptor.url ? MTLBinaryArchiveErrorInvalidFile : MTLBinaryArchiveErrorCompilationFailure,
            @"Vulkan refused the pipeline archive for this device");
        return nil;
    }
    return self;
}
- (void)dealloc { rn_vk_archive_cache_close(cache); }
- (BOOL)containsOrCanAdd:(NSData * _Nullable)key error:(NSError * _Nullable * _Nullable)error {
    if (!key || (![entries containsObject:key] && entries.count >= RN_ARCHIVE_MAX_ENTRIES)) {
        if (error) *error = rn_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"Unsupported descriptor or full pipeline archive");
        return NO;
    }
    return YES;
}
- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    NSData *key = rn_archive_compute_key(_device, descriptor);
    @synchronized (self) {
        if (![self containsOrCanAdd:key error:error]) return NO;
        if ([entries containsObject:key]) return YES;
        rn_vk_archive_cache *previous = rn_vk_archive_cache_select(cache);
        BOOL good = NO;
        @try {
            good = rn_archive_prime(rn_pso_from_compute_descriptor(_device, descriptor, NULL, error));
        } @finally {
            rn_vk_archive_cache_select(previous);
        }
        if (good) [entries addObject:key];
        else if (error && !*error) *error = rn_archive_error(MTLBinaryArchiveErrorCompilationFailure, @"Could not compile the compute archive pipeline");
        return good;
    }
}
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    NSData *key = rn_archive_render_key(_device, descriptor);
    @synchronized (self) {
        if (![self containsOrCanAdd:key error:error]) return NO;
        if ([entries containsObject:key]) return YES;
        rn_vk_archive_cache *previous = rn_vk_archive_cache_select(cache);
        BOOL good = NO;
        @try {
            RedNaviMTLRenderPipelineState *p = rn_render_pso_from_descriptor(_device, descriptor, NULL, error);
            good = p && !p->dead;
        } @finally {
            rn_vk_archive_cache_select(previous);
        }
        if (good) [entries addObject:key];
        else if (error && !*error) *error = rn_archive_error(MTLBinaryArchiveErrorCompilationFailure, @"Could not compile the render archive pipeline");
        return good;
    }
}
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = rn_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"Tile pipeline archives are unsupported");
    return NO;
}
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = rn_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"Mesh pipeline archives are unsupported");
    return NO;
}
- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor library:(id<MTLLibrary>)library error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = rn_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"Standalone binary functions are unsupported");
    return NO;
}
- (BOOL)addLibraryWithDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = rn_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"Stitched library archives are unsupported");
    return NO;
}
- (BOOL)serializeToURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!url.isFileURL) {
        if (error) *error = rn_archive_error(MTLBinaryArchiveErrorInvalidFile, @"Binary archives require a file URL");
        return NO;
    }
    NSData *binary;
    NSArray *keys;
    @synchronized (self) {
        size_t length = 0;
        void *raw = rn_vk_archive_cache_data(cache, &length, RN_ARCHIVE_MAX_BYTES);
        if (!raw) {
            if (error) *error = rn_archive_error(MTLBinaryArchiveErrorInternalError, @"Could not export the Vulkan pipeline archive");
            return NO;
        }
        binary = [NSData dataWithBytesNoCopy:raw length:length freeWhenDone:YES];
        keys = [entries.allObjects sortedArrayUsingComparator:^NSComparisonResult(NSData *a, NSData *b) {
            const int cmp = memcmp(a.bytes, b.bytes, CC_SHA256_DIGEST_LENGTH);
            return cmp < 0 ? NSOrderedAscending : cmp > 0 ? NSOrderedDescending : NSOrderedSame;
        }];
    }
    NSDictionary *format = @{@"version": @(RN_ARCHIVE_VERSION), @"compiler": @(_compiler),
                             @"entries": keys, @"pipelineCache": binary,
                             @"pipelineCacheDigest": rn_archive_blob_digest(binary)};
    NSData *file = [NSPropertyListSerialization dataWithPropertyList:format format:NSPropertyListBinaryFormat_v1_0 options:0 error:error];
    if (file.length > RN_ARCHIVE_MAX_BYTES) {
        if (error) *error = rn_archive_error(MTLBinaryArchiveErrorInvalidFile, @"Serialized binary archive exceeds the size limit");
        return NO;
    }
    return [file writeToURL:url options:NSDataWritingAtomic error:error];
}
@end

static RedNaviMTLBinaryArchive * _Nullable rn_archive_find(id<MTLDevice> device, NSData * _Nullable key, NSArray *archives) {
    if (!key) return nil;
    for (id value in archives) {
        if (![value isKindOfClass:[RedNaviMTLBinaryArchive class]]) continue;
        RedNaviMTLBinaryArchive *archive = value;
        if (archive.device != device) continue;
        @synchronized (archive) {
            if ([archive->entries containsObject:key]) return archive;
        }
    }
    return nil;
}

static BOOL rn_archive_requires_hit(MTLPipelineOption options, NSError * _Nullable * _Nullable error) {
    if (!(options & MTLPipelineOptionFailOnBinaryArchiveMiss)) return NO;
    if (error) *error = rn_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"Pipeline does not have a matching binary archive entry");
    return YES;
}

static id _Nullable rn_archive_compute_pipeline(id<MTLDevice> device, MTLComputePipelineDescriptor *desc, MTLPipelineOption options,
        MTLComputePipelineReflection * _Nullable __autoreleasing * _Nullable reflection, NSError * _Nullable * _Nullable error) {
    RedNaviMTLBinaryArchive *archive = desc.binaryArchives.count ?
        rn_archive_find(device, rn_archive_compute_key(device, desc), desc.binaryArchives) : nil;
    if (!archive) {
        if (rn_archive_requires_hit(options, error)) { if (reflection) *reflection = nil; return nil; }
        return rn_pso_from_compute_descriptor(device, desc, reflection, error);
    }
    @synchronized (archive) {
        rn_vk_archive_cache *previous = rn_vk_archive_cache_select(archive->cache);
        @try {
            RedNaviMTLComputePipelineState *p = rn_pso_from_compute_descriptor(device, desc, reflection, error);
            if (rn_archive_prime(p)) return p;
            if (rn_archive_requires_hit(options, error)) { if (reflection) *reflection = nil; return nil; }
        } @finally {
            rn_vk_archive_cache_select(previous);
        }
    }
    return rn_pso_from_compute_descriptor(device, desc, reflection, error);
}

static id _Nullable rn_archive_render_pipeline(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc, MTLPipelineOption options,
        MTLRenderPipelineReflection * _Nullable __autoreleasing * _Nullable reflection, NSError * _Nullable * _Nullable error) {
    RedNaviMTLBinaryArchive *archive = desc.binaryArchives.count ?
        rn_archive_find(device, rn_archive_render_key(device, desc), desc.binaryArchives) : nil;
    if (!archive) {
        if (rn_archive_requires_hit(options, error)) { if (reflection) *reflection = nil; return nil; }
        return rn_render_pso_from_descriptor(device, desc, reflection, error);
    }
    @synchronized (archive) {
        rn_vk_archive_cache *previous = rn_vk_archive_cache_select(archive->cache);
        @try {
            RedNaviMTLRenderPipelineState *p = rn_render_pso_from_descriptor(device, desc, reflection, error);
            if (p && !p->dead) return p;
            if (rn_archive_requires_hit(options, error)) { if (reflection) *reflection = nil; return nil; }
        } @finally {
            rn_vk_archive_cache_select(previous);
        }
    }
    return rn_render_pso_from_descriptor(device, desc, reflection, error);
}

NS_ASSUME_NONNULL_END
