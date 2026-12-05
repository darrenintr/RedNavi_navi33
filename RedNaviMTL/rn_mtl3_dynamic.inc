// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

NS_ASSUME_NONNULL_BEGIN

enum { RN_DYNAMIC_MAX_BYTES = 64 * 1024 * 1024 };

static NSError *rn_dynamic_error(MTLDynamicLibraryError code, NSString *reason) {
    return [NSError errorWithDomain:MTLDynamicLibraryDomain code:code
                           userInfo:@{NSLocalizedDescriptionKey: reason}];
}

@interface RedNaviMTLDynamicLibrary : NSObject <MTLDynamicLibrary>
@property (readonly) id<MTLDevice> device;
@property (readonly) NSString *installName;
@property (atomic, copy, nullable) NSString *label;
@property (readonly) NSData *nativeData;
@property (readonly, nullable) NSArray<NSString *> *dependencyNames;
@property (nonatomic, nullable) NSURL *origin;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device nativeData:(NSData *)nativeData error:(NSError **)error;
@end

@implementation RedNaviMTLDynamicLibrary
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device nativeData:(NSData *)nativeData error:(NSError **)error {
    if (!(self = [super init])) return nil;
    NSData *air = rn_metallib_air_data(nativeData);
    _installName = rn_native_dynamic_install_name(air ?: nativeData, error);
    if (!_installName) return nil;
    _device = device;
    _nativeData = [air ?: nativeData copy];
    _dependencyNames = rn_dynamic_dependency_names(_nativeData);
    return self;
}
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
    if (error) *error = nil;
    if (!url.isFileURL) {
        if (error) *error = rn_dynamic_error(MTLDynamicLibraryErrorInvalidFile, @"A file URL is required");
        return NO;
    }
    return [_nativeData writeToURL:url options:NSDataWritingAtomic error:error];
}
@end

static RedNaviMTLDynamicLibrary * _Nullable rn_dynamic_from_library(id<MTLDevice> device, id<MTLLibrary> _Nullable library,
        NSError * _Nullable * _Nullable error) {
    if (error) *error = nil;
    if (!library || library.device != device || library.type != MTLLibraryTypeDynamic) {
        if (error) *error = rn_dynamic_error(MTLDynamicLibraryErrorUnsupported, @"A dynamic Metal library from this device is required");
        return nil;
    }
    NSData *data = rn_library_data(library);
    if (!data.length || data.length > RN_DYNAMIC_MAX_BYTES) {
        if (error) *error = rn_dynamic_error(MTLDynamicLibraryErrorInvalidFile, @"Dynamic metallib bytes are unavailable or too large");
        return nil;
    }
    RedNaviMTLDynamicLibrary *result = [[RedNaviMTLDynamicLibrary alloc] initWithDevice:device nativeData:data error:error];
    if ([library isKindOfClass:[RedNaviMTLLibrary class]]) result.origin = ((RedNaviMTLLibrary *)library)->libraryURL_;
    return result;
}

static RedNaviMTLDynamicLibrary * _Nullable rn_dynamic_from_url(id<MTLDevice> device, NSURL * _Nullable url,
        NSError * _Nullable * _Nullable error) {
    if (error) *error = nil;
    NSData *data = rn_read_pipeline_file(url, RN_DYNAMIC_MAX_BYTES, NULL);
    if (data.length) {
        RedNaviMTLDynamicLibrary *library = [[RedNaviMTLDynamicLibrary alloc] initWithDevice:device nativeData:data error:error];
        library.origin = url;
        return library;
    }
    if (error) *error = rn_dynamic_error(MTLDynamicLibraryErrorInvalidFile, @"A readable dynamic metallib file is required");
    return nil;
}

static NSString * _Nullable rn_dynamic_add_modules(id<MTLDevice> _Nullable device,
        NSArray<id<MTLDynamicLibrary>> * _Nullable libraries, NSMutableArray<NSData *> *nativeModules) {
    for (id candidate in libraries) {
        if (![candidate isKindOfClass:[RedNaviMTLDynamicLibrary class]] || [candidate device] != device)
            return @"Dynamic libraries must be RedNavi libraries from this device";
        RedNaviMTLDynamicLibrary *library = candidate;
        if ([nativeModules containsObject:library.nativeData]) continue;
        if (nativeModules.count >= RN_AIR_MAX_DYNAMIC_LIBRARIES) return @"Too many native dynamic libraries";
        [nativeModules addObject:library.nativeData];
    }
    return nil;
}

static NSURL * _Nullable rn_dynamic_dependency_url(NSString *name, NSURL * _Nullable executable, NSURL * _Nullable loader) {
    if (name.isAbsolutePath) return [NSURL fileURLWithPath:name];
    for (NSString *prefix in @[@"@loader_path/", @"@executable_path/"]) {
        if (![name hasPrefix:prefix]) continue;
        NSURL *origin = [prefix isEqualToString:@"@loader_path/"] ? loader : executable;
        if (!origin.isFileURL || name.length == prefix.length) return nil;
        return [[origin URLByDeletingLastPathComponent] URLByAppendingPathComponent:[name substringFromIndex:prefix.length]];
    }
    return nil;
}

static NSString * _Nullable rn_dynamic_collect(id<MTLDevice> _Nullable device, RedNaviMTLFunction *function,
        NSArray<id<MTLDynamicLibrary>> * _Nullable preloads, NSMutableArray<NSData *> *modules,
        NSMutableArray<id<MTLDynamicLibrary>> *retained) {
    NSString *failure = rn_dynamic_add_modules(device, preloads, modules);
    if (!failure) failure = rn_dynamic_add_modules(device, function->libraryDependencies, modules);
    if (failure) return failure;
    [retained addObjectsFromArray:preloads ?: @[]];
    [retained addObjectsFromArray:function->libraryDependencies ?: @[]];
    NSMutableArray<NSArray *> *pending = [NSMutableArray array];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    void (^enqueue)(NSArray<NSString *> *, NSURL *) = ^(NSArray<NSString *> *names, NSURL *origin) {
        for (NSString *name in names) {
            if ([seen containsObject:name]) continue;
            [seen addObject:name];
            [pending addObject:@[name, origin ?: NSNull.null]];
        }
    };
    enqueue(function->dependencyNames, function->libraryURL);
    for (RedNaviMTLDynamicLibrary *library in retained) enqueue(library.dependencyNames, library.origin);
    for (NSUInteger i = 0; i < pending.count; i++) {
        if (pending.count > RN_AIR_MAX_DYNAMIC_LIBRARIES) return @"Too many dynamic library dependency names";
        NSString *name = pending[i][0];
        BOOL loaded = NO;
        for (id<MTLDynamicLibrary> library in retained) {
            if ([library.installName isEqualToString:name]) { loaded = YES; break; }
        }
        if (loaded) continue;
        id origin = pending[i][1];
        NSURL *path = rn_dynamic_dependency_url(name, function->libraryURL, origin == NSNull.null ? nil : origin);
        NSError *error = nil;
        RedNaviMTLDynamicLibrary *library = path ? rn_dynamic_from_url(device, path, &error) : nil;
        if (!library) return [NSString stringWithFormat:@"Cannot load dynamic library %@ (%@)", name,
            error.localizedDescription ?: @"no file location for install name"];
        failure = rn_dynamic_add_modules(device, @[library], modules);
        if (failure) return failure;
        [retained addObject:library];
        enqueue(library.dependencyNames, library.origin);
    }
    return nil;
}

// Keep RedNavi library objects on our side of the Apple compiler. Its front end can emit
// unresolved imports for preloaded libraries, and the pipeline linker resolves the same imports.
static BOOL rn_dynamic_source_options(id<MTLDevice> device, MTLCompileOptions * _Nullable * _Nonnull options,
        NSArray<id<MTLDynamicLibrary>> * _Nullable * _Nonnull dependencies, NSError * _Nullable * _Nullable error) {
    NSArray<id<MTLDynamicLibrary>> *libraries = (*options).libraries;
    BOOL managed = NO;
    for (id library in libraries) {
        if ([library isKindOfClass:[RedNaviMTLDynamicLibrary class]]) { managed = YES; break; }
    }
    if (!managed) return YES;
    NSString *reason = (*options).libraryType == MTLLibraryTypeDynamic ? @"Dependencies of a dynamic library are unsupported" :
        rn_dynamic_add_modules(device, libraries, [NSMutableArray array]);
    if (reason) {
        if (error) *error = rn_dynamic_error(MTLDynamicLibraryErrorDependencyLoadFailure, reason);
        return NO;
    }
    *dependencies = [libraries copy];
    MTLCompileOptions *native = [*options copy];
    native.libraries = nil;
    *options = native;
    return YES;
}

static id _Nullable rn_finish_source_library(id<MTLDevice> device, id<MTLLibrary> _Nullable library, uint32_t msMask,
        NSArray<id<MTLDynamicLibrary>> * _Nullable dependencies, NSError * _Nullable * _Nullable error) {
    id wrapped = rn_wrap_apple_library(device, library, error);
    if ([wrapped isKindOfClass:[RedNaviMTLLibrary class]]) {
        RedNaviMTLLibrary *air = wrapped;
        if (msMask) air->msTexMask = msMask;
        if (dependencies.count) air->dependencies_ = dependencies;
    } else if (dependencies.count) {
        if (error) *error = rn_dynamic_error(MTLDynamicLibraryErrorDependencyLoadFailure, @"Cannot attach dynamic libraries to unreadable AIR");
        return nil;
    }
    return wrapped;
}

NS_ASSUME_NONNULL_END
