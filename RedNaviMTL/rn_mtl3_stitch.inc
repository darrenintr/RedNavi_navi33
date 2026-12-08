// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Metal 3 stitched library bridge (CoreImage / CoreUI / MTLFunctionStitchingGraph)
// and linked-function / visible-function-table pipeline helpers.

typedef uintptr_t (*rn_orig_new_lib_data_fn)(id, SEL, id, NSError **);
static rn_orig_new_lib_data_fn g_rn_orig_new_lib_data = NULL;

static NSError *rn_stitch_error(NSString *reason) {
    return [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
                           userInfo:@{NSLocalizedDescriptionKey: reason ?: @"stitched library compilation failed"}];
}

// Lazily materialize an Apple _MTLLibrary backed by the raw metallib bytes of a RedNaviMTLLibrary
// so Apple's MTLCompilerService AIR stitcher can inspect private _MTLFunction metadata safely.
static id rn_library_apple_backing(id<MTLDevice> dev, RedNaviMTLLibrary *lib, NSError **error) {
    if (!lib) return nil;
    os_unfair_lock_lock(&lib->backingLock);
    id cached = lib->appleBackingLib;
    os_unfair_lock_unlock(&lib->backingLock);
    if (cached) return cached;
    if (!g_rn_orig_new_lib_data || !lib->data.length || !dev) {
        if (error) *error = rn_stitch_error(@"source library has no backing metallib data for stitching");
        return nil;
    }
    NSData *blob = lib->data;
    dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    if (!dd) {
        if (error) *error = rn_stitch_error(@"cannot allocate dispatch_data for stitching");
        return nil;
    }
    NSError *superErr = nil;
    uintptr_t raw = g_rn_orig_new_lib_data((id)dev, sel_registerName("newLibraryWithData:error:"), (id)dd, &superErr);
    if (!raw) {
        if (error) *error = superErr ?: rn_stitch_error(@"backing Apple library creation failed for stitching");
        return nil;
    }
    id appleLib = CFBridgingRelease((void *)raw);
    os_unfair_lock_lock(&lib->backingLock);
    if (!lib->appleBackingLib) lib->appleBackingLib = appleLib;
    else appleLib = lib->appleBackingLib;
    os_unfair_lock_unlock(&lib->backingLock);
    return appleLib;
}

static id rn_function_to_apple(id<MTLDevice> dev, id fnObj, NSError **error) {
    if (!fnObj) return nil;
    if (![fnObj isKindOfClass:[RedNaviMTLFunction class]]) return fnObj;
    RedNaviMTLFunction *fn = (RedNaviMTLFunction *)fnObj;
    id appleLib = rn_library_apple_backing(dev, fn->ownerLibrary, error);
    if (!appleLib) return nil;
    id appleFn = nil;
    if (fn->rawDescriptor && [appleLib respondsToSelector:@selector(newFunctionWithDescriptor:error:)]) {
        MTLFunctionDescriptor *descCopy = [fn->rawDescriptor copy];
        if ([descCopy respondsToSelector:@selector(setBinaryArchives:)]) {
            descCopy.binaryArchives = nil;
        }
#if __has_include(<Metal/MTLLogState.h>)
        if (@available(macOS 15.0, *)) {
            if ([descCopy respondsToSelector:@selector(options)] && [descCopy respondsToSelector:@selector(setOptions:)]) {
                MTLFunctionOptions opts = descCopy.options;
                opts &= ~(MTLFunctionOptions)MTLFunctionOptionFailOnBinaryArchiveMiss;
                descCopy.options = opts;
            }
        }
#endif
        appleFn = [appleLib newFunctionWithDescriptor:descCopy error:error];
    } else if (fn->rawConstantValues) {
        appleFn = [appleLib newFunctionWithName:fn->name constantValues:fn->rawConstantValues error:error];
    } else {
        appleFn = [appleLib newFunctionWithName:fn->name];
        if (!appleFn && error && !*error)
            *error = rn_stitch_error([NSString stringWithFormat:@"backing Apple library missing function %@", fn->name]);
    }
    return appleFn;
}

static NSArray *rn_functions_array_to_apple(id<MTLDevice> dev, NSArray *fns, NSError **error) {
    if (!fns) return nil;
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:fns.count];
    for (id fn in fns) {
        id appleFn = rn_function_to_apple(dev, fn, error);
        if (!appleFn) return nil;
        [out addObject:appleFn];
    }
    return out;
}

static id rn_stitch_descriptor_to_apple(id<MTLDevice> dev, id desc, NSError **error) {
    if (!desc) {
        if (error) *error = rn_stitch_error(@"nil stitched library descriptor");
        return nil;
    }
    id cloned = [desc respondsToSelector:@selector(copyWithZone:)] ? [desc copy] : desc;
    if ([cloned respondsToSelector:@selector(setBinaryArchives:)]) {
        [cloned setBinaryArchives:nil];
    }
    if ([cloned respondsToSelector:@selector(functions)] && [cloned respondsToSelector:@selector(setFunctions:)]) {
        NSArray *origFns = [cloned functions];
        BOOL hasRedNavi = NO;
        for (id fn in origFns) {
            if ([fn isKindOfClass:[RedNaviMTLFunction class]]) { hasRedNavi = YES; break; }
        }
        if (hasRedNavi) {
            NSArray *appleFns = rn_functions_array_to_apple(dev, origFns, error);
            if (!appleFns) return nil;
            [cloned setFunctions:appleFns];
        }
    }
    return cloned;
}

static id rn_finish_stitched_library(id<MTLDevice> dev, id appleLib, NSError **error) {
    if (!appleLib) return nil;
    NSError *wrapErr = nil;
    id wrapped = rn_finish_source_library(dev, appleLib, 0, nil, &wrapErr);
    if (!wrapped) {
        if (error && wrapErr) *error = wrapErr;
        return nil;
    }
    return wrapped;
}

// Collect all linked functions (functions, privateFunctions, binaryFunctions, groups) for a compute
// or render stage, assigning RN_AIR_LINK_* flags so metal2vulkan links references and assigns exact
// visible-function-table handles.
static NSString *rn_collect_linked_functions(id<MTLDevice> dev, MTLLinkedFunctions *links,
        NSMutableArray<RedNaviMTLFunction *> *outFns, NSMutableArray<NSNumber *> *outFlags,
        BOOL *outHasAny) {
    if (outHasAny) *outHasAny = NO;
    if (!links) return nil;
    NSMutableArray<RedNaviMTLFunction *> *callableFns = [NSMutableArray array];
    void (^appendList)(NSArray *, uint32_t, NSString **) = ^(NSArray *src, uint32_t listFlag, NSString **whyOut) {
        for (id<MTLFunction> raw in src) {
            RedNaviMTLFunction *callee = rn_ensure_function(dev, raw);
            if (!callee || (callee->type != MTLFunctionTypeVisible && callee->type != MTLFunctionTypeIntersection) ||
                !callee->bitcode.length || !callee->name.length) {
                *whyOut = [NSString stringWithFormat:@"linked function %@ has no visible AIR definition",
                    [raw respondsToSelector:@selector(name)] ? raw.name : @"?"];
                return;
            }
            uint32_t flags = (callee->isSpecialized ? RN_AIR_LINK_SPECIALIZED : 0u) | listFlag;
            [outFns addObject:callee];
            [outFlags addObject:@(flags)];
            if (!(listFlag & RN_AIR_LINK_PRIVATE)) [callableFns addObject:callee];
            if (outHasAny) *outHasAny = YES;
        }
    };
    NSString *why = nil;
    if (links.functions.count) appendList(links.functions, 0u, &why);
    if (!why && links.binaryFunctions.count) appendList(links.binaryFunctions, RN_AIR_LINK_BINARY, &why);
    if (!why && links.privateFunctions.count) appendList(links.privateFunctions, RN_AIR_LINK_PRIVATE, &why);
    if (!why && links.groups.count) {
        for (NSString *groupName in links.groups) {
            NSArray *groupFns = links.groups[groupName];
            for (id<MTLFunction> raw in groupFns) {
                RedNaviMTLFunction *callee = rn_ensure_function(dev, raw);
                if (!callee || (callee->type != MTLFunctionTypeVisible && callee->type != MTLFunctionTypeIntersection) ||
                    !callee->bitcode.length || !callee->name.length) {
                    return [NSString stringWithFormat:@"linked group %@ function %@ has no visible AIR definition",
                        groupName, [raw respondsToSelector:@selector(name)] ? raw.name : @"?"];
                }
                if (![callableFns containsObject:callee]) {
                    uint32_t flags = callee->isSpecialized ? RN_AIR_LINK_SPECIALIZED : 0u;
                    [outFns addObject:callee];
                    [outFlags addObject:@(flags)];
                    [callableFns addObject:callee];
                    if (outHasAny) *outHasAny = YES;
                }
            }
        }
    }
    return why;
}

// Pack collected RedNaviMTLFunction + RN_AIR_LINK_* flags into a contiguous rn_air_linked_function array
// and compute the exact FunctionHandle objects for every callable function.
static NSString *rn_pack_linked_functions(id<MTLDevice> dev, NSArray<RedNaviMTLFunction *> *linked,
        NSArray<NSNumber *> *flags, BOOL allowExtendedFlags,
        NSMutableData * __autoreleasing *outStore, NSMutableArray<NSData *> * __autoreleasing *outConstOwners,
        NSArray<RedNaviMTLFunctionHandle *> * __autoreleasing *outHandles) {
    if (outStore) *outStore = nil;
    if (outConstOwners) *outConstOwners = nil;
    if (outHandles) *outHandles = nil;
    if (!linked.count) return nil;
    if (linked.count > UINT_MAX || linked.count > SIZE_MAX / sizeof(rn_air_linked_function))
        return @"too many linked functions";
    NSMutableData *store = [NSMutableData dataWithLength:linked.count * sizeof(rn_air_linked_function)];
    NSMutableArray<NSData *> *constOwners = [NSMutableArray arrayWithCapacity:linked.count];
    rn_air_linked_function *args = store.mutableBytes;
    if (!args) return @"cannot allocate the linked function list";
    for (NSUInteger i = 0; i < linked.count; i++) {
        RedNaviMTLFunction *callee = linked[i];
        NSData *constants = rn_fc_storage(callee->fcs);
        if (!constants) return @"too many linked function constants";
        [constOwners addObject:constants];
        uint32_t f = (i < flags.count) ? flags[i].unsignedIntValue : (callee->isSpecialized ? RN_AIR_LINK_SPECIALIZED : 0u);
        if (!allowExtendedFlags) f &= RN_AIR_LINK_SPECIALIZED;
        args[i] = (rn_air_linked_function){
            callee->bitcode.bytes, callee->bitcode.length,
            callee->name.UTF8String, callee->specializedName.UTF8String,
            constants.bytes, (uint32_t)callee->fcs.count, f,
        };
    }
    if (outHandles) {
        uint32_t *words = calloc(linked.count, sizeof(uint32_t));
        if (words) {
            char herr[128] = "";
            if (!rn_air_function_table_handles(NULL, args, (unsigned)linked.count, words, herr, sizeof(herr))) {
                NSMutableArray<RedNaviMTLFunctionHandle *> *handles = [NSMutableArray arrayWithCapacity:linked.count];
                for (NSUInteger i = 0; i < linked.count; i++) {
                    if (!words[i]) continue;
                    RedNaviMTLFunction *callee = linked[i];
                    uint8_t sha[CC_SHA256_DIGEST_LENGTH];
                    rn_function_bitcode_sha256(callee, sha);
                    RedNaviMTLFunctionHandle *h = [[RedNaviMTLFunctionHandle alloc]
                        initWithDevice:dev name:callee->name specializedName:callee->specializedName
                                  type:callee->type word:words[i] sha256:sha];
                    [handles addObject:h];
                }
                *outHandles = [handles copy];
            }
            free(words);
        }
    }
    if (outStore) *outStore = store;
    if (outConstOwners) *outConstOwners = constOwners;
    return nil;
}

static id<MTLFunctionHandle> rn_lookup_function_handle(id<MTLDevice> dev,
        NSArray<RedNaviMTLFunctionHandle *> *handles, id<MTLFunction> fnObj) {
    if (!handles.count || !fnObj) return nil;
    RedNaviMTLFunction *fn = rn_ensure_function(dev, fnObj);
    if (fn) {
        uint8_t sha[CC_SHA256_DIGEST_LENGTH];
        rn_function_bitcode_sha256(fn, sha);
        NSString *wantName = fn->specializedName.length ? fn->specializedName : fn->name;
        for (RedNaviMTLFunctionHandle *h in handles) {
            if ([h.name isEqualToString:wantName] && !memcmp(h->bitcodeSha256, sha, CC_SHA256_DIGEST_LENGTH))
                return h;
        }
        for (RedNaviMTLFunctionHandle *h in handles) {
            if ([h.name isEqualToString:wantName]) return h;
        }
    }
    NSString *rawName = [fnObj respondsToSelector:@selector(name)] ? fnObj.name : nil;
    if (rawName.length) {
        for (RedNaviMTLFunctionHandle *h in handles) {
            if ([h.name isEqualToString:rawName]) return h;
        }
    }
    return nil;
}
