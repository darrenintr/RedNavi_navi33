// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

NS_ASSUME_NONNULL_BEGIN

static RedNaviMTLComputePipelineState * _Nullable rn_pso_from_function_opts(id<MTLDevice> _Nullable dev, id _Nullable fobj,
        NSString * _Nullable label, NSUInteger maxTotalThreads, MTLSize required, BOOL embeddedReflection, BOOL indirectCommands,
        BOOL supportAddingBinaryFunctions, MTLLinkedFunctions * _Nullable links, NSArray<id<MTLDynamicLibrary>> * _Nullable libraries,
        MTLComputePipelineReflection * _Nullable __autoreleasing * _Nullable reflection,
        NSError * _Nullable __autoreleasing * _Nullable error);

static void rn_mtl4_library_error(NSError * _Nullable * _Nullable error, NSString *message) {
    if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
                                       userInfo:@{NSLocalizedDescriptionKey: message}];
}

static BOOL rn_mtl4_has_static_links(MTL4StaticLinkingDescriptor * _Nullable links) {
    return links.functionDescriptors.count || links.privateFunctionDescriptors.count || links.groups.count;
}

static id<MTLFunction> _Nullable rn_mtl4_library_function(id<MTLDevice> device,
        MTL4FunctionDescriptor * _Nullable descriptor, NSError * _Nullable * _Nullable error) {
    MTL4SpecializedFunctionDescriptor *specialization = nil;
    if ([descriptor isKindOfClass:[MTL4SpecializedFunctionDescriptor class]]) {
        specialization = (MTL4SpecializedFunctionDescriptor *)descriptor;
        descriptor = specialization.functionDescriptor;
    }
    if (![descriptor isKindOfClass:[MTL4LibraryFunctionDescriptor class]]) {
        rn_mtl4_library_error(error, @"The pipeline requires a Metal library function");
        return nil;
    }
    MTL4LibraryFunctionDescriptor *source = (MTL4LibraryFunctionDescriptor *)descriptor;
    id<MTLLibrary> library = source.library;
    NSString *name = source.name;
    if (!library || library.device != device || !name.length) {
        rn_mtl4_library_error(error, @"The function needs a name and a library on this device");
        return nil;
    }
    if (specialization.specializedName.length || specialization.constantValues) {
        MTLFunctionDescriptor *legacy = [MTLFunctionDescriptor functionDescriptor];
        legacy.name = name;
        legacy.specializedName = specialization.specializedName;
        legacy.constantValues = specialization.constantValues;
        return [library newFunctionWithDescriptor:legacy error:error];
    }
    id<MTLFunction> function = [library newFunctionWithName:name];
    if (!function) rn_mtl4_library_error(error, [NSString stringWithFormat:@"The library does not contain %@", name]);
    return function;
}

@interface RNMetal4CompilerTask : NSObject <MTL4CompilerTask>
@property (readonly) id<MTL4Compiler> compiler;
- (instancetype)initWithCompiler:(id<MTL4Compiler>)compiler;
- (void)submit:(dispatch_block_t)compile completion:(dispatch_block_t)completion;
@end

@implementation RNMetal4CompilerTask {
    dispatch_group_t _done;
    atomic_long _status;
}
- (instancetype)initWithCompiler:(id<MTL4Compiler>)compiler {
    if ((self = [super init])) {
        _compiler = compiler;
        _done = dispatch_group_create();
    }
    return self;
}
- (MTL4CompilerTaskStatus)status { return atomic_load(&_status); }
- (void)waitUntilCompleted { dispatch_group_wait(_done, DISPATCH_TIME_FOREVER); }
- (void)submit:(dispatch_block_t)compile completion:(dispatch_block_t)completion {
    dispatch_group_enter(_done);
    atomic_store(&_status, MTL4CompilerTaskStatusScheduled);
    rn_compile_async(YES, ^{
        @autoreleasepool {
            atomic_store(&self->_status, MTL4CompilerTaskStatusCompiling);
            compile();
            atomic_store(&self->_status, MTL4CompilerTaskStatusFinished);
            dispatch_group_leave(self->_done);
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), completion);
        }
    });
}
@end

@interface RNMetal4Compiler : NSObject <MTL4Compiler>
@property (readonly) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
@property (readonly, strong, nullable) id<MTL4PipelineDataSetSerializer> pipelineDataSetSerializer;
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label;
@end

@implementation RNMetal4Compiler
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label {
    if ((self = [super init])) {
        _device = device;
        _label = [label copy];
    }
    return self;
}
- (nullable id<MTLLibrary>)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)descriptor error:(NSError **)error {
    NSString *source = descriptor.source;
    if (!source.length) {
        rn_mtl4_library_error(error, @"The Metal 4 library descriptor has no shader source");
        return nil;
    }
    id<MTLLibrary> library = [_device newLibraryWithSource:source options:descriptor.options error:error];
    if (descriptor.name) library.label = descriptor.name;
    return library;
}
- (id<MTL4CompilerTask>)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)descriptor
                               completionHandler:(MTLNewLibraryCompletionHandler)completion {
    MTL4LibraryDescriptor *snapshot = [descriptor copy];
    RNMetal4CompilerTask *task = [[RNMetal4CompilerTask alloc] initWithCompiler:self];
    __block id<MTLLibrary> library;
    __block NSError *error;
    [task submit:^{ library = [self newLibraryWithDescriptor:snapshot error:&error]; }
      completion:^{ completion(library, error); }];
    return task;
}
- (nullable id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
                          compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
                                   compilerTaskOptions:options error:error];
}
- (nullable id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
                      dynamicLinkingDescriptor:(nullable MTL4PipelineStageDynamicLinkingDescriptor *)dynamicLinking
                           compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options error:(NSError **)error {
    if (error) *error = nil;
    const MTL4ShaderReflection reflection = descriptor.options.shaderReflection;
    if (descriptor.supportBinaryLinking || rn_mtl4_has_static_links(descriptor.staticLinkingDescriptor) ||
        dynamicLinking.binaryLinkedFunctions.count || dynamicLinking.preloadedLibraries.count || dynamicLinking.maxCallStackDepth ||
        options.lookupArchives.count || descriptor.supportIndirectCommandBuffers ||
        (reflection & ~MTL4ShaderReflectionBindingInfo) || descriptor.options.shaderValidation == MTLShaderValidationEnabled) {
        rn_mtl4_library_error(error, @"The compute pipeline descriptor requests features unavailable in RedNavi Metal 4");
        return nil;
    }
    id<MTLFunction> function = rn_mtl4_library_function(_device, descriptor.computeFunctionDescriptor, error);
    if (!function) return nil;
    NSError *buildError = nil;
    RedNaviMTLComputePipelineState *state = rn_pso_from_function_opts(_device, function, descriptor.label,
        descriptor.maxTotalThreadsPerThreadgroup, descriptor.requiredThreadsPerThreadgroup,
        reflection == MTL4ShaderReflectionBindingInfo, NO, NO, nil, nil, NULL, &buildError);
    if (error) *error = buildError;
    return state && state->c ? (id<MTLComputePipelineState>)state : nil;
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
           compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options
             completionHandler:(MTLNewComputePipelineStateCompletionHandler)completion {
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
                                   compilerTaskOptions:options completionHandler:completion];
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
      dynamicLinkingDescriptor:(nullable MTL4PipelineStageDynamicLinkingDescriptor *)dynamicLinking
           compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options
             completionHandler:(MTLNewComputePipelineStateCompletionHandler)completion {
    MTL4ComputePipelineDescriptor *snapshot = [descriptor copy];
    MTL4CompilerTaskOptions *taskOptions = [options copy];
    MTL4PipelineStageDynamicLinkingDescriptor *linking = [dynamicLinking copy];
    RNMetal4CompilerTask *task = [[RNMetal4CompilerTask alloc] initWithCompiler:self];
    __block id<MTLComputePipelineState> pipeline;
    __block NSError *error;
    [task submit:^{
        pipeline = [self newComputePipelineStateWithDescriptor:snapshot dynamicLinkingDescriptor:linking
                                            compilerTaskOptions:taskOptions error:&error];
    } completion:^{
        completion(pipeline, error);
    }];
    return task;
}
- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                          compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options error:(NSError **)error {
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
                                  compilerTaskOptions:options error:error];
}
- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)baseDescriptor
                      dynamicLinkingDescriptor:(nullable MTL4RenderPipelineDynamicLinkingDescriptor *)dynamicLinking
                           compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options error:(NSError **)error {
    if (error) *error = nil;
    if (![baseDescriptor isKindOfClass:[MTL4RenderPipelineDescriptor class]]) {
        rn_mtl4_library_error(error, @"The pipeline needs a vertex and fragment render descriptor");
        return nil;
    }
    MTL4RenderPipelineDescriptor *descriptor = (MTL4RenderPipelineDescriptor *)baseDescriptor;
    const MTL4ShaderReflection reflection = descriptor.options.shaderReflection;
    if (descriptor.supportVertexBinaryLinking || descriptor.supportFragmentBinaryLinking ||
        rn_mtl4_has_static_links(descriptor.vertexStaticLinkingDescriptor) ||
        rn_mtl4_has_static_links(descriptor.fragmentStaticLinkingDescriptor) ||
        dynamicLinking || options.lookupArchives.count || descriptor.supportIndirectCommandBuffers ||
        descriptor.maxVertexAmplificationCount > 1 ||
        (descriptor.colorAttachmentMappingState != MTL4LogicalToPhysicalColorAttachmentMappingStateIdentity &&
         descriptor.colorAttachmentMappingState != MTL4LogicalToPhysicalColorAttachmentMappingStateInherited) ||
        (reflection & ~MTL4ShaderReflectionBindingInfo) || descriptor.options.shaderValidation == MTLShaderValidationEnabled) {
        rn_mtl4_library_error(error, @"The render pipeline descriptor requests features unavailable in RedNavi Metal 4");
        return nil;
    }
    id<MTLFunction> vertex = rn_mtl4_library_function(_device, descriptor.vertexFunctionDescriptor, error);
    if (!vertex) return nil;
    id<MTLFunction> fragment = descriptor.fragmentFunctionDescriptor ?
        rn_mtl4_library_function(_device, descriptor.fragmentFunctionDescriptor, error) : nil;
    if (descriptor.fragmentFunctionDescriptor && !fragment) return nil;
    MTLRenderPipelineDescriptor *legacy = [MTLRenderPipelineDescriptor new];
    legacy.vertexFunction = vertex;
    legacy.fragmentFunction = fragment;
    legacy.vertexDescriptor = descriptor.vertexDescriptor;
    legacy.label = descriptor.label;
    legacy.rasterSampleCount = descriptor.rasterSampleCount;
    legacy.rasterizationEnabled = descriptor.rasterizationEnabled;
    legacy.inputPrimitiveTopology = descriptor.inputPrimitiveTopology;
    legacy.alphaToCoverageEnabled = descriptor.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
    legacy.alphaToOneEnabled = descriptor.alphaToOneState == MTL4AlphaToOneStateEnabled;
    for (NSUInteger i = 0; i < 8; i++) {
        MTL4RenderPipelineColorAttachmentDescriptor *source = descriptor.colorAttachments[i];
        MTLRenderPipelineColorAttachmentDescriptor *target = legacy.colorAttachments[i];
        target.pixelFormat = source.pixelFormat;
        target.blendingEnabled = source.blendingState == MTL4BlendStateEnabled;
        target.sourceRGBBlendFactor = source.sourceRGBBlendFactor;
        target.destinationRGBBlendFactor = source.destinationRGBBlendFactor;
        target.rgbBlendOperation = source.rgbBlendOperation;
        target.sourceAlphaBlendFactor = source.sourceAlphaBlendFactor;
        target.destinationAlphaBlendFactor = source.destinationAlphaBlendFactor;
        target.alphaBlendOperation = source.alphaBlendOperation;
        target.writeMask = source.writeMask;
    }
    NSError *buildError = nil;
    MTLRenderPipelineReflection *bindings = nil;
    id<MTLRenderPipelineState> state = reflection == MTL4ShaderReflectionBindingInfo ?
        [_device newRenderPipelineStateWithDescriptor:legacy options:MTLPipelineOptionBindingInfo reflection:&bindings error:&buildError] :
        [_device newRenderPipelineStateWithDescriptor:legacy error:&buildError];
    if (buildError) {
        if (error) *error = buildError;
        return nil;
    }
    return state ? [[RNMetal4RenderPipeline alloc] initWithTemplate:legacy state:state
        reflection:bindings
        inheritsColorMapping:descriptor.colorAttachmentMappingState == MTL4LogicalToPhysicalColorAttachmentMappingStateInherited] : nil;
}
- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
           compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options
             completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completion {
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
                                  compilerTaskOptions:options completionHandler:completion];
}
- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
      dynamicLinkingDescriptor:(nullable MTL4RenderPipelineDynamicLinkingDescriptor *)dynamicLinking
           compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options
             completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completion {
    MTL4PipelineDescriptor *snapshot = [descriptor copy];
    MTL4CompilerTaskOptions *taskOptions = [options copy];
    MTL4RenderPipelineDynamicLinkingDescriptor *linking = [dynamicLinking copy];
    RNMetal4CompilerTask *task = [[RNMetal4CompilerTask alloc] initWithCompiler:self];
    __block id<MTLRenderPipelineState> pipeline;
    __block NSError *error;
    [task submit:^{
        pipeline = [self newRenderPipelineStateWithDescriptor:snapshot dynamicLinkingDescriptor:linking
                                           compilerTaskOptions:taskOptions error:&error];
    } completion:^{
        completion(pipeline, error);
    }];
    return task;
}
@end

NS_ASSUME_NONNULL_END
