// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// See rn_vk.h. Plain Vulkan 1.1, loaded by hand: the process may be any Metal client, so nothing here links against a Vulkan library.
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // glibc exposes Dl_info and dladdr under this feature macro
#endif
#include "rn_vk.h"
#include "../RedNavi/rn_uapi.h"
#include "rn_shared_direct.h"
#include "rn_host_import_share.h"
#include "rn_air.h"
#include "rn_indirect_prepare_spv.h"
#include "rn_visibility_reduce_spv.h"
#include "rn_export_pitch_spv.h"
#include "rn_profile.h"
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <time.h>
#include <dlfcn.h>
#include <unistd.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <vulkan/vulkan.h>
#include <stdatomic.h>
#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

#define FUNCS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceProperties2) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceQueueFamilyProperties2) X(GetPhysicalDeviceMemoryProperties) \
    X(CreateDevice) X(GetDeviceProcAddr) X(GetPhysicalDeviceFeatures) X(GetPhysicalDeviceFeatures2) X(GetPhysicalDeviceFormatProperties) X(GetPhysicalDeviceImageFormatProperties) X(GetPhysicalDeviceExternalBufferProperties) X(EnumerateDeviceExtensionProperties)
#define DFUNCS(X) \
    X(CreatePipelineCache) X(GetPipelineCacheData) X(DestroyPipelineCache) X(MergePipelineCaches) \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateBuffer) X(DestroyBuffer) X(CreateBufferView) X(DestroyBufferView) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(GetBufferDeviceAddress) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateComputePipelines) X(DestroyPipeline) \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateCommandPool) \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(ResetCommandBuffer) X(CmdBindPipeline) X(CmdBindDescriptorSets) \
    X(CmdPushConstants) X(CmdDispatch) X(CmdDispatchIndirect) X(CmdPipelineBarrier) X(CreateFence) X(DestroyFence) X(ResetFences) X(WaitForFences) X(CreateSemaphore) X(DestroySemaphore) X(QueueSubmit) X(ResetDescriptorPool) \
    X(CreateQueryPool) X(DestroyQueryPool) X(CmdResetQueryPool) X(CmdWriteTimestamp) X(CmdBeginQuery) X(CmdEndQuery) X(CmdCopyQueryPoolResults) X(GetQueryPoolResults) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(GetImageSubresourceLayout) X(BindImageMemory) X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler) \
    X(GetImageSparseMemoryRequirements) X(QueueBindSparse) \
    X(CmdCopyBuffer) X(CmdFillBuffer) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CmdCopyImage) X(CmdClearColorImage) X(CmdClearDepthStencilImage) X(CmdClearAttachments) X(CmdResolveImage) X(CmdBlitImage) X(CreateRenderPass) X(CreateRenderPass2) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) \
    X(CreateGraphicsPipelines) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBeginRenderPass2) X(CmdEndRenderPass2) X(CmdSetViewport) X(CmdSetScissor) X(CmdDraw) X(CmdDrawIndirect) X(CmdDrawIndexedIndirect) X(CmdBindVertexBuffers) X(CmdSetBlendConstants) X(CmdSetStencilReference) X(CmdSetStencilCompareMask) X(CmdSetStencilWriteMask) X(CmdSetDepthBias) X(CmdSetDepthBounds) X(CmdBindIndexBuffer) X(CmdDrawIndexed)

#define RN_VK_DESC_TYPE_COUNT 11

typedef struct {
    VkDescriptorPool handle;
    uint32_t sets, counts[RN_VK_DESC_TYPE_COUNT];
} rn_descriptor_pool;

// One indirect dispatch may end a synchronous batch. Its descriptors and
// scratch are reusable after that batch's fence, under submitLock.
typedef struct {
    VkDescriptorSetLayout prepareDSL, regionDSL;
    VkPipelineLayout prepareLayout;
    VkDescriptorPool pool;
    VkDescriptorSet prepareSet, regionSet;
    VkPipeline pipeline;
    rn_vk_buffer *scratch;
    uint32_t regionOffset;
} rn_indirect_dispatch;

typedef void (*rn_bridge_read_only_host_import_fn)(const void *, size_t);
typedef int (*rn_bridge_scanout_fn)(uint32_t, uint32_t *, uint32_t *, uint32_t *, void **, size_t *);
typedef int (*rn_bridge_caps_fn)(uint32_t *);
typedef int (*rn_bridge_shared_surface_fn)(const struct rn_uc_shared_surface_req *, struct rn_uc_shared_surface_resp *);
typedef int (*rn_bridge_shared_surface_v2_fn)(const struct rn_uc_shared_surface_req_v2 *, struct rn_uc_shared_surface_resp_v2 *);

#define RN_VK_UPLOAD_CACHE_COUNT 64
#define RN_VK_UPLOAD_CACHE_LIMIT 65536
#define RN_VK_UPLOAD_ARENA_BYTES (256u << 10)
#define RN_VK_UPLOAD_ARENA_POOL 16
#define RN_BUF_CACHE_MAX_BYTES 65536
#define RN_BUF_CACHE_SLOTS 256
#define RN_BUF_CACHE_BUCKETS 9u
#define RN_BUF_CACHE_MAX_TOTAL_BYTES (4u << 20)
#define RN_BIG_BUF_CACHE_MAX_BYTES (64u << 20)
#define RN_BIG_BUF_CACHE_SLOTS 24
#define RN_BIG_BUF_CACHE_MAX_TOTAL_BYTES (96u << 20)
#define RN_IMG_MEM_POOL_SLOTS 16
#define RN_IMG_MEM_POOL_MAX_BYTES (128ull << 20)
#define RN_VK_FENCE_CACHE_COUNT 16
#define RN_VK_BATCH_POOL_COUNT (RN_VK_FRAME_SLOTS + 2)
#define RN_VK_RENDER_POOL_DEPTH (RN_VK_FRAME_SLOTS + 1)
#define RN_VK_COMPUTE_BATCH_POOL_CACHE 8
#define RN_VK_BUF_SLAB_BYTES (4u << 20)
#define RN_VK_BUF_SLAB_MAX (512u << 10)
#define RN_VK_IMG_SLAB_SMALL_BYTES (4u << 20)
#define RN_VK_IMG_SLAB_SMALL_MAX (1u << 20)
#define RN_VK_IMG_SLAB_MED_BYTES (16u << 20)
#define RN_VK_IMG_SLAB_MED_MAX (4u << 20)
#define RN_VK_IMG_SLAB_BYTES (64u << 20)
#define RN_VK_IMG_SLAB_MAX (16u << 20)
#define RN_VK_SLAB_KEEP_EMPTY 1u
// The compositor asks for a texture of every surface it draws, every frame. The image of a surface is kept, with its host copy, so that the
// comparison of an unchanged surface has a baseline and no allocation is made per frame. The bytes cover the working set of the compositor;
// the staging part is bounded separately, because it is the host memory of the card's GART window.
#define RN_VK_IMAGE_CACHE_COUNT 1024
#define RN_VK_SURFACE_MISS_SLOTS 256
#define RN_VK_IMAGE_CACHE_BYTES (96u << 20)
#define RN_VK_IMAGE_CACHE_STAGE_BYTES (48u << 20)
#define RN_VK_IMAGE_CACHE_HOST_IMPORT_BYTES (192u << 20)
// Dynamic automatic idle reclamation TTLs: unused host-import bindings release wired
// RAM back to the kernel after 4 s (letting dead IOSurface VRAM images recycle cleanly),
// idle staging buffers after 20 s, and idle cached images + empty slabs after 30 s
// (or aggressively on macOS memory pressure).
#define RN_VK_IDLE_HOST_IMPORT_TTL_NS (4ULL * 1000000000ULL)
#define RN_VK_IDLE_STAGE_TTL_NS       (20ULL * 1000000000ULL)
#define RN_VK_IDLE_IMAGE_TTL_NS       (30ULL * 1000000000ULL)
#define RN_VK_IDLE_RECLAIM_PERIOD_NS  (4ULL * 1000000000ULL)
#define RN_VK_HOST_IMPORT_BACKOFF_NS  (2ULL * 1000000000ULL)
#define RN_VK_HOST_IMPORT_BACKOFF_STREAK 4u
#define RN_VK_PRESSURE_WARN_IMAGE_TTL_NS (5ULL * 1000000000ULL)
#define RN_VK_PRESSURE_WARN_HOST_TTL_NS  (2ULL * 1000000000ULL)
#define RN_VK_PRESSURE_WARN_STAGE_TTL_NS (5ULL * 1000000000ULL)
#define RN_VK_RECLAIM_ALIVE_BATCH     128u
// The alive check is a kernel call: a scan asks it about at most this many candidates that passed every cheap test.
#define RN_VK_RECYCLE_LOOKUPS 16
#define RN_VK_STAGE_POOL_COUNT 24
#define RN_VK_STAGE_POOL_MIN_BYTES (RN_VK_BUF_SLAB_MAX + 1u)
#define RN_VK_STAGE_POOL_BYTES (96u << 20)
#define RN_VK_SAMPLER_CACHE_SLOTS 128
// Large image transfers run faster through a device-local buffer than straight
// between host memory and the image. Sized dynamically in tiers (8/16/32/64 MiB)
// and released back to VRAM once idle or under VRAM pressure.
#define RN_VK_BOUNCE_SMALL_BYTES (8u << 20)
#define RN_VK_BOUNCE_MED_BYTES (16u << 20)
#define RN_VK_BOUNCE_LARGE_BYTES (32u << 20)
#define RN_VK_BOUNCE_BYTES (64u << 20)
#define RN_VK_BOUNCE_MIN_BYTES (1u << 20)
#define RN_VK_EXPORT_PITCH_SETS_PER_SLOT 8

typedef struct rn_vk_slab rn_vk_slab;
typedef struct rn_vk_retired rn_vk_retired;

struct rn_vk_retired {
    rn_vk_retired *next;
    uint64_t afterSerial;
    rn_vk_buffer *buffer;
    rn_vk_image *image;
    rn_vk_slab *slab;
    rn_vk_heap *heap;
    VkFramebuffer framebuffer;
};

typedef struct rn_vk_bindless rn_vk_bindless;
typedef struct rn_vk_gpl_cache rn_vk_gpl_cache;
typedef struct rn_vk_descbuf_chunk rn_vk_descbuf_chunk;
static void rn_vk_gpl_cleanup(rn_vk *vk);
static void rn_vk_descbuf_cleanup(rn_vk *vk);
static void rn_vk_descbuf_free_list(rn_vk *vk, rn_vk_descbuf_chunk *head);
typedef struct rn_pass_desc_entry rn_pass_desc_entry;
#define RN_VK_PASS_DESC_CACHE_SIZE 512

struct rn_vk {
    void *lib;
    int libOwned;
    PFN_vkGetInstanceProcAddr gipa;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkPhysicalDeviceMemoryProperties mp;
    uint32_t apiVersion;
    int isNavi33;
    int bufferDeviceAddress;
    VkDeviceSize storageAlign;
    VkDeviceSize uniformAlign;
    uint32_t maxUniformBufferRange;
    uint32_t maxStorageBufferRange;
    uint32_t maxDynStorage;
    uint32_t maxDynUniform;
    int stageComputeBufferAtomics;
    VkDeviceSize heapGranularity;
    VkSampleCountFlags sampleCounts;
    VkBool32 cubeArray;
    VkBool32 depthBiasClamp;
    VkBool32 independentBlend;
    VkBool32 textureCompressionBC;
    VkBool32 depthClamp;
    VkBool32 depthBounds;
    VkBool32 fillModeNonSolid;
    VkBool32 alphaToOne;
    VkBool32 mirrorClampToEdge;
    VkBool32 multiViewport;
    VkBool32 occlusionQueryPrecise;
    VkBool32 vertexDivisor;
    VkBool32 vertexZeroDivisor;
    uint32_t maxVertexDivisor;
    VkBool32 provokingVertexLast;
    VkBool32 samplerFilterMinmax;
    VkBool32 shaderFloat16;
    VkBool32 storage16Bit;
    VkBool32 robustBufferAccess2;
    VkBool32 indirectFirstInstance;
    VkBool32 nullDescriptor;
    VkBool32 subgroupSizeControl;
    VkBool32 computeFullSubgroups;
    VkBool32 depthStencilResolve;
    VkBool32 d24s8Native;
    VkBool32 independentResolve, independentResolveNone;   // the depth/stencil resolve rules of VkPhysicalDeviceDepthStencilResolveProperties
    VkResolveModeFlags supportedDepthResolveModes;
    VkResolveModeFlags supportedStencilResolveModes;
    VkSubgroupFeatureFlags subgroupOps;
    VkShaderStageFlags subgroupStages;
    VkShaderStageFlags requiredSubgroupSizeStages;
    uint32_t subgroupSize;
    uint32_t minSubgroupSize;
    uint32_t maxSubgroupSize;
    uint32_t maxComputeWorkgroupSubgroups;
    uint32_t maxTexelBufferElements;
    uint32_t maxVertexInputBindingStride;
    uint32_t gpuCoreCount;
    uint32_t timestampValidBits;
    float maxAnisotropy;
    float maxSamplerLodBias;
    int orderedColorBlend;
    int orderedAllDraws;
    VkBool32 sampleRateShading;               // the core feature is enabled on the device
    VkBool32 descriptorIndexing;              // Vulkan 1.2 runtimeDescriptorArray + partiallyBound + updateAfterBind
    VkBool32 updateUnusedWhilePending;        // Vulkan 1.2 descriptorBindingUpdateUnusedWhilePending
    VkBool32 pixelInterlock;                  // VK_EXT_fragment_shader_interlock (Raster Order Groups)
    VkBool32 barycentric;                     // VK_KHR_fragment_shader_barycentric
    VkBool32 tessellationShader;              // core tessellationShader
    VkBool32 meshShader;                      // VK_EXT_mesh_shader (meshShader)
    VkBool32 taskShader;                      // VK_EXT_mesh_shader (taskShader)
    VkBool32 accelerationStructure;           // VK_KHR_acceleration_structure
    VkBool32 rayQuery;                        // VK_KHR_ray_query
    VkBool32 sparseBinding;                   // core sparseBinding
    VkBool32 sparseResidency;                 // sparseBinding + sparseResidencyImage2D + shaderResourceResidency
    VkBool32 shadingRate;                     // VK_KHR_fragment_shading_rate
    VkBool32 pipelineShadingRate;
    VkBool32 attachmentShadingRate;
    uint32_t vrsTexelWidth, vrsTexelHeight;
    VkBool32 sampleLocations;                 // VK_EXT_sample_locations
    VkSampleCountFlags sampleLocationCounts;
    VkBool32 stencilExport;                   // VK_EXT_shader_stencil_export
    VkBool32 atomicFloat;                     // VK_EXT_shader_atomic_float
    VkBool32 depthClipEnable;                 // VK_EXT_depth_clip_enable
    VkBool32 customBorderColor;               // VK_EXT_custom_border_color
    VkBool32 subgroupExt;                     // VK_KHR_shader_subgroup_rotate / VK_KHR_shader_quad_control
    VkBool32 rwTextureTier2;                  // shaderStorageImageExtendedFormats + read/write without format
    VkBool32 supports32BitMsaa;               // R32F/RG32F/RGBA32F 4x color attachment support
    uint32_t maxUabSamplers;
    uint32_t maxUabSampledImages;
    uint32_t maxUabStorageImages;
    uint32_t maxUabStorageBuffers;
    uint32_t maxCustomSamplePositions;
    uint64_t deviceLocalMemoryBytes;
    uint32_t maxComputeInvocations, maxComputeLocalSize[3], maxComputeGroupCount[3];   // props.limits, for the checks of every dispatch
    VkBool32 orderedFetch;                    // VK_EXT_rasterization_order_attachment_access (colour) is enabled: fetch is ordered within a draw
    uint32_t fetchInputLimit;                 // RN_MTL_FRAMEBUFFER_FETCH set: input attachments a pass may use (0: off), and every colour target then also has the input usage
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    char err[256];                                 // why the last pass or dispatch was refused
    VkDevice dev;
    VkQueue queue;
    VkPipelineCache pcache;                    // per-process pipeline cache, persisted asynchronously with merge-on-save
    pthread_mutex_t pcacheLock;
    int pcacheInit;
    atomic_uint pcacheDirty;
    atomic_int pcacheTimerArmed;
    char pcachePath[1024];
    struct timespec pcacheMtime;
#ifdef __APPLE__
    dispatch_queue_t pcacheQueue;
    dispatch_source_t pcacheTimer;
    dispatch_queue_t reclaimQueue;             // background serial BO / evicted-image teardown queue
    dispatch_source_t reclaimTimer;            // periodic idle-memory reaper on reclaimQueue
    dispatch_source_t pressureSource;          // macOS memory-pressure listener on reclaimQueue
#endif
    int eds;                                   // VK_EXT_extended_dynamic_state is enabled
    int eds2;                                  // VK_EXT_extended_dynamic_state2 is enabled (dynamic primitive restart)
    int eds2PatchControlPoints;                // VK_EXT_extended_dynamic_state2 dynamic patch control points
    int eds3;                                  // VK_EXT_extended_dynamic_state3 enabled
    int dynamicRenderState;                    // cull, front face, topology, depth/stencil dynamic state available
    int dynamicPrimRestart;                    // dynamic primitiveRestartEnable available (merges strip + list pipelines)
    int dynamicDepthClamp;                     // EDS3 depthClampEnable available
    int dynamicPolygonMode;                    // EDS3 polygonMode available
    int dynamicProvokingVertex;                // EDS3 provokingVertexMode available
    int dynamicPatchControlPoints;             // EDS2 patchControlPoints available
    int dynamicRendering;                      // Vulkan 1.3 dynamicRendering / VK_KHR_dynamic_rendering available
    int dynamicRenderingLocalRead;             // Vulkan 1.4 dynamicRenderingLocalRead / VK_KHR_dynamic_rendering_local_read
    int dynamicRenderingUnusedAttachments;     // VK_EXT_dynamic_rendering_unused_attachments available
    int sync2;                                 // Vulkan 1.3 synchronization2 / vkCmdPipelineBarrier2 available
    int queueSubmit2;                          // Vulkan 1.3 vkQueueSubmit2 available
    int timelineSemaphore;                     // Vulkan 1.2 timelineSemaphore available
    VkSemaphore submitTimeline;                // monotonic GPU submission timeline (value == submitted serial)
    int hostimport;                            // the device has VK_EXT_external_memory_host: host memory (an IOSurface's) can back an image
    int hostImageCopy;                         // Vulkan 1.4 hostImageCopy / VK_EXT_host_image_copy available
    int gpl;                                   // VK_EXT_graphics_pipeline_library available
    int gplFastLinking;                        // graphicsPipelineLibraryFastLinking supported
    int descriptorBuffer;                      // VK_EXT_descriptor_buffer available
    VkDeviceSize descBufOffsetAlign;
    struct {
        size_t sampler;
        size_t sampledImage;
        size_t storageImage;
        size_t uniformBuffer;
        size_t storageBuffer;
        size_t uniformTexelBuffer;
        size_t storageTexelBuffer;
        size_t accelStruct;
    } descBufSizes;
    rn_vk_gpl_cache *gplCache;
    rn_vk_descbuf_chunk *descBufRing;
    int pushDescriptor;                        // VK_KHR_push_descriptor enabled
    uint32_t maxPushDescriptors;
    uint32_t family;
    VkCommandPool pool;
    VkCommandPool framePools[RN_VK_FRAME_SLOTS];
    VkCommandBuffer syncCb;
    VkCommandBuffer frameCbs[RN_VK_FRAME_SLOTS];
    rn_indirect_dispatch indirect;
    _Atomic(rn_vk_buffer *) zeroFill;           // zeros copied into a new block-compressed image (zero_fill_image)
    rn_vk_compute *visibilityReducer;
    rn_vk_compute *exportPitcher;
    VkDescriptorPool exportPitchPool;
    VkDescriptorSet exportPitchSets[(RN_VK_FRAME_SLOTS + 1) * RN_VK_EXPORT_PITCH_SETS_PER_SLOT];
    int exportPitchTried;
    unsigned frameSlots;
    atomic_int quarantined;
    atomic_int deviceFailed;
    int asyncRecording;
    uint32_t unzeroedBuffers;
    pthread_mutex_t recordLock;                     // serializes command recording and shared recording scratch; lock order: recordLock -> submitLock -> renderPoolLock / retireLock
    pthread_mutex_t submitLock;                     // serializes the queue, async slot bookkeeping, and lazy surface realization
    // Serial numbers on this queue, protected by submitLock.
    uint64_t submitted, completed;
    // Timestamp pairs for the first staging readback and optional full render batch.
    VkQueryPool readbackQueries;
    VkQueryPool occlusionQueries;
    uint32_t occlusionQueryCap;
    VkQueryPool sampleQuery;                        // 1-slot pool for rn_vk_sample_timestamps
    uint64_t timestampMask, sampledBytes;
    atomic_ullong lastBatchGpuNs;
    float timestampPeriod;
    int profileRenderBatch;
    int forceBatchTimestamps; // RN_VK_GPU_TIMESTAMPS, independent of the trace deadline
    pthread_mutex_t renderPoolLock;
    rn_descriptor_pool renderPoolCache[RN_VK_RENDER_BATCH_LIMIT][RN_VK_RENDER_POOL_DEPTH];
    rn_descriptor_pool computeBatchPoolCache[RN_VK_COMPUTE_BATCH_POOL_CACHE];
    unsigned computeBatchPoolCacheCount;
    VkFence fenceCache[RN_VK_FENCE_CACHE_COUNT];
    unsigned fenceCacheCount;
    rn_vk_buffer *uploadCache[RN_VK_UPLOAD_CACHE_COUNT];
    rn_vk_buffer *uploadArenaPool[RN_VK_UPLOAD_ARENA_POOL];
    unsigned uploadArenaPoolCount;
    rn_vk_render_batch *batchPool[RN_VK_BATCH_POOL_COUNT];
    unsigned batchPoolCount;
    rn_vk_buffer *bufCacheHeads[RN_BUF_CACHE_BUCKETS];
    unsigned bufCacheCount;
    size_t bufCacheBytes;
    rn_vk_buffer *bigBufCache[RN_BIG_BUF_CACHE_SLOTS];
    uint64_t bigBufCacheParkNs[RN_BIG_BUF_CACHE_SLOTS];
    unsigned bigBufCacheCount;
    size_t bigBufCacheBytes;
    struct {
        VkDeviceMemory mem;
        VkDeviceSize size;
        uint32_t type;
        uint64_t parkNs;
    } imgMemPool[RN_IMG_MEM_POOL_SLOTS];
    unsigned imgMemPoolCount;
    uint64_t imgMemPoolBytes;
    rn_vk_image *clrScratch[8];
    unsigned clrScratchNext;
    rn_vk_sampler *samplerCache[RN_VK_SAMPLER_CACHE_SLOTS];
    VkBuffer bounce;
    VkDeviceMemory bounceMemory;
    VkDeviceSize bounceSize;
    uint64_t bounceLastUseNs;
    uint64_t bounceUsedSerial;
    int bounceTried;
    rn_vk_image *imageCache[RN_VK_IMAGE_CACHE_COUNT];
    uint32_t absentSurfaceIds[RN_VK_SURFACE_MISS_SLOTS];
    uint32_t sharedKnownSurfIds[1024];
    uint32_t sharedKnownSurfCursor;
    size_t imageCacheBytes;
    size_t imageCacheStageBytes;
    size_t imageCacheHostImportBytes;
    rn_host_import_table hostImportTable;
    atomic_ullong hostImportBackoffUntilNs;
    atomic_uint hostImportTransientStreak;
    size_t cacheBytesLimit;     // hardware-derived admission bounds, fixed at device open; 0 in hand-built test instances
    size_t cacheStageLimit;
    uint64_t imageCacheClock;
    rn_vk_buffer *stagePool[RN_VK_STAGE_POOL_COUNT];
    uint64_t stagePoolAge[RN_VK_STAGE_POOL_COUNT];
    uint64_t stagePoolParkNs[RN_VK_STAGE_POOL_COUNT];
    size_t stagePoolBytes;
    unsigned reclaimProbeCursor;
    int closing;
    struct { rn_vk_image *real, *proxy; } storeProxies[RN_VK_MAX_BINDINGS];   // the stand-ins of the dispatch being recorded (protected by recordLock)
    unsigned nStoreProxies;
    atomic_ullong recycledImages, recycledStages;   // cached images and host copies handed to a new surface
    pthread_mutex_t slabLock;
    int slabInit;
    rn_vk_slab *slabs;
    pthread_mutex_t retireLock;
    int retireInit;
    uint64_t retireSubmitted;
    uint64_t retireCompleted;
    unsigned submitHolders;
    pthread_t submitOwner;
    unsigned recordHolders;
    pthread_t recordOwner;
    rn_vk_retired *retiredHead, *retiredTail;
    // Reusable scratch arrays for rn_vk_render_pass_attachments (protected by recordLock).
    VkDescriptorSetLayout *passLayouts;
    VkDescriptorSet *passAllocSets, *passSets;
    int *passSlotAllocIdx;
    uint8_t *passStageReused;
    uint32_t *passPushOff;
    VkDeviceAddress *passDbAddr;
    VkDeviceSize *passDbOff;
    rn_pass_desc_entry *passDescCache;
    uint32_t passDescCacheGen;
    rn_vk_image **passIn, **passOut;
    VkWriteDescriptorSet *passWrites;
    VkDescriptorBufferInfo *passBufInfo;
    VkDescriptorImageInfo *passImgInfo;
    VkBufferView *passTexelViews;
    VkWriteDescriptorSetAccelerationStructureKHR asWrites[256];
    VkAccelerationStructureKHR asHandles[256];
    unsigned asWriteUsed;
    size_t passSetCap, passImgCap, passWriteCap;
    struct {
        VkFramebuffer fb;
        VkRenderPass rp;
        uint32_t w, h, layers;
        uint8_t nviews;
        VkImageView views[9];
        const rn_vk_image *imgs[9];
#define RN_VK_FB_CACHE_SLOTS 64u
        uint64_t lru;
    } fbCache[RN_VK_FB_CACHE_SLOTS];
    uint64_t fbCacheTick;
    rn_bridge_scanout_fn bridgeScanout;
    rn_bridge_read_only_host_import_fn bridgeReadOnlyHostImport;
    rn_vk_bindless *bindless;
    rn_bridge_caps_fn bridgeCaps;
    rn_bridge_shared_surface_fn bridgeSharedSurface;
    rn_bridge_shared_surface_v2_fn bridgeSharedSurfaceV2;
    PFN_vkGetMemoryHostPointerPropertiesEXT GetMemoryHostPointerPropertiesEXT;
    PFN_vkCmdBindVertexBuffers2EXT CmdBindVertexBuffers2EXT;
    PFN_vkCmdBindIndexBuffer2KHR CmdBindIndexBuffer2KHR;
    PFN_vkCmdSetViewportWithCountEXT CmdSetViewportWithCountEXT;
    PFN_vkCmdSetScissorWithCountEXT CmdSetScissorWithCountEXT;
    PFN_vkCmdSetCullModeEXT CmdSetCullModeEXT;
    PFN_vkCmdSetFrontFaceEXT CmdSetFrontFaceEXT;
    PFN_vkCmdSetPrimitiveTopologyEXT CmdSetPrimitiveTopologyEXT;
    PFN_vkCmdSetDepthTestEnableEXT CmdSetDepthTestEnableEXT;
    PFN_vkCmdSetDepthWriteEnableEXT CmdSetDepthWriteEnableEXT;
    PFN_vkCmdSetDepthCompareOpEXT CmdSetDepthCompareOpEXT;
    PFN_vkCmdSetDepthBoundsTestEnableEXT CmdSetDepthBoundsTestEnableEXT;
    PFN_vkCmdSetStencilTestEnableEXT CmdSetStencilTestEnableEXT;
    PFN_vkCmdSetStencilOpEXT CmdSetStencilOpEXT;
    PFN_vkCmdSetPrimitiveRestartEnableEXT CmdSetPrimitiveRestartEnableEXT;
    PFN_vkCmdSetPatchControlPointsEXT CmdSetPatchControlPointsEXT;
    PFN_vkCmdSetDepthClampEnableEXT CmdSetDepthClampEnableEXT;
    PFN_vkCmdSetPolygonModeEXT CmdSetPolygonModeEXT;
    PFN_vkCmdSetProvokingVertexModeEXT CmdSetProvokingVertexModeEXT;
    PFN_vkCmdBeginRendering CmdBeginRendering;
    PFN_vkCmdEndRendering CmdEndRendering;
    PFN_vkCmdSetRenderingAttachmentLocations CmdSetRenderingAttachmentLocations;
    PFN_vkCmdSetRenderingInputAttachmentIndices CmdSetRenderingInputAttachmentIndices;
    PFN_vkCmdPipelineBarrier2 CmdPipelineBarrier2;
    PFN_vkQueueSubmit2 QueueSubmit2;
    PFN_vkWaitSemaphores WaitSemaphores;
    PFN_vkSignalSemaphore SignalSemaphore;
    PFN_vkGetSemaphoreCounterValue GetSemaphoreCounterValue;
    PFN_vkGetCalibratedTimestampsKHR GetCalibratedTimestamps;
    atomic_int calibratedTimestampsFailed;
    PFN_vkCmdPushDescriptorSetKHR CmdPushDescriptorSetKHR;
    PFN_vkGetPhysicalDeviceFormatProperties2 GetPhysicalDeviceFormatProperties2;
    PFN_vkCopyMemoryToImage CopyMemoryToImage;
    PFN_vkCopyImageToMemory CopyImageToMemory;
    PFN_vkTransitionImageLayout TransitionImageLayout;
    PFN_vkGetDescriptorSetLayoutSizeEXT GetDescriptorSetLayoutSizeEXT;
    PFN_vkGetDescriptorSetLayoutBindingOffsetEXT GetDescriptorSetLayoutBindingOffsetEXT;
    PFN_vkGetDescriptorEXT GetDescriptorEXT;
    PFN_vkCmdBindDescriptorBuffersEXT CmdBindDescriptorBuffersEXT;
    PFN_vkCmdSetDescriptorBufferOffsetsEXT CmdSetDescriptorBufferOffsetsEXT;
    struct {
        VkBuffer buffer;
        VkDeviceMemory memory;
        uint32_t width, height, pitch;
        VkImage blitImg;
        VkDeviceMemory blitMem;
        uint32_t blitW, blitH;
        VkFormat blitFmt;
    } scanout[3];
    // Optional Vulkan Video decode/encode sharing (reuses this single VkDevice / hardware VMID).
    int videoEnabled;
    int videoTxFamily;
    int videoDecodeFamily;
    int videoEncodeFamily;
    uint32_t videoCodecOps;
    const char *videoDevExts[96];
    uint32_t videoDevExtCount;
    VkPhysicalDeviceFeatures2 videoFeatures2;
    VkPhysicalDeviceVulkan11Features videoFeatures11;
    VkPhysicalDeviceVulkan12Features videoFeatures12;
    VkPhysicalDeviceVulkan13Features videoFeatures13;
    VkPhysicalDeviceVulkan14Features videoFeatures14;
    VkPhysicalDeviceVideoMaintenance1FeaturesKHR videoMaint1;
    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR videoVP9;
    VkPhysicalDeviceVideoEncodeAV1FeaturesKHR videoEncodeAV1;
    // Extension device proc addresses for Mesh, Ray Tracing, VRS, Sample Locations.
    PFN_vkCmdDrawMeshTasksEXT CmdDrawMeshTasksEXT;
    PFN_vkCmdDrawMeshTasksIndirectEXT CmdDrawMeshTasksIndirectEXT;
    PFN_vkGetAccelerationStructureBuildSizesKHR GetAccelerationStructureBuildSizesKHR;
    PFN_vkCreateAccelerationStructureKHR CreateAccelerationStructureKHR;
    PFN_vkDestroyAccelerationStructureKHR DestroyAccelerationStructureKHR;
    PFN_vkGetAccelerationStructureDeviceAddressKHR GetAccelerationStructureDeviceAddressKHR;
    PFN_vkCmdBuildAccelerationStructuresKHR CmdBuildAccelerationStructuresKHR;
    PFN_vkCmdCopyAccelerationStructureKHR CmdCopyAccelerationStructureKHR;
    PFN_vkCmdWriteAccelerationStructuresPropertiesKHR CmdWriteAccelerationStructuresPropertiesKHR;
    PFN_vkCmdSetFragmentShadingRateKHR CmdSetFragmentShadingRateKHR;
    PFN_vkCmdSetSampleLocationsEXT CmdSetSampleLocationsEXT;
#define X(n) PFN_vk##n n;
    FUNCS(X)
    DFUNCS(X)
#undef X
};

static pthread_once_t profile_once = PTHREAD_ONCE_INIT;
static atomic_int profile_enabled;
static atomic_ullong profile_deadline;                  // mono ns; 0: no limit
static void flush_trace_sink(void);
static void configure_profile(void) {
    const char *value = getenv("RN_PROFILE_PIPELINE");
    atomic_store_explicit(&profile_enabled, value && strcmp(value, "1") == 0, memory_order_relaxed);
    const char *seconds = getenv("RN_PROFILE_PIPELINE_SECONDS");
    const double span = seconds && *seconds ? strtod(seconds, NULL) : 0;
    atomic_store_explicit(&profile_deadline, span > 0 ? rn_profile_now() + (uint64_t)(span * 1000000000.0) : 0,
        memory_order_relaxed);
}

uint64_t rn_profile_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

uint64_t rn_profile_start(void) {
    pthread_once(&profile_once, configure_profile);
    if (!atomic_load_explicit(&profile_enabled, memory_order_acquire)) return 0;
    const uint64_t now = rn_profile_now();
    const uint64_t deadline = atomic_load_explicit(&profile_deadline, memory_order_acquire);
    if (deadline && now >= deadline) {
        // One-time switch-off: the thread that wins the compare flushes the sink once.
        int expected = 1;
        if (atomic_compare_exchange_strong_explicit(&profile_enabled, &expected, 0, memory_order_acq_rel, memory_order_acquire))
            flush_trace_sink();
        return 0;
    }
    return now;
}

// getprogname() without a platform dependency: glibc publishes the same string in program_invocation_short_name,
// and a host that has neither simply reports no name (the policies below then take their default branch).
static const char *rn_progname(void) {
#ifdef __APPLE__
    return getprogname();
#elif defined(__linux__) && defined(__GLIBC__)
    return program_invocation_short_name;
#else
    return NULL;
#endif
}

static pthread_once_t vk_env_once = PTHREAD_ONCE_INIT;
static _Atomic int vk_env_done;
static void configure_vk_env(void);
static inline void ensure_vk_env(void) {
    if (__builtin_expect(!atomic_load_explicit(&vk_env_done, memory_order_acquire), 0)) {
        pthread_once(&vk_env_once, configure_vk_env);
        atomic_store_explicit(&vk_env_done, 1, memory_order_release);
    }
}
static int vk_disable_image_cache;
static int vk_disable_descriptor_cache;
static int vk_disable_suballoc;
static int vk_disable_big_buf_cache;
static int vk_disable_img_mem_pool;
static int vk_disable_render_area;
static int vk_disable_clear_scratch;
static int vk_direct_transfer;
static int vk_surface_recycle;
static int vk_force_store_proxy;                        // RN_VK_FORCE_STORE_PROXY: a test device that can store sRGB takes the stand-in path all the same
static _Atomic(rn_vk_surface_alive_fn) surface_alive_fn;
static _Atomic(rn_vk_vram_pressure_fn) vram_pressure_fn;
// Explicit cache budget overrides in megabytes (0 = derive from hardware). The
// budget bounds what the surface image cache pins beyond active use; it is a
// memory footprint policy, not a correctness mechanism, because allocation
// failure already purges the cache (image_cache_purge) whichever client runs.
static size_t vk_image_cache_bytes_override;
static size_t vk_image_cache_stage_override;
static void configure_vk_env(void) {
    // A benchmark process can isolate these five diagnostics without changing
    // WindowServer's settings. Explicit per-process disables still apply.
    const char *ignore = getenv("RN_VK_IGNORE_PERF_MARKERS");
    const int markers = !ignore || strcmp(ignore, "1") != 0;
    vk_disable_image_cache = getenv("RN_VK_DISABLE_IMAGE_CACHE") != NULL ||
        (markers && access("/Users/Shared/rednavi-noimgcache", F_OK) == 0);
    vk_disable_descriptor_cache = getenv("RN_VK_DISABLE_DESCRIPTOR_CACHE") != NULL;
    vk_disable_suballoc = getenv("RN_VK_DISABLE_SUBALLOC") != NULL;
    vk_disable_big_buf_cache = getenv("RN_VK_DISABLE_BIG_BUF_CACHE") != NULL ||
        (markers && access("/Users/Shared/rednavi-nobigcache", F_OK) == 0);
    vk_disable_img_mem_pool = getenv("RN_VK_DISABLE_IMG_MEM_POOL") != NULL ||
        (markers && access("/Users/Shared/rednavi-nomempool", F_OK) == 0);
    vk_disable_render_area = getenv("RN_VK_DISABLE_RENDER_AREA") != NULL ||
        (markers && access("/Users/Shared/rednavi-norenderarea", F_OK) == 0);
    vk_disable_clear_scratch = getenv("RN_VK_DISABLE_CLEAR_SCRATCH") != NULL ||
        (markers && access("/Users/Shared/rednavi-noclrscratch", F_OK) == 0);
    if (!markers)
        fprintf(stderr, "rn_perf_config pid=%d image_cache=%d big_buf_cache=%d img_mem_pool=%d render_area=%d clear_scratch=%d\n",
                getpid(), !vk_disable_image_cache, !vk_disable_big_buf_cache, !vk_disable_img_mem_pool,
                !vk_disable_render_area, !vk_disable_clear_scratch);
    vk_direct_transfer = getenv("RN_VK_DIRECT_TRANSFER") != NULL;
    vk_force_store_proxy = getenv("RN_VK_FORCE_STORE_PROXY") != NULL;
    const char *recycle = getenv("RN_VK_SURFACE_RECYCLE");
    vk_surface_recycle = !recycle || strcmp(recycle, "0") != 0;
    const char *cacheMb = getenv("RN_VK_IMAGE_CACHE_MB");
    if (cacheMb && *cacheMb) {
        unsigned long mb = strtoul(cacheMb, NULL, 10);
        if (mb <= 1024) vk_image_cache_bytes_override = (size_t)mb << 20;
    }
    const char *stageMb = getenv("RN_VK_IMAGE_CACHE_STAGE_MB");
    if (stageMb && *stageMb) {
        unsigned long mb = strtoul(stageMb, NULL, 10);
        if (mb <= 512) vk_image_cache_stage_override = (size_t)mb << 20;
    }
}

// Cache budgets derive from the device-local heap the driver reports: the same
// fraction of the card for every client, because which working set deserves
// caching is a property of the hardware's capacity, not of the executable's
// name. The floor keeps hand-built instances (and tests without real memory
// properties) at the long-standing defaults; the ceiling keeps large cards
// from pinning more than the desktop ever needed. Pressure adaptivity comes
// from the purge-on-failure path, uniformly.
#define RN_VK_CACHE_HEAP_FRACTION 24
#define RN_VK_CACHE_CEILING_BYTES (384u << 20)
static size_t rn_vk_cache_budget(const VkPhysicalDeviceMemoryProperties *mp, size_t overrideBytes, int stage) {
    if (overrideBytes) return overrideBytes;
    uint64_t deviceLocal = 0;
    for (uint32_t i = 0; i < mp->memoryHeapCount; i++)
        if (mp->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) deviceLocal += mp->memoryHeaps[i].size;
    size_t budget = (size_t)(deviceLocal / RN_VK_CACHE_HEAP_FRACTION);
    if (stage) budget /= 2;
    const size_t floorBytes = stage ? RN_VK_IMAGE_CACHE_STAGE_BYTES : RN_VK_IMAGE_CACHE_BYTES;
    const size_t ceiling = stage ? RN_VK_CACHE_CEILING_BYTES / 2 : RN_VK_CACHE_CEILING_BYTES;
    if (budget < floorBytes) budget = floorBytes;
    if (budget > ceiling) budget = ceiling;
    return budget;
}

// The admission bounds of a device: the hardware-derived values fixed at open,
// or the floor for hand-built instances that never opened one.
static size_t image_cache_limit(const rn_vk *vk, int stage) {
    const size_t v = stage ? vk->cacheStageLimit : vk->cacheBytesLimit;
    return v ? v : (stage ? RN_VK_IMAGE_CACHE_STAGE_BYTES : RN_VK_IMAGE_CACHE_BYTES);
}

static size_t image_cache_host_import_limit(const rn_vk *vk) {
    if (!vk->cacheBytesLimit) return RN_VK_IMAGE_CACHE_HOST_IMPORT_BYTES;
    const size_t cacheLimit = vk->cacheBytesLimit;
    if (cacheLimit <= RN_VK_IMAGE_CACHE_BYTES)
        return RN_VK_IMAGE_CACHE_HOST_IMPORT_BYTES < cacheLimit
            ? RN_VK_IMAGE_CACHE_HOST_IMPORT_BYTES : cacheLimit;
    // Scale host-import binding capacity with VRAM-derived cache budget so large
    // multi-surface clients (e.g. CoreSimulator) do not churn userptr BOs, while
    // keeping a strict ceiling below cacheLimit.
    const size_t scaled = (cacheLimit / 3u) * 2u;
    const size_t ceiling = 256u << 20;
    if (scaled < RN_VK_IMAGE_CACHE_HOST_IMPORT_BYTES) return RN_VK_IMAGE_CACHE_HOST_IMPORT_BYTES;
    return scaled < ceiling ? scaled : ceiling;
}

// The stderr of the window server is /dev/null, so the trace of a client that cannot be read there is written to a file when
// RN_PROFILE_TRACE_FILE names one. The file is opened once and kept open with a 64 KB buffer so tracing does not flush per line.
static pthread_once_t trace_once = PTHREAD_ONCE_INIT;
static FILE *trace_sink;
static atomic_uint trace_lines;
static void flush_trace_sink(void) {
    if (trace_sink) fflush(trace_sink);
}
static void open_trace_sink(void) {
    const char *path = getenv("RN_PROFILE_TRACE_FILE");
    if (path && *path) {
        trace_sink = fopen(path, "a");
        if (trace_sink) {
            setvbuf(trace_sink, NULL, _IOFBF, 65536);
            atexit(flush_trace_sink);
        }
    }
}

void rn_profile_emit(const char *stage, const char *path, uint64_t duration,
                     uint64_t bytes, int result, int64_t depth) {
    // A fence wait or a pipeline build may have started before the cutoff.
    const uint64_t stamp = rn_profile_start();
    if (!stamp) return;
    uint64_t tid = 0;
#ifdef __APPLE__
    pthread_threadid_np(NULL, &tid);
#endif
    char line[512];
    const int n = snprintf(line, sizeof(line), "rn_pipeline stage=%s path=%s ns=%" PRIu64 " bytes=%" PRIu64
            " result=%d depth=%" PRId64 " pid=%d mono_ns=%" PRIu64 " tid=%" PRIu64 "\n",
            stage, path, duration, bytes, result, depth, getpid(), stamp, tid);
    if (n < 0 || (size_t)n >= sizeof(line)) return;
    fwrite(line, 1, (size_t)n, stderr);
    pthread_once(&trace_once, open_trace_sink);
    if (trace_sink) {
        fwrite(line, 1, (size_t)n, trace_sink);
        if (result != 0 || (atomic_fetch_add(&trace_lines, 1) & 255u) == 255u)
            fflush(trace_sink);
    }
}

// Count the paths actually taken, not just which switches allowed them.
static inline void profile_choice(const char *stage, const char *path) {
    if (rn_profile_start()) rn_profile_emit(stage, path, 0, 0, 0, -1);
}

static void drain_retired(rn_vk *vk);

static void lock_record(rn_vk *vk) {
    pthread_mutex_lock(&vk->recordLock);
    if (vk->retireInit) {
        pthread_mutex_lock(&vk->retireLock);
        vk->recordOwner = pthread_self();
        vk->recordHolders++;
        pthread_mutex_unlock(&vk->retireLock);
    }
}

static void unlock_record(rn_vk *vk) {
    if (vk->retireInit) {
        pthread_mutex_lock(&vk->retireLock);
        if (vk->recordHolders) vk->recordHolders--;
        pthread_mutex_unlock(&vk->retireLock);
    }
    pthread_mutex_unlock(&vk->recordLock);
    drain_retired(vk);
}

static void lock_submit(rn_vk *vk) {
    uint64_t start = rn_profile_start();
    if (!start) {
        pthread_mutex_lock(&vk->submitLock);
    } else {
        int attempt = pthread_mutex_trylock(&vk->submitLock);
        if (attempt) pthread_mutex_lock(&vk->submitLock);
        rn_profile_end("lock_wait", attempt == EBUSY ? "contended" : "uncontended", start, 0, 0);
    }
    if (vk->retireInit) {
        pthread_mutex_lock(&vk->retireLock);
        vk->submitOwner = pthread_self();
        vk->submitHolders++;
        pthread_mutex_unlock(&vk->retireLock);
    }
}

static void unlock_submit(rn_vk *vk) {
    if (vk->retireInit) {
        pthread_mutex_lock(&vk->retireLock);
        if (vk->submitHolders) vk->submitHolders--;
        pthread_mutex_unlock(&vk->retireLock);
    }
    pthread_mutex_unlock(&vk->submitLock);
    drain_retired(vk);
}

static VkResult allocate_memory(rn_vk *vk, const char *kind, const VkMemoryAllocateInfo *info,
                                VkDeviceMemory *memory) {
    uint64_t start = rn_profile_start();
    VkResult result = vk->AllocateMemory(vk->dev, info, NULL, memory);
    rn_profile_end("allocation", kind, start, info->allocationSize, result);
    return result;
}

static VkResult map_memory(rn_vk *vk, const char *kind, VkDeviceMemory memory,
                           VkDeviceSize size, void **ptr) {
    uint64_t start = rn_profile_start();
    VkResult result = vk->MapMemory(vk->dev, memory, 0, VK_WHOLE_SIZE, 0, ptr);
    rn_profile_end("map", kind, start, size, result);
    return result;
}

typedef struct rn_heap_region {
    struct rn_heap_region *next;
    uint64_t offset, span;
} rn_heap_region;

struct rn_vk_slab {
    struct rn_vk_slab *next;
    VkDeviceMemory memory;
    void *map;
    uint64_t size, used, emptySinceNs;
    uint32_t type, refs;
    int mapped;
    rn_heap_region *first;
};

struct rn_vk_heap {
    pthread_mutex_t lock;
    atomic_uint refs;
    VkDeviceMemory memory;
    void *map;
    uint64_t size, granularity, used;
    uint32_t type;
    int deviceLocal, addressable;
    rn_heap_region *first;
    uint32_t sparsePageSize, sparsePageCount, sparseUsedPages;
    uint64_t *sparsePageBits;
};

struct rn_vk_buffer {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    size_t size;                              // the logical length the caller asked for: every range check uses it
    size_t capacity;                          // VkBuffer bytes including any pool or private word padding (0: exactly `size`)
    VkDeviceAddress address;
    uint8_t deviceLocal;
    uint8_t needsZero;
    uint8_t externalHost;
    uint8_t noCache;
    uint8_t noRootTrack;
    uint8_t inVram;
    uint8_t hostImportShared;
    uint8_t sharedImgTried;
    uint8_t sharedImgInit;
    uint32_t memTypeIndex;
    VkImage sharedImg;
    VkImageView sharedView;
    VkImageView sharedAltView;
    VkFormat sharedImgFmt;
    VkFormat sharedAltFmt;
    uint32_t sharedImgW;
    uint32_t sharedImgH;
    rn_vk_buffer *atomicMirror;
    rn_vk_heap *heap;
    rn_heap_region region;
    rn_vk_slab *slab;
    rn_heap_region slabRegion;
    rn_vk_buffer *cacheNext;
    const void *hostOwner;
    void (*releaseHostOwner)(const void *);
};
static size_t buffer_capacity(const rn_vk_buffer *b) { return b->capacity ? b->capacity : b->size; }
struct rn_vk_image {
#ifdef RN_VK_CARET_TRACE
    unsigned caretId, caretGen;
#endif
    rn_vk_image *base;
    VkImage img;
    VkImageView view;
    VkImageView attachView;
    VkImageView depthSampleView;
    VkImageView storageLevels[32];
    VkFramebuffer singleFramebuffer;
    VkRenderPass clearPass;
    VkFramebuffer clearFramebuffer;
    VkDeviceMemory mem;
    _Atomic(rn_vk_buffer *) stage;
    VkFormat fmt;
    VkImageAspectFlags aspect;
    VkSampleCountFlagBits samples;
    VkImageViewType viewType;
    uint32_t w, h, d;
    uint32_t level, levels, layer, layers;
    unsigned texel;
    int storage, color, initialized, dirty, format;
    VkImageLayout layout;
    uint32_t mtlUsage;
    int deferReadback, lazySurface;
    int gpudirty;                             // a render pass wrote the image after the host copy was taken: read back before the host reads it
    int hostmem;                              // rn_vk_image_from_host: the image lives on the caller's host memory, no staging buffer
    void *hostptr;                            // that memory (page aligned)
    size_t hostpitch;                         // its row pitch
    uint64_t surfaceImageId;                  // diagnostic identity, stable across wrapper/cache reuse
    uint32_t surfId;                          // the IOSurface this image mirrors (0: not a surface image)
    uint32_t surfPlane, dirtyFirst, dirtyEnd; // dirtyEnd == 0 denotes a full upload
    VkBufferImageCopy *dirtyRects;            // optional refinement of [dirtyFirst, dirtyEnd)
    uint32_t dirtyRectCount, dirtyRectCapacity;
    size_t surfPitch;
    const void *surfaceOwner;
    const void *(*retainSurfaceOwner)(const void *);
    void (*releaseSurfaceOwner)(const void *);
    size_t surfaceOwnerBytes;
    uint64_t cacheAge;
    uint64_t cacheParkNs;
    int mirrorValid;                          // the host copy holds the content of that surface as of the last sync
    uint32_t gpuSeed;                         // IOSurface seed when the GPU image holds authoritative pixels (direct scanout)
    uint8_t gpuSeedValid;
    uint32_t surfSeed;                        // IOSurface seed state kept on the cached image across Metal texture wrappers
    uint8_t surfSeedValid;
    uint8_t seedUntrusted;
    uint8_t surfaceMergePending;              // survives a failed patch even if the mirror is no longer a diff baseline
    unsigned seedClean;
    uint8_t scanoutSource;                    // the image's content is copied to a scanout IOSurface after the frame
    rn_vk_buffer *hostImport;
    void *hostImportAddress;
    size_t hostImportBytes;
    uint8_t hostImportRefused;
    uint8_t hostImported;
    uint64_t hostDigestLo;
    uint64_t hostDigestHi;
    uint8_t hostDigestValid;
    rn_vk_buffer *hostWriteback;
    void *hostWritebackAddress;
    size_t hostWritebackBytes;
    uint8_t hostWritebackRefused;
#define RN_VK_SHARED_VRAM_SLOTS 2u
    rn_vk_buffer *sharedVram[RN_VK_SHARED_VRAM_SLOTS];
    uint64_t sharedVramToken[RN_VK_SHARED_VRAM_SLOTS];
    size_t sharedVramBytes[RN_VK_SHARED_VRAM_SLOTS];
    unsigned sharedVramNext;
    uint64_t sharedVramGen;
    rn_vk_buffer *sharedDirectBuf;            // non-NULL when sampling directly from a linear shared VRAM VkImage (zero copy)
    uint64_t sharedDirectGen;                 // shared generation active on sharedDirectBuf
    uint8_t sharedExportSkip;
    uint8_t sharedExportMisses;
    uint8_t sharedExportHasMissSeed;
    uint8_t sharedExported;
    uint32_t sharedExportLastMissSeed;
    uint8_t sharedQuerySkip;
    uint8_t sharedQueryMisses;
    uint8_t sharedQueryHasMissSeed;
    uint8_t sharedQueryEverHit;
    uint32_t sharedQueryLastMissSeed;
    unsigned swizzle[4];                      // canonical VkComponentSwizzle (0s when identity)
    int hasSwizzle;
    atomic_int hostStale;
    VkDeviceSize allocationBytes;
    VkDeviceSize memSize;                     // non-zero only when `mem` came from image_mem_alloc (poolable standalone memory)
    uint32_t memType;
    rn_vk_heap *heap;
    rn_heap_region region;
    rn_vk_slab *slab;
    rn_heap_region slabRegion;
    VkBufferView bufView;                     // MTLTextureTypeTextureBuffer backing
    VkBufferView atomicBufView;               // the same view over bufBacking's VRAM mirror
    VkDeviceSize bufViewOffset, bufViewBytes;
    rn_vk_buffer *bufBacking;
    uint8_t isBufferView;
    uint8_t uniformTexel;                     // the buffer view's format supports UNIFORM_TEXEL_BUFFER
    _Atomic int stageNeedsZero;
    uint8_t linearBlit;                       // the backing format supports linear blits in both directions
    rn_vk_image *storeProxy;                  // the linear stand-in a kernel writes when this image's format cannot be a storage image (store_proxy)
    uint32_t heapSlot;                        // non-zero when registered in Set 2 bindless descriptor heap
    uint8_t heapDirtyQueued;                  // non-zero while queued in bh->dirtyImgs (guarded by bh->lock)
    uint8_t isSparse;
    uint8_t hostTransfer;                     // VK_IMAGE_USAGE_HOST_TRANSFER_BIT: CPU copy directly into optimal tiling
    uint32_t sparseTileW, sparseTileH, sparseTileD, sparseFirstMipInTail;
    uint64_t sparseTailOffset, sparseTailSize, sparseTailStride;
    uint8_t sparseSingleMipTail;
    VkImageAspectFlags sparseAspect;
    void *sparseTable;
};
struct rn_vk_sampler {
    VkSampler s;
    VkSampler sCmp;                           // lazy compare-enabled twin for bindless sampler heap
    rn_vk_sampler_desc key;
    uint32_t refs;
    uint32_t heapSlot;                        // non-zero when registered in Set 2 bindless descriptor heap
    uint8_t cached;
    uint8_t descReady;                        // cached raw descriptor bytes for VK_EXT_descriptor_buffer
    uint8_t descBytes[64];
};
typedef struct {
    uint32_t l[3];
    uint32_t renderArea[2];
    uint32_t imageblock[2];
    int indirect;
    VkPipeline pipe;
} rn_vk_compute_variant;
struct rn_vk_compute {
    VkShaderModule sm; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkDescriptorPool dp; VkDescriptorSet ds;
    VkShaderModule indirectModule;
    VkPipelineLayout indirectLayout;
    uint32_t *indirectSpirv;
    size_t indirectSpirvBytes;
    unsigned nbind, push, binds[RN_VK_MAX_BINDINGS], kinds[RN_VK_MAX_BINDINGS], counts[RN_VK_MAX_BINDINGS];
    unsigned argCount;
    uint8_t writable[RN_VK_MAX_BINDINGS];
    uint8_t pushDesc;
    uint8_t isDyn[RN_VK_MAX_BINDINGS];
    uint8_t dynCount;
    uint8_t dynArgIdx[RN_VK_MAX_BINDINGS];
    uint8_t dynIsUbo[RN_VK_MAX_BINDINGS];
    int dyn;                                  // threads-dynamic kernels: 48 (upstream) or 32 (native m2v 0.2.0) bytes of push constants per region
    int flat_spec_id;                         // SpecId of flattened WorkgroupSize.x (l[0]*l[1]*l[2]), or -1 for 3-axis (SpecId 0,1,2)
    uint32_t required_subgroup_size;          // Vulkan 1.3 subgroupSizeControl: 0 = driver default, else pinned width (e.g. 32)
    int require_full_subgroups;               // Vulkan 1.3 computeFullSubgroups
    int storageBufferAtomics;
    uint64_t atomicBindingMask;               // bitmask of set-0 bindings touched by OpAtomic* (~0ull when conservative)
    VkSampler statics[RN_VK_MAX_BINDINGS];
    int spec;
    uint8_t hasTileSpecIds;
    uint32_t tileLocalSpecIds[4];
    uint32_t tileRenderAreaSpecIds[2];
    uint32_t tileImageblockSpecIds[2];
    uint32_t tileRenderArea[2];
    uint32_t tileImageblock[2];
    rn_vk_compute_variant *variants;
    unsigned nvariants, variantsCap;
    rn_vk_buffer *constants;
    unsigned levelCountOffsets[RN_VK_MAX_BINDINGS];
    uint32_t metalIndex[RN_VK_MAX_BINDINGS];
    int hasMipViews;
    int usesHeap;
    int hasRootTable;
    int hasDispatchRegion;
    uint32_t dispatchRegionOffset;
    unsigned npushFields;
    rn_vk_push_field pushFields[RN_VK_MAX_PUSH_FIELDS];
};

static void rn_vk_bindless_destroy(rn_vk *vk);
static int rn_vk_heap_ensure(rn_vk *vk);
static void rn_vk_heap_track_buffer(rn_vk *vk, rn_vk_buffer *b);
static void rn_vk_heap_untrack_buffer(rn_vk *vk, rn_vk_buffer *b);
static int rn_vk_heap_prepare_root_table(rn_vk *vk, rn_vk_buffer *const *slotBufs,
                                         const uint64_t *slotOffsets, unsigned nslots,
                                         uint64_t *outBda, uint64_t *outByteOffset);
static int rn_vk_heap_flush_dirty_images(rn_vk *vk, VkCommandBuffer cb);
static void rn_vk_fill_push_fields_staged(rn_vk *vk, uint8_t *pushBuf, uint32_t pushCap,
                                          unsigned nfields, const rn_vk_push_field *fields,
                                          uint64_t rootBda,
                                          rn_vk_buffer *const (*stageBufs)[32],
                                          const uint64_t (*stageOffsets)[32],
                                          const uint32_t (*stageTexLevels)[32],
                                          unsigned nstages,
                                          uint32_t baseVertex, uint32_t baseInstance,
                                          uint32_t instanceCount, uint32_t viewportCount,
                                          uint32_t rtArrayLen);
static void rn_vk_fill_push_fields(rn_vk *vk, uint8_t *pushBuf, uint32_t pushCap,
                                   unsigned nfields, const rn_vk_push_field *fields,
                                   uint64_t rootBda, rn_vk_buffer *const *slotBufs,
                                   const uint64_t *slotOffsets, const uint32_t *slotTexLevels,
                                   uint32_t baseVertex, uint32_t baseInstance,
                                   uint32_t instanceCount, uint32_t viewportCount,
                                   uint32_t rtArrayLen);
static VkDescriptorSetLayout rn_vk_heap_dsl(rn_vk *vk);
static VkDescriptorSetLayout rn_vk_heap_empty_dsl(rn_vk *vk);
static VkDescriptorSet rn_vk_heap_set(rn_vk *vk);
static rn_vk_buffer *rn_vk_heap_synth_buffer(rn_vk *vk, unsigned kind, uint64_t *outOffset);

static void seterr(char *err, size_t n, const char *what, long v) { if (err && n) snprintf(err, n, "%s (%ld)", what, v); }
static int stage_pool_purge(rn_vk *vk);
static int image_cache_purge(rn_vk *vk);
static int slab_purge_empty(rn_vk *vk, uint64_t nowNs, uint64_t ttlNs);
static int buf_cache_purge(rn_vk *vk);
static int big_buf_cache_purge(rn_vk *vk);
static int img_mem_pool_purge(rn_vk *vk);
static int upload_cache_purge(rn_vk *vk);
#ifdef __APPLE__
static _Thread_local int rn_in_reclaim_queue;
#endif
static int reclaim_drain(rn_vk *vk);
static int rn_vk_reclaim_idle(rn_vk *vk, uint64_t nowNs, uint64_t imageTtlNs,
                              uint64_t hostImportTtlNs, uint64_t stageTtlNs, int purgeAuxCaches);
static void sampler_cache_clear(rn_vk *vk);
static void fb_cache_clear(rn_vk *vk);
static void fb_cache_invalidate_image(rn_vk *vk, const rn_vk_image *im);
static void fb_cache_invalidate_rp(rn_vk *vk, VkRenderPass rp);
static void indirect_dispatch_destroy(rn_vk *vk);
static void batch_pool_clear(rn_vk *vk);
static void image_destroy_now(rn_vk *vk, rn_vk_image *im);

static inline void mark_buffer_needs_zero(rn_vk *vk, rn_vk_buffer *b) {
    if (b && !b->needsZero) {
        b->needsZero = 1;
        __atomic_fetch_add(&vk->unzeroedBuffers, 1, __ATOMIC_RELAXED);
    }
}

static inline void clear_buffer_needs_zero(rn_vk *vk, rn_vk_buffer *b) {
    if (b && b->needsZero) {
        b->needsZero = 0;
        __atomic_fetch_sub(&vk->unzeroedBuffers, 1, __ATOMIC_RELAXED);
    }
}

// Why the last pass or dispatch was refused: the check that refused it, with the numbers it saw. The plug-in reads it and writes it in its log.
static void vk_err(rn_vk *vk, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(vk->err, sizeof(vk->err), fmt, ap);
    va_end(ap);
}

static int supports_extension(rn_vk *vk, const char *name) {
    uint32_t count = 0;
    if (vk->EnumerateDeviceExtensionProperties(vk->pd, NULL, &count, NULL) != VK_SUCCESS || !count) return 0;
    VkExtensionProperties *extensions = calloc(count, sizeof(*extensions));
    if (!extensions) return 0;
    int found = 0;
    if (vk->EnumerateDeviceExtensionProperties(vk->pd, NULL, &count, extensions) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; i++)
            if (strcmp(extensions[i].extensionName, name) == 0) {
                found = 1;
                break;
            }
    }
    free(extensions);
    return found;
}

static int supports_host_import(rn_vk *vk) {
    if (!vk->bridgeScanout && !vk->bridgeReadOnlyHostImport) return 0;
    return supports_extension(vk, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
}

// Where RADV and its libraries are: RN_VK_DIR, else Contents/Resources/vk of the bundle this code is in (WindowServer's sandbox maps code only from /Library/GPUBundles), else the shared folder.
const char *rn_vk_dir(void) {
    static char path[1024];
    if (path[0]) return path;
    const char *d = getenv("RN_VK_DIR");
    if (d) { snprintf(path, sizeof(path), "%s", d); return path; }
    Dl_info info;
    if (dladdr((void *)rn_vk_dir, &info) && info.dli_fname) {
        char probe[1024];
        snprintf(probe, sizeof(probe), "%s", info.dli_fname);
        char *slash = strstr(probe, "/Contents/MacOS/");
        if (slash) {
            *slash = 0;
            snprintf(path, sizeof(path), "%s/Contents/Resources/vk", probe);
            char lib[1100];
            snprintf(lib, sizeof(lib), "%s/libvulkan_radeon.dylib", path);
            if (access(lib, R_OK) == 0) return path;
        }
    }
    snprintf(path, sizeof(path), "/Library/Application Support/RedNavi/vk");
    return path;
}

// Per-process pipeline cache: prefer RN_VK_PIPECACHE_DIR, then DARWIN_USER_CACHE_DIR for regular/sandboxed user apps
// (survives reboots and is writable inside App Sandbox / Chrome gpu.sb) or /private/var/tmp for system daemons like WindowServer.
// Each executable gets its own file so apps never overwrite each other's compiled shaders.
static void pipecache_sanitize_name(const char *raw, char *out, size_t n) {
    if (!out || !n) return;
    if (!raw || !*raw) raw = "app";
    size_t w = 0;
    for (size_t i = 0; raw[i] && w + 1 < n; i++) {
        const unsigned char c = (unsigned char)raw[i];
        const int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (w == 0 && c == '.') continue;
        out[w++] = ok ? (char)c : '_';
    }
    if (!w && n > 3) { memcpy(out, "app", 3); w = 3; }
    out[w] = '\0';
}
static void pipecache_sanitize_prog(char *out, size_t n) {
    pipecache_sanitize_name(rn_progname(), out, n);
}
static void pipecache_format_dir(char *path, size_t n, const char *dir, int uid, const char *tag) {
    const size_t dlen = strlen(dir);
    const char *sep = (dlen > 0 && dir[dlen - 1] == '/') ? "" : "/";
    if (tag && *tag) snprintf(path, n, "%s%srednavi-pipecache-%d-%s.bin", dir, sep, uid, tag);
    else snprintf(path, n, "%s%srednavi-pipecache-%d.bin", dir, sep, uid);
}
static void pipecache_paths(char *path, size_t n, char *legacyPath, size_t ln) {
    char tag[64];
    pipecache_sanitize_prog(tag, sizeof(tag));
    const int euid = (int)geteuid();
    const int ruid = (int)getuid();
    if (legacyPath && ln) legacyPath[0] = '\0';
    const char *envDir = getenv("RN_VK_PIPECACHE_DIR");
    if (envDir && *envDir && access(envDir, W_OK) == 0) {
        pipecache_format_dir(path, n, envDir, euid, tag);
        if (legacyPath && ln) pipecache_format_dir(legacyPath, ln, envDir, ruid, NULL);
        return;
    }
    if (legacyPath && ln) pipecache_format_dir(legacyPath, ln, "/private/var/tmp", ruid, NULL);
#ifdef __APPLE__
    char base[768];
    if (euid >= 500 && confstr(_CS_DARWIN_USER_CACHE_DIR, base, sizeof(base)) > 0 && access(base, W_OK) == 0) {
        pipecache_format_dir(path, n, base, euid, tag);
        return;
    }
#endif
    if (access("/private/var/tmp", W_OK) == 0) {
        pipecache_format_dir(path, n, "/private/var/tmp", euid, tag);
        return;
    }
#ifdef __APPLE__
    if (confstr(_CS_DARWIN_USER_CACHE_DIR, base, sizeof(base)) > 0 && access(base, W_OK) == 0) {
        pipecache_format_dir(path, n, base, euid, tag);
        return;
    }
#endif
    const char *tmp = getenv("TMPDIR");
    if (tmp && *tmp && access(tmp, W_OK) == 0) {
        pipecache_format_dir(path, n, tmp, euid, tag);
        return;
    }
    pipecache_format_dir(path, n, "/private/var/tmp", euid, tag);
}
static struct timespec pipecache_mtime(const struct stat *st) {
#ifdef __APPLE__
    return st->st_mtimespec;
#else
    return st->st_mtim;
#endif
}
static int pipecache_mtime_newer(struct timespec a, struct timespec b) {
    return a.tv_sec > b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec > b.tv_nsec);
}
static void *pipecache_read_file(const char *path, size_t *outLen, struct timespec *outMtime) {
    *outLen = 0;
    if (!path || !*path) return NULL;
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat st;
    const uid_t euid = geteuid(), ruid = getuid();
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        (st.st_uid != euid && st.st_uid != ruid) ||
        (st.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
        st.st_size <= 0 || st.st_size >= (64 << 20)) {
        close(fd);
        return NULL;
    }
    const size_t total = (size_t)st.st_size;
    uint8_t *data = malloc(total);
    if (!data) { close(fd); return NULL; }
    size_t off = 0;
    while (off < total) {
        const ssize_t n = read(fd, data + off, total - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(data);
            close(fd);
            return NULL;
        }
        if (n == 0) {
            free(data);
            close(fd);
            return NULL;
        }
        off += (size_t)n;
    }
    close(fd);
    *outLen = total;
    if (outMtime) *outMtime = pipecache_mtime(&st);
    return data;
}
static _Atomic unsigned g_pcache_tmp_seq;
static void pipecache_flush_now(rn_vk *vk) {
    if (!vk || !vk->pcacheInit || !vk->pcache || !vk->dev || !vk->GetPipelineCacheData || vk->quarantined || vk->deviceFailed) return;
    pthread_mutex_lock(&vk->pcacheLock);
    if (!vk->pcache || vk->quarantined || vk->deviceFailed || !atomic_exchange_explicit(&vk->pcacheDirty, 0, memory_order_acq_rel)) {
        pthread_mutex_unlock(&vk->pcacheLock);
        return;
    }
    // If another process of the same executable updated the cache on disk since we last read/wrote it,
    // merge its entries into our cache before serializing so neither process discards the other's shaders.
    struct stat st;
    if (vk->MergePipelineCaches && vk->CreatePipelineCache && vk->DestroyPipelineCache &&
        vk->pcachePath[0] && lstat(vk->pcachePath, &st) == 0 && S_ISREG(st.st_mode) &&
        pipecache_mtime_newer(pipecache_mtime(&st), vk->pcacheMtime)) {
        size_t diskLen = 0;
        struct timespec diskMt = {0};
        void *diskData = pipecache_read_file(vk->pcachePath, &diskLen, &diskMt);
        if (diskData && diskLen) {
            VkPipelineCacheCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = diskLen, .pInitialData = diskData};
            VkPipelineCache diskCache = VK_NULL_HANDLE;
            if (vk->CreatePipelineCache(vk->dev, &dci, NULL, &diskCache) == VK_SUCCESS && diskCache != VK_NULL_HANDLE) {
                vk->MergePipelineCaches(vk->dev, vk->pcache, 1, &diskCache);
                vk->DestroyPipelineCache(vk->dev, diskCache, NULL);
            }
        }
        free(diskData);
    }
    size_t len = 0;
    void *data = NULL;
    VkResult gr = VK_ERROR_UNKNOWN;
    for (int attempt = 0; attempt < 2; attempt++) {
        len = 0;
        if (vk->GetPipelineCacheData(vk->dev, vk->pcache, &len, NULL) != VK_SUCCESS || !len) { free(data); data = NULL; break; }
        const size_t cap = len + (attempt ? 4096u : 0u);
        void *grown = realloc(data, cap);
        if (!grown) { free(data); data = NULL; break; }
        data = grown;
        len = cap;
        gr = vk->GetPipelineCacheData(vk->dev, vk->pcache, &len, data);
        if (gr == VK_SUCCESS && len) break;
        if (gr != VK_INCOMPLETE) { free(data); data = NULL; break; }
    }
    int flushed = 0;
    if (data && len && (gr == VK_SUCCESS || gr == VK_INCOMPLETE) && vk->pcachePath[0]) {
        char tmp[1088];
        const unsigned seq = atomic_fetch_add_explicit(&g_pcache_tmp_seq, 1, memory_order_relaxed);
        snprintf(tmp, sizeof(tmp), "%s.%d.%u.tmp", vk->pcachePath, (int)getpid(), seq);
        const int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            const uint8_t *p = (const uint8_t *)data;
            size_t off = 0;
            int ok = 1;
            while (off < len) {
                const ssize_t n = write(fd, p + off, len - off);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    ok = 0;
                    break;
                }
                off += (size_t)n;
            }
            if (close(fd) != 0) ok = 0;
            if (ok && rename(tmp, vk->pcachePath) == 0) {
                if (lstat(vk->pcachePath, &st) == 0) vk->pcacheMtime = pipecache_mtime(&st);
                flushed = 1;
            } else {
                unlink(tmp);
            }
        }
    }
    if (!flushed) atomic_store_explicit(&vk->pcacheDirty, 1, memory_order_release);
    free(data);
    pthread_mutex_unlock(&vk->pcacheLock);
}
#define RN_VK_MAX_ATEXIT_CACHES 8
static pthread_mutex_t g_pcache_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static rn_vk *g_pcache_reg[RN_VK_MAX_ATEXIT_CACHES];
static pthread_once_t g_pcache_atexit_once = PTHREAD_ONCE_INIT;
static void pipecache_atexit(void) {
    pthread_mutex_lock(&g_pcache_reg_lock);
    for (unsigned i = 0; i < RN_VK_MAX_ATEXIT_CACHES; i++) {
        rn_vk *vk = g_pcache_reg[i];
        if (vk && !vk->closing) pipecache_flush_now(vk);
    }
    pthread_mutex_unlock(&g_pcache_reg_lock);
}
static void pipecache_install_atexit(void) { atexit(pipecache_atexit); }
static void pipecache_register(rn_vk *vk) {
    pthread_once(&g_pcache_atexit_once, pipecache_install_atexit);
    pthread_mutex_lock(&g_pcache_reg_lock);
    for (unsigned i = 0; i < RN_VK_MAX_ATEXIT_CACHES; i++) {
        if (!g_pcache_reg[i]) { g_pcache_reg[i] = vk; break; }
    }
    pthread_mutex_unlock(&g_pcache_reg_lock);
}
static void pipecache_unregister(rn_vk *vk) {
    pthread_mutex_lock(&g_pcache_reg_lock);
    for (unsigned i = 0; i < RN_VK_MAX_ATEXIT_CACHES; i++) {
        if (g_pcache_reg[i] == vk) g_pcache_reg[i] = NULL;
    }
    pthread_mutex_unlock(&g_pcache_reg_lock);
}
static void pipecache_load(rn_vk *vk) {
    char legacyPath[1024];
    pipecache_paths(vk->pcachePath, sizeof(vk->pcachePath), legacyPath, sizeof(legacyPath));
    size_t len = 0;
    struct timespec mt = {0};
    void *data = pipecache_read_file(vk->pcachePath, &len, &mt);
    if (data) {
        vk->pcacheMtime = mt;
    } else if (legacyPath[0] && strcmp(legacyPath, vk->pcachePath) != 0) {
        // Seed per-app cache from the legacy shared file on first launch after upgrade.
        data = pipecache_read_file(legacyPath, &len, NULL);
    }
    VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = len, .pInitialData = data};
    if (vk->CreatePipelineCache(vk->dev, &ci, NULL, &vk->pcache) != VK_SUCCESS) vk->pcache = VK_NULL_HANDLE;
    free(data);
    if (!vk->pcache) return;
    if (pthread_mutex_init(&vk->pcacheLock, NULL) != 0) {
        vk->DestroyPipelineCache(vk->dev, vk->pcache, NULL);
        vk->pcache = VK_NULL_HANDLE;
        return;
    }
    vk->pcacheInit = 1;
#ifdef __APPLE__
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    vk->pcacheQueue = dispatch_queue_create("org.rednavi.vk.pipecache", attr);
    if (vk->pcacheQueue) {
        vk->pcacheTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, vk->pcacheQueue);
        if (vk->pcacheTimer) {
            dispatch_source_set_timer(vk->pcacheTimer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
            dispatch_source_set_event_handler(vk->pcacheTimer, ^{
                atomic_store_explicit(&vk->pcacheTimerArmed, 0, memory_order_release);
                if (!vk->closing) pipecache_flush_now(vk);
            });
            dispatch_resume(vk->pcacheTimer);
        }
    }
#endif
    pipecache_register(vk);
}
static void pipecache_close(rn_vk *vk) {
    if (!vk || !vk->pcacheInit) return;
    pipecache_unregister(vk);
#ifdef __APPLE__
    if (vk->pcacheTimer) dispatch_source_cancel(vk->pcacheTimer);
    if (vk->pcacheQueue) {
        dispatch_sync(vk->pcacheQueue, ^{
            if (!vk->quarantined && !vk->deviceFailed) pipecache_flush_now(vk);
        });
    } else if (!vk->quarantined && !vk->deviceFailed) {
        pipecache_flush_now(vk);
    }
    if (vk->pcacheTimer) { dispatch_release(vk->pcacheTimer); vk->pcacheTimer = NULL; }
    if (vk->pcacheQueue) { dispatch_release(vk->pcacheQueue); vk->pcacheQueue = NULL; }
#else
    if (!vk->quarantined && !vk->deviceFailed) pipecache_flush_now(vk);
#endif
    if (vk->dev && vk->pcache) {
        vk->DestroyPipelineCache(vk->dev, vk->pcache, NULL);
        vk->pcache = VK_NULL_HANDLE;
    }
    pthread_mutex_destroy(&vk->pcacheLock);
    vk->pcacheInit = 0;
}
struct rn_vk_archive_cache {
    rn_vk *vk;
    VkPipelineCache handle;
};

static _Thread_local rn_vk_archive_cache *archive_cache;

rn_vk_archive_cache *rn_vk_archive_cache_open(rn_vk *vk, const void *data, size_t length) {
    if (!vk || !vk->CreatePipelineCache || !vk->DestroyPipelineCache || !vk->GetPipelineCacheData) return NULL;
    if (length) {
        VkPipelineCacheHeaderVersionOne header;
        if (!data || length < sizeof(header)) return NULL;
        memcpy(&header, data, sizeof(header));
        VkPhysicalDeviceProperties properties;
        vk->GetPhysicalDeviceProperties(vk->pd, &properties);
        if (header.headerSize != sizeof(header) || header.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
            header.vendorID != properties.vendorID || header.deviceID != properties.deviceID ||
            memcmp(header.pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE)) return NULL;
    }
    rn_vk_archive_cache *cache = calloc(1, sizeof(*cache));
    if (!cache) return NULL;
    const VkPipelineCacheCreateInfo info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = length, .pInitialData = data};
    if (vk->CreatePipelineCache(vk->dev, &info, NULL, &cache->handle) != VK_SUCCESS) {
        free(cache);
        return NULL;
    }
    cache->vk = vk;
    return cache;
}

void rn_vk_archive_cache_close(rn_vk_archive_cache *cache) {
    if (!cache) return;
    cache->vk->DestroyPipelineCache(cache->vk->dev, cache->handle, NULL);
    free(cache);
}

void *rn_vk_archive_cache_data(rn_vk_archive_cache *cache, size_t *length, size_t limit) {
    *length = 0;
    rn_vk *vk = cache->vk;
    size_t bytes = 0;
    if (vk->GetPipelineCacheData(vk->dev, cache->handle, &bytes, NULL) != VK_SUCCESS || !bytes || bytes > limit)
        return NULL;
    void *data = malloc(bytes);
    if (data && vk->GetPipelineCacheData(vk->dev, cache->handle, &bytes, data) == VK_SUCCESS) {
        *length = bytes;
        return data;
    }
    free(data);
    return NULL;
}

rn_vk_archive_cache *rn_vk_archive_cache_select(rn_vk_archive_cache *cache) {
    rn_vk_archive_cache *previous = archive_cache;
    archive_cache = cache;
    return previous;
}

int rn_vk_archive_cache_active(const rn_vk *vk) {
    return archive_cache && archive_cache->vk == vk;
}

static VkPipelineCache pipeline_cache_for(rn_vk *vk) {
    return rn_vk_archive_cache_active(vk) ? archive_cache->handle : vk->pcache;
}

static void pipecache_note(rn_vk *vk) {
    if (rn_vk_archive_cache_active(vk)) return;
    if (!vk || !vk->pcache || !vk->pcacheInit || vk->closing || vk->quarantined || vk->deviceFailed) return;
    const unsigned n = atomic_fetch_add_explicit(&vk->pcacheDirty, 1, memory_order_acq_rel) + 1;
#ifdef __APPLE__
    if (vk->pcacheTimer) {
        if (!atomic_exchange_explicit(&vk->pcacheTimerArmed, 1, memory_order_acq_rel)) {
            dispatch_source_set_timer(vk->pcacheTimer,
                dispatch_time(DISPATCH_TIME_NOW, 2ull * NSEC_PER_SEC),
                DISPATCH_TIME_FOREVER,
                500ull * NSEC_PER_MSEC);
        }
        return;
    }
#endif
    if (n >= 4) pipecache_flush_now(vk);
}

static pthread_mutex_t g_vk_lib_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_vk_cached_lib = NULL;

static void rn_vk_prepare_env(void) {
    // RADV's on-disk shader cache previously returned stale pipelines for QuartzCore; keep off by
    // default unless explicitly opted in via RN_VK_MESA_SHADER_CACHE=1.
    const char *mesaCache = getenv("RN_VK_MESA_SHADER_CACHE");
    if (!(mesaCache && strcmp(mesaCache, "1") == 0))
        setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
    // DCC & fast clears are enabled now that textures declare usage-scoped flags and
    // explicit optimal layout transitions (COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL)
    // trigger RADV's automatic DCC decompress before linear scanout/host copies.
    // Emergency escape hatch: RN_VK_NODCC=1 or /Users/Shared/rednavi-nodcc.
    const char *nodcc = getenv("RN_VK_NODCC");
    if ((nodcc && strcmp(nodcc, "1") == 0) || access("/Users/Shared/rednavi-nodcc", F_OK) == 0)
        setenv("RADV_DEBUG", "nodcc,nofastclears", 0);
}

static void *rn_vk_dlopen_cached(const char *dir, int *outOwned, char *err, size_t errlen) {
    if (outOwned) *outOwned = 1;
    const int useCache = (dir == NULL);
    const char *resolvedDir = dir ? dir : rn_vk_dir();
    char path[1024];
    snprintf(path, sizeof(path), "%s/libvulkan_radeon.dylib", resolvedDir);
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (err) snprintf(err, errlen, "no Vulkan ICD at %s", path);
        return NULL;
    }
    if (useCache) {
        pthread_mutex_lock(&g_vk_lib_lock);
        if (g_vk_cached_lib) {
            void *h = g_vk_cached_lib;
            pthread_mutex_unlock(&g_vk_lib_lock);
            if (outOwned) *outOwned = 0;
            return h;
        }
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            if (err) snprintf(err, errlen, "dlopen: %s", dlerror());
            pthread_mutex_unlock(&g_vk_lib_lock);
            return NULL;
        }
        g_vk_cached_lib = h;
        pthread_mutex_unlock(&g_vk_lib_lock);
        if (outOwned) *outOwned = 0;
        return h;
    }
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h && err) snprintf(err, errlen, "dlopen: %s", dlerror());
    return h;
}

int rn_vk_video_client_allowed(void) {
    const char *prog = rn_progname();
    const int isWS = prog && strcmp(prog, "WindowServer") == 0;
    return !isWS && !getenv("RN_VIDEO_DISABLE");
}

static int rn_vk_video_device_supported(rn_vk *vk, uint32_t apiVersion) {
    return apiVersion >= VK_API_VERSION_1_3 && vk->GetPhysicalDeviceQueueFamilyProperties2 &&
        vk->GetPhysicalDeviceFeatures2 && supports_extension(vk, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) &&
        (supports_extension(vk, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME) ||
         supports_extension(vk, VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME));
}

static uint32_t rn_vk_video_extension_ops(rn_vk *vk) {
    uint32_t ops = 0;
    if (supports_extension(vk, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME)) {
        if (supports_extension(vk, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME)) ops |= VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        if (supports_extension(vk, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME)) ops |= VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        if (supports_extension(vk, VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME)) ops |= VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
        if (supports_extension(vk, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME)) ops |= VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    }
    if (supports_extension(vk, VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME)) {
        if (supports_extension(vk, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME)) ops |= VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        if (supports_extension(vk, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME)) ops |= VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        if (supports_extension(vk, VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME)) ops |= VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    }
    return ops;
}

// Both probing and device creation select the same decode/encode families. A transfer
// family is optional because the graphics family can service those copies.
static uint32_t rn_vk_video_queues_ex(rn_vk *vk, uint32_t supportedOps, int *decodeFamily, int *encodeFamily, int *transferFamily) {
    if (decodeFamily) *decodeFamily = -1;
    if (encodeFamily) *encodeFamily = -1;
    if (transferFamily) *transferFamily = (int)vk->family;
    if (!supportedOps) return 0;

    uint32_t count = 0;
    vk->GetPhysicalDeviceQueueFamilyProperties2(vk->pd, &count, NULL);
    enum { capacity = 16 };
    if (count > capacity) count = capacity;
    VkQueueFamilyProperties2 props[capacity] = {0};
    VkQueueFamilyVideoPropertiesKHR video[capacity] = {0};
    for (uint32_t i = 0; i < count; i++) {
        video[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
        props[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
        props[i].pNext = &video[i];
    }
    vk->GetPhysicalDeviceQueueFamilyProperties2(vk->pd, &count, props);

    const uint32_t kDecodeMask =
        VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    const uint32_t kEncodeMask =
        VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;

    int decFam = -1, encFam = -1;
    int txFam = (int)vk->family;
    uint32_t selectedOps = 0;
    const VkQueueFlags transfer = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
    for (uint32_t i = 0; i < count; i++) {
        if (!props[i].queueFamilyProperties.queueCount) continue;
        const VkQueueFlags flags = props[i].queueFamilyProperties.queueFlags;
        if (decFam < 0 && (flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR)) {
            const uint32_t decOps = video[i].videoCodecOperations & supportedOps & kDecodeMask;
            if (decOps) {
                decFam = (int)i;
                selectedOps |= decOps;
            }
        }
        if (encodeFamily && encFam < 0 && (flags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR)) {
            const uint32_t encOps = video[i].videoCodecOperations & supportedOps & kEncodeMask;
            if (encOps) {
                encFam = (int)i;
                selectedOps |= encOps;
            }
        }
        if (txFam == (int)vk->family && i != vk->family && (flags & transfer) == transfer)
            txFam = (int)i;
    }
    if (decodeFamily) *decodeFamily = decFam;
    if (encodeFamily) *encodeFamily = encFam;
    if (transferFamily) *transferFamily = txFam;
    return selectedOps;
}

static inline __attribute__((unused)) uint32_t rn_vk_video_queues(rn_vk *vk, uint32_t supportedOps, int *decodeFamily, int *transferFamily) {
    return rn_vk_video_queues_ex(vk, supportedOps, decodeFamily, NULL, transferFamily);
}

static uint32_t rn_vk_probe_video_decode_ops(rn_vk *vk, uint32_t apiVersion) {
    if (!rn_vk_video_device_supported(vk, apiVersion)) return 0;
    uint32_t vidOps = rn_vk_video_extension_ops(vk);
    if (!vidOps) return 0;

    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR qvp9 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR};
    VkPhysicalDeviceVideoEncodeAV1FeaturesKHR qav1enc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_AV1_FEATURES_KHR};
    const int vp9Sup = (vidOps & VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) != 0;
    const int av1EncSup = (vidOps & VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) != 0;
    void *extChain = NULL;
    if (vp9Sup) { qvp9.pNext = extChain; extChain = &qvp9; }
    if (av1EncSup) { qav1enc.pNext = extChain; extChain = &qav1enc; }
    VkPhysicalDeviceVulkan13Features q13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = extChain};
    VkPhysicalDeviceVulkan12Features q12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &q13};
    VkPhysicalDeviceFeatures2 qf2Feat = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &q12};
    vk->GetPhysicalDeviceFeatures2(vk->pd, &qf2Feat);
    if (!q12.timelineSemaphore || !q13.synchronization2) return 0;

    if (!qvp9.videoDecodeVP9) vidOps &= ~VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    if (!qav1enc.videoEncodeAV1) vidOps &= ~VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    int decodeFamily, encodeFamily, transferFamily;
    return rn_vk_video_queues_ex(vk, vidOps, &decodeFamily, &encodeFamily, &transferFamily);
}

static rn_vk *g_readback_vk;                                    // the device for lazy readback; accessed atomically
static int rn_vk_init_internal(const char *dir, rn_vk_probe_info *probeOut, rn_vk **vkOut, char *err, size_t errlen) {
    rn_vk_prepare_env();
    rn_vk *vk = calloc(1, sizeof(*vk));
    if (!vk) return -1;
    vk->lib = rn_vk_dlopen_cached(dir, &vk->libOwned, err, errlen);
    if (!vk->lib) { free(vk); return -1; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk->lib, "vk_icdGetInstanceProcAddr");
    typedef VkResult (*negotiate_t)(uint32_t *);
    negotiate_t neg = (negotiate_t)dlsym(vk->lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (!gipa) { seterr(err, errlen, "no vk_icdGetInstanceProcAddr", 0); goto probe_or_inst_fail; }
    uint32_t ver = 5;
    if (neg) neg(&ver);
    vk->gipa = gipa;

    PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    uint32_t instApi = VK_API_VERSION_1_4;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "RedNaviMTL", .apiVersion = instApi};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkResult r = createInstance(&ici, NULL, &vk->inst);
    if (r != VK_SUCCESS) {
        instApi = VK_API_VERSION_1_3;
        app.apiVersion = instApi;
        r = createInstance(&ici, NULL, &vk->inst);
    }
    if (r != VK_SUCCESS) {
        instApi = VK_API_VERSION_1_2;
        app.apiVersion = instApi;
        r = createInstance(&ici, NULL, &vk->inst);
    }
    if (r != VK_SUCCESS) { seterr(err, errlen, "vkCreateInstance", r); goto probe_or_inst_fail; }
#define X(n) vk->n = (PFN_vk##n)gipa(vk->inst, "vk" #n);
    FUNCS(X)
#undef X
    vk->GetPhysicalDeviceFormatProperties2 = (PFN_vkGetPhysicalDeviceFormatProperties2)gipa(vk->inst, "vkGetPhysicalDeviceFormatProperties2");
    if (!vk->GetPhysicalDeviceFormatProperties2)
        vk->GetPhysicalDeviceFormatProperties2 = (PFN_vkGetPhysicalDeviceFormatProperties2)gipa(vk->inst, "vkGetPhysicalDeviceFormatProperties2KHR");
    uint32_t n = 1;
    r = vk->EnumeratePhysicalDevices(vk->inst, &n, &vk->pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n < 1) { seterr(err, errlen, "no physical device", r); goto probe_or_inst_fail; }
    VkPhysicalDeviceProperties props;
    vk->GetPhysicalDeviceProperties(vk->pd, &props);
    vk->isNavi33 = props.vendorID == 0x1002 && props.deviceID == 0x7480;
    vk->apiVersion = props.apiVersion < instApi ? props.apiVersion : instApi;
    snprintf(vk->name, sizeof(vk->name), "%s", props.deviceName);
    // An offscreen A/B must identify the ICD actually providing the entry point,
    // not just the requested path or the name reported by a Metal wrapper.
    const char *expected = getenv("RN_PERF_EXPECT_DEVICE");
    if (expected && !probeOut) {
        Dl_info info;
        struct stat st;
        if (!strstr(vk->name, expected) ||
            (!strcmp(expected, "SwiftShader") ? props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU :
                !(vk->isNavi33 || (props.vendorID == 0x1002 && props.deviceID == 0x747e))) ||
            !dladdr((void *)gipa, &info) || !info.dli_fname || stat(info.dli_fname, &st)) {
            seterr(err, errlen, "unexpected benchmark device or ICD", 0);
            goto probe_or_inst_fail;
        }
        fprintf(stderr, "rn_perf_icd pid=%d vendor=%04x device=%04x file=%ju:%ju\n", getpid(),
                props.vendorID, props.deviceID, (uintmax_t)st.st_dev, (uintmax_t)st.st_ino);
    }
#ifdef __APPLE__
    // On the Darwin Navi 33 bridge, shader atomics to system memory can complete without writing
    // on older MTYPE_UC kernels; allow opting into native PCIe atomics under MTYPE_NC via env.
    {
        const char *nativeAtomics = getenv("RN_VK_NATIVE_HOST_ATOMICS");
        vk->stageComputeBufferAtomics = (props.vendorID == 0x1002 && props.deviceID == 0x7480) &&
            !(nativeAtomics && strcmp(nativeAtomics, "1") == 0);
    }
#endif
    vk->maxTexelBufferElements = props.limits.maxTexelBufferElements;
    vk->maxVertexInputBindingStride = props.limits.maxVertexInputBindingStride;
    vk->timestampPeriod = props.limits.timestampPeriod;
    // Detect real CU count from PCI device ID when known (RX 7600 Navi 33 = 32 CUs, RX 7800 XT Navi 32 = 60 CUs, RX 7700 XT = 54 CUs).
    if (vk->isNavi33) vk->gpuCoreCount = 32;
    else if (props.vendorID == 0x1002 && props.deviceID == 0x747e) vk->gpuCoreCount = 60;
    else vk->gpuCoreCount = 32;
    VkBool32 robustBufferAccessUpdateAfterBind = VK_FALSE;
    VkPhysicalDeviceVulkan14Properties props14 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES};
    if (props.apiVersion >= VK_API_VERSION_1_1 && vk->GetPhysicalDeviceProperties2) {
        VkPhysicalDeviceSubgroupProperties sg = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceDepthStencilResolveProperties dsr = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES};
        VkPhysicalDeviceSubgroupSizeControlProperties ssc = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
        VkPhysicalDeviceDescriptorIndexingProperties dip = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES};
        VkPhysicalDeviceSampleLocationsPropertiesEXT slp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
        VkPhysicalDeviceFragmentShadingRatePropertiesKHR fsrp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR};
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gplp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceDescriptorBufferPropertiesEXT dbp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT};
        const int hasGplProp = supports_extension(vk, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
        const int hasDbProp = supports_extension(vk, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);
        void *pChain = &sg;
        if (props.apiVersion >= VK_API_VERSION_1_2) {
            dsr.pNext = pChain; pChain = &dsr;
            dip.pNext = pChain; pChain = &dip;
        }
        if (vk->apiVersion >= VK_API_VERSION_1_3) {
            ssc.pNext = pChain; pChain = &ssc;
        }
        if (vk->apiVersion >= VK_API_VERSION_1_4) {
            props14.pNext = pChain; pChain = &props14;
        }
        if (supports_extension(vk, VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME)) {
            slp.pNext = pChain; pChain = &slp;
        }
        if (supports_extension(vk, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME)) {
            fsrp.pNext = pChain; pChain = &fsrp;
        }
        if (hasGplProp) {
            gplp.pNext = pChain; pChain = &gplp;
        }
        if (hasDbProp) {
            dbp.pNext = pChain; pChain = &dbp;
        }
        VkPhysicalDeviceProperties2 props2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = pChain};
        vk->GetPhysicalDeviceProperties2(vk->pd, &props2);
        if (hasGplProp) {
            vk->gplFastLinking = gplp.graphicsPipelineLibraryFastLinking ? 1 : 0;
        }
        if (hasDbProp) {
            vk->descBufOffsetAlign = dbp.descriptorBufferOffsetAlignment ? dbp.descriptorBufferOffsetAlignment : 16u;
            vk->descBufSizes.sampler = dbp.samplerDescriptorSize;
            vk->descBufSizes.sampledImage = dbp.sampledImageDescriptorSize;
            vk->descBufSizes.storageImage = dbp.storageImageDescriptorSize;
            vk->descBufSizes.uniformBuffer = dbp.uniformBufferDescriptorSize;
            vk->descBufSizes.storageBuffer = dbp.storageBufferDescriptorSize;
            vk->descBufSizes.uniformTexelBuffer = dbp.uniformTexelBufferDescriptorSize;
            vk->descBufSizes.storageTexelBuffer = dbp.storageTexelBufferDescriptorSize;
            vk->descBufSizes.accelStruct = dbp.accelerationStructureDescriptorSize;
        }
        vk->subgroupSize = sg.subgroupSize;
        vk->subgroupOps = sg.supportedOperations;
        vk->subgroupStages = sg.supportedStages;
        vk->supportedDepthResolveModes = dsr.supportedDepthResolveModes;
        vk->independentResolve = dsr.independentResolve;
        vk->independentResolveNone = dsr.independentResolveNone;
        vk->supportedStencilResolveModes = dsr.supportedStencilResolveModes;
        if (props.apiVersion >= VK_API_VERSION_1_2) {
            robustBufferAccessUpdateAfterBind = dip.robustBufferAccessUpdateAfterBind;
            vk->maxUabSamplers = dip.maxDescriptorSetUpdateAfterBindSamplers;
            vk->maxUabSampledImages = dip.maxDescriptorSetUpdateAfterBindSampledImages;
            vk->maxUabStorageImages = dip.maxDescriptorSetUpdateAfterBindStorageImages;
            vk->maxUabStorageBuffers = dip.maxDescriptorSetUpdateAfterBindStorageBuffers;
        }
        if (vk->apiVersion >= VK_API_VERSION_1_3) {
            vk->minSubgroupSize = ssc.minSubgroupSize;
            vk->maxSubgroupSize = ssc.maxSubgroupSize;
            vk->requiredSubgroupSizeStages = ssc.requiredSubgroupSizeStages;
            vk->maxComputeWorkgroupSubgroups = ssc.maxComputeWorkgroupSubgroups;
        }
        if (supports_extension(vk, VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME) && slp.sampleLocationSampleCounts) {
            uint32_t maxSamples = 0;
            for (uint32_t sc = 1; sc <= 16; sc <<= 1)
                if (slp.sampleLocationSampleCounts & sc) maxSamples = sc;
            vk->maxCustomSamplePositions = maxSamples;
            vk->sampleLocationCounts = slp.sampleLocationSampleCounts;
        }
        if (supports_extension(vk, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME) &&
            fsrp.minFragmentShadingRateAttachmentTexelSize.width > 0) {
            vk->vrsTexelWidth = fsrp.minFragmentShadingRateAttachmentTexelSize.width;
            vk->vrsTexelHeight = fsrp.minFragmentShadingRateAttachmentTexelSize.height;
        }
    }
    {
        VkFormatProperties d24p, r32fp;
        vk->GetPhysicalDeviceFormatProperties(vk->pd, VK_FORMAT_D24_UNORM_S8_UINT, &d24p);
        vk->d24s8Native = (d24p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
        vk->GetPhysicalDeviceFormatProperties(vk->pd, VK_FORMAT_R32G32B32A32_SFLOAT, &r32fp);
        vk->supports32BitMsaa = ((r32fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0 &&
            (props.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_4_BIT) != 0) ? VK_TRUE : VK_FALSE;
    }
    const char *noOrderedBlend = getenv("RN_VK_NO_ORDERED_BLEND");
    const char *forceOrderedBlend = getenv("RN_VK_ORDERED_BLEND");
    // Verified on RX 7600 (Navi 33): modern unified preamble+CS submission and nodcc/nofastclears
    // eliminate the historical per-draw CB/VS/PS flush without pixel regressions (1200 CA frames +
    // 120 dynamic UI frames + 37/37 preflight bit-exact). Keep opt-in via RN_VK_ORDERED_BLEND=1.
    vk->orderedColorBlend = vk->isNavi33 &&
        (forceOrderedBlend && strcmp(forceOrderedBlend, "1") == 0) &&
        (!noOrderedBlend || strcmp(noOrderedBlend, "1") != 0);
    const char *orderedAll = getenv("RN_VK_ORDERED_ALL_DRAWS");
    vk->orderedAllDraws = vk->orderedColorBlend && orderedAll && strcmp(orderedAll, "1") == 0;
    const char *fetchGate = getenv("RN_MTL_FRAMEBUFFER_FETCH");
    vk->fetchInputLimit = (!fetchGate || strcmp(fetchGate, "0") != 0) ? props.limits.maxPerStageDescriptorInputAttachments : 0;
    if (vk->fetchInputLimit > props.limits.maxDescriptorSetInputAttachments) vk->fetchInputLimit = props.limits.maxDescriptorSetInputAttachments;
    vk->maxComputeInvocations = props.limits.maxComputeWorkGroupInvocations;
    for (int axis = 0; axis < 3; axis++) {
        vk->maxComputeLocalSize[axis] = props.limits.maxComputeWorkGroupSize[axis];
        vk->maxComputeGroupCount[axis] = props.limits.maxComputeWorkGroupCount[axis];
    }
    vk->storageAlign = props.limits.minStorageBufferOffsetAlignment ? props.limits.minStorageBufferOffsetAlignment : 4;
    vk->uniformAlign = props.limits.minUniformBufferOffsetAlignment ? props.limits.minUniformBufferOffsetAlignment : 4;
    vk->maxUniformBufferRange = props.limits.maxUniformBufferRange;
    vk->maxStorageBufferRange = props.limits.maxStorageBufferRange;
    const char *noDynDesc = getenv("RN_VK_NO_DYNAMIC_DESCRIPTORS");
    if (!noDynDesc || strcmp(noDynDesc, "1") != 0) {
        vk->maxDynStorage = props.limits.maxDescriptorSetStorageBuffersDynamic;
        vk->maxDynUniform = props.limits.maxDescriptorSetUniformBuffersDynamic;
    }
    vk->heapGranularity = props.limits.bufferImageGranularity ? props.limits.bufferImageGranularity : 1;
    vk->sampleCounts = props.limits.framebufferColorSampleCounts & props.limits.framebufferDepthSampleCounts & props.limits.framebufferStencilSampleCounts;
    vk->GetPhysicalDeviceMemoryProperties(vk->pd, &vk->mp);
    {
        uint64_t devLocal = 0;
        for (uint32_t hi = 0; hi < vk->mp.memoryHeapCount; hi++)
            if (vk->mp.memoryHeaps[hi].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                devLocal += vk->mp.memoryHeaps[hi].size;
        vk->deviceLocalMemoryBytes = devLocal;
    }
    ensure_vk_env();
    vk->cacheBytesLimit = rn_vk_cache_budget(&vk->mp, vk_image_cache_bytes_override, 0);
    vk->cacheStageLimit = rn_vk_cache_budget(&vk->mp, vk_image_cache_stage_override, 1);
    uint32_t nq = 0;
    vk->GetPhysicalDeviceQueueFamilyProperties(vk->pd, &nq, NULL);
    VkQueueFamilyProperties qf[8];
    if (nq > 8) nq = 8;
    vk->GetPhysicalDeviceQueueFamilyProperties(vk->pd, &nq, qf);
    int fam = -1;
    for (uint32_t i = 0; i < nq; i++) {
        if ((qf[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) {
            if (fam < 0 || ((qf[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) && !(qf[fam].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT)))
                fam = (int)i;
        }
    }
    if (fam < 0) { seterr(err, errlen, "no graphics and compute queue family", 0); goto probe_or_inst_fail; }
    const int queueSupportsSparse = (qf[fam].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0;
    vk->family = (uint32_t)fam;
    vk->timestampValidBits = qf[fam].timestampValidBits;
    if (vk->timestampValidBits) vk->timestampMask = UINT64_MAX >> (64 - (vk->timestampValidBits > 64 ? 64 : vk->timestampValidBits));
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = vk->family, .queueCount = 1, .pQueuePriorities = &prio};
    // Storage images are read and written without a format in the translated shaders (a Metal texture's format is the app's choice).
    VkPhysicalDeviceFeatures have, want;
    vk->GetPhysicalDeviceFeatures(vk->pd, &have);
    memset(&want, 0, sizeof(want));
    want.robustBufferAccess = have.robustBufferAccess;
    want.fullDrawIndexUint32 = have.fullDrawIndexUint32;
    want.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
    want.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
    want.shaderStorageImageExtendedFormats = have.shaderStorageImageExtendedFormats;
    want.shaderStorageImageMultisample = have.shaderStorageImageMultisample;
    want.shaderStorageImageArrayDynamicIndexing = have.shaderStorageImageArrayDynamicIndexing;
    want.shaderUniformBufferArrayDynamicIndexing = have.shaderUniformBufferArrayDynamicIndexing;
    want.shaderSampledImageArrayDynamicIndexing = have.shaderSampledImageArrayDynamicIndexing;
    want.shaderStorageBufferArrayDynamicIndexing = have.shaderStorageBufferArrayDynamicIndexing;
    want.geometryShader = have.geometryShader;
    want.tessellationShader = vk->tessellationShader = have.tessellationShader;
    want.shaderTessellationAndGeometryPointSize = have.shaderTessellationAndGeometryPointSize;
    want.multiDrawIndirect = have.multiDrawIndirect;
    want.logicOp = have.logicOp;
    want.largePoints = have.largePoints;
    want.shaderResourceMinLod = have.shaderResourceMinLod;
    want.shaderResourceResidency = have.shaderResourceResidency;
    want.sparseBinding = vk->sparseBinding = (have.sparseBinding && queueSupportsSparse) ? VK_TRUE : VK_FALSE;
    want.sparseResidencyBuffer = queueSupportsSparse ? have.sparseResidencyBuffer : VK_FALSE;
    want.sparseResidencyImage2D = queueSupportsSparse ? have.sparseResidencyImage2D : VK_FALSE;
    want.sparseResidencyImage3D = queueSupportsSparse ? have.sparseResidencyImage3D : VK_FALSE;
    want.sparseResidencyAliased = queueSupportsSparse ? have.sparseResidencyAliased : VK_FALSE;
    want.shaderFloat64 = have.shaderFloat64;
    vk->sparseResidency = (want.sparseBinding && want.sparseResidencyImage2D && have.shaderResourceResidency) ? VK_TRUE : VK_FALSE;
    vk->rwTextureTier2 = (have.shaderStorageImageReadWithoutFormat && have.shaderStorageImageWriteWithoutFormat &&
        have.shaderStorageImageExtendedFormats) ? VK_TRUE : VK_FALSE;
    want.drawIndirectFirstInstance = have.drawIndirectFirstInstance;
    want.imageCubeArray = vk->cubeArray = have.imageCubeArray;
    want.depthBiasClamp = vk->depthBiasClamp = have.depthBiasClamp;
    want.independentBlend = vk->independentBlend = have.independentBlend;
    want.textureCompressionBC = vk->textureCompressionBC = have.textureCompressionBC;
    want.dualSrcBlend = have.dualSrcBlend;
    want.shaderInt64 = have.shaderInt64;                        // the translated vertex shaders declare Int64
    want.shaderInt16 = have.shaderInt16;
    want.samplerAnisotropy = have.samplerAnisotropy;
    vk->maxAnisotropy = have.samplerAnisotropy ? props.limits.maxSamplerAnisotropy : 1.0f;
    vk->maxSamplerLodBias = props.limits.maxSamplerLodBias;
    want.shaderImageGatherExtended = have.shaderImageGatherExtended;
    want.shaderClipDistance = have.shaderClipDistance;
    want.shaderCullDistance = have.shaderCullDistance;
    want.wideLines = have.wideLines;
    want.sampleRateShading = vk->sampleRateShading = have.sampleRateShading;
    want.depthClamp = vk->depthClamp = have.depthClamp;
    want.depthBounds = vk->depthBounds = have.depthBounds;
    want.fillModeNonSolid = vk->fillModeNonSolid = have.fillModeNonSolid;
    want.alphaToOne = vk->alphaToOne = have.alphaToOne;
    want.multiViewport = vk->multiViewport = have.multiViewport;
    want.occlusionQueryPrecise = vk->occlusionQueryPrecise = have.occlusionQueryPrecise;
    want.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics;
    want.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
    want.drawIndirectFirstInstance = vk->indirectFirstInstance = have.drawIndirectFirstInstance;
    vk->bridgeScanout = (rn_bridge_scanout_fn)dlsym(vk->lib, "rn_bridge_scanout");
    vk->bridgeReadOnlyHostImport = (rn_bridge_read_only_host_import_fn)dlsym(vk->lib, "rn_bridge_read_only_host_import");
    vk->bridgeCaps = (rn_bridge_caps_fn)dlsym(vk->lib, "rn_bridge_caps");
    vk->bridgeSharedSurface = (rn_bridge_shared_surface_fn)dlsym(vk->lib, "rn_bridge_shared_surface");
    vk->bridgeSharedSurfaceV2 = (rn_bridge_shared_surface_v2_fn)dlsym(vk->lib, "rn_bridge_shared_surface_v2");
    const char *importExtension = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    const char *scalarExtension = VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME;
    const char *edsExtension = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
    const char *eds2Extension = VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME;
    const char *eds3Extension = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
    const char *dynRenderExtension = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
    const char *dynLocalReadExtension = VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME;
    const char *dynUnusedAttExtension = VK_EXT_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_EXTENSION_NAME;
    const char *mirrorClampExtension = VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME;
    const char *divisorExtension = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    const char *provokingExtension = VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME;
    const char *minmaxExtension = VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME;
    const char *dsResolveExtension = VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME;
    const char *rob2Extension = VK_EXT_ROBUSTNESS_2_EXTENSION_NAME;
    const char *maintenance5Extension = VK_KHR_MAINTENANCE_5_EXTENSION_NAME;
    const char *fmaExtension = VK_KHR_SHADER_FMA_EXTENSION_NAME;
    const char *sgucfExtension = VK_KHR_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_EXTENSION_NAME;
    const char *maxrecExtension = VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME;
    const char *wgmelExtension = VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME;
    const char *orderedExtension = VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME;
    const char *calTsKhrExtension = VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
    const char *calTsExtExtension = VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
    const char *interlockExtension = VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;
    const char *barycentricExtension = VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME;
    const char *meshExtension = VK_EXT_MESH_SHADER_EXTENSION_NAME;
    const char *deferredHostExtension = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
    const char *accelStructExtension = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
    const char *rayQueryExtension = VK_KHR_RAY_QUERY_EXTENSION_NAME;
    const char *shadingRateExtension = VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
    const char *sampleLocationsExtension = VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME;
    const char *customBorderExtension = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    const char *borderSwizzleExtension = VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME;
    const char *stencilExportExtension = VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME;
    const char *atomicFloatExtension = VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME;
    const char *depthClipExtension = VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME;
    const char *depthRangeExtension = VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME;
    const char *sgRotateExtension = VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME;
    const char *quadCtrlExtension = VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME;
    const char *pushDescExtension = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    const char *hostImgCopyExtension = VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME;
    const char *pipeLibExtension = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
    const char *gplExtension = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
    const char *descBufExtension = VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME;
    const int core12 = vk->apiVersion >= VK_API_VERSION_1_2;
    const int core13 = vk->apiVersion >= VK_API_VERSION_1_3;
    const int core14 = vk->apiVersion >= VK_API_VERSION_1_4;
    const int hostImportSupported = supports_host_import(vk);
    const int scalarSupported = supports_extension(vk, scalarExtension);
    const int edsSupported = supports_extension(vk, edsExtension);
    const int eds2Supported = supports_extension(vk, eds2Extension);
    const int eds3Supported = supports_extension(vk, eds3Extension);
    const char *noDynRenderEnv = getenv("RN_VK_NO_DYNAMIC_RENDERING");
    const int allowDynRender = !noDynRenderEnv || strcmp(noDynRenderEnv, "1") != 0;
    const int dynRenderSupported = allowDynRender && (core13 || supports_extension(vk, dynRenderExtension));
    const int dynLocalReadSupported = allowDynRender && (core14 || supports_extension(vk, dynLocalReadExtension));
    const int dynUnusedAttSupported = allowDynRender && supports_extension(vk, dynUnusedAttExtension);
    const int mirrorClampSupported = supports_extension(vk, mirrorClampExtension);
    const int divisorSupported = !core14 && supports_extension(vk, divisorExtension);
    const int provokingSupported = supports_extension(vk, provokingExtension);
    const int minmaxSupported = supports_extension(vk, minmaxExtension);
    const int dsResolveSupported = supports_extension(vk, dsResolveExtension);
    const int rob2Supported = supports_extension(vk, rob2Extension);
    const int maintenance5Supported = !core14 && core13 && rob2Supported && supports_extension(vk, maintenance5Extension);
    const int fmaSupported = supports_extension(vk, fmaExtension);
    const int sgucfSupported = supports_extension(vk, sgucfExtension);
    const int maxrecSupported = supports_extension(vk, maxrecExtension);
    const int wgmelSupported = supports_extension(vk, wgmelExtension);
    const int orderedSupported = vk->fetchInputLimit && supports_extension(vk, orderedExtension);
    const int calTsKhrSupported = supports_extension(vk, calTsKhrExtension);
    const int calTsExtSupported = !calTsKhrSupported && supports_extension(vk, calTsExtExtension);
    const int interlockSupported = supports_extension(vk, interlockExtension);
    const int barycentricSupported = supports_extension(vk, barycentricExtension);
    const int meshSupported = core12 && supports_extension(vk, meshExtension);
    const int rtSupported = core12 && supports_extension(vk, deferredHostExtension) &&
        supports_extension(vk, accelStructExtension) && supports_extension(vk, rayQueryExtension);
    const int shadingRateSupported = supports_extension(vk, shadingRateExtension);
    const int sampleLocationsSupported = supports_extension(vk, sampleLocationsExtension);
    const int customBorderSupported = supports_extension(vk, customBorderExtension);
    const int borderSwizzleSupported = customBorderSupported && supports_extension(vk, borderSwizzleExtension);
    const int stencilExportSupported = supports_extension(vk, stencilExportExtension);
    const int atomicFloatSupported = supports_extension(vk, atomicFloatExtension);
    const int depthClipSupported = supports_extension(vk, depthClipExtension);
    const int depthRangeSupported = supports_extension(vk, depthRangeExtension);
    const int sgRotateSupported = !core14 && supports_extension(vk, sgRotateExtension);
    const int quadCtrlSupported = supports_extension(vk, quadCtrlExtension);
    const char *noPushDesc = getenv("RN_VK_NO_PUSH_DESCRIPTOR");
    const int allowPushDesc = !noPushDesc || strcmp(noPushDesc, "1") != 0;
    const int pushDescSupported = allowPushDesc && !core14 && supports_extension(vk, pushDescExtension);
    const char *noHic = getenv("RN_VK_NO_HOST_IMAGE_COPY");
    const int allowHostImageCopy = !noHic || strcmp(noHic, "1") != 0;
    const int hostImgCopyExtSupported = allowHostImageCopy && !core14 && supports_extension(vk, hostImgCopyExtension);
    const char *noGpl = getenv("RN_VK_NO_GPL");
    const int allowGpl = allowDynRender && (!noGpl || strcmp(noGpl, "1") != 0);
    const int gplSupported = allowGpl && supports_extension(vk, pipeLibExtension) && supports_extension(vk, gplExtension);
    const char *noDescBuf = getenv("RN_VK_NO_DESCRIPTOR_BUFFER");
    const int allowDescBuf = !noDescBuf || strcmp(noDescBuf, "1") != 0;
    const int descBufSupported = allowDescBuf && core12 && supports_extension(vk, descBufExtension);
    const char *enabledExtensions[80];
    unsigned enabledExtensionCount = 0;
    if (hostImportSupported) enabledExtensions[enabledExtensionCount++] = importExtension;
    if (pushDescSupported) enabledExtensions[enabledExtensionCount++] = pushDescExtension;
    if (!core12 && scalarSupported) enabledExtensions[enabledExtensionCount++] = scalarExtension;
    if (!core13 && edsSupported) enabledExtensions[enabledExtensionCount++] = edsExtension;
    if (!core13 && eds2Supported) enabledExtensions[enabledExtensionCount++] = eds2Extension;
    if (!core13 && dynRenderSupported) enabledExtensions[enabledExtensionCount++] = dynRenderExtension;
    if (mirrorClampSupported) enabledExtensions[enabledExtensionCount++] = mirrorClampExtension;
    if (divisorSupported) enabledExtensions[enabledExtensionCount++] = divisorExtension;
    if (provokingSupported) enabledExtensions[enabledExtensionCount++] = provokingExtension;
    if (minmaxSupported) enabledExtensions[enabledExtensionCount++] = minmaxExtension;
    if (dsResolveSupported) enabledExtensions[enabledExtensionCount++] = dsResolveExtension;
    if (rob2Supported) enabledExtensions[enabledExtensionCount++] = rob2Extension;
    if (fmaSupported) enabledExtensions[enabledExtensionCount++] = fmaExtension;
    if (sgucfSupported) enabledExtensions[enabledExtensionCount++] = sgucfExtension;
    if (maxrecSupported) enabledExtensions[enabledExtensionCount++] = maxrecExtension;
    if (wgmelSupported) enabledExtensions[enabledExtensionCount++] = wgmelExtension;
    if (calTsKhrSupported) enabledExtensions[enabledExtensionCount++] = calTsKhrExtension;
    else if (calTsExtSupported) enabledExtensions[enabledExtensionCount++] = calTsExtExtension;
    if (sampleLocationsSupported) enabledExtensions[enabledExtensionCount++] = sampleLocationsExtension;
    if (stencilExportSupported) enabledExtensions[enabledExtensionCount++] = stencilExportExtension;
    if (depthRangeSupported) enabledExtensions[enabledExtensionCount++] = depthRangeExtension;
    // The translated modules pack uniform arrays at their natural stride and scalar-align
    // their blocks: both need the matching device features, which RADV exposes. Per-draw
    // topology, cull, front face, primitive restart, depth/stencil, and EDS3 raster state
    // are dynamic so pipelines don't recompile on first draw.
    VkPhysicalDeviceVulkan11Features layer11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features layer = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features layer13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan14Features layer14 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT edsf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceDynamicRenderingFeatures dynRenderF = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    VkPhysicalDeviceDynamicRenderingLocalReadFeatures dynLocalReadF = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES};
    VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT dynUnusedF = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT};
    VkPhysicalDeviceScalarBlockLayoutFeatures scalar = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES};
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT divf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT};
    VkPhysicalDeviceProvokingVertexFeaturesEXT provf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
    VkPhysicalDeviceRobustness2FeaturesEXT rob2f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
    VkPhysicalDeviceShaderFmaFeaturesKHR fmaf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FMA_FEATURES_KHR};
    VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR sgucff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_FEATURES_KHR};
    VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR maxrecf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR};
    VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wgmelf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR};
    VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT orderedf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT};
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlockf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR baryf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR};
    VkPhysicalDeviceMeshShaderFeaturesEXT meshf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR accelf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rayqf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsrf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbcf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT bcsf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT};
    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT atfloatf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT};
    VkPhysicalDeviceDepthClipEnableFeaturesEXT dclipf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT};
    VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR sgrotf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES_KHR};
    VkPhysicalDeviceShaderQuadControlFeaturesKHR quadcf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR};
    VkPhysicalDeviceHostImageCopyFeaturesEXT hicf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceDescriptorBufferFeaturesEXT dbf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
    if (props.apiVersion >= VK_API_VERSION_1_1 && vk->GetPhysicalDeviceFeatures2) {
        void *qChain = NULL;
        if (core12) {
            layer11.pNext = qChain; qChain = &layer11;
            layer.pNext = qChain; qChain = &layer;
        } else if (scalarSupported) {
            scalar.pNext = qChain; qChain = &scalar;
        }
        if (core13) {
            layer13.pNext = qChain; qChain = &layer13;
            if (eds2Supported) { eds2f.pNext = qChain; qChain = &eds2f; }
        } else {
            if (edsSupported) { edsf.pNext = qChain; qChain = &edsf; }
            if (eds2Supported) { eds2f.pNext = qChain; qChain = &eds2f; }
            if (dynRenderSupported) { dynRenderF.pNext = qChain; qChain = &dynRenderF; }
        }
        if (core14) {
            layer14.pNext = qChain; qChain = &layer14;
        } else {
            if (dynLocalReadSupported) { dynLocalReadF.pNext = qChain; qChain = &dynLocalReadF; }
        }
        if (eds3Supported) { eds3f.pNext = qChain; qChain = &eds3f; }
        if (dynUnusedAttSupported) { dynUnusedF.pNext = qChain; qChain = &dynUnusedF; }
        if (divisorSupported) { divf.pNext = qChain; qChain = &divf; }
        if (provokingSupported) { provf.pNext = qChain; qChain = &provf; }
        if (rob2Supported) { rob2f.pNext = qChain; qChain = &rob2f; }
        if (maintenance5Supported) { maintenance5.pNext = qChain; qChain = &maintenance5; }
        if (fmaSupported) { fmaf.pNext = qChain; qChain = &fmaf; }
        if (sgucfSupported) { sgucff.pNext = qChain; qChain = &sgucff; }
        if (maxrecSupported) { maxrecf.pNext = qChain; qChain = &maxrecf; }
        if (wgmelSupported) { wgmelf.pNext = qChain; qChain = &wgmelf; }
        if (orderedSupported) { orderedf.pNext = qChain; qChain = &orderedf; }
        if (interlockSupported) { interlockf.pNext = qChain; qChain = &interlockf; }
        if (barycentricSupported) { baryf.pNext = qChain; qChain = &baryf; }
        if (meshSupported) { meshf.pNext = qChain; qChain = &meshf; }
        if (rtSupported) {
            accelf.pNext = qChain; qChain = &accelf;
            rayqf.pNext = qChain; qChain = &rayqf;
        }
        if (shadingRateSupported) { fsrf.pNext = qChain; qChain = &fsrf; }
        if (customBorderSupported) { cbcf.pNext = qChain; qChain = &cbcf; }
        if (borderSwizzleSupported) { bcsf.pNext = qChain; qChain = &bcsf; }
        if (atomicFloatSupported) { atfloatf.pNext = qChain; qChain = &atfloatf; }
        if (depthClipSupported) { dclipf.pNext = qChain; qChain = &dclipf; }
        if (sgRotateSupported) { sgrotf.pNext = qChain; qChain = &sgrotf; }
        if (quadCtrlSupported) { quadcf.pNext = qChain; qChain = &quadcf; }
        if (hostImgCopyExtSupported) { hicf.pNext = qChain; qChain = &hicf; }
        if (gplSupported) { gplf.pNext = qChain; qChain = &gplf; }
        if (descBufSupported) { dbf.pNext = qChain; qChain = &dbf; }
        VkPhysicalDeviceFeatures2 query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = qChain};
        vk->GetPhysicalDeviceFeatures2(vk->pd, &query);
    }
    if (core13 || !edsSupported) edsf.extendedDynamicState = 0;
    const VkBool32 wantEds2PatchCp = (eds2Supported && eds2f.extendedDynamicState2PatchControlPoints && want.tessellationShader) ? VK_TRUE : VK_FALSE;
    if (!eds2Supported) {
        eds2f.extendedDynamicState2 = 0;
        eds2f.extendedDynamicState2PatchControlPoints = 0;
    } else {
        if (core13 && !wantEds2PatchCp) eds2f.extendedDynamicState2 = 0;
        eds2f.extendedDynamicState2PatchControlPoints = wantEds2PatchCp;
        if (core13 && wantEds2PatchCp) enabledExtensions[enabledExtensionCount++] = eds2Extension;
    }
    edsf.pNext = NULL;
    eds2f.pNext = NULL;
    eds2f.extendedDynamicState2LogicOp = 0;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT wantEds3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    if (eds3Supported) {
        if (want.depthClamp && eds3f.extendedDynamicState3DepthClampEnable)
            wantEds3.extendedDynamicState3DepthClampEnable = VK_TRUE;
        if (want.fillModeNonSolid && eds3f.extendedDynamicState3PolygonMode)
            wantEds3.extendedDynamicState3PolygonMode = VK_TRUE;
        if (provokingSupported && provf.provokingVertexLast && eds3f.extendedDynamicState3ProvokingVertexMode)
            wantEds3.extendedDynamicState3ProvokingVertexMode = VK_TRUE;
    }
    const int anyEds3 = wantEds3.extendedDynamicState3DepthClampEnable ||
        wantEds3.extendedDynamicState3PolygonMode || wantEds3.extendedDynamicState3ProvokingVertexMode;
    if (anyEds3) enabledExtensions[enabledExtensionCount++] = eds3Extension;
    VkPhysicalDeviceDynamicRenderingFeatures wantDynRender = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    if (!core13 && dynRenderSupported && dynRenderF.dynamicRendering)
        wantDynRender.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceDynamicRenderingLocalReadFeatures wantDynLocalRead = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES};
    if (!core14 && dynLocalReadSupported && dynLocalReadF.dynamicRenderingLocalRead) {
        wantDynLocalRead.dynamicRenderingLocalRead = VK_TRUE;
        enabledExtensions[enabledExtensionCount++] = dynLocalReadExtension;
    }
    VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT wantDynUnused = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT};
    if (dynUnusedAttSupported && dynUnusedF.dynamicRenderingUnusedAttachments) {
        wantDynUnused.dynamicRenderingUnusedAttachments = VK_TRUE;
        enabledExtensions[enabledExtensionCount++] = dynUnusedAttExtension;
    }
    if (core12 || !scalarSupported) scalar.scalarBlockLayout = 0;
    scalar.pNext = NULL;
    if (!divisorSupported) { divf.vertexAttributeInstanceRateDivisor = 0; divf.vertexAttributeInstanceRateZeroDivisor = 0; }
    divf.pNext = NULL;
    // Only the colour access is requested, by its own want struct, and the extension is enabled only when the device reports the bit.
    VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT wantOrdered = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT};
    if (orderedSupported && orderedf.rasterizationOrderColorAttachmentAccess) {
        wantOrdered.rasterizationOrderColorAttachmentAccess = VK_TRUE;
        enabledExtensions[enabledExtensionCount++] = orderedExtension;
    }
    vk->orderedFetch = wantOrdered.rasterizationOrderColorAttachmentAccess;
    if (!provokingSupported) { provf.provokingVertexLast = 0; provf.transformFeedbackPreservesProvokingVertex = 0; }
    provf.pNext = NULL;
    // Keep Vulkan 1.1/1.2/1.3 feature structs clean: enable only the specific features we use.
    VkPhysicalDeviceVulkan11Features want11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    if (core12) {
        want11.storageBuffer16BitAccess = layer11.storageBuffer16BitAccess;
        want11.uniformAndStorageBuffer16BitAccess = layer11.uniformAndStorageBuffer16BitAccess;
        want11.storagePushConstant16 = layer11.storagePushConstant16;
        want11.storageInputOutput16 = layer11.storageInputOutput16;
        want11.shaderDrawParameters = layer11.shaderDrawParameters;
    }
    vk->storage16Bit = want11.storageBuffer16BitAccess;
    const int any11 = want11.storageBuffer16BitAccess || want11.uniformAndStorageBuffer16BitAccess ||
        want11.storagePushConstant16 || want11.storageInputOutput16 || want11.shaderDrawParameters;
    VkPhysicalDeviceVulkan12Features want12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    if (core12) {
        want12.shaderOutputLayer = layer.shaderOutputLayer;
        want12.shaderOutputViewportIndex = layer.shaderOutputViewportIndex;
        want12.uniformBufferStandardLayout = layer.uniformBufferStandardLayout;
        want12.samplerMirrorClampToEdge = layer.samplerMirrorClampToEdge;
        want12.samplerFilterMinmax = layer.samplerFilterMinmax;
        want12.shaderFloat16 = layer.shaderFloat16;
        want12.descriptorIndexing = layer.descriptorIndexing;
        want12.shaderInputAttachmentArrayDynamicIndexing = layer.shaderInputAttachmentArrayDynamicIndexing;
        want12.shaderUniformTexelBufferArrayDynamicIndexing = layer.shaderUniformTexelBufferArrayDynamicIndexing;
        want12.shaderStorageTexelBufferArrayDynamicIndexing = layer.shaderStorageTexelBufferArrayDynamicIndexing;
        want12.shaderUniformBufferArrayNonUniformIndexing = layer.shaderUniformBufferArrayNonUniformIndexing;
        want12.shaderSampledImageArrayNonUniformIndexing = layer.shaderSampledImageArrayNonUniformIndexing;
        want12.shaderStorageBufferArrayNonUniformIndexing = layer.shaderStorageBufferArrayNonUniformIndexing;
        want12.shaderStorageImageArrayNonUniformIndexing = layer.shaderStorageImageArrayNonUniformIndexing;
        want12.shaderInputAttachmentArrayNonUniformIndexing = layer.shaderInputAttachmentArrayNonUniformIndexing;
        want12.shaderUniformTexelBufferArrayNonUniformIndexing = layer.shaderUniformTexelBufferArrayNonUniformIndexing;
        want12.shaderStorageTexelBufferArrayNonUniformIndexing = layer.shaderStorageTexelBufferArrayNonUniformIndexing;
        const VkBool32 bufUab = (!want.robustBufferAccess || robustBufferAccessUpdateAfterBind) ? VK_TRUE : VK_FALSE;
        want12.descriptorBindingUniformBufferUpdateAfterBind = bufUab && layer.descriptorBindingUniformBufferUpdateAfterBind;
        want12.descriptorBindingSampledImageUpdateAfterBind = layer.descriptorBindingSampledImageUpdateAfterBind;
        want12.descriptorBindingStorageImageUpdateAfterBind = layer.descriptorBindingStorageImageUpdateAfterBind;
        want12.descriptorBindingStorageBufferUpdateAfterBind = bufUab && layer.descriptorBindingStorageBufferUpdateAfterBind;
        want12.descriptorBindingUniformTexelBufferUpdateAfterBind = bufUab && layer.descriptorBindingUniformTexelBufferUpdateAfterBind;
        want12.descriptorBindingStorageTexelBufferUpdateAfterBind = bufUab && layer.descriptorBindingStorageTexelBufferUpdateAfterBind;
        want12.descriptorBindingUpdateUnusedWhilePending = layer.descriptorBindingUpdateUnusedWhilePending;
        want12.descriptorBindingPartiallyBound = layer.descriptorBindingPartiallyBound;
        want12.descriptorBindingVariableDescriptorCount = layer.descriptorBindingVariableDescriptorCount;
        want12.runtimeDescriptorArray = layer.runtimeDescriptorArray;
        want12.drawIndirectCount = layer.drawIndirectCount;
        want12.hostQueryReset = layer.hostQueryReset;
        want12.shaderInt8 = layer.shaderInt8;
        want12.scalarBlockLayout = layer.scalarBlockLayout;
        want12.storageBuffer8BitAccess = layer.storageBuffer8BitAccess;
        want12.uniformAndStorageBuffer8BitAccess = layer.uniformAndStorageBuffer8BitAccess;
        want12.storagePushConstant8 = layer.storagePushConstant8;
        want12.shaderBufferInt64Atomics = layer.shaderBufferInt64Atomics;
        want12.shaderSharedInt64Atomics = layer.shaderSharedInt64Atomics;
        want12.bufferDeviceAddress = layer.bufferDeviceAddress;
        want12.vulkanMemoryModel = layer.vulkanMemoryModel;
        want12.vulkanMemoryModelDeviceScope = layer.vulkanMemoryModel ? layer.vulkanMemoryModelDeviceScope : 0;
        want12.shaderSubgroupExtendedTypes = layer.shaderSubgroupExtendedTypes;
        const char *noTl = getenv("RN_VK_NO_TIMELINE_SEMAPHORE");
        want12.timelineSemaphore = (!noTl || strcmp(noTl, "1") != 0) ? layer.timelineSemaphore : VK_FALSE;
    }
    vk->descriptorIndexing = (want12.descriptorIndexing && want12.runtimeDescriptorArray &&
        want12.descriptorBindingPartiallyBound && want12.descriptorBindingSampledImageUpdateAfterBind &&
        want12.descriptorBindingStorageImageUpdateAfterBind && want12.shaderSampledImageArrayNonUniformIndexing) ? VK_TRUE : VK_FALSE;
    vk->updateUnusedWhilePending = want12.descriptorBindingUpdateUnusedWhilePending;
    const int any12 = want12.shaderOutputLayer || want12.shaderOutputViewportIndex || want12.uniformBufferStandardLayout ||
        want12.samplerMirrorClampToEdge || want12.samplerFilterMinmax || want12.shaderFloat16 ||
        want12.descriptorIndexing || want12.shaderStorageImageArrayNonUniformIndexing || want12.shaderInt8 ||
        want12.scalarBlockLayout || want12.storageBuffer8BitAccess || want12.drawIndirectCount || want12.hostQueryReset ||
        want12.uniformAndStorageBuffer8BitAccess || want12.storagePushConstant8 || want12.shaderBufferInt64Atomics ||
        want12.shaderSharedInt64Atomics || want12.bufferDeviceAddress || want12.vulkanMemoryModel ||
        want12.vulkanMemoryModelDeviceScope || want12.shaderSubgroupExtendedTypes || want12.timelineSemaphore;
    VkPhysicalDeviceVulkan13Features want13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    if (core13) {
        want13.robustImageAccess = layer13.robustImageAccess;
        want13.shaderZeroInitializeWorkgroupMemory = layer13.shaderZeroInitializeWorkgroupMemory;
        want13.shaderDemoteToHelperInvocation = layer13.shaderDemoteToHelperInvocation;
        want13.shaderTerminateInvocation = layer13.shaderTerminateInvocation;
        want13.subgroupSizeControl = layer13.subgroupSizeControl;
        want13.computeFullSubgroups = layer13.subgroupSizeControl ? layer13.computeFullSubgroups : 0;
        want13.maintenance4 = layer13.maintenance4;
        want13.pipelineCreationCacheControl = layer13.pipelineCreationCacheControl;
        want13.synchronization2 = layer13.synchronization2;
        want13.dynamicRendering = allowDynRender ? layer13.dynamicRendering : VK_FALSE;
    }
    vk->subgroupSizeControl = want13.subgroupSizeControl;
    vk->computeFullSubgroups = want13.computeFullSubgroups;
    const int any13 = want13.robustImageAccess || want13.shaderZeroInitializeWorkgroupMemory ||
        want13.shaderDemoteToHelperInvocation || want13.shaderTerminateInvocation ||
        want13.subgroupSizeControl || want13.computeFullSubgroups || want13.maintenance4 ||
        want13.pipelineCreationCacheControl || want13.synchronization2 || want13.dynamicRendering;
    VkPhysicalDeviceVulkan14Features want14 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
    if (core14) {
        want14.maintenance5 = (want.robustBufferAccess && layer14.maintenance5) ? VK_TRUE : VK_FALSE;
        want14.maintenance6 = layer14.maintenance6;
        want14.pushDescriptor = allowPushDesc ? layer14.pushDescriptor : VK_FALSE;
        want14.dynamicRenderingLocalRead = (allowDynRender && want13.dynamicRendering) ? layer14.dynamicRenderingLocalRead : VK_FALSE;
        want14.vertexAttributeInstanceRateDivisor = layer14.vertexAttributeInstanceRateDivisor;
        want14.vertexAttributeInstanceRateZeroDivisor = layer14.vertexAttributeInstanceRateZeroDivisor;
        want14.shaderSubgroupRotate = layer14.shaderSubgroupRotate;
        want14.shaderSubgroupRotateClustered = layer14.shaderSubgroupRotateClustered;
        want14.hostImageCopy = allowHostImageCopy ? layer14.hostImageCopy : VK_FALSE;
    }
    const int any14 = want14.maintenance5 || want14.maintenance6 || want14.pushDescriptor ||
        want14.dynamicRenderingLocalRead || want14.vertexAttributeInstanceRateDivisor ||
        want14.vertexAttributeInstanceRateZeroDivisor || want14.shaderSubgroupRotate ||
        want14.shaderSubgroupRotateClustered || want14.hostImageCopy;
    VkPhysicalDeviceHostImageCopyFeaturesEXT wantHic = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT};
    if (hostImgCopyExtSupported && hicf.hostImageCopy) {
        wantHic.hostImageCopy = VK_TRUE;
        enabledExtensions[enabledExtensionCount++] = hostImgCopyExtension;
    }
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT wantGpl = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    if (gplSupported && gplf.graphicsPipelineLibrary) {
        wantGpl.graphicsPipelineLibrary = VK_TRUE;
        enabledExtensions[enabledExtensionCount++] = pipeLibExtension;
        enabledExtensions[enabledExtensionCount++] = gplExtension;
    }
    VkPhysicalDeviceDescriptorBufferFeaturesEXT wantDescBuf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
    if (descBufSupported && want12.bufferDeviceAddress && dbf.descriptorBuffer &&
        vk->descBufSizes.storageBuffer > 0 && vk->descBufSizes.sampler > 0 && vk->descBufSizes.sampler <= 64u) {
        wantDescBuf.descriptorBuffer = VK_TRUE;
        wantDescBuf.descriptorBufferPushDescriptors = dbf.descriptorBufferPushDescriptors;
        enabledExtensions[enabledExtensionCount++] = descBufExtension;
    }
    VkPhysicalDeviceRobustness2FeaturesEXT wantRob2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    if (rob2Supported) {
        // Keep robustBufferAccess2 off by default so RADV/ACO can vectorize buffer loads
        // (buffer_load_dwordx4) instead of scalarizing to per-element bounds checks; opt-in via env.
        const char *rob2Env = getenv("RN_VK_ROBUST_BUFFER_ACCESS2");
        const int enableRobBuf2 = rob2Env && strcmp(rob2Env, "1") == 0;
        wantRob2.robustBufferAccess2 = (enableRobBuf2 && want.robustBufferAccess && rob2f.robustBufferAccess2) ? VK_TRUE : VK_FALSE;
        wantRob2.robustImageAccess2 = rob2f.robustImageAccess2;
        wantRob2.nullDescriptor = rob2f.nullDescriptor;
    }
    vk->robustBufferAccess2 = wantRob2.robustBufferAccess2;
    maintenance5.maintenance5 &= want.robustBufferAccess;
    maintenance5.pNext = NULL;
    if (maintenance5.maintenance5) enabledExtensions[enabledExtensionCount++] = maintenance5Extension;
    vk->nullDescriptor = wantRob2.nullDescriptor;
    const int anyRob2 = wantRob2.robustBufferAccess2 || wantRob2.robustImageAccess2 || wantRob2.nullDescriptor;
    VkPhysicalDeviceShaderFmaFeaturesKHR wantFma = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FMA_FEATURES_KHR};
    if (fmaSupported) {
        wantFma.shaderFmaFloat16 = fmaf.shaderFmaFloat16;
        wantFma.shaderFmaFloat32 = fmaf.shaderFmaFloat32;
    }
    const int anyFma = wantFma.shaderFmaFloat16 || wantFma.shaderFmaFloat32;
    VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR wantSgucf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_FEATURES_KHR};
    if (sgucfSupported) wantSgucf.shaderSubgroupUniformControlFlow = sgucff.shaderSubgroupUniformControlFlow;
    VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR wantMaxrec = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR};
    if (maxrecSupported) wantMaxrec.shaderMaximalReconvergence = maxrecf.shaderMaximalReconvergence;
    VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wantWgmel = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR};
    if (wgmelSupported) {
        wantWgmel.workgroupMemoryExplicitLayout = wgmelf.workgroupMemoryExplicitLayout;
        if (wantWgmel.workgroupMemoryExplicitLayout) {
            wantWgmel.workgroupMemoryExplicitLayoutScalarBlockLayout = wgmelf.workgroupMemoryExplicitLayoutScalarBlockLayout;
            wantWgmel.workgroupMemoryExplicitLayout8BitAccess = wgmelf.workgroupMemoryExplicitLayout8BitAccess;
            wantWgmel.workgroupMemoryExplicitLayout16BitAccess = wgmelf.workgroupMemoryExplicitLayout16BitAccess;
        }
    }
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT wantInterlock = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
    if (interlockSupported && (interlockf.fragmentShaderPixelInterlock || interlockf.fragmentShaderSampleInterlock)) {
        wantInterlock.fragmentShaderPixelInterlock = interlockf.fragmentShaderPixelInterlock;
        wantInterlock.fragmentShaderSampleInterlock = interlockf.fragmentShaderSampleInterlock;
        enabledExtensions[enabledExtensionCount++] = interlockExtension;
    }
    vk->pixelInterlock = wantInterlock.fragmentShaderPixelInterlock;
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR wantBary = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR};
    if (barycentricSupported && baryf.fragmentShaderBarycentric) {
        wantBary.fragmentShaderBarycentric = VK_TRUE;
        enabledExtensions[enabledExtensionCount++] = barycentricExtension;
    }
    vk->barycentric = wantBary.fragmentShaderBarycentric;
    VkPhysicalDeviceMeshShaderFeaturesEXT wantMesh = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    if (meshSupported && meshf.meshShader) {
        wantMesh.meshShader = VK_TRUE;
        wantMesh.taskShader = meshf.taskShader;
        enabledExtensions[enabledExtensionCount++] = meshExtension;
    }
    vk->meshShader = wantMesh.meshShader;
    vk->taskShader = wantMesh.taskShader;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR wantAccel = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR wantRayq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    if (rtSupported && want12.bufferDeviceAddress && accelf.accelerationStructure && rayqf.rayQuery) {
        wantAccel.accelerationStructure = VK_TRUE;
        wantAccel.descriptorBindingAccelerationStructureUpdateAfterBind = accelf.descriptorBindingAccelerationStructureUpdateAfterBind;
        wantRayq.rayQuery = VK_TRUE;
        enabledExtensions[enabledExtensionCount++] = deferredHostExtension;
        enabledExtensions[enabledExtensionCount++] = accelStructExtension;
        enabledExtensions[enabledExtensionCount++] = rayQueryExtension;
    }
    vk->accelerationStructure = wantAccel.accelerationStructure;
    vk->rayQuery = wantRayq.rayQuery;
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR wantFsr = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    if (shadingRateSupported && (fsrf.pipelineFragmentShadingRate || fsrf.attachmentFragmentShadingRate)) {
        wantFsr.pipelineFragmentShadingRate = fsrf.pipelineFragmentShadingRate;
        wantFsr.attachmentFragmentShadingRate = fsrf.attachmentFragmentShadingRate;
        enabledExtensions[enabledExtensionCount++] = shadingRateExtension;
    }
    vk->pipelineShadingRate = wantFsr.pipelineFragmentShadingRate;
    vk->attachmentShadingRate = wantFsr.attachmentFragmentShadingRate;
    vk->shadingRate = (wantFsr.pipelineFragmentShadingRate || wantFsr.attachmentFragmentShadingRate) ? VK_TRUE : VK_FALSE;
    vk->sampleLocations = (sampleLocationsSupported && vk->maxCustomSamplePositions > 0) ? VK_TRUE : VK_FALSE;
    vk->stencilExport = stencilExportSupported ? VK_TRUE : VK_FALSE;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT wantCbc = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT wantBcs = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT};
    if (customBorderSupported && cbcf.customBorderColors) {
        wantCbc.customBorderColors = VK_TRUE;
        wantCbc.customBorderColorWithoutFormat = cbcf.customBorderColorWithoutFormat;
        enabledExtensions[enabledExtensionCount++] = customBorderExtension;
        if (borderSwizzleSupported && bcsf.borderColorSwizzle) {
            wantBcs.borderColorSwizzle = VK_TRUE;
            wantBcs.borderColorSwizzleFromImage = bcsf.borderColorSwizzleFromImage;
            enabledExtensions[enabledExtensionCount++] = borderSwizzleExtension;
        }
    }
    vk->customBorderColor = wantCbc.customBorderColors;
    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT wantAtFloat = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT};
    if (atomicFloatSupported && (atfloatf.shaderBufferFloat32Atomics || atfloatf.shaderBufferFloat32AtomicAdd ||
            atfloatf.shaderSharedFloat32Atomics || atfloatf.shaderSharedFloat32AtomicAdd)) {
        wantAtFloat.shaderBufferFloat32Atomics = atfloatf.shaderBufferFloat32Atomics;
        wantAtFloat.shaderBufferFloat32AtomicAdd = atfloatf.shaderBufferFloat32AtomicAdd;
        wantAtFloat.shaderSharedFloat32Atomics = atfloatf.shaderSharedFloat32Atomics;
        wantAtFloat.shaderSharedFloat32AtomicAdd = atfloatf.shaderSharedFloat32AtomicAdd;
        enabledExtensions[enabledExtensionCount++] = atomicFloatExtension;
    }
    vk->atomicFloat = (wantAtFloat.shaderBufferFloat32Atomics || wantAtFloat.shaderBufferFloat32AtomicAdd) ? VK_TRUE : VK_FALSE;
    VkPhysicalDeviceDepthClipEnableFeaturesEXT wantDclip = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT};
    if (depthClipSupported && dclipf.depthClipEnable) {
        wantDclip.depthClipEnable = VK_TRUE;
        enabledExtensions[enabledExtensionCount++] = depthClipExtension;
    }
    vk->depthClipEnable = wantDclip.depthClipEnable;
    VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR wantSgRot = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES_KHR};
    if (sgRotateSupported && sgrotf.shaderSubgroupRotate) {
        wantSgRot.shaderSubgroupRotate = VK_TRUE;
        wantSgRot.shaderSubgroupRotateClustered = sgrotf.shaderSubgroupRotateClustered;
        enabledExtensions[enabledExtensionCount++] = sgRotateExtension;
    }
    VkPhysicalDeviceShaderQuadControlFeaturesKHR wantQuadC = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR};
    if (quadCtrlSupported && quadcf.shaderQuadControl) {
        wantQuadC.shaderQuadControl = VK_TRUE;
        enabledExtensions[enabledExtensionCount++] = quadCtrlExtension;
    }
    vk->subgroupExt = ((core14 ? want14.shaderSubgroupRotate : wantSgRot.shaderSubgroupRotate) || wantQuadC.shaderQuadControl) ? VK_TRUE : VK_FALSE;
    vk->mirrorClampToEdge = (mirrorClampSupported || want12.samplerMirrorClampToEdge) ? VK_TRUE : VK_FALSE;
    vk->samplerFilterMinmax = (minmaxSupported || want12.samplerFilterMinmax) ? VK_TRUE : VK_FALSE;
    vk->shaderFloat16 = want12.shaderFloat16;
    vk->vertexDivisor = core14 ? want14.vertexAttributeInstanceRateDivisor : divf.vertexAttributeInstanceRateDivisor;
    vk->vertexZeroDivisor = core14 ? want14.vertexAttributeInstanceRateZeroDivisor : divf.vertexAttributeInstanceRateZeroDivisor;
    vk->maxVertexDivisor = 1;
    if (core14) {
        if (props14.maxVertexAttribDivisor) vk->maxVertexDivisor = props14.maxVertexAttribDivisor;
        if (want14.pushDescriptor) vk->maxPushDescriptors = props14.maxPushDescriptors;
    } else {
        if (vk->vertexDivisor && props.apiVersion >= VK_API_VERSION_1_1 && vk->GetPhysicalDeviceProperties2) {
            VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT dp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dp};
            vk->GetPhysicalDeviceProperties2(vk->pd, &p2);
            if (dp.maxVertexAttribDivisor) vk->maxVertexDivisor = dp.maxVertexAttribDivisor;
        }
        if (pushDescSupported && props.apiVersion >= VK_API_VERSION_1_1 && vk->GetPhysicalDeviceProperties2) {
            VkPhysicalDevicePushDescriptorPropertiesKHR pdp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
            VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &pdp};
            vk->GetPhysicalDeviceProperties2(vk->pd, &p2);
            vk->maxPushDescriptors = pdp.maxPushDescriptors;
        }
    }
    vk->provokingVertexLast = provf.provokingVertexLast;
    vk->depthStencilResolve = (dsResolveSupported || props.apiVersion >= VK_API_VERSION_1_2) &&
        (vk->supportedDepthResolveModes != 0 || vk->supportedStencilResolveModes != 0);
    if (probeOut) {
        memset(probeOut, 0, sizeof(*probeOut));
        snprintf(probeOut->device_name, sizeof(probeOut->device_name), "%s", vk->name);
        probeOut->vendor_id = props.vendorID;
        probeOut->device_id = props.deviceID;
        probeOut->gpu_core_count = vk->gpuCoreCount ? vk->gpuCoreCount : 32;
        probeOut->sample_counts = vk->sampleCounts;
        probeOut->max_texel_buffer_elements = vk->maxTexelBufferElements;
        probeOut->min_texel_buffer_offset_alignment = props.limits.minTexelBufferOffsetAlignment
            ? (uint32_t)props.limits.minTexelBufferOffsetAlignment : 4u;
        probeOut->timestamp_valid_bits = vk->timestampValidBits;
        probeOut->subgroup_size = vk->subgroupSize;
        probeOut->subgroup_ops = vk->subgroupOps;
        probeOut->supports_bc = vk->textureCompressionBC != 0;
        probeOut->supports_mirror_clamp_to_edge = vk->mirrorClampToEdge != 0;
        probeOut->supports_sampler_reduction_mode = vk->samplerFilterMinmax != 0;
        const int edsMaybe = (core13 || (edsSupported && edsf.extendedDynamicState)) ? 1 : 0;
        probeOut->supports_dynamic_vstride = edsMaybe;
        probeOut->supports_occlusion_query = vk->occlusionQueryPrecise != 0;
        probeOut->supports_multi_viewport = (vk->multiViewport != 0 && edsMaybe) ? 1 : 0;
        probeOut->supports_depth_bounds = vk->depthBounds != 0;
        if (vk->GetPhysicalDeviceFormatProperties) {
            VkFormatProperties d24p;
            vk->GetPhysicalDeviceFormatProperties(vk->pd, VK_FORMAT_D24_UNORM_S8_UINT, &d24p);
            probeOut->supports_d24s8 = (d24p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
        } else probeOut->supports_d24s8 = 0;
        probeOut->supports_fp16 = vk->shaderFloat16 != 0;
        probeOut->supports_ordered_fetch = vk->orderedFetch && vk->fetchInputLimit ? 1 : 0;
        const int sg = (vk->subgroupSize >= 32 &&
            (vk->subgroupOps & VK_SUBGROUP_FEATURE_BASIC_BIT) != 0 &&
            (vk->subgroupOps & VK_SUBGROUP_FEATURE_VOTE_BIT) != 0 &&
            (vk->subgroupOps & VK_SUBGROUP_FEATURE_BALLOT_BIT) != 0) ? 1 : 0;
        probeOut->supports_simd_group = sg;
        probeOut->supports_simd_reduction = (sg && (vk->subgroupOps & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) != 0) ? 1 : 0;
        probeOut->supports_simd_shuffle = (sg && (vk->subgroupOps & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) != 0) ? 1 : 0;
        probeOut->supports_descriptor_indexing = vk->descriptorIndexing != 0;
        probeOut->supports_buffer_device_address = want12.bufferDeviceAddress != 0;
        probeOut->supports_pixel_interlock = vk->pixelInterlock != 0;
        probeOut->supports_barycentric = vk->barycentric != 0;
        probeOut->supports_tessellation = vk->tessellationShader != 0;
        probeOut->supports_mesh_shader = vk->meshShader != 0;
        probeOut->supports_ray_tracing = (vk->accelerationStructure && vk->rayQuery) ? 1 : 0;
        probeOut->supports_sparse_residency = vk->sparseResidency != 0;
        probeOut->supports_shading_rate = vk->shadingRate != 0;
        probeOut->supports_sample_locations = vk->sampleLocations != 0;
        probeOut->supports_stencil_export = vk->stencilExport != 0;
        probeOut->supports_atomic_float = vk->atomicFloat != 0;
        probeOut->supports_rw_texture_tier2 = vk->rwTextureTier2 != 0;
        probeOut->supports_32bit_msaa = vk->supports32BitMsaa != 0;
        probeOut->max_uab_samplers = vk->maxUabSamplers;
        probeOut->max_uab_sampled_images = vk->maxUabSampledImages;
        probeOut->max_custom_sample_positions = vk->maxCustomSamplePositions;
        probeOut->device_local_memory_bytes = vk->deviceLocalMemoryBytes;
        probeOut->max_storage_buffer_range = vk->maxStorageBufferRange;
        probeOut->video_codec_ops = rn_vk_probe_video_decode_ops(vk, props.apiVersion);
        probeOut->max_image_1d = props.limits.maxImageDimension1D;
        probeOut->max_image_2d = props.limits.maxImageDimension2D;
        probeOut->max_image_3d = props.limits.maxImageDimension3D;
        probeOut->max_image_cube = props.limits.maxImageDimensionCube;
        probeOut->max_image_layers = props.limits.maxImageArrayLayers;
        probeOut->max_color_attachments = props.limits.maxColorAttachments;
        probeOut->max_vertex_attributes = props.limits.maxVertexInputAttributes;
        memcpy(probeOut->max_compute_group_size, props.limits.maxComputeWorkGroupSize, sizeof(probeOut->max_compute_group_size));
        probeOut->max_compute_invocations = props.limits.maxComputeWorkGroupInvocations;
        probeOut->max_compute_shared_memory = props.limits.maxComputeSharedMemorySize;
        probeOut->buffer_offset_alignment = vk->uniformAlign > vk->storageAlign ? vk->uniformAlign : vk->storageAlign;
        if (vk->inst && vk->DestroyInstance) vk->DestroyInstance(vk->inst, NULL);
        if (vk->lib && vk->libOwned) dlclose(vk->lib);
        free(vk);
        return 0;
    }
    if (pthread_mutex_init(&vk->renderPoolLock, NULL)) goto probe_or_inst_fail;
    if (pthread_mutex_init(&vk->recordLock, NULL)) {
        pthread_mutex_destroy(&vk->renderPoolLock);
        goto probe_or_inst_fail;
    }
    if (pthread_mutex_init(&vk->submitLock, NULL)) {
        pthread_mutex_destroy(&vk->recordLock);
        pthread_mutex_destroy(&vk->renderPoolLock);
        goto probe_or_inst_fail;
    }
    if (pthread_mutex_init(&vk->slabLock, NULL)) {
        pthread_mutex_destroy(&vk->submitLock);
        pthread_mutex_destroy(&vk->recordLock);
        pthread_mutex_destroy(&vk->renderPoolLock);
        goto probe_or_inst_fail;
    }
    vk->slabInit = 1;
    if (pthread_mutex_init(&vk->retireLock, NULL)) {
        pthread_mutex_destroy(&vk->slabLock);
        pthread_mutex_destroy(&vk->submitLock);
        pthread_mutex_destroy(&vk->recordLock);
        pthread_mutex_destroy(&vk->renderPoolLock);
        goto probe_or_inst_fail;
    }
    vk->retireInit = 1;
    void *featureChain = NULL;
    if (any11) { want11.pNext = featureChain; featureChain = &want11; }
    if (any12) {
        want12.pNext = featureChain;
        featureChain = &want12;
    } else if (!core12 && scalar.scalarBlockLayout) {
        scalar.pNext = featureChain;
        featureChain = &scalar;
    }
    if (any13) { want13.pNext = featureChain; featureChain = &want13; }
    if (any14) { want14.pNext = featureChain; featureChain = &want14; }
    if (anyRob2) { wantRob2.pNext = featureChain; featureChain = &wantRob2; }
    if (!core14 && maintenance5.maintenance5) { maintenance5.pNext = featureChain; featureChain = &maintenance5; }
    if (anyFma) { wantFma.pNext = featureChain; featureChain = &wantFma; }
    if (wantSgucf.shaderSubgroupUniformControlFlow) { wantSgucf.pNext = featureChain; featureChain = &wantSgucf; }
    if (wantMaxrec.shaderMaximalReconvergence) { wantMaxrec.pNext = featureChain; featureChain = &wantMaxrec; }
    if (wantWgmel.workgroupMemoryExplicitLayout) { wantWgmel.pNext = featureChain; featureChain = &wantWgmel; }
    if (!core14 && divf.vertexAttributeInstanceRateDivisor) { divf.pNext = featureChain; featureChain = &divf; }
    if (provf.provokingVertexLast) { provf.pNext = featureChain; featureChain = &provf; }
    if (wantOrdered.rasterizationOrderColorAttachmentAccess) { wantOrdered.pNext = featureChain; featureChain = &wantOrdered; }
    if (wantInterlock.fragmentShaderPixelInterlock || wantInterlock.fragmentShaderSampleInterlock) { wantInterlock.pNext = featureChain; featureChain = &wantInterlock; }
    if (wantBary.fragmentShaderBarycentric) { wantBary.pNext = featureChain; featureChain = &wantBary; }
    if (wantMesh.meshShader) { wantMesh.pNext = featureChain; featureChain = &wantMesh; }
    if (wantAccel.accelerationStructure) { wantAccel.pNext = featureChain; featureChain = &wantAccel; }
    if (wantRayq.rayQuery) { wantRayq.pNext = featureChain; featureChain = &wantRayq; }
    if (wantFsr.pipelineFragmentShadingRate || wantFsr.attachmentFragmentShadingRate) { wantFsr.pNext = featureChain; featureChain = &wantFsr; }
    if (wantCbc.customBorderColors) { wantCbc.pNext = featureChain; featureChain = &wantCbc; }
    if (wantBcs.borderColorSwizzle) { wantBcs.pNext = featureChain; featureChain = &wantBcs; }
    if (vk->atomicFloat) { wantAtFloat.pNext = featureChain; featureChain = &wantAtFloat; }
    if (wantDclip.depthClipEnable) { wantDclip.pNext = featureChain; featureChain = &wantDclip; }
    if (!core14 && wantSgRot.shaderSubgroupRotate) { wantSgRot.pNext = featureChain; featureChain = &wantSgRot; }
    if (wantQuadC.shaderQuadControl) { wantQuadC.pNext = featureChain; featureChain = &wantQuadC; }
    if (!core13 && wantDynRender.dynamicRendering) { wantDynRender.pNext = featureChain; featureChain = &wantDynRender; }
    if (!core14 && wantDynLocalRead.dynamicRenderingLocalRead) { wantDynLocalRead.pNext = featureChain; featureChain = &wantDynLocalRead; }
    if (wantDynUnused.dynamicRenderingUnusedAttachments) { wantDynUnused.pNext = featureChain; featureChain = &wantDynUnused; }
    if (!core14 && wantHic.hostImageCopy) { wantHic.pNext = featureChain; featureChain = &wantHic; }
    if (wantGpl.graphicsPipelineLibrary) { wantGpl.pNext = featureChain; featureChain = &wantGpl; }
    if (wantDescBuf.descriptorBuffer) { wantDescBuf.pNext = featureChain; featureChain = &wantDescBuf; }
    void *chainNoEds = featureChain;                // eds3/eds2f/edsf go first so a retry can drop them with one pointer
    if (anyEds3) { wantEds3.pNext = featureChain; featureChain = &wantEds3; }
    if ((!core13 && eds2f.extendedDynamicState2) || wantEds2PatchCp) { eds2f.pNext = featureChain; featureChain = &eds2f; }
    if (!core13 && edsf.extendedDynamicState) { edsf.pNext = featureChain; featureChain = &edsf; }
    vk->videoEnabled = 0;
    vk->videoTxFamily = -1;
    vk->videoDecodeFamily = -1;
    vk->videoEncodeFamily = -1;
    vk->videoCodecOps = 0;
    // Try opening the shared device with Vulkan Video decode/encode queues + Vulkan 1.3 video features
    // in non-WindowServer processes (browsers, media players, test tools) so video decode & encode share
    // this single hardware VMID with zero extra VMID cost. On any failure, fall back seamlessly to
    // the Metal-only VkDevice path below.
    {
        if (rn_vk_video_client_allowed() && rn_vk_video_device_supported(vk, props.apiVersion)) {
            uint32_t vidOps = rn_vk_video_extension_ops(vk);
            if (vidOps) {
                const int vm1Sup = supports_extension(vk, VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME);
                VkPhysicalDeviceVideoMaintenance1FeaturesKHR qvm1 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR};
                VkPhysicalDeviceVulkan13Features q13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = vm1Sup ? &qvm1 : NULL};
                VkPhysicalDeviceVulkan12Features q12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &q13};
                VkPhysicalDeviceVulkan11Features q11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &q12};
                VkPhysicalDeviceFeatures2 qf2Feat = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q11};
                const int vp9Sup = (vidOps & VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) != 0;
                const int av1EncSup = (vidOps & VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) != 0;
                memset(&vk->videoVP9, 0, sizeof(vk->videoVP9));
                vk->videoVP9.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR;
                if (vp9Sup) {
                    vk->videoVP9.pNext = q13.pNext;
                    q13.pNext = &vk->videoVP9;
                }
                memset(&vk->videoEncodeAV1, 0, sizeof(vk->videoEncodeAV1));
                vk->videoEncodeAV1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_AV1_FEATURES_KHR;
                if (av1EncSup) {
                    vk->videoEncodeAV1.pNext = q13.pNext;
                    q13.pNext = &vk->videoEncodeAV1;
                }
                vk->GetPhysicalDeviceFeatures2(vk->pd, &qf2Feat);
                vk->videoVP9.pNext = NULL;
                vk->videoEncodeAV1.pNext = NULL;
                if (!vk->videoVP9.videoDecodeVP9) vidOps &= ~VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
                if (!vk->videoEncodeAV1.videoEncodeAV1) vidOps &= ~VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
                int vidDecFam, vidEncFam, vidTxFam;
                vidOps = rn_vk_video_queues_ex(vk, vidOps, &vidDecFam, &vidEncFam, &vidTxFam);
                if (vidOps && q12.timelineSemaphore && q13.synchronization2) {
                    vk->videoFeatures11 = want11;
                    vk->videoFeatures11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
                    vk->videoFeatures11.pNext = NULL;
                    vk->videoFeatures11.samplerYcbcrConversion = q11.samplerYcbcrConversion;
                    vk->videoFeatures11.storagePushConstant16 = q11.storagePushConstant16;
                    vk->videoFeatures11.storageBuffer16BitAccess = q11.storageBuffer16BitAccess;
                    vk->videoFeatures11.uniformAndStorageBuffer16BitAccess = q11.uniformAndStorageBuffer16BitAccess;

                    vk->videoFeatures12 = want12;
                    vk->videoFeatures12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
                    vk->videoFeatures12.pNext = NULL;
                    vk->videoFeatures12.timelineSemaphore = VK_TRUE;
                    vk->videoFeatures12.bufferDeviceAddress = q12.bufferDeviceAddress;
                    vk->videoFeatures12.hostQueryReset = q12.hostQueryReset;
                    vk->videoFeatures12.storagePushConstant8 = q12.storagePushConstant8;
                    vk->videoFeatures12.shaderInt8 = q12.shaderInt8;
                    vk->videoFeatures12.storageBuffer8BitAccess = q12.storageBuffer8BitAccess;
                    vk->videoFeatures12.uniformAndStorageBuffer8BitAccess = q12.uniformAndStorageBuffer8BitAccess;
                    vk->videoFeatures12.shaderFloat16 = q12.shaderFloat16;
                    vk->videoFeatures12.shaderSharedInt64Atomics = q12.shaderSharedInt64Atomics;
                    vk->videoFeatures12.vulkanMemoryModel = q12.vulkanMemoryModel;
                    vk->videoFeatures12.vulkanMemoryModelDeviceScope = q12.vulkanMemoryModel ? q12.vulkanMemoryModelDeviceScope : 0;

                    vk->videoFeatures13 = want13;
                    vk->videoFeatures13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
                    vk->videoFeatures13.pNext = NULL;
                    vk->videoFeatures13.synchronization2 = VK_TRUE;
                    vk->videoFeatures13.dynamicRendering = q13.dynamicRendering;
                    vk->videoFeatures13.maintenance4 = q13.maintenance4;
                    vk->videoFeatures13.subgroupSizeControl = q13.subgroupSizeControl;
                    vk->videoFeatures13.computeFullSubgroups = q13.subgroupSizeControl ? q13.computeFullSubgroups : 0;
                    vk->videoFeatures13.shaderZeroInitializeWorkgroupMemory = q13.shaderZeroInitializeWorkgroupMemory;

                    memset(&vk->videoMaint1, 0, sizeof(vk->videoMaint1));
                    vk->videoMaint1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR;
                    vk->videoMaint1.videoMaintenance1 = vm1Sup ? qvm1.videoMaintenance1 : VK_FALSE;

                    vk->videoFeatures11.pNext = &vk->videoFeatures12;
                    vk->videoFeatures12.pNext = &vk->videoFeatures13;
                    void *vidTail = (vm1Sup && vk->videoMaint1.videoMaintenance1) ? (void *)&vk->videoMaint1 : NULL;
                    vk->videoMaint1.pNext = NULL;
                    if (vidDecFam >= 0 && (vidOps & VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) && vk->videoVP9.videoDecodeVP9) {
                        vk->videoVP9.pNext = vidTail;
                        vidTail = &vk->videoVP9;
                    }
                    if (vidEncFam >= 0 && (vidOps & VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) && vk->videoEncodeAV1.videoEncodeAV1) {
                        vk->videoEncodeAV1.pNext = vidTail;
                        vidTail = &vk->videoEncodeAV1;
                    }
                    if (core14 && any14) {
                        vk->videoFeatures14 = want14;
                        vk->videoFeatures14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
                        vk->videoFeatures14.pNext = vidTail;
                        vk->videoFeatures13.pNext = &vk->videoFeatures14;
                    } else {
                        vk->videoFeatures13.pNext = vidTail;
                    }

                    vk->videoFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                    vk->videoFeatures2.features = want;
                    vk->videoFeatures2.pNext = &vk->videoFeatures11;

                    void *vidChain = &vk->videoFeatures11;
                    VkPhysicalDeviceRobustness2FeaturesEXT vrob2 = wantRob2;
                    VkPhysicalDeviceMaintenance5FeaturesKHR vmaintenance5 = maintenance5;
                    VkPhysicalDeviceShaderFmaFeaturesKHR vfma = wantFma;
                    VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR vsgucf = wantSgucf;
                    VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR vmaxrec = wantMaxrec;
                    VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR vwgmel = wantWgmel;
                    VkPhysicalDeviceProvokingVertexFeaturesEXT vprov = provf;
                    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT vdiv = divf;
                    VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT vord = wantOrdered;
                    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT vinterlock = wantInterlock;
                    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR vbary = wantBary;
                    VkPhysicalDeviceMeshShaderFeaturesEXT vmesh = wantMesh;
                    VkPhysicalDeviceAccelerationStructureFeaturesKHR vaccel = wantAccel;
                    VkPhysicalDeviceRayQueryFeaturesKHR vrayq = wantRayq;
                    VkPhysicalDeviceFragmentShadingRateFeaturesKHR vfsr = wantFsr;
                    VkPhysicalDeviceCustomBorderColorFeaturesEXT vcbc = wantCbc;
                    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT vbcs = wantBcs;
                    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT vatfloat = wantAtFloat;
                    VkPhysicalDeviceDepthClipEnableFeaturesEXT vdclip = wantDclip;
                    VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR vsgrot = wantSgRot;
                    VkPhysicalDeviceShaderQuadControlFeaturesKHR vquadc = wantQuadC;
                    VkPhysicalDeviceDynamicRenderingLocalReadFeatures vdynLocalRead = wantDynLocalRead;
                    VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT vdynUnused = wantDynUnused;
                    VkPhysicalDeviceHostImageCopyFeaturesEXT vhic = wantHic;
                    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT vgpl = wantGpl;
                    VkPhysicalDeviceDescriptorBufferFeaturesEXT vdescbuf = wantDescBuf;
                    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT veds3 = wantEds3;
                    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT veds2 = eds2f;
                    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT veds = edsf;
                    if (anyRob2) { vrob2.pNext = vidChain; vidChain = &vrob2; }
                    if (!core14 && vmaintenance5.maintenance5) { vmaintenance5.pNext = vidChain; vidChain = &vmaintenance5; }
                    if (anyFma) { vfma.pNext = vidChain; vidChain = &vfma; }
                    if (vsgucf.shaderSubgroupUniformControlFlow) { vsgucf.pNext = vidChain; vidChain = &vsgucf; }
                    if (vmaxrec.shaderMaximalReconvergence) { vmaxrec.pNext = vidChain; vidChain = &vmaxrec; }
                    if (vwgmel.workgroupMemoryExplicitLayout) { vwgmel.pNext = vidChain; vidChain = &vwgmel; }
                    if (vprov.provokingVertexLast) { vprov.pNext = vidChain; vidChain = &vprov; }
                    if (!core14 && vdiv.vertexAttributeInstanceRateDivisor) { vdiv.pNext = vidChain; vidChain = &vdiv; }
                    if (vord.rasterizationOrderColorAttachmentAccess) { vord.pNext = vidChain; vidChain = &vord; }
                    if (vinterlock.fragmentShaderPixelInterlock || vinterlock.fragmentShaderSampleInterlock) { vinterlock.pNext = vidChain; vidChain = &vinterlock; }
                    if (vbary.fragmentShaderBarycentric) { vbary.pNext = vidChain; vidChain = &vbary; }
                    if (vmesh.meshShader) { vmesh.pNext = vidChain; vidChain = &vmesh; }
                    if (vaccel.accelerationStructure) { vaccel.pNext = vidChain; vidChain = &vaccel; }
                    if (vrayq.rayQuery) { vrayq.pNext = vidChain; vidChain = &vrayq; }
                    if (vfsr.pipelineFragmentShadingRate || vfsr.attachmentFragmentShadingRate) { vfsr.pNext = vidChain; vidChain = &vfsr; }
                    if (vcbc.customBorderColors) { vcbc.pNext = vidChain; vidChain = &vcbc; }
                    if (vbcs.borderColorSwizzle) { vbcs.pNext = vidChain; vidChain = &vbcs; }
                    if (vk->atomicFloat) { vatfloat.pNext = vidChain; vidChain = &vatfloat; }
                    if (vdclip.depthClipEnable) { vdclip.pNext = vidChain; vidChain = &vdclip; }
                    if (!core14 && vsgrot.shaderSubgroupRotate) { vsgrot.pNext = vidChain; vidChain = &vsgrot; }
                    if (vquadc.shaderQuadControl) { vquadc.pNext = vidChain; vidChain = &vquadc; }
                    if (!core14 && vdynLocalRead.dynamicRenderingLocalRead) { vdynLocalRead.pNext = vidChain; vidChain = &vdynLocalRead; }
                    if (vdynUnused.dynamicRenderingUnusedAttachments) { vdynUnused.pNext = vidChain; vidChain = &vdynUnused; }
                    if (!core14 && vhic.hostImageCopy) { vhic.pNext = vidChain; vidChain = &vhic; }
                    if (vgpl.graphicsPipelineLibrary) { vgpl.pNext = vidChain; vidChain = &vgpl; }
                    if (vdescbuf.descriptorBuffer) { vdescbuf.pNext = vidChain; vidChain = &vdescbuf; }
                    if (anyEds3) { veds3.pNext = vidChain; vidChain = &veds3; }
                    if ((!core13 && veds2.extendedDynamicState2) || wantEds2PatchCp) { veds2.pNext = vidChain; vidChain = &veds2; }
                    if (!core13 && veds.extendedDynamicState) { veds.pNext = vidChain; vidChain = &veds; }

                    const unsigned maxVidExts = (unsigned)(sizeof(vk->videoDevExts) / sizeof(vk->videoDevExts[0]));
                    unsigned vExtCnt = 0;
                    for (unsigned i = 0; i < enabledExtensionCount && vExtCnt < maxVidExts; i++)
                        vk->videoDevExts[vExtCnt++] = enabledExtensions[i];
                    if (vExtCnt < maxVidExts)
                        vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_QUEUE_EXTENSION_NAME;
                    if (vm1Sup && vk->videoMaint1.videoMaintenance1 && vExtCnt < maxVidExts)
                        vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME;
                    if (vidDecFam >= 0) {
                        if (vExtCnt < maxVidExts)
                            vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME;
                        if ((vidOps & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) && vExtCnt < maxVidExts)
                            vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME;
                        if ((vidOps & VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) && vExtCnt < maxVidExts)
                            vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME;
                        if ((vidOps & VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) && vExtCnt < maxVidExts)
                            vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME;
                        if ((vidOps & VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) && vExtCnt < maxVidExts)
                            vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME;
                    }
                    if (vidEncFam >= 0) {
                        if (vExtCnt < maxVidExts)
                            vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME;
                        if ((vidOps & VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) && vExtCnt < maxVidExts)
                            vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME;
                        if ((vidOps & VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) && vExtCnt < maxVidExts)
                            vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME;
                        if ((vidOps & VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) && vExtCnt < maxVidExts)
                            vk->videoDevExts[vExtCnt++] = VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME;
                    }

                    VkDeviceQueueCreateInfo qcis[4];
                    unsigned nQcis = 0;
                    qcis[nQcis++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                        .queueFamilyIndex = vk->family, .queueCount = 1, .pQueuePriorities = &prio};
                    if (vidTxFam != (int)vk->family) {
                        qcis[nQcis++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                            .queueFamilyIndex = (uint32_t)vidTxFam, .queueCount = 1, .pQueuePriorities = &prio};
                    }
                    if (vidDecFam >= 0 && vidDecFam != (int)vk->family && vidDecFam != vidTxFam) {
                        qcis[nQcis++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                            .queueFamilyIndex = (uint32_t)vidDecFam, .queueCount = 1, .pQueuePriorities = &prio};
                    }
                    if (vidEncFam >= 0 && vidEncFam != (int)vk->family && vidEncFam != vidTxFam && vidEncFam != vidDecFam) {
                        qcis[nQcis++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                            .queueFamilyIndex = (uint32_t)vidEncFam, .queueCount = 1, .pQueuePriorities = &prio};
                    }

                    VkDeviceCreateInfo vdci = {
                        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                        .pNext = vidChain,
                        .queueCreateInfoCount = nQcis,
                        .pQueueCreateInfos = qcis,
                        .enabledExtensionCount = vExtCnt,
                        .ppEnabledExtensionNames = vk->videoDevExts,
                        .pEnabledFeatures = &want,
                    };
                    VkResult vr = vk->CreateDevice(vk->pd, &vdci, NULL, &vk->dev);
                    if (vr == VK_SUCCESS) {
                        vk->videoEnabled = 1;
                        vk->videoTxFamily = vidTxFam;
                        vk->videoDecodeFamily = vidDecFam;
                        vk->videoEncodeFamily = vidEncFam;
                        vk->videoCodecOps = vidOps;
                        vk->videoDevExtCount = vExtCnt;
                        vk->eds = core13 ? 1 : (veds.extendedDynamicState ? 1 : 0);
                        vk->eds2 = core13 ? 1 : (veds2.extendedDynamicState2 ? 1 : 0);
                        vk->eds2PatchControlPoints = wantEds2PatchCp ? 1 : 0;
                        vk->eds3 = anyEds3 ? 1 : 0;
                        vk->hostimport = hostImportSupported ? 1 : 0;
                        r = VK_SUCCESS;
                    }
                }
            }
        }
    }
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .pEnabledFeatures = &want,
        .pNext = featureChain,
        .enabledExtensionCount = enabledExtensionCount, .ppEnabledExtensionNames = enabledExtensions};
    if (!vk->videoEnabled) {
        r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
        vk->eds = r == VK_SUCCESS && (core13 || edsf.extendedDynamicState);
        vk->eds2 = r == VK_SUCCESS && (core13 || eds2f.extendedDynamicState2);
        vk->eds2PatchControlPoints = r == VK_SUCCESS && wantEds2PatchCp;
        vk->eds3 = r == VK_SUCCESS && anyEds3;
    }
    if (r != VK_SUCCESS && (anyEds3 || wantEds2PatchCp || (!core13 && (edsSupported || eds2Supported)))) { // again without extended dynamic state extensions
        unsigned n = 0;
        for (unsigned i = 0; i < enabledExtensionCount; i++)
            if (enabledExtensions[i] != edsExtension && enabledExtensions[i] != eds2Extension && enabledExtensions[i] != eds3Extension)
                enabledExtensions[n++] = enabledExtensions[i];
        dci.enabledExtensionCount = n;
        dci.pNext = chainNoEds;
        r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
        vk->eds = r == VK_SUCCESS && core13;
        vk->eds2 = r == VK_SUCCESS && core13;
        vk->eds2PatchControlPoints = 0;
        vk->eds3 = 0;
    }
    vk->hostimport = r == VK_SUCCESS && hostImportSupported;
    if (r != VK_SUCCESS && hostImportSupported) {    // without the host-import extension everything is copied as before
        unsigned n = 0;
        for (unsigned i = 0; i < dci.enabledExtensionCount; i++)
            if (enabledExtensions[i] != importExtension) enabledExtensions[n++] = enabledExtensions[i];
        dci.enabledExtensionCount = n;
        r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
        vk->hostimport = 0;
    }
    if (r != VK_SUCCESS) {
        dci.enabledExtensionCount = 0;
        dci.pNext = NULL;
        vk->eds = 0; vk->eds2 = 0; vk->eds2PatchControlPoints = 0; vk->eds3 = 0;
        vk->dynamicRendering = 0; vk->dynamicRenderingLocalRead = 0; vk->dynamicRenderingUnusedAttachments = 0; vk->sync2 = 0;
        vk->hostImageCopy = 0; vk->gpl = 0; vk->descriptorBuffer = 0;
        vk->hostimport = 0; vk->vertexDivisor = 0; vk->vertexZeroDivisor = 0;
        vk->orderedFetch = 0;
        vk->descriptorIndexing = 0; vk->updateUnusedWhilePending = 0;
        vk->pixelInterlock = 0; vk->barycentric = 0; vk->meshShader = 0; vk->taskShader = 0;
        vk->accelerationStructure = 0; vk->rayQuery = 0; vk->shadingRate = 0;
        vk->sampleLocations = 0; vk->stencilExport = 0; vk->atomicFloat = 0;
        vk->depthClipEnable = 0; vk->customBorderColor = 0; vk->subgroupExt = 0;
        vk->provokingVertexLast = 0; vk->samplerFilterMinmax = 0; vk->shaderFloat16 = 0;
        vk->storage16Bit = 0; vk->robustBufferAccess2 = 0; vk->subgroupSizeControl = 0; vk->computeFullSubgroups = 0;
        r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
    }
    if (r != VK_SUCCESS) { seterr(err, errlen, "vkCreateDevice", r); goto fail; }
    const int devHasFeatureChain = vk->videoEnabled || dci.pNext != NULL;
    vk->bufferDeviceAddress = vk->videoEnabled ? vk->videoFeatures12.bufferDeviceAddress :
        (dci.pNext && want12.bufferDeviceAddress);
    if (devHasFeatureChain && (core14 ? want14.maintenance5 : maintenance5.maintenance5)) {
        vk->CmdBindIndexBuffer2KHR = (PFN_vkCmdBindIndexBuffer2KHR)vk->GetDeviceProcAddr(vk->dev, "vkCmdBindIndexBuffer2");
        if (!vk->CmdBindIndexBuffer2KHR)
            vk->CmdBindIndexBuffer2KHR = (PFN_vkCmdBindIndexBuffer2KHR)vk->GetDeviceProcAddr(vk->dev, "vkCmdBindIndexBuffer2KHR");
    }
    if (calTsKhrSupported)
        vk->GetCalibratedTimestamps = (PFN_vkGetCalibratedTimestampsKHR)vk->GetDeviceProcAddr(vk->dev, "vkGetCalibratedTimestampsKHR");
    else if (calTsExtSupported)
        vk->GetCalibratedTimestamps = (PFN_vkGetCalibratedTimestampsKHR)vk->GetDeviceProcAddr(vk->dev, "vkGetCalibratedTimestampsEXT");
#define X(n) vk->n = (PFN_vk##n)vk->GetDeviceProcAddr(vk->dev, "vk" #n);
    DFUNCS(X)
#undef X
    if (!vk->CreateRenderPass2) vk->CreateRenderPass2 = (PFN_vkCreateRenderPass2)vk->GetDeviceProcAddr(vk->dev, "vkCreateRenderPass2KHR");
    if (!vk->CmdBeginRenderPass2) vk->CmdBeginRenderPass2 = (PFN_vkCmdBeginRenderPass2)vk->GetDeviceProcAddr(vk->dev, "vkCmdBeginRenderPass2KHR");
    if (!vk->CmdEndRenderPass2) vk->CmdEndRenderPass2 = (PFN_vkCmdEndRenderPass2)vk->GetDeviceProcAddr(vk->dev, "vkCmdEndRenderPass2KHR");
    if (!vk->CreateRenderPass2 || !vk->CmdBeginRenderPass2 || !vk->CmdEndRenderPass2) vk->depthStencilResolve = 0;
    if (hostImportSupported)
        vk->GetMemoryHostPointerPropertiesEXT = (PFN_vkGetMemoryHostPointerPropertiesEXT)vk->GetDeviceProcAddr(vk->dev, "vkGetMemoryHostPointerPropertiesEXT");
    if (vk->eds) {
        vk->CmdBindVertexBuffers2EXT = (PFN_vkCmdBindVertexBuffers2EXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdBindVertexBuffers2EXT");
        if (!vk->CmdBindVertexBuffers2EXT) vk->CmdBindVertexBuffers2EXT = (PFN_vkCmdBindVertexBuffers2EXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdBindVertexBuffers2");
        vk->CmdSetViewportWithCountEXT = (PFN_vkCmdSetViewportWithCountEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetViewportWithCountEXT");
        if (!vk->CmdSetViewportWithCountEXT) vk->CmdSetViewportWithCountEXT = (PFN_vkCmdSetViewportWithCountEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetViewportWithCount");
        vk->CmdSetScissorWithCountEXT = (PFN_vkCmdSetScissorWithCountEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetScissorWithCountEXT");
        if (!vk->CmdSetScissorWithCountEXT) vk->CmdSetScissorWithCountEXT = (PFN_vkCmdSetScissorWithCountEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetScissorWithCount");
        vk->CmdSetCullModeEXT = (PFN_vkCmdSetCullModeEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetCullModeEXT");
        if (!vk->CmdSetCullModeEXT) vk->CmdSetCullModeEXT = (PFN_vkCmdSetCullModeEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetCullMode");
        vk->CmdSetFrontFaceEXT = (PFN_vkCmdSetFrontFaceEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetFrontFaceEXT");
        if (!vk->CmdSetFrontFaceEXT) vk->CmdSetFrontFaceEXT = (PFN_vkCmdSetFrontFaceEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetFrontFace");
        vk->CmdSetPrimitiveTopologyEXT = (PFN_vkCmdSetPrimitiveTopologyEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetPrimitiveTopologyEXT");
        if (!vk->CmdSetPrimitiveTopologyEXT) vk->CmdSetPrimitiveTopologyEXT = (PFN_vkCmdSetPrimitiveTopologyEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetPrimitiveTopology");
        vk->CmdSetDepthTestEnableEXT = (PFN_vkCmdSetDepthTestEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDepthTestEnableEXT");
        if (!vk->CmdSetDepthTestEnableEXT) vk->CmdSetDepthTestEnableEXT = (PFN_vkCmdSetDepthTestEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDepthTestEnable");
        vk->CmdSetDepthWriteEnableEXT = (PFN_vkCmdSetDepthWriteEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDepthWriteEnableEXT");
        if (!vk->CmdSetDepthWriteEnableEXT) vk->CmdSetDepthWriteEnableEXT = (PFN_vkCmdSetDepthWriteEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDepthWriteEnable");
        vk->CmdSetDepthCompareOpEXT = (PFN_vkCmdSetDepthCompareOpEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDepthCompareOpEXT");
        if (!vk->CmdSetDepthCompareOpEXT) vk->CmdSetDepthCompareOpEXT = (PFN_vkCmdSetDepthCompareOpEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDepthCompareOp");
        vk->CmdSetDepthBoundsTestEnableEXT = (PFN_vkCmdSetDepthBoundsTestEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDepthBoundsTestEnableEXT");
        if (!vk->CmdSetDepthBoundsTestEnableEXT) vk->CmdSetDepthBoundsTestEnableEXT = (PFN_vkCmdSetDepthBoundsTestEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDepthBoundsTestEnable");
        vk->CmdSetStencilTestEnableEXT = (PFN_vkCmdSetStencilTestEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetStencilTestEnableEXT");
        if (!vk->CmdSetStencilTestEnableEXT) vk->CmdSetStencilTestEnableEXT = (PFN_vkCmdSetStencilTestEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetStencilTestEnable");
        vk->CmdSetStencilOpEXT = (PFN_vkCmdSetStencilOpEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetStencilOpEXT");
        if (!vk->CmdSetStencilOpEXT) vk->CmdSetStencilOpEXT = (PFN_vkCmdSetStencilOpEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetStencilOp");
    }
    if (vk->eds2) {
        vk->CmdSetPrimitiveRestartEnableEXT = (PFN_vkCmdSetPrimitiveRestartEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetPrimitiveRestartEnableEXT");
        if (!vk->CmdSetPrimitiveRestartEnableEXT) vk->CmdSetPrimitiveRestartEnableEXT = (PFN_vkCmdSetPrimitiveRestartEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetPrimitiveRestartEnable");
    }
    if (vk->eds2PatchControlPoints) {
        vk->CmdSetPatchControlPointsEXT = (PFN_vkCmdSetPatchControlPointsEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetPatchControlPointsEXT");
        if (!vk->CmdSetPatchControlPointsEXT) vk->eds2PatchControlPoints = 0;
    }
    if (vk->eds3) {
        if (wantEds3.extendedDynamicState3DepthClampEnable)
            vk->CmdSetDepthClampEnableEXT = (PFN_vkCmdSetDepthClampEnableEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDepthClampEnableEXT");
        if (wantEds3.extendedDynamicState3PolygonMode)
            vk->CmdSetPolygonModeEXT = (PFN_vkCmdSetPolygonModeEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetPolygonModeEXT");
        if (wantEds3.extendedDynamicState3ProvokingVertexMode)
            vk->CmdSetProvokingVertexModeEXT = (PFN_vkCmdSetProvokingVertexModeEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetProvokingVertexModeEXT");
    }
    if (devHasFeatureChain && allowDynRender && (core13 ? want13.dynamicRendering : wantDynRender.dynamicRendering)) {
        vk->CmdBeginRendering = (PFN_vkCmdBeginRendering)vk->GetDeviceProcAddr(vk->dev, "vkCmdBeginRendering");
        if (!vk->CmdBeginRendering) vk->CmdBeginRendering = (PFN_vkCmdBeginRendering)vk->GetDeviceProcAddr(vk->dev, "vkCmdBeginRenderingKHR");
        vk->CmdEndRendering = (PFN_vkCmdEndRendering)vk->GetDeviceProcAddr(vk->dev, "vkCmdEndRendering");
        if (!vk->CmdEndRendering) vk->CmdEndRendering = (PFN_vkCmdEndRendering)vk->GetDeviceProcAddr(vk->dev, "vkCmdEndRenderingKHR");
        vk->dynamicRendering = (vk->CmdBeginRendering && vk->CmdEndRendering) ? 1 : 0;
    }
    if (vk->dynamicRendering && (core14 ? want14.dynamicRenderingLocalRead : wantDynLocalRead.dynamicRenderingLocalRead)) {
        vk->CmdSetRenderingAttachmentLocations =
            (PFN_vkCmdSetRenderingAttachmentLocations)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetRenderingAttachmentLocations");
        if (!vk->CmdSetRenderingAttachmentLocations)
            vk->CmdSetRenderingAttachmentLocations =
                (PFN_vkCmdSetRenderingAttachmentLocations)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetRenderingAttachmentLocationsKHR");
        vk->CmdSetRenderingInputAttachmentIndices =
            (PFN_vkCmdSetRenderingInputAttachmentIndices)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetRenderingInputAttachmentIndices");
        if (!vk->CmdSetRenderingInputAttachmentIndices)
            vk->CmdSetRenderingInputAttachmentIndices =
                (PFN_vkCmdSetRenderingInputAttachmentIndices)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetRenderingInputAttachmentIndicesKHR");
        vk->dynamicRenderingLocalRead = (vk->CmdSetRenderingAttachmentLocations && vk->CmdSetRenderingInputAttachmentIndices) ? 1 : 0;
    }
    vk->dynamicRenderingUnusedAttachments = (vk->dynamicRendering && wantDynUnused.dynamicRenderingUnusedAttachments) ? 1 : 0;
    if (devHasFeatureChain && core13 && want13.synchronization2) {
        const char *noSync2 = getenv("RN_VK_NO_SYNC2");
        const int allowSync2 = !noSync2 || strcmp(noSync2, "1") != 0;
        if (allowSync2) {
            vk->CmdPipelineBarrier2 = (PFN_vkCmdPipelineBarrier2)vk->GetDeviceProcAddr(vk->dev, "vkCmdPipelineBarrier2");
            if (!vk->CmdPipelineBarrier2)
                vk->CmdPipelineBarrier2 = (PFN_vkCmdPipelineBarrier2)vk->GetDeviceProcAddr(vk->dev, "vkCmdPipelineBarrier2KHR");
            vk->sync2 = vk->CmdPipelineBarrier2 != NULL;
            vk->QueueSubmit2 = (PFN_vkQueueSubmit2)vk->GetDeviceProcAddr(vk->dev, "vkQueueSubmit2");
            if (!vk->QueueSubmit2)
                vk->QueueSubmit2 = (PFN_vkQueueSubmit2)vk->GetDeviceProcAddr(vk->dev, "vkQueueSubmit2KHR");
            vk->queueSubmit2 = (vk->sync2 && vk->QueueSubmit2 != NULL) ? 1 : 0;
        }
    }
    if (devHasFeatureChain && core12 && want12.timelineSemaphore) {
        vk->WaitSemaphores = (PFN_vkWaitSemaphores)vk->GetDeviceProcAddr(vk->dev, "vkWaitSemaphores");
        if (!vk->WaitSemaphores)
            vk->WaitSemaphores = (PFN_vkWaitSemaphores)vk->GetDeviceProcAddr(vk->dev, "vkWaitSemaphoresKHR");
        vk->SignalSemaphore = (PFN_vkSignalSemaphore)vk->GetDeviceProcAddr(vk->dev, "vkSignalSemaphore");
        if (!vk->SignalSemaphore)
            vk->SignalSemaphore = (PFN_vkSignalSemaphore)vk->GetDeviceProcAddr(vk->dev, "vkSignalSemaphoreKHR");
        vk->GetSemaphoreCounterValue = (PFN_vkGetSemaphoreCounterValue)vk->GetDeviceProcAddr(vk->dev, "vkGetSemaphoreCounterValue");
        if (!vk->GetSemaphoreCounterValue)
            vk->GetSemaphoreCounterValue = (PFN_vkGetSemaphoreCounterValue)vk->GetDeviceProcAddr(vk->dev, "vkGetSemaphoreCounterValueKHR");
        if (vk->CreateSemaphore && vk->DestroySemaphore && vk->WaitSemaphores && vk->GetSemaphoreCounterValue) {
            VkSemaphoreTypeCreateInfo stci = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                .initialValue = 0,
            };
            VkSemaphoreCreateInfo sci = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                .pNext = &stci,
            };
            if (vk->CreateSemaphore(vk->dev, &sci, NULL, &vk->submitTimeline) == VK_SUCCESS) {
                vk->timelineSemaphore = 1;
            } else {
                vk->submitTimeline = VK_NULL_HANDLE;
            }
        }
    }
    if (vk->meshShader) {
        vk->CmdDrawMeshTasksEXT = (PFN_vkCmdDrawMeshTasksEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdDrawMeshTasksEXT");
        vk->CmdDrawMeshTasksIndirectEXT = (PFN_vkCmdDrawMeshTasksIndirectEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdDrawMeshTasksIndirectEXT");
        if (!vk->CmdDrawMeshTasksEXT) { vk->meshShader = 0; vk->taskShader = 0; }
    }
    if (vk->accelerationStructure) {
        vk->GetAccelerationStructureBuildSizesKHR = (PFN_vkGetAccelerationStructureBuildSizesKHR)vk->GetDeviceProcAddr(vk->dev, "vkGetAccelerationStructureBuildSizesKHR");
        vk->CreateAccelerationStructureKHR = (PFN_vkCreateAccelerationStructureKHR)vk->GetDeviceProcAddr(vk->dev, "vkCreateAccelerationStructureKHR");
        vk->DestroyAccelerationStructureKHR = (PFN_vkDestroyAccelerationStructureKHR)vk->GetDeviceProcAddr(vk->dev, "vkDestroyAccelerationStructureKHR");
        vk->GetAccelerationStructureDeviceAddressKHR = (PFN_vkGetAccelerationStructureDeviceAddressKHR)vk->GetDeviceProcAddr(vk->dev, "vkGetAccelerationStructureDeviceAddressKHR");
        vk->CmdBuildAccelerationStructuresKHR = (PFN_vkCmdBuildAccelerationStructuresKHR)vk->GetDeviceProcAddr(vk->dev, "vkCmdBuildAccelerationStructuresKHR");
        vk->CmdCopyAccelerationStructureKHR = (PFN_vkCmdCopyAccelerationStructureKHR)vk->GetDeviceProcAddr(vk->dev, "vkCmdCopyAccelerationStructureKHR");
        vk->CmdWriteAccelerationStructuresPropertiesKHR = (PFN_vkCmdWriteAccelerationStructuresPropertiesKHR)vk->GetDeviceProcAddr(vk->dev, "vkCmdWriteAccelerationStructuresPropertiesKHR");
        if (!vk->GetAccelerationStructureBuildSizesKHR || !vk->CreateAccelerationStructureKHR ||
            !vk->DestroyAccelerationStructureKHR || !vk->GetAccelerationStructureDeviceAddressKHR ||
            !vk->CmdBuildAccelerationStructuresKHR) {
            vk->accelerationStructure = 0;
            vk->rayQuery = 0;
        }
    }
    if (vk->shadingRate) {
        vk->CmdSetFragmentShadingRateKHR = (PFN_vkCmdSetFragmentShadingRateKHR)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetFragmentShadingRateKHR");
        if (!vk->CmdSetFragmentShadingRateKHR) {
            vk->shadingRate = 0;
            vk->pipelineShadingRate = 0;
            vk->attachmentShadingRate = 0;
        }
    }
    if (vk->sampleLocations) {
        vk->CmdSetSampleLocationsEXT = (PFN_vkCmdSetSampleLocationsEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetSampleLocationsEXT");
        if (!vk->CmdSetSampleLocationsEXT) vk->sampleLocations = 0;
    }
    if (devHasFeatureChain && (core14 ? want14.pushDescriptor : (pushDescSupported && (vk->videoEnabled || dci.enabledExtensionCount > 0)))) {
        vk->CmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)vk->GetDeviceProcAddr(vk->dev, "vkCmdPushDescriptorSet");
        if (!vk->CmdPushDescriptorSetKHR)
            vk->CmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)vk->GetDeviceProcAddr(vk->dev, "vkCmdPushDescriptorSetKHR");
        vk->pushDescriptor = vk->CmdPushDescriptorSetKHR != NULL && vk->maxPushDescriptors > 0;
    }
    if (devHasFeatureChain && (core14 ? want14.hostImageCopy : wantHic.hostImageCopy)) {
        vk->CopyMemoryToImage = (PFN_vkCopyMemoryToImage)vk->GetDeviceProcAddr(vk->dev, "vkCopyMemoryToImage");
        if (!vk->CopyMemoryToImage)
            vk->CopyMemoryToImage = (PFN_vkCopyMemoryToImage)vk->GetDeviceProcAddr(vk->dev, "vkCopyMemoryToImageEXT");
        vk->CopyImageToMemory = (PFN_vkCopyImageToMemory)vk->GetDeviceProcAddr(vk->dev, "vkCopyImageToMemory");
        if (!vk->CopyImageToMemory)
            vk->CopyImageToMemory = (PFN_vkCopyImageToMemory)vk->GetDeviceProcAddr(vk->dev, "vkCopyImageToMemoryEXT");
        vk->TransitionImageLayout = (PFN_vkTransitionImageLayout)vk->GetDeviceProcAddr(vk->dev, "vkTransitionImageLayout");
        if (!vk->TransitionImageLayout)
            vk->TransitionImageLayout = (PFN_vkTransitionImageLayout)vk->GetDeviceProcAddr(vk->dev, "vkTransitionImageLayoutEXT");
        vk->hostImageCopy = (vk->CopyMemoryToImage && vk->CopyImageToMemory && vk->TransitionImageLayout) ? 1 : 0;
    }
    if (devHasFeatureChain && wantGpl.graphicsPipelineLibrary && vk->dynamicRendering) {
        vk->gpl = 1;
    }
    if (devHasFeatureChain && wantDescBuf.descriptorBuffer && vk->bufferDeviceAddress) {
        vk->GetDescriptorSetLayoutSizeEXT = (PFN_vkGetDescriptorSetLayoutSizeEXT)vk->GetDeviceProcAddr(vk->dev, "vkGetDescriptorSetLayoutSizeEXT");
        vk->GetDescriptorSetLayoutBindingOffsetEXT = (PFN_vkGetDescriptorSetLayoutBindingOffsetEXT)vk->GetDeviceProcAddr(vk->dev, "vkGetDescriptorSetLayoutBindingOffsetEXT");
        vk->GetDescriptorEXT = (PFN_vkGetDescriptorEXT)vk->GetDeviceProcAddr(vk->dev, "vkGetDescriptorEXT");
        vk->CmdBindDescriptorBuffersEXT = (PFN_vkCmdBindDescriptorBuffersEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdBindDescriptorBuffersEXT");
        vk->CmdSetDescriptorBufferOffsetsEXT = (PFN_vkCmdSetDescriptorBufferOffsetsEXT)vk->GetDeviceProcAddr(vk->dev, "vkCmdSetDescriptorBufferOffsetsEXT");
        vk->descriptorBuffer = (vk->GetDescriptorSetLayoutSizeEXT && vk->GetDescriptorSetLayoutBindingOffsetEXT &&
            vk->GetDescriptorEXT && vk->CmdBindDescriptorBuffersEXT && vk->CmdSetDescriptorBufferOffsetsEXT) ? 1 : 0;
    }
    {
        const char *noDynState = getenv("RN_VK_NO_DYNAMIC_STATE");
        const int allowDynState = !noDynState || strcmp(noDynState, "1") != 0;
        vk->dynamicRenderState = allowDynState && vk->eds &&
            vk->CmdSetCullModeEXT && vk->CmdSetFrontFaceEXT && vk->CmdSetPrimitiveTopologyEXT &&
            vk->CmdSetDepthTestEnableEXT && vk->CmdSetDepthWriteEnableEXT && vk->CmdSetDepthCompareOpEXT &&
            vk->CmdSetStencilTestEnableEXT && vk->CmdSetStencilOpEXT &&
            vk->CmdSetStencilCompareMask && vk->CmdSetStencilWriteMask;
        vk->dynamicPrimRestart = vk->dynamicRenderState && vk->eds2 && vk->CmdSetPrimitiveRestartEnableEXT != NULL;
        vk->dynamicDepthClamp = vk->dynamicRenderState && vk->eds3 && vk->depthClamp && vk->CmdSetDepthClampEnableEXT != NULL;
        vk->dynamicPolygonMode = vk->dynamicRenderState && vk->eds3 && vk->fillModeNonSolid && vk->CmdSetPolygonModeEXT != NULL;
        vk->dynamicProvokingVertex = vk->dynamicRenderState && vk->eds3 && vk->provokingVertexLast && vk->CmdSetProvokingVertexModeEXT != NULL;
        vk->dynamicPatchControlPoints = vk->dynamicRenderState && vk->eds2PatchControlPoints && vk->CmdSetPatchControlPointsEXT != NULL;
    }
    vk->GetDeviceQueue(vk->dev, vk->family, 0, &vk->queue);
#ifdef __APPLE__
    {
        dispatch_queue_attr_t reclaimAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        vk->reclaimQueue = dispatch_queue_create("org.rednavi.vk.reclaim", reclaimAttr);
        if (vk->reclaimQueue) {
            vk->reclaimTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, vk->reclaimQueue);
            if (vk->reclaimTimer) {
                dispatch_source_set_timer(vk->reclaimTimer,
                    dispatch_time(DISPATCH_TIME_NOW, (int64_t)RN_VK_IDLE_RECLAIM_PERIOD_NS),
                    RN_VK_IDLE_RECLAIM_PERIOD_NS, 2ULL * NSEC_PER_SEC);
                dispatch_source_set_event_handler(vk->reclaimTimer, ^{
                    if (vk->closing || vk->deviceFailed || vk->quarantined) return;
                    rn_in_reclaim_queue = 1;
                    const rn_vk_vram_pressure_fn pfn = atomic_load_explicit(&vram_pressure_fn, memory_order_acquire);
                    const int pressure = pfn ? pfn() : RN_VRAM_PRESSURE_NORMAL;
                    const uint64_t now = rn_profile_now();
                    if (pressure >= RN_VRAM_PRESSURE_CRITICAL) {
                        rn_vk_reclaim_idle(vk, now, 0, 0, 0, 2);
                        (void)reclaim_drain(vk);
                    } else if (pressure == RN_VRAM_PRESSURE_WARN) {
                        rn_vk_reclaim_idle(vk, now,
                            RN_VK_PRESSURE_WARN_IMAGE_TTL_NS, RN_VK_PRESSURE_WARN_HOST_TTL_NS,
                            RN_VK_PRESSURE_WARN_STAGE_TTL_NS, 1);
                    } else {
                        rn_vk_reclaim_idle(vk, now,
                            RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 0);
                    }
                    rn_in_reclaim_queue = 0;
                });
                dispatch_resume(vk->reclaimTimer);
            }
            vk->pressureSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL, vk->reclaimQueue);
            if (vk->pressureSource) {
                dispatch_source_set_event_handler(vk->pressureSource, ^{
                    if (vk->closing || vk->deviceFailed || vk->quarantined) return;
                    const unsigned long flags = dispatch_source_get_data(vk->pressureSource);
                    rn_in_reclaim_queue = 1;
                    if (flags & DISPATCH_MEMORYPRESSURE_CRITICAL) {
                        // Reclaim all non-authoritative caches, host bindings, staging pools,
                        // idle bounce buffer, backup shared-VRAM slots, and empty slabs.
                        rn_vk_reclaim_idle(vk, rn_profile_now(), 0, 0, 0, 2);
                        (void)reclaim_drain(vk);
                    } else if (flags & DISPATCH_MEMORYPRESSURE_WARN) {
                        rn_vk_reclaim_idle(vk, rn_profile_now(),
                            RN_VK_PRESSURE_WARN_IMAGE_TTL_NS, RN_VK_PRESSURE_WARN_HOST_TTL_NS,
                            RN_VK_PRESSURE_WARN_STAGE_TTL_NS, 1);
                    }
                    rn_in_reclaim_queue = 0;
                });
                dispatch_resume(vk->pressureSource);
            }
        }
    }
#endif
    const char *gpu_ts = getenv("RN_VK_GPU_TIMESTAMPS");
    vk->forceBatchTimestamps = gpu_ts && !strcmp(gpu_ts, "1");
    if ((vk->forceBatchTimestamps || rn_profile_start()) && vk->timestampValidBits &&
        vk->CreateQueryPool && vk->CmdResetQueryPool && vk->CmdWriteTimestamp && vk->GetQueryPoolResults) {
        const char *batch_profile = getenv("RN_PROFILE_GPU_BATCH");
        vk->profileRenderBatch = batch_profile && !strcmp(batch_profile, "1");
        VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 4u};
        VkResult result = vk->CreateQueryPool(vk->dev, &info, NULL, &vk->readbackQueries);
        if (result != VK_SUCCESS) {
            vk->readbackQueries = VK_NULL_HANDLE;
            rn_profile_emit("gpu_timer", "unavailable", 0, 0, result, -1);
        }
    }
    VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk->family};
    r = vk->CreateCommandPool(vk->dev, &cpci, NULL, &vk->pool);
    if (r != VK_SUCCESS) { seterr(err, errlen, "vkCreateCommandPool", r); goto fail; }
    if (!getenv("RN_VK_DISABLE_PIPELINE_CACHE")) pipecache_load(vk);
    if (vkOut) {
        rn_vk *expected = NULL;
        (void)__atomic_compare_exchange_n(&g_readback_vk, &expected, vk, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        *vkOut = vk;
    }
    return 0;
probe_or_inst_fail:
    if (vk->inst && vk->DestroyInstance) vk->DestroyInstance(vk->inst, NULL);
    if (vk->lib && vk->libOwned) dlclose(vk->lib);
    free(vk);
    return -1;
fail:
    rn_vk_close(vk);
    return -1;
}

rn_vk *rn_vk_open(const char *dir, char *err, size_t errlen) {
    rn_vk *vk = NULL;
    if (rn_vk_init_internal(dir, NULL, &vk, err, errlen) != 0) return NULL;
    return vk;
}

int rn_vk_probe(const char *dir, rn_vk_probe_info *out, char *err, size_t errlen) {
    if (!out) return -1;
    return rn_vk_init_internal(dir, out, NULL, err, errlen);
}

int rn_vk_probe_supports_sample_count(const rn_vk_probe_info *info, uint32_t samples) {
    return info && samples && !(samples & (samples - 1)) && (info->sample_counts & samples) != 0;
}

void rn_vk_close(rn_vk *vk) {
    flush_trace_sink();
    if (!vk) return;
    // An unconfirmed submission owns storage through process teardown.
    pthread_mutex_lock(&vk->renderPoolLock);
    const unsigned activeSlots = vk->frameSlots;
    pthread_mutex_unlock(&vk->renderPoolLock);
    if (atomic_load_explicit(&vk->quarantined, memory_order_acquire) || activeSlots) return;
    {
        rn_vk *expected = vk;
        (void)__atomic_compare_exchange_n(&g_readback_vk, &expected, NULL, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&vk->closing, 1, __ATOMIC_RELEASE);
#ifdef __APPLE__
    if (vk->reclaimTimer) {
        dispatch_source_cancel(vk->reclaimTimer);
        dispatch_release(vk->reclaimTimer);
        vk->reclaimTimer = NULL;
    }
    if (vk->pressureSource) {
        dispatch_source_cancel(vk->pressureSource);
        dispatch_release(vk->pressureSource);
        vk->pressureSource = NULL;
    }
    if (vk->reclaimQueue) {
        dispatch_sync(vk->reclaimQueue, ^{});
        dispatch_release(vk->reclaimQueue);
        vk->reclaimQueue = NULL;
    }
#endif
    drain_retired(vk);
    image_cache_purge(vk);
    fb_cache_clear(vk);
    vk->syncCb = VK_NULL_HANDLE;
    memset(vk->frameCbs, 0, sizeof(vk->frameCbs));
    for (unsigned i = 0; i < RN_VK_FRAME_SLOTS; i++)
        if (vk->framePools[i]) vk->DestroyCommandPool(vk->dev, vk->framePools[i], NULL);
    for (unsigned i = 0; i < sizeof(vk->scanout) / sizeof(vk->scanout[0]); i++) {
        if (vk->scanout[i].blitImg) vk->DestroyImage(vk->dev, vk->scanout[i].blitImg, NULL);
        if (vk->scanout[i].blitMem) vk->FreeMemory(vk->dev, vk->scanout[i].blitMem, NULL);
        if (vk->scanout[i].buffer) vk->DestroyBuffer(vk->dev, vk->scanout[i].buffer, NULL);
        if (vk->scanout[i].memory) vk->FreeMemory(vk->dev, vk->scanout[i].memory, NULL);
    }
    if (vk->bounce) vk->DestroyBuffer(vk->dev, vk->bounce, NULL);
    if (vk->bounceMemory) vk->FreeMemory(vk->dev, vk->bounceMemory, NULL);
    indirect_dispatch_destroy(vk);
    rn_vk_buffer *zeroFill = atomic_exchange_explicit(&vk->zeroFill, NULL, memory_order_acq_rel);
    if (zeroFill) rn_vk_buffer_destroy(vk, zeroFill);
    if (vk->exportPitchPool) vk->DestroyDescriptorPool(vk->dev, vk->exportPitchPool, NULL);
    rn_vk_compute_destroy(vk, vk->exportPitcher);
    rn_vk_compute_destroy(vk, vk->visibilityReducer);
    for (unsigned i = 0; i < RN_VK_UPLOAD_CACHE_COUNT; i++) {
        rn_vk_buffer_destroy(vk, vk->uploadCache[i]);
        vk->uploadCache[i] = NULL;
    }
    for (unsigned i = 0; i < vk->uploadArenaPoolCount; i++) {
        rn_vk_buffer_destroy(vk, vk->uploadArenaPool[i]);
        vk->uploadArenaPool[i] = NULL;
    }
    vk->uploadArenaPoolCount = 0;
    batch_pool_clear(vk);
    for (unsigned i = 0; i < 8; i++) {
        if (vk->clrScratch[i]) {
            image_destroy_now(vk, vk->clrScratch[i]);
            vk->clrScratch[i] = NULL;
        }
    }
    buf_cache_purge(vk);
    big_buf_cache_purge(vk);
    slab_purge_empty(vk, 0, 0);
    drain_retired(vk);
    stage_pool_purge(vk);
    img_mem_pool_purge(vk);
    for (unsigned i = 0; i < RN_VK_RENDER_BATCH_LIMIT; i++)
        for (unsigned j = 0; j < RN_VK_RENDER_POOL_DEPTH; j++)
            if (vk->renderPoolCache[i][j].handle)
                vk->DestroyDescriptorPool(vk->dev, vk->renderPoolCache[i][j].handle, NULL);
    for (unsigned i = 0; i < vk->computeBatchPoolCacheCount; i++)
        if (vk->computeBatchPoolCache[i].handle)
            vk->DestroyDescriptorPool(vk->dev, vk->computeBatchPoolCache[i].handle, NULL);
    vk->computeBatchPoolCacheCount = 0;
    for (unsigned i = 0; i < vk->fenceCacheCount; i++)
        if (vk->fenceCache[i]) vk->DestroyFence(vk->dev, vk->fenceCache[i], NULL);
    vk->fenceCacheCount = 0;
    if (vk->submitTimeline && vk->DestroySemaphore) {
        vk->DestroySemaphore(vk->dev, vk->submitTimeline, NULL);
        vk->submitTimeline = VK_NULL_HANDLE;
    }
    sampler_cache_clear(vk);
    rn_vk_gpl_cleanup(vk);
    rn_vk_descbuf_cleanup(vk);
    rn_vk_bindless_destroy(vk);
    pipecache_close(vk);
    if (vk->dev && vk->pcache) vk->DestroyPipelineCache(vk->dev, vk->pcache, NULL);
    if (vk->dev && vk->pool) vk->DestroyCommandPool(vk->dev, vk->pool, NULL);
    if (vk->readbackQueries) vk->DestroyQueryPool(vk->dev, vk->readbackQueries, NULL);
    if (vk->occlusionQueries) vk->DestroyQueryPool(vk->dev, vk->occlusionQueries, NULL);
    if (vk->sampleQuery) vk->DestroyQueryPool(vk->dev, vk->sampleQuery, NULL);

    if (vk->dev) vk->DestroyDevice(vk->dev, NULL);
    if (vk->inst) vk->DestroyInstance(vk->inst, NULL);
    if (vk->lib && vk->libOwned) dlclose(vk->lib);
    free(vk->passLayouts);
    free(vk->passAllocSets);
    free(vk->passSets);
    free(vk->passSlotAllocIdx);
    free(vk->passStageReused);
    free(vk->passPushOff);
    free(vk->passDbAddr);
    free(vk->passDbOff);
    free(vk->passDescCache);
    free(vk->passIn);
    free(vk->passOut);
    free(vk->passWrites);
    free(vk->passBufInfo);
    free(vk->passImgInfo);
    free(vk->passTexelViews);
    if (vk->retireInit) pthread_mutex_destroy(&vk->retireLock);
    if (vk->slabInit) pthread_mutex_destroy(&vk->slabLock);
    pthread_mutex_destroy(&vk->renderPoolLock);
    pthread_mutex_destroy(&vk->submitLock);
    pthread_mutex_destroy(&vk->recordLock);
    free(vk);
}

static int reclaim_drain(rn_vk *vk) {
#ifdef __APPLE__
    if (vk && vk->reclaimQueue && !vk->closing && !rn_in_reclaim_queue) {
        dispatch_sync(vk->reclaimQueue, ^{});
        return 1;
    }
#else
    (void)vk;
#endif
    return 0;
}

static void descriptor_pool_destroy_async(rn_vk *vk, VkDescriptorPool handle) {
    if (!handle || !vk || vk->quarantined) return;
#ifdef __APPLE__
    if (vk->reclaimQueue && !vk->closing && !vk->deviceFailed && !rn_in_reclaim_queue) {
        dispatch_async(vk->reclaimQueue, ^{
            rn_in_reclaim_queue = 1;
            if (!vk->quarantined) vk->DestroyDescriptorPool(vk->dev, handle, NULL);
            rn_in_reclaim_queue = 0;
        });
        return;
    }
#endif
    vk->DestroyDescriptorPool(vk->dev, handle, NULL);
}

static uint32_t descriptor_capacity(uint32_t needed) {
    if (!needed) return 0;
    uint32_t capacity = 32;
    while (capacity < needed && capacity <= UINT32_MAX / 2) capacity *= 2;
    return capacity < needed ? needed : capacity;
}

// Descriptor pools allocate and map GPU memory through IOKit on this backend.
// Reuse idle pools across RN_VK_FRAME_SLOTS concurrent frames instead of creating/destroying mappings per pass.
static int render_pool_acquire_ex(rn_vk *vk, unsigned slot, uint32_t sets, const uint32_t counts[RN_VK_DESC_TYPE_COUNT], rn_descriptor_pool *out) {
    ensure_vk_env();
    const int cache = !vk_disable_descriptor_cache;
    memset(out, 0, sizeof(*out));
    if (cache && slot < RN_VK_RENDER_BATCH_LIMIT) {
        pthread_mutex_lock(&vk->renderPoolLock);
        int fitIdx = -1, anyIdx = -1, lastIdx = -1;
        for (int j = 0; j < (int)RN_VK_RENDER_POOL_DEPTH; j++) {
            const rn_descriptor_pool *p = &vk->renderPoolCache[slot][j];
            if (!p->handle) continue;
            lastIdx = j;
            if (anyIdx < 0) anyIdx = j;
            if (fitIdx < 0 && p->sets >= sets) {
                int fits = 1;
                for (unsigned k = 0; k < RN_VK_DESC_TYPE_COUNT; k++) fits &= p->counts[k] >= counts[k];
                if (fits) fitIdx = j;
            }
        }
        const int pick = fitIdx >= 0 ? fitIdx : anyIdx;
        if (pick >= 0) {
            *out = vk->renderPoolCache[slot][pick];
            if (pick != lastIdx) vk->renderPoolCache[slot][pick] = vk->renderPoolCache[slot][lastIdx];
            vk->renderPoolCache[slot][lastIdx] = (rn_descriptor_pool){0};
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        if (fitIdx >= 0) return 1;
    }
    const rn_descriptor_pool previous = *out;
    descriptor_pool_destroy_async(vk, out->handle);
    memset(out, 0, sizeof(*out));
    out->sets = descriptor_capacity(sets);
    if (out->sets < previous.sets) out->sets = previous.sets;
    static const VkDescriptorType types[RN_VK_DESC_TYPE_COUNT] = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
        VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR
    };
    VkDescriptorPoolSize sizes[RN_VK_DESC_TYPE_COUNT];
    uint32_t n = 0;
    for (unsigned i = 0; i < RN_VK_DESC_TYPE_COUNT; i++) {
        out->counts[i] = descriptor_capacity(counts[i]);
        if (out->counts[i] < previous.counts[i]) out->counts[i] = previous.counts[i];
        if (out->counts[i]) sizes[n++] = (VkDescriptorPoolSize){types[i], out->counts[i]};
    }
    VkDescriptorPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = out->sets, .poolSizeCount = n, .pPoolSizes = n ? sizes : NULL};
    return vk->CreateDescriptorPool(vk->dev, &info, NULL, &out->handle) == VK_SUCCESS;
}

__attribute__((unused)) static inline int render_pool_acquire(rn_vk *vk, unsigned slot, uint32_t sets, const uint32_t counts[8], rn_descriptor_pool *out) {
    uint32_t full[RN_VK_DESC_TYPE_COUNT] = {0};
    memcpy(full, counts, 8 * sizeof(uint32_t));
    return render_pool_acquire_ex(vk, slot, sets, full, out);
}

static int compute_batch_pool_acquire(rn_vk *vk, const uint32_t minCounts[RN_VK_DESC_TYPE_COUNT], rn_descriptor_pool *out) {
    ensure_vk_env();
    memset(out, 0, sizeof(*out));
    if (!vk_disable_descriptor_cache) {
        pthread_mutex_lock(&vk->renderPoolLock);
        for (int j = (int)vk->computeBatchPoolCacheCount - 1; j >= 0; j--) {
            const rn_descriptor_pool *p = &vk->computeBatchPoolCache[j];
            if (!p->handle || p->sets < 1) continue;
            int fits = 1;
            for (unsigned k = 0; k < RN_VK_DESC_TYPE_COUNT; k++) fits &= p->counts[k] >= minCounts[k];
            if (fits) {
                *out = *p;
                vk->computeBatchPoolCache[j] = vk->computeBatchPoolCache[--vk->computeBatchPoolCacheCount];
                vk->computeBatchPoolCache[vk->computeBatchPoolCacheCount] = (rn_descriptor_pool){0};
                pthread_mutex_unlock(&vk->renderPoolLock);
                return 1;
            }
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
    static const uint32_t chunkDefaults[RN_VK_DESC_TYPE_COUNT] = {512, 128, 128, 64, 0, 32, 32, 128, 512, 128, 0};
    static const VkDescriptorType types[RN_VK_DESC_TYPE_COUNT] = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
        VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR
    };
    out->sets = 256;
    VkDescriptorPoolSize sizes[RN_VK_DESC_TYPE_COUNT];
    uint32_t n = 0;
    for (unsigned i = 0; i < RN_VK_DESC_TYPE_COUNT; i++) {
        uint32_t need = minCounts[i] > chunkDefaults[i] ? descriptor_capacity(minCounts[i]) : chunkDefaults[i];
        out->counts[i] = need;
        if (need) sizes[n++] = (VkDescriptorPoolSize){types[i], need};
    }
    VkDescriptorPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = out->sets, .poolSizeCount = n, .pPoolSizes = n ? sizes : NULL};
    return vk->CreateDescriptorPool(vk->dev, &info, NULL, &out->handle) == VK_SUCCESS;
}

static void compute_batch_pool_release(rn_vk *vk, rn_descriptor_pool *pool, int completed) {
    if (!pool->handle) return;
    ensure_vk_env();
    if (completed && !vk_disable_descriptor_cache && !vk->closing && !vk->deviceFailed &&
        vk->ResetDescriptorPool(vk->dev, pool->handle, 0) == VK_SUCCESS) {
        pthread_mutex_lock(&vk->renderPoolLock);
        if (vk->computeBatchPoolCacheCount < RN_VK_COMPUTE_BATCH_POOL_CACHE) {
            vk->computeBatchPoolCache[vk->computeBatchPoolCacheCount++] = *pool;
            pool->handle = VK_NULL_HANDLE;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
    if (pool->handle) descriptor_pool_destroy_async(vk, pool->handle);
    pool->handle = VK_NULL_HANDLE;
}

static void render_pool_release(rn_vk *vk, unsigned slot, rn_descriptor_pool *pool, int completed) {
    if (!pool->handle) return;
    // Only a successful fence wait permits reset/reuse. A failed pass keeps the
    // old destruction path; it must never put a possibly live pool in the cache.
    ensure_vk_env();
    if (completed && !vk_disable_descriptor_cache && slot < RN_VK_RENDER_BATCH_LIMIT &&
        vk->ResetDescriptorPool(vk->dev, pool->handle, 0) == VK_SUCCESS) {
        pthread_mutex_lock(&vk->renderPoolLock);
        for (unsigned j = 0; j < RN_VK_RENDER_POOL_DEPTH; j++) {
            if (!vk->renderPoolCache[slot][j].handle) {
                vk->renderPoolCache[slot][j] = *pool;
                pool->handle = VK_NULL_HANDLE;
                break;
            }
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
    if (pool->handle) descriptor_pool_destroy_async(vk, pool->handle);
    pool->handle = VK_NULL_HANDLE;
}

// Reuse signaled fences via vkResetFences instead of creating/destroying a fence per submission.
static VkFence fence_acquire(rn_vk *vk) {
    VkFence fence = VK_NULL_HANDLE;
    pthread_mutex_lock(&vk->renderPoolLock);
    if (vk->fenceCacheCount) fence = vk->fenceCache[--vk->fenceCacheCount];
    pthread_mutex_unlock(&vk->renderPoolLock);
    if (fence) return fence;
    VkFenceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    return vk->CreateFence(vk->dev, &info, NULL, &fence) == VK_SUCCESS ? fence : VK_NULL_HANDLE;
}

static void fence_release(rn_vk *vk, VkFence fence, int reusable) {
    if (!fence) return;
    if (reusable && !vk->deviceFailed && vk->ResetFences(vk->dev, 1, &fence) == VK_SUCCESS) {
        pthread_mutex_lock(&vk->renderPoolLock);
        if (vk->fenceCacheCount < RN_VK_FENCE_CACHE_COUNT) {
            vk->fenceCache[vk->fenceCacheCount++] = fence;
            fence = VK_NULL_HANDLE;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
}

const char *rn_vk_device_name(const rn_vk *vk) { return vk->name; }
int rn_vk_is_navi33(const rn_vk *vk) { return vk && vk->isNavi33; }
void rn_vk_vulkan_handles(const rn_vk *vk, void **instance, void **physical_device, void **gipa) {
    if (instance) *instance = vk ? (void *)vk->inst : NULL;
    if (physical_device) *physical_device = vk ? (void *)vk->pd : NULL;
    if (gipa) *gipa = vk ? (void *)vk->gipa : NULL;
}
int rn_vk_get_video_device_info(const rn_vk *vk, rn_vk_video_device_info *out) {
    if (!vk || !out || !vk->videoEnabled || (vk->videoDecodeFamily < 0 && vk->videoEncodeFamily < 0)) return 0;
    memset(out, 0, sizeof(*out));
    out->instance = (void *)vk->inst;
    out->physical_device = (void *)vk->pd;
    out->device = (void *)vk->dev;
    out->gipa = (void *)vk->gipa;
    out->tx_queue_family = vk->videoTxFamily;
    out->decode_queue_family = vk->videoDecodeFamily;
    out->encode_queue_family = vk->videoEncodeFamily;
    out->video_codec_ops = vk->videoCodecOps;
    out->enabled_dev_extensions = vk->videoDevExts;
    out->enabled_dev_extension_count = vk->videoDevExtCount;
    out->device_features2 = &vk->videoFeatures2;
    out->bridge_caps = (void *)vk->bridgeCaps;
    out->bridge_shared_surface_v2 = (void *)vk->bridgeSharedSurfaceV2;
    out->bridge_read_only_host_import = (void *)vk->bridgeReadOnlyHostImport;
    return 1;
}
const char *rn_vk_last_error(const rn_vk *vk) { return vk ? vk->err : ""; }
int rn_vk_image_can_store(const rn_vk_image *image) { return image ? image->storage : 0; }

static VkBufferCreateInfo buffer_info(size_t bytes) {
    return (VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
            VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
}

static int memory_type(rn_vk *vk, uint32_t bits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & flags) == flags) return (int)i;
    return -1;
}

static int host_memory_type(rn_vk *vk, uint32_t bits);

// Prefer non-host-visible device-local VRAM (the large devPool) so private buffers, heaps,
// and images do not exhaust the small BAR0 CPU-visible aperture.
static int device_local_memory_type(rn_vk *vk, uint32_t bits) {
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = vk->mp.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
            !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            return (int)i;
    }
    const int anyLocal = memory_type(vk, bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    return anyLocal >= 0 ? anyLocal : host_memory_type(vk, bits);
}

static int host_memory_type(rn_vk *vk, uint32_t bits) {
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = vk->mp.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) &&
            (f & (want | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) ==
                (want | VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            return (int)i;
    }
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = vk->mp.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (f & (want | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) == want) return (int)i;
    }
    return memory_type(vk, bits, want);
}

static int image_cache_purge(rn_vk *vk);

static int set_buffer_address(rn_vk *vk, rn_vk_buffer *buffer);

static VkResult allocate_host_memory(rn_vk *vk, const char *kind, uint64_t size, uint32_t memoryTypeBits,
                                     uint32_t *outType, VkDeviceMemory *outMem) {
    const int mt = host_memory_type(vk, memoryTypeBits);
    if (mt < 0) return VK_ERROR_OUT_OF_HOST_MEMORY;
    const VkMemoryAllocateFlagsInfo flags = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = rn_vk_supports_buffer_address(vk) ? &flags : NULL,
        .allocationSize = size,
        .memoryTypeIndex = (uint32_t)mt,
    };
    VkResult r = allocate_memory(vk, kind, &mai, outMem);
    if (r != VK_SUCCESS && image_cache_purge(vk)) r = allocate_memory(vk, kind, &mai, outMem);
    if (r == VK_SUCCESS) *outType = (uint32_t)mt;
    return r;
}

static uint64_t align_up(uint64_t size, uint64_t alignment) {
    if (size > UINT64_MAX - (alignment - 1)) return UINT64_MAX;
    return (size + alignment - 1) & ~(alignment - 1);
}

static int slab_take_locked(rn_vk_slab *slab, uint64_t size, uint64_t align, rn_heap_region *region) {
    uint64_t cursor = 0;
    for (rn_heap_region **entry = &slab->first;; entry = &(*entry)->next) {
        const uint64_t start = align_up(cursor, align);
        const uint64_t limit = *entry ? (*entry)->offset : slab->size;
        if (start >= cursor && start <= limit && size <= limit - start) {
            *region = (rn_heap_region){*entry, start, size};
            *entry = region;
            slab->used += size;
            slab->refs++;
            return 1;
        }
        if (!*entry) break;
        cursor = (*entry)->offset + (*entry)->span;
    }
    return 0;
}

static uint64_t img_slab_size_for(uint64_t mrSize) {
    if (mrSize <= RN_VK_IMG_SLAB_SMALL_MAX) return RN_VK_IMG_SLAB_SMALL_BYTES;
    if (mrSize <= RN_VK_IMG_SLAB_MED_MAX) return RN_VK_IMG_SLAB_MED_BYTES;
    return RN_VK_IMG_SLAB_BYTES;
}

static int slab_alloc(rn_vk *vk, VkMemoryRequirements mr, int mapped, int recover,
    rn_vk_slab **outSlab, rn_heap_region *outRegion) {
    ensure_vk_env();
    const uint64_t maxItem = mapped ? RN_VK_BUF_SLAB_MAX : RN_VK_IMG_SLAB_MAX;
    const uint64_t slabSize = mapped ? RN_VK_BUF_SLAB_BYTES : img_slab_size_for(mr.size);
    if (!vk->slabInit || vk_disable_suballoc || !mr.size || mr.size > maxItem) return 0;
    uint64_t align = mr.alignment ? mr.alignment : 1;
    if (align < 256) align = 256;
    if (vk->storageAlign > align) align = vk->storageAlign;
    if (vk->uniformAlign > align) align = vk->uniformAlign;
    if (align & (align - 1)) return 0;
    const uint64_t span = align_up(mr.size, 256);
    if (span == UINT64_MAX || span > slabSize) return 0;

    pthread_mutex_lock(&vk->slabLock);
    for (rn_vk_slab *s = vk->slabs; s; s = s->next) {
        if (s->mapped != mapped || s->size != slabSize || !(mr.memoryTypeBits & (1u << s->type))) continue;
        if (slab_take_locked(s, span, align, outRegion)) {
            *outSlab = s;
            pthread_mutex_unlock(&vk->slabLock);
            return 1;
        }
    }
    pthread_mutex_unlock(&vk->slabLock);

    rn_vk_slab *slab = calloc(1, sizeof(*slab));
    if (!slab) return 0;
    slab->size = slabSize;
    slab->mapped = mapped;
    const char *kind = mapped ? "buffer_slab" : "image_slab";
    VkResult ar;
    if (mapped) {
        ar = allocate_host_memory(vk, kind, slabSize, mr.memoryTypeBits, &slab->type, &slab->memory);
    } else {
        const int mt = device_local_memory_type(vk, mr.memoryTypeBits);
        if (mt < 0) { free(slab); return 0; }
        slab->type = (uint32_t)mt;
        const VkMemoryAllocateFlagsInfo flags = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
            .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
        };
        const VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = rn_vk_supports_buffer_address(vk) ? &flags : NULL,
            .allocationSize = slabSize,
            .memoryTypeIndex = slab->type,
        };
        ar = allocate_memory(vk, kind, &mai, &slab->memory);
        if (ar != VK_SUCCESS && recover && image_cache_purge(vk)) ar = allocate_memory(vk, kind, &mai, &slab->memory);
    }
    if (ar != VK_SUCCESS) {
        free(slab);
        return 0;
    }
    if (mapped && map_memory(vk, kind, slab->memory, slabSize, &slab->map) != VK_SUCCESS) {
        vk->FreeMemory(vk->dev, slab->memory, NULL);
        free(slab);
        return 0;
    }
    *outRegion = (rn_heap_region){NULL, 0, span};
    slab->first = outRegion;
    slab->used = span;
    slab->refs = 1;
    pthread_mutex_lock(&vk->slabLock);
    slab->next = vk->slabs;
    vk->slabs = slab;
    pthread_mutex_unlock(&vk->slabLock);
    *outSlab = slab;
    return 1;
}

static void slab_destroy_now(rn_vk *vk, rn_vk_slab *slab) {
    if (!slab) return;
    if (slab->memory && !vk->quarantined) vk->FreeMemory(vk->dev, slab->memory, NULL);
    free(slab);
}

static void buffer_destroy_now(rn_vk *vk, rn_vk_buffer *b);
static void heap_destroy_now(rn_vk *vk, rn_vk_heap *heap);

static _Atomic uint64_t g_retire_oom_leaks;
static void note_retire_oom_leak(const char *kind) {
    const uint64_t n = atomic_fetch_add_explicit(&g_retire_oom_leaks, 1u, memory_order_relaxed) + 1u;
    if (n <= 4u || (n & (n - 1u)) == 0u)
        fprintf(stderr, "rednavi: deferred retire allocation failed for %s; retaining in-flight object (leak #%llu)\n",
                kind, (unsigned long long)n);
}

static int retire_try_defer_heap(rn_vk *vk, rn_vk_heap *heap) {
    if (!vk || !heap || !vk->retireInit) return 0;
    pthread_mutex_lock(&vk->retireLock);
    const int inFlight = vk->retireSubmitted > vk->retireCompleted;
    const pthread_t self = pthread_self();
    const int otherActive =
        (vk->submitHolders > 0 && !pthread_equal(vk->submitOwner, self)) ||
        (vk->recordHolders > 0 && !pthread_equal(vk->recordOwner, self));
    if (!inFlight && !otherActive) {
        pthread_mutex_unlock(&vk->retireLock);
        return 0;
    }
    const uint64_t afterSerial = otherActive ? (vk->retireSubmitted + 1) : vk->retireSubmitted;
    rn_vk_retired *node = calloc(1, sizeof(*node));
    if (node) {
        node->afterSerial = afterSerial;
        node->heap = heap;
        if (vk->retiredTail) vk->retiredTail->next = node;
        else __atomic_store_n(&vk->retiredHead, node, __ATOMIC_RELEASE);
        vk->retiredTail = node;
    } else {
        note_retire_oom_leak("heap");
    }
    pthread_mutex_unlock(&vk->retireLock);
    return 1;
}

static int retire_defer_after_next_image(rn_vk *vk, rn_vk_image *image) {
    if (!vk || !image || !vk->retireInit) return 0;
    rn_vk_retired *node = calloc(1, sizeof(*node));
    if (!node) return 0;
    pthread_mutex_lock(&vk->retireLock);
    node->afterSerial = vk->retireSubmitted + 1;
    node->image = image;
    if (vk->retiredTail) vk->retiredTail->next = node;
    else __atomic_store_n(&vk->retiredHead, node, __ATOMIC_RELEASE);
    vk->retiredTail = node;
    pthread_mutex_unlock(&vk->retireLock);
    return 1;
}
static int buffer_try_cache(rn_vk *vk, rn_vk_buffer *b);
static int stage_pool_put(rn_vk *vk, rn_vk_buffer *stage);

static int retire_try_defer(rn_vk *vk, rn_vk_buffer *buffer, rn_vk_image *image, rn_vk_slab *slab) {
    if (!vk || !vk->retireInit) return 0;
    pthread_mutex_lock(&vk->retireLock);
    const int inFlight = vk->retireSubmitted > vk->retireCompleted;
    const pthread_t self = pthread_self();
    const int otherActive =
        (vk->submitHolders > 0 && !pthread_equal(vk->submitOwner, self)) ||
        (vk->recordHolders > 0 && !pthread_equal(vk->recordOwner, self));
    if (!inFlight && !otherActive) {
        pthread_mutex_unlock(&vk->retireLock);
        return 0;
    }
    const uint64_t afterSerial = otherActive ? (vk->retireSubmitted + 1) : vk->retireSubmitted;
    rn_vk_retired *node = calloc(1, sizeof(*node));
    if (node) {
        node->afterSerial = afterSerial;
        node->buffer = buffer;
        node->image = image;
        node->slab = slab;
        if (vk->retiredTail) vk->retiredTail->next = node;
        else __atomic_store_n(&vk->retiredHead, node, __ATOMIC_RELEASE);
        vk->retiredTail = node;
    } else {
        note_retire_oom_leak(buffer ? "buffer" : (image ? "image" : "slab"));
    }
    pthread_mutex_unlock(&vk->retireLock);
    return 1;
}

static void destroy_retired_list(rn_vk *vk, rn_vk_retired *ready) {
    while (ready) {
        rn_vk_retired *next = ready->next;
        if (!vk->quarantined) {
            if (ready->buffer) buffer_destroy_now(vk, ready->buffer);
            if (ready->image) image_destroy_now(vk, ready->image);
            if (ready->slab) slab_destroy_now(vk, ready->slab);
            if (ready->heap) heap_destroy_now(vk, ready->heap);
            if (ready->framebuffer && vk->DestroyFramebuffer)
                vk->DestroyFramebuffer(vk->dev, ready->framebuffer, NULL);
        }
        free(ready);
        ready = next;
    }
}

static void drain_retired(rn_vk *vk) {
    if (!vk || !vk->retireInit || vk->quarantined) return;
    if (!__atomic_load_n(&vk->retiredHead, __ATOMIC_ACQUIRE)) return;
    rn_vk_retired *ready = NULL, *readyTail = NULL;
    pthread_mutex_lock(&vk->retireLock);
    const pthread_t self = pthread_self();
    const int noOtherHolder =
        (vk->submitHolders == 0 || pthread_equal(vk->submitOwner, self)) &&
        (vk->recordHolders == 0 || pthread_equal(vk->recordOwner, self));
    if (vk->retiredHead && noOtherHolder) {
        const int canDrainAll = vk->retireSubmitted == vk->retireCompleted &&
            vk->submitHolders == 0 && vk->recordHolders == 0;
        rn_vk_retired *prev = NULL, *cur = vk->retiredHead;
        while (cur) {
            rn_vk_retired *next = cur->next;
            if (canDrainAll || cur->afterSerial <= vk->retireCompleted) {
                if (prev) prev->next = next;
                else __atomic_store_n(&vk->retiredHead, next, __ATOMIC_RELEASE);
                if (vk->retiredTail == cur) vk->retiredTail = prev;
                cur->next = NULL;
                if (readyTail) readyTail->next = cur;
                else ready = cur;
                readyTail = cur;
            } else {
                prev = cur;
            }
            cur = next;
        }
    }
    pthread_mutex_unlock(&vk->retireLock);
    if (!ready) return;
#ifdef __APPLE__
    if (vk->reclaimQueue && !vk->closing && !vk->deviceFailed && !vk->quarantined && !rn_in_reclaim_queue) {
        rn_vk_retired *asyncHead = NULL, *asyncTail = NULL;
        rn_vk_retired *cur = ready;
        while (cur) {
            rn_vk_retired *next = cur->next;
            cur->next = NULL;
            if (cur->buffer && buffer_try_cache(vk, cur->buffer)) cur->buffer = NULL;
            if (cur->image && !cur->image->base && cur->image->stage && stage_pool_put(vk, cur->image->stage))
                cur->image->stage = NULL;
            if (!cur->buffer && !cur->image && !cur->slab && !cur->heap && !cur->framebuffer) {
                free(cur);
            } else {
                if (asyncTail) asyncTail->next = cur;
                else asyncHead = cur;
                asyncTail = cur;
            }
            cur = next;
        }
        if (asyncHead) {
            dispatch_async(vk->reclaimQueue, ^{
                rn_in_reclaim_queue = 1;
                destroy_retired_list(vk, asyncHead);
                rn_in_reclaim_queue = 0;
            });
        }
        return;
    }
#endif
    destroy_retired_list(vk, ready);
}

static void slab_free(rn_vk *vk, rn_vk_slab *slab, rn_heap_region *region) {
    if (!slab || !vk->slabInit) return;
    int destroy = 0;
    pthread_mutex_lock(&vk->slabLock);
    for (rn_heap_region **entry = &slab->first; *entry; entry = &(*entry)->next) {
        if (*entry != region) continue;
        *entry = region->next;
        slab->used -= region->span;
        region->span = 0;
        slab->refs--;
        break;
    }
    if (!slab->refs) {
        unsigned emptySameKind = 0;
        for (rn_vk_slab *s = vk->slabs; s; s = s->next)
            if (s->mapped == slab->mapped && !s->refs) emptySameKind++;
        if (emptySameKind > RN_VK_SLAB_KEEP_EMPTY) {
            for (rn_vk_slab **link = &vk->slabs; *link; link = &(*link)->next) {
                if (*link != slab) continue;
                *link = slab->next;
                destroy = 1;
                break;
            }
        } else slab->emptySinceNs = rn_profile_now();
    }
    pthread_mutex_unlock(&vk->slabLock);
    if (destroy && !retire_try_defer(vk, NULL, NULL, slab)) slab_destroy_now(vk, slab);
}

// A zero TTL forces a purge for memory pressure, allocation failure or teardown.
static int slab_purge_empty(rn_vk *vk, uint64_t nowNs, uint64_t ttlNs) {
    if (!vk->slabInit) return 0;
    rn_vk_slab *dead = NULL;
    pthread_mutex_lock(&vk->slabLock);
    for (rn_vk_slab **link = &vk->slabs; *link;) {
        rn_vk_slab *s = *link;
        if (s->refs || (ttlNs && (nowNs < s->emptySinceNs || nowNs - s->emptySinceNs < ttlNs))) {
            link = &s->next;
            continue;
        }
        *link = s->next;
        s->next = dead;
        dead = s;
    }
    pthread_mutex_unlock(&vk->slabLock);
    int purged = 0;
    while (dead) {
        rn_vk_slab *next = dead->next;
        if (!retire_try_defer(vk, NULL, NULL, dead)) slab_destroy_now(vk, dead);
        dead = next;
        purged = 1;
    }
    return purged;
}

// Small buffers come and go at a high rate (every draw with setVertexBytes / setFragmentBytes makes one): each is a Vulkan buffer, a buffer object in the kernel, a CPU mapping and a GPU
// address, and freeing it undoes all of that, a few kernel calls each way (the sample of the compositor showed them as the largest cost of a commit). Freed small buffers are kept per-device, by exact
// size class (a power of two, so a buffer is up to twice the size asked for), and handed out again zeroed.
uint64_t rn_vk_bufstat[6];                                    // hit, miss (small), big, kept on free, dropped on free (cache full), largest big size; read by the commit statistics
static size_t small_buf_size_class(size_t bytes) {
    size_t cls = 256;
    while (cls < bytes) cls <<= 1;
    return cls;
}
static inline unsigned small_buf_bucket(size_t cls) {
    if (cls < 256u || cls > RN_BUF_CACHE_MAX_BYTES || (cls & (cls - 1u)) != 0) return RN_BUF_CACHE_BUCKETS;
    return (unsigned)__builtin_ctzll((unsigned long long)cls) - 8u;
}
// Round sizes >= 64 KiB up to 1/8 of their power of two so neighbouring large
// buffers and standalone image allocations share pooled Vulkan memory.
static uint64_t size_class_eighth(uint64_t n) {
    if (n < (1ull << 16)) return n;
    uint64_t p = 1ull << 16;
    while (p <= n / 2u) p <<= 1;
    const uint64_t step = p >> 3;
    if (n > UINT64_MAX - (step - 1u)) return n;
    return ((n + step - 1u) / step) * step;
}

static void init_host_buffer(rn_vk_buffer *b, const void *data) {
    const size_t copied = data ? b->size : 0;
    if (copied) memcpy(b->map, data, copied);
    if (copied < buffer_capacity(b))
        memset((uint8_t *)b->map + copied, 0, buffer_capacity(b) - copied);
}

static rn_vk_buffer *create_host_buffer(rn_vk *vk, size_t bytes, int initialize, const void *data) {
    ensure_vk_env();
    const size_t requested = bytes;
    rn_vk_buffer *hit = NULL;
    if (bytes > RN_BUF_CACHE_MAX_BYTES) {
        __atomic_fetch_add(&rn_vk_bufstat[2], 1, __ATOMIC_RELAXED);
        uint64_t prevMax = __atomic_load_n(&rn_vk_bufstat[5], __ATOMIC_RELAXED);
        while (bytes > prevMax &&
               !__atomic_compare_exchange_n(&rn_vk_bufstat[5], &prevMax, bytes, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
    if (bytes <= RN_BUF_CACHE_MAX_BYTES) {                       // size classes (powers of two from 256 bytes): sizes of setBytes data vary, an exact match almost never hit
        bytes = small_buf_size_class(bytes);
        const unsigned bucket = small_buf_bucket(bytes);
        pthread_mutex_lock(&vk->renderPoolLock);
        if (bucket < RN_BUF_CACHE_BUCKETS && vk->bufCacheHeads[bucket]) {
            hit = vk->bufCacheHeads[bucket];
            vk->bufCacheHeads[bucket] = hit->cacheNext;
            hit->cacheNext = NULL;
            vk->bufCacheCount--;
            vk->bufCacheBytes -= buffer_capacity(hit);
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        if (!hit) __atomic_fetch_add(&rn_vk_bufstat[1], 1, __ATOMIC_RELAXED);
    } else if (bytes > RN_VK_BUF_SLAB_MAX && bytes <= RN_BIG_BUF_CACHE_MAX_BYTES && !vk_disable_big_buf_cache) {
        const size_t bucket = (size_t)size_class_eighth((uint64_t)bytes);
        if (bucket >= bytes && bucket <= RN_BIG_BUF_CACHE_MAX_BYTES) {
            bytes = bucket;
            pthread_mutex_lock(&vk->renderPoolLock);
            for (unsigned i = 0; i < vk->bigBufCacheCount; i++) {
                if (buffer_capacity(vk->bigBufCache[i]) == bytes) {
                    hit = vk->bigBufCache[i];
                    const unsigned last = --vk->bigBufCacheCount;
                    vk->bigBufCache[i] = vk->bigBufCache[last];
                    vk->bigBufCacheParkNs[i] = vk->bigBufCacheParkNs[last];
                    vk->bigBufCache[last] = NULL;
                    vk->bigBufCacheParkNs[last] = 0;
                    vk->bigBufCacheBytes -= buffer_capacity(hit);
                    break;
                }
            }
            pthread_mutex_unlock(&vk->renderPoolLock);
        }
    }
    if (hit) {
        __atomic_fetch_add(&rn_vk_bufstat[0], 1, __ATOMIC_RELAXED);
        profile_choice("cache", bytes <= RN_BUF_CACHE_MAX_BYTES ? "small_buffer_hit" : "big_buffer_hit");
        // Scrub recycled storage even for callers that don't need fresh
        // allocations initialized. Do this before publishing the address.
        hit->size = requested;
        init_host_buffer(hit, data);
        if (hit->address && !hit->noRootTrack) rn_vk_heap_track_buffer(vk, hit);
        return hit;
    }
    rn_vk_buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->size = requested;
    b->capacity = bytes;
    const int addressable = rn_vk_supports_buffer_address(vk);
    VkBufferCreateInfo bci = buffer_info(bytes);
    if (addressable) {
        bci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        if (vk->accelerationStructure) {
            bci.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                         VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
        }
    }
    if (vk->CreateBuffer(vk->dev, &bci, NULL, &b->buf) != VK_SUCCESS) goto fail;
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->dev, b->buf, &mr);
    rn_vk_slab *slab = NULL;
    if (slab_alloc(vk, mr, 1, 1, &slab, &b->slabRegion)) {
        b->slab = slab;
        if (vk->BindBufferMemory(vk->dev, b->buf, slab->memory, b->slabRegion.offset) != VK_SUCCESS) goto fail;
        b->map = (uint8_t *)slab->map + b->slabRegion.offset;
        b->inVram = (vk->mp.memoryTypes[slab->type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
        if (initialize) init_host_buffer(b, data);
        if (addressable) (void)set_buffer_address(vk, b);
        return b;
    }
    uint32_t mt = 0;
    if (allocate_host_memory(vk, "buffer", mr.size, mr.memoryTypeBits, &mt, &b->mem) != VK_SUCCESS) {
        if (!reclaim_drain(vk) || allocate_host_memory(vk, "buffer", mr.size, mr.memoryTypeBits, &mt, &b->mem) != VK_SUCCESS)
            goto fail;
    }
    if (vk->BindBufferMemory(vk->dev, b->buf, b->mem, 0) != VK_SUCCESS) goto fail;
    if (map_memory(vk, "buffer", b->mem, mr.size, &b->map) != VK_SUCCESS) goto fail;
    b->inVram = (vk->mp.memoryTypes[mt].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    if (initialize) init_host_buffer(b, data);
    if (addressable) (void)set_buffer_address(vk, b);
    return b;
fail:
    rn_vk_buffer_destroy(vk, b);
    return NULL;
}

rn_vk_buffer *rn_vk_buffer_create(rn_vk *vk, size_t bytes) {
    return create_host_buffer(vk, bytes, 0, NULL);
}

rn_vk_buffer *rn_vk_buffer_create_initialized(rn_vk *vk, size_t bytes, const void *data) {
    return create_host_buffer(vk, bytes, 1, data);
}

static rn_vk_buffer *create_private_buffer(rn_vk *vk, size_t bytes, int requireVram) {
    if (!vk || !bytes || bytes > SIZE_MAX - 3) return NULL;
    rn_vk_buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->size = bytes;
    // A lazy Vulkan clear can only write whole words. Reserve the last
    // word within this private buffer, never in a neighbouring slab slice.
    b->capacity = align_up(bytes, 4);
    b->deviceLocal = 1;
    mark_buffer_needs_zero(vk, b);
    const int addressable = rn_vk_supports_buffer_address(vk);
    VkBufferCreateInfo bci = buffer_info(b->capacity);
    if (addressable) {
        bci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        if (vk->accelerationStructure) {
            bci.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                         VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
        }
    }
    if (vk->CreateBuffer(vk->dev, &bci, NULL, &b->buf) != VK_SUCCESS) goto fail;
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->dev, b->buf, &mr);
    if (requireVram) {
        for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
            if (!(vk->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                mr.memoryTypeBits &= ~(1u << i);
    }
    rn_vk_slab *slab = NULL;
    if (slab_alloc(vk, mr, 0, !requireVram, &slab, &b->slabRegion)) {
        b->slab = slab;
        if (vk->BindBufferMemory(vk->dev, b->buf, slab->memory, b->slabRegion.offset) != VK_SUCCESS) goto fail;
        b->inVram = (vk->mp.memoryTypes[slab->type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
        if (addressable) (void)set_buffer_address(vk, b);
        return b;
    }
    const int mt = device_local_memory_type(vk, mr.memoryTypeBits);
    if (mt < 0) goto fail;
    const VkMemoryAllocateFlagsInfo flags = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = addressable ? &flags : NULL,
        .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt};
    VkResult ar = allocate_memory(vk, "private_buffer", &mai, &b->mem);
    if (ar != VK_SUCCESS && !requireVram && image_cache_purge(vk)) ar = allocate_memory(vk, "private_buffer", &mai, &b->mem);
    uint32_t memoryType = (uint32_t)mt;
    if (ar != VK_SUCCESS) {
        if (requireVram) goto fail;
        // Fall back to host-visible GTT if device-local VRAM is exhausted.
        if (allocate_host_memory(vk, "private_buffer_gtt", mr.size, mr.memoryTypeBits, &memoryType, &b->mem) != VK_SUCCESS) goto fail;
    }
    if (vk->BindBufferMemory(vk->dev, b->buf, b->mem, 0) != VK_SUCCESS) goto fail;
    b->inVram = (vk->mp.memoryTypes[memoryType].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    if (addressable) (void)set_buffer_address(vk, b);
    return b;
fail:
    rn_vk_buffer_destroy(vk, b);
    return NULL;
}
rn_vk_buffer *rn_vk_buffer_create_private(rn_vk *vk, size_t bytes) {
    return create_private_buffer(vk, bytes, 0);
}

int rn_vk_supports_buffer_address(const rn_vk *vk) {
    return vk && vk->bufferDeviceAddress && vk->GetBufferDeviceAddress;
}

static int set_buffer_address(rn_vk *vk, rn_vk_buffer *buffer) {
    const VkBufferDeviceAddressInfo query = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = buffer->buf};
    const VkDeviceAddress address = vk->GetBufferDeviceAddress(vk->dev, &query);
    if (!address || buffer->size > UINT64_MAX - address) return 0;
    buffer->address = address;
    if (!buffer->noRootTrack) rn_vk_heap_track_buffer(vk, buffer);
    return 1;
}

rn_vk_buffer *rn_vk_buffer_create_addressable(rn_vk *vk, size_t bytes, int privateStorage) {
    if (!rn_vk_supports_buffer_address(vk) || !bytes || (privateStorage && bytes > SIZE_MAX - 3)) return NULL;
    rn_vk_buffer *buffer = calloc(1, sizeof(*buffer));
    if (!buffer) return NULL;
    buffer->size = bytes;
    buffer->capacity = privateStorage ? align_up(bytes, 4) : bytes;
    buffer->deviceLocal = privateStorage != 0;
    buffer->noCache = 1;
    if (privateStorage) mark_buffer_needs_zero(vk, buffer);
    VkBufferCreateInfo info = buffer_info(buffer->capacity);
    info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (vk->accelerationStructure) {
        info.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
    }
    if (vk->CreateBuffer(vk->dev, &info, NULL, &buffer->buf) != VK_SUCCESS) goto fail;
    VkMemoryRequirements req;
    vk->GetBufferMemoryRequirements(vk->dev, buffer->buf, &req);
    const int hostType = host_memory_type(vk, req.memoryTypeBits);
    const int type = privateStorage ? device_local_memory_type(vk, req.memoryTypeBits) : hostType;
    if (type < 0) goto fail;
    const VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &flags,
        .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type};
    VkResult result = allocate_memory(vk, "addressable_buffer", &allocation, &buffer->mem);
    if (result != VK_SUCCESS && reclaim_drain(vk))
        result = allocate_memory(vk, "addressable_buffer", &allocation, &buffer->mem);
    if (result != VK_SUCCESS && privateStorage && hostType >= 0 && hostType != type) {
        allocation.memoryTypeIndex = (uint32_t)hostType;
        result = allocate_memory(vk, "addressable_buffer_gtt", &allocation, &buffer->mem);
    }
    if (result != VK_SUCCESS || vk->BindBufferMemory(vk->dev, buffer->buf, buffer->mem, 0) != VK_SUCCESS)
        goto fail;
    buffer->inVram = (vk->mp.memoryTypes[allocation.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    if (!set_buffer_address(vk, buffer)) goto fail;
    if (!privateStorage && map_memory(vk, "addressable_buffer", buffer->mem, req.size, &buffer->map) != VK_SUCCESS)
        goto fail;
    return buffer;
fail:
    rn_vk_buffer_destroy(vk, buffer);
    return NULL;
}

uint64_t rn_vk_buffer_address(const rn_vk_buffer *buffer) { return buffer ? buffer->address : 0; }
int rn_vk_buffer_is_private(const rn_vk_buffer *b) { return b && (b->deviceLocal || !b->map); }
int rn_vk_buffer_is_external_host(const rn_vk_buffer *b) { return b && b->externalHost; }
void *rn_vk_buffer_contents(rn_vk_buffer *b) { return b ? b->map : NULL; }
size_t rn_vk_buffer_length(const rn_vk_buffer *b) { return b ? b->size : 0; }

static VkBufferCreateInfo heap_buffer_info(const rn_vk *vk, size_t bytes, int addressable) {
    VkBufferCreateInfo info = buffer_info(bytes ? bytes : 1);
    if (addressable) {
        info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        if (vk && vk->accelerationStructure) {
            info.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                          VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
        }
    }
    return info;
}

static int heap_buffer_requirements(rn_vk *vk, size_t length, int addressable, VkMemoryRequirements *req) {
    VkBuffer buffer;
    const VkBufferCreateInfo info = heap_buffer_info(vk, length, addressable);
    if (vk->CreateBuffer(vk->dev, &info, NULL, &buffer) != VK_SUCCESS) return 0;
    vk->GetBufferMemoryRequirements(vk->dev, buffer, req);
    vk->DestroyBuffer(vk->dev, buffer, NULL);
    return 1;
}

static rn_vk_size_alignment heap_requirements(rn_vk *vk, VkMemoryRequirements req) {
    const uint64_t granularity = vk->heapGranularity;
    return (rn_vk_size_alignment){align_up(req.size, granularity), req.alignment > granularity ? req.alignment : granularity};
}

rn_vk_size_alignment rn_vk_heap_buffer_requirements(rn_vk *vk, size_t bytes) {
    return rn_vk_heap_buffer_requirements_ex(vk, bytes, 0);
}

rn_vk_size_alignment rn_vk_heap_buffer_requirements_ex(rn_vk *vk, size_t bytes, int addressable) {
    VkMemoryRequirements req;
    if (!vk || (addressable && !rn_vk_supports_buffer_address(vk)) ||
        !heap_buffer_requirements(vk, bytes, addressable, &req)) return (rn_vk_size_alignment){0};
    return heap_requirements(vk, req);
}

rn_vk_heap *rn_vk_heap_create(rn_vk *vk, uint64_t size, int local) {
    return rn_vk_heap_create_ex(vk, size, local, rn_vk_supports_buffer_address(vk));
}

rn_vk_heap *rn_vk_heap_create_ex(rn_vk *vk, uint64_t size, int local, int addressable) {
    VkMemoryRequirements req;
    if (!vk || !size || (addressable && !rn_vk_supports_buffer_address(vk)) ||
        !heap_buffer_requirements(vk, 1, addressable, &req)) return NULL;
    const int type = local ? device_local_memory_type(vk, req.memoryTypeBits) : host_memory_type(vk, req.memoryTypeBits);
    if (type < 0) return NULL;
    rn_vk_heap *heap = calloc(1, sizeof(*heap));
    if (!heap) return NULL;
    if (pthread_mutex_init(&heap->lock, NULL)) { free(heap); return NULL; }
    atomic_init(&heap->refs, 1u);
    heap->granularity = vk->heapGranularity;
    heap->type = (uint32_t)type;
    heap->deviceLocal = local != 0;
    heap->addressable = addressable != 0;
    heap->size = align_up(size, heap->granularity);
    const VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    const VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = addressable ? &flags : NULL,
        .allocationSize = heap->size, .memoryTypeIndex = heap->type};
    if (heap->size == UINT64_MAX || allocate_memory(vk, local ? "private_heap" : "heap", &alloc, &heap->memory) != VK_SUCCESS) {
        heap_destroy_now(vk, heap);
        return NULL;
    }
    if (!local && map_memory(vk, "heap", heap->memory, heap->size, &heap->map) != VK_SUCCESS) {
        heap_destroy_now(vk, heap);
        return NULL;
    }
    return heap;
}

static void heap_retain(rn_vk_heap *heap) {
    if (heap) atomic_fetch_add_explicit(&heap->refs, 1u, memory_order_relaxed);
}

static void heap_destroy_now(rn_vk *vk, rn_vk_heap *heap) {
    if (!heap) return;
    if (vk && !vk->quarantined && heap->memory) vk->FreeMemory(vk->dev, heap->memory, NULL);
    free(heap->sparsePageBits);
    pthread_mutex_destroy(&heap->lock);
    free(heap);
}

static void heap_release(rn_vk *vk, rn_vk_heap *heap) {
    if (!heap) return;
    if (atomic_fetch_sub_explicit(&heap->refs, 1u, memory_order_acq_rel) != 1u) return;
    if (!vk || vk->quarantined) return;
    if (retire_try_defer_heap(vk, heap)) return;
    heap_destroy_now(vk, heap);
}

void rn_vk_heap_destroy(rn_vk *vk, rn_vk_heap *heap) {
    if (!heap || !vk || vk->quarantined) return;
    heap_release(vk, heap);
}

uint64_t rn_vk_heap_size(const rn_vk_heap *heap) { return heap->size; }

uint64_t rn_vk_heap_used(rn_vk_heap *heap) {
    pthread_mutex_lock(&heap->lock);
    const uint64_t used = heap->used;
    pthread_mutex_unlock(&heap->lock);
    return used;
}

uint64_t rn_vk_heap_available(rn_vk_heap *heap, uint64_t alignment) {
    if (alignment & (alignment - 1)) return 0;
    if (alignment < heap->granularity) alignment = heap->granularity;
    uint64_t cursor = 0, largest = 0;
    pthread_mutex_lock(&heap->lock);
    for (rn_heap_region *region = heap->first;; region = region->next) {
        const uint64_t end = region ? region->offset : heap->size;
        const uint64_t aligned = align_up(cursor, alignment);
        if (aligned <= end && end - aligned > largest) largest = end - aligned;
        if (!region) break;
        cursor = region->offset + region->span;
    }
    pthread_mutex_unlock(&heap->lock);
    return largest;
}

static int heap_take(rn_vk *vk, rn_vk_heap *heap, VkMemoryRequirements req, uint64_t offset, rn_heap_region *region) {
    if (!(req.memoryTypeBits & (1u << heap->type))) return 0;
    const rn_vk_size_alignment layout = heap_requirements(vk, req);
    if (offset != UINT64_MAX && offset % layout.alignment) return 0;
    uint64_t cursor = 0;
    pthread_mutex_lock(&heap->lock);
    for (rn_heap_region **entry = &heap->first;; entry = &(*entry)->next) {
        const uint64_t start = offset == UINT64_MAX ? align_up(cursor, layout.alignment) : offset;
        const uint64_t limit = *entry ? (*entry)->offset : heap->size;
        if (start >= cursor && start <= limit && layout.size <= limit - start) {
            *region = (rn_heap_region){*entry, start, layout.size};
            *entry = region;
            heap->used += layout.size;
            pthread_mutex_unlock(&heap->lock);
            return 1;
        }
        if (!*entry) break;
        cursor = (*entry)->offset + (*entry)->span;
    }
    pthread_mutex_unlock(&heap->lock);
    return 0;
}

static int heap_give(rn_vk_heap *heap, rn_heap_region *region) {
    pthread_mutex_lock(&heap->lock);
    int found = 0;
    for (rn_heap_region **entry = &heap->first; *entry; entry = &(*entry)->next) {
        if (*entry != region) continue;
        *entry = region->next;
        heap->used -= region->span;
        region->span = 0;
        found = 1;
        break;
    }
    pthread_mutex_unlock(&heap->lock);
    return found;
}

rn_vk_buffer *rn_vk_heap_buffer_create(rn_vk *vk, rn_vk_heap *heap, size_t bytes, uint64_t offset) {
    rn_vk_buffer *buffer = calloc(1, sizeof(*buffer));
    if (!buffer) return NULL;
    buffer->size = bytes;
    const VkBufferCreateInfo info = heap_buffer_info(vk, bytes, heap->addressable);
    VkMemoryRequirements req;
    if (vk->CreateBuffer(vk->dev, &info, NULL, &buffer->buf) != VK_SUCCESS) goto fail;
    vk->GetBufferMemoryRequirements(vk->dev, buffer->buf, &req);
    if (!heap_take(vk, heap, req, offset, &buffer->region)) goto fail;
    buffer->heap = heap;
    heap_retain(heap);
    buffer->deviceLocal = heap->deviceLocal != 0;
    buffer->inVram = (vk->mp.memoryTypes[heap->type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    if (vk->BindBufferMemory(vk->dev, buffer->buf, heap->memory, buffer->region.offset) != VK_SUCCESS) goto fail;
    if (heap->addressable && !set_buffer_address(vk, buffer)) goto fail;
    buffer->map = heap->map ? (uint8_t *)heap->map + buffer->region.offset : NULL;
    return buffer;
fail:
    rn_vk_buffer_destroy(vk, buffer);
    return NULL;
}

uint64_t rn_vk_buffer_heap_offset(const rn_vk_buffer *buffer) { return buffer->region.offset; }
int rn_vk_buffer_make_aliasable(rn_vk_buffer *buffer) { return buffer->heap && heap_give(buffer->heap, &buffer->region); }

static int buffer_try_cache(rn_vk *vk, rn_vk_buffer *b) {
    if (!vk || vk->closing || vk->quarantined || vk->deviceFailed || !b || b->noCache || b->hostOwner || !b->map ||
        b->externalHost || b->deviceLocal || b->heap || b->atomicMirror || !b->buf || (!b->mem && !b->slab))
        return 0;
    const size_t cap = buffer_capacity(b);
    if (cap <= RN_BUF_CACHE_MAX_BYTES) {
        const unsigned bucket = small_buf_bucket(cap);
        int kept = 0;
        if (bucket < RN_BUF_CACHE_BUCKETS) {
            pthread_mutex_lock(&vk->renderPoolLock);
            if (vk->bufCacheCount < RN_BUF_CACHE_SLOTS && cap <= RN_BUF_CACHE_MAX_TOTAL_BYTES - vk->bufCacheBytes) {
                b->cacheNext = vk->bufCacheHeads[bucket];
                vk->bufCacheHeads[bucket] = b;
                vk->bufCacheCount++;
                vk->bufCacheBytes += cap;
                kept = 1;
            }
            pthread_mutex_unlock(&vk->renderPoolLock);
        }
        __atomic_fetch_add(&rn_vk_bufstat[kept ? 3 : 4], 1, __ATOMIC_RELAXED);
        return kept;
    }
    ensure_vk_env();
    if (!vk_disable_big_buf_cache && !b->slab && b->mem &&
        cap > RN_VK_BUF_SLAB_MAX && cap <= RN_BIG_BUF_CACHE_MAX_BYTES &&
        cap == (size_t)size_class_eighth((uint64_t)cap)) {
        rn_vk_buffer *evicted[RN_BIG_BUF_CACHE_SLOTS];
        unsigned ne = 0;
        int kept = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        while (vk->bigBufCacheCount > 0 &&
               (vk->bigBufCacheCount >= RN_BIG_BUF_CACHE_SLOTS ||
                cap > RN_BIG_BUF_CACHE_MAX_TOTAL_BYTES - vk->bigBufCacheBytes)) {
            unsigned oldest = 0;
            for (unsigned i = 1; i < vk->bigBufCacheCount; i++)
                if (vk->bigBufCacheParkNs[i] < vk->bigBufCacheParkNs[oldest]) oldest = i;
            rn_vk_buffer *drop = vk->bigBufCache[oldest];
            vk->bigBufCacheBytes -= buffer_capacity(drop);
            const unsigned last = --vk->bigBufCacheCount;
            vk->bigBufCache[oldest] = vk->bigBufCache[last];
            vk->bigBufCacheParkNs[oldest] = vk->bigBufCacheParkNs[last];
            vk->bigBufCache[last] = NULL;
            vk->bigBufCacheParkNs[last] = 0;
            evicted[ne++] = drop;
        }
        if (vk->bigBufCacheCount < RN_BIG_BUF_CACHE_SLOTS &&
            cap <= RN_BIG_BUF_CACHE_MAX_TOTAL_BYTES - vk->bigBufCacheBytes) {
            const unsigned idx = vk->bigBufCacheCount++;
            vk->bigBufCache[idx] = b;
            vk->bigBufCacheParkNs[idx] = rn_profile_now();
            vk->bigBufCacheBytes += cap;
            kept = 1;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        for (unsigned i = 0; i < ne; i++) {
            evicted[i]->noCache = 1;
            buffer_destroy_now(vk, evicted[i]);
        }
        __atomic_fetch_add(&rn_vk_bufstat[kept ? 3 : 4], 1, __ATOMIC_RELAXED);
        return kept;
    }
    return 0;
}

static int big_buf_cache_purge(rn_vk *vk) {
    if (!vk) return 0;
    rn_vk_buffer *idle[RN_BIG_BUF_CACHE_SLOTS];
    pthread_mutex_lock(&vk->renderPoolLock);
    const unsigned n = vk->bigBufCacheCount;
    if (n) memcpy(idle, vk->bigBufCache, n * sizeof(idle[0]));
    memset(vk->bigBufCache, 0, sizeof(vk->bigBufCache));
    memset(vk->bigBufCacheParkNs, 0, sizeof(vk->bigBufCacheParkNs));
    vk->bigBufCacheCount = 0;
    vk->bigBufCacheBytes = 0;
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < n; i++) {
        idle[i]->noCache = 1;
        buffer_destroy_now(vk, idle[i]);
    }
    return n > 0;
}

static VkResult image_mem_alloc(rn_vk *vk, VkDeviceSize need, uint32_t type,
                                VkDeviceMemory *outMem, VkDeviceSize *outSize) {
    ensure_vk_env();
    const VkDeviceSize want = vk_disable_img_mem_pool ? need : (VkDeviceSize)size_class_eighth((uint64_t)need);
    if (!vk_disable_img_mem_pool && want <= RN_IMG_MEM_POOL_MAX_BYTES) {
        const VkDeviceSize maxFit = want <= UINT64_MAX - (want >> 3) ? want + (want >> 3) : UINT64_MAX;
        int best = -1;
        pthread_mutex_lock(&vk->renderPoolLock);
        for (unsigned i = 0; i < vk->imgMemPoolCount; i++) {
            if (vk->imgMemPool[i].type != type) continue;
            if (vk->imgMemPool[i].size < need || vk->imgMemPool[i].size > maxFit) continue;
            if (best < 0 || vk->imgMemPool[i].size < vk->imgMemPool[best].size) best = (int)i;
        }
        if (best >= 0) {
            *outMem = vk->imgMemPool[best].mem;
            *outSize = vk->imgMemPool[best].size;
            vk->imgMemPoolBytes -= vk->imgMemPool[best].size;
            const unsigned last = --vk->imgMemPoolCount;
            vk->imgMemPool[best] = vk->imgMemPool[last];
            memset(&vk->imgMemPool[last], 0, sizeof(vk->imgMemPool[last]));
            pthread_mutex_unlock(&vk->renderPoolLock);
            profile_choice("cache", "img_mem_pool_hit");
            return VK_SUCCESS;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = want,
        .memoryTypeIndex = type,
    };
    VkResult r = allocate_memory(vk, "image", &mai, outMem);
    if (r != VK_SUCCESS && image_cache_purge(vk)) r = allocate_memory(vk, "image", &mai, outMem);
    if (r != VK_SUCCESS && want != need) {
        mai.allocationSize = need;
        r = allocate_memory(vk, "image", &mai, outMem);
        if (r == VK_SUCCESS) { *outSize = need; return VK_SUCCESS; }
    }
    *outSize = (r == VK_SUCCESS) ? want : 0;
    return r;
}

static int image_mem_keep(rn_vk *vk, VkDeviceMemory mem, VkDeviceSize size, uint32_t type) {
    ensure_vk_env();
    if (!vk || vk->closing || vk->quarantined || vk->deviceFailed || vk_disable_img_mem_pool ||
        !mem || !size || size > RN_IMG_MEM_POOL_MAX_BYTES)
        return 0;
    VkDeviceMemory evicted[RN_IMG_MEM_POOL_SLOTS];
    unsigned ne = 0;
    int kept = 0;
    pthread_mutex_lock(&vk->renderPoolLock);
    while (vk->imgMemPoolCount > 0 &&
           (vk->imgMemPoolCount >= RN_IMG_MEM_POOL_SLOTS ||
            size > RN_IMG_MEM_POOL_MAX_BYTES - vk->imgMemPoolBytes)) {
        unsigned oldest = 0;
        for (unsigned i = 1; i < vk->imgMemPoolCount; i++)
            if (vk->imgMemPool[i].parkNs < vk->imgMemPool[oldest].parkNs) oldest = i;
        evicted[ne++] = vk->imgMemPool[oldest].mem;
        vk->imgMemPoolBytes -= vk->imgMemPool[oldest].size;
        const unsigned last = --vk->imgMemPoolCount;
        vk->imgMemPool[oldest] = vk->imgMemPool[last];
        memset(&vk->imgMemPool[last], 0, sizeof(vk->imgMemPool[last]));
    }
    if (vk->imgMemPoolCount < RN_IMG_MEM_POOL_SLOTS &&
        size <= RN_IMG_MEM_POOL_MAX_BYTES - vk->imgMemPoolBytes) {
        const unsigned idx = vk->imgMemPoolCount++;
        vk->imgMemPool[idx].mem = mem;
        vk->imgMemPool[idx].size = size;
        vk->imgMemPool[idx].type = type;
        vk->imgMemPool[idx].parkNs = rn_profile_now();
        vk->imgMemPoolBytes += size;
        kept = 1;
    }
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < ne; i++) vk->FreeMemory(vk->dev, evicted[i], NULL);
    return kept;
}

static int img_mem_pool_purge(rn_vk *vk) {
    if (!vk) return 0;
    VkDeviceMemory idle[RN_IMG_MEM_POOL_SLOTS];
    pthread_mutex_lock(&vk->renderPoolLock);
    const unsigned n = vk->imgMemPoolCount;
    for (unsigned i = 0; i < n; i++) idle[i] = vk->imgMemPool[i].mem;
    memset(vk->imgMemPool, 0, sizeof(vk->imgMemPool));
    vk->imgMemPoolCount = 0;
    vk->imgMemPoolBytes = 0;
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < n; i++) vk->FreeMemory(vk->dev, idle[i], NULL);
    return n > 0;
}

static int buf_cache_purge(rn_vk *vk) {
    if (!vk) return 0;
    rn_vk_buffer *heads[RN_BUF_CACHE_BUCKETS];
    pthread_mutex_lock(&vk->renderPoolLock);
    memcpy(heads, vk->bufCacheHeads, sizeof(heads));
    memset(vk->bufCacheHeads, 0, sizeof(vk->bufCacheHeads));
    const unsigned n = vk->bufCacheCount;
    vk->bufCacheCount = 0;
    vk->bufCacheBytes = 0;
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned bi = 0; bi < RN_BUF_CACHE_BUCKETS; bi++) {
        for (rn_vk_buffer *b = heads[bi]; b; ) {
            rn_vk_buffer *next = b->cacheNext;
            b->cacheNext = NULL;
            b->noCache = 1;
            rn_vk_buffer_destroy(vk, b);
            b = next;
        }
    }
    return n > 0;
}

static int upload_cache_purge(rn_vk *vk) {
    if (!vk) return 0;
    rn_vk_buffer *idle[RN_VK_UPLOAD_CACHE_COUNT];
    int had = 0;
    pthread_mutex_lock(&vk->renderPoolLock);
    memcpy(idle, vk->uploadCache, sizeof(idle));
    memset(vk->uploadCache, 0, sizeof(vk->uploadCache));
    for (unsigned i = 0; i < RN_VK_UPLOAD_CACHE_COUNT; i++) if (idle[i]) had = 1;
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_UPLOAD_CACHE_COUNT; i++) {
        if (!idle[i]) continue;
        idle[i]->noCache = 1;
        rn_vk_buffer_destroy(vk, idle[i]);
    }
    return had;
}

static void buffer_bind_host_owner(rn_vk_buffer *b, const void *owner,
                                   const void *(*retain)(const void *),
                                   void (*release)(const void *)) {
    if (!b || !owner || !release || b->hostOwner) return;
    b->hostOwner = retain ? retain(owner) : owner;
    b->releaseHostOwner = release;
}

void rn_vk_buffer_set_host_owner(rn_vk_buffer *b, const void *owner, void (*release)(const void *)) {
    buffer_bind_host_owner(b, owner, NULL, release);
}

static void buffer_destroy_now(rn_vk *vk, rn_vk_buffer *b) {
    if (!b || vk->quarantined) return;
    if (b->address && !b->noRootTrack) rn_vk_heap_untrack_buffer(vk, b);
    clear_buffer_needs_zero(vk, b);
    if (buffer_try_cache(vk, b)) return;
    buffer_destroy_now(vk, b->atomicMirror);
    if (b->sharedAltView) vk->DestroyImageView(vk->dev, b->sharedAltView, NULL);
    if (b->sharedView) vk->DestroyImageView(vk->dev, b->sharedView, NULL);
    if (b->sharedImg) vk->DestroyImage(vk->dev, b->sharedImg, NULL);
    if (b->buf) vk->DestroyBuffer(vk->dev, b->buf, NULL);
    if (b->heap) {
        rn_vk_heap *heap = b->heap;
        b->heap = NULL;
        heap_give(heap, &b->region);
        heap_release(vk, heap);
    }
    if (b->slab) slab_free(vk, b->slab, &b->slabRegion);
    if (b->mem) vk->FreeMemory(vk->dev, b->mem, NULL);
    if (b->hostOwner && b->releaseHostOwner) {
        b->releaseHostOwner(b->hostOwner);
        b->hostOwner = NULL;
        b->releaseHostOwner = NULL;
    }
    free(b);
}

void rn_vk_buffer_destroy(rn_vk *vk, rn_vk_buffer *b) {
    if (!b || vk->quarantined) return;
    if (retire_try_defer(vk, b, NULL, NULL)) return;
    buffer_destroy_now(vk, b);
}

// Offload non-user-dealloc BO unmapping / VM TLB flush onto the background reclaim queue so
// interactive threads (e.g. CrGpuMain creating/recycling IOSurface textures) don't block on IOKit.
static void buffer_destroy_async(rn_vk *vk, rn_vk_buffer *b) {
    if (!b || vk->quarantined) return;
    if (retire_try_defer(vk, b, NULL, NULL)) return;
#ifdef __APPLE__
    if (vk->reclaimQueue && !vk->closing && !vk->deviceFailed && !rn_in_reclaim_queue) {
        dispatch_async(vk->reclaimQueue, ^{
            rn_in_reclaim_queue = 1;
            buffer_destroy_now(vk, b);
            rn_in_reclaim_queue = 0;
        });
        return;
    }
#endif
    buffer_destroy_now(vk, b);
}

rn_vk_buffer *rn_vk_upload_acquire(rn_vk *vk, size_t bytes) {
    rn_vk_buffer *buffer = NULL;
    if (bytes <= RN_VK_UPLOAD_CACHE_LIMIT) {
        const size_t cls = small_buf_size_class(bytes);
        pthread_mutex_lock(&vk->renderPoolLock);
        for (unsigned i = 0; i < RN_VK_UPLOAD_CACHE_COUNT; i++) {
            if (!vk->uploadCache[i] || buffer_capacity(vk->uploadCache[i]) != cls) continue;
            buffer = vk->uploadCache[i];
            vk->uploadCache[i] = NULL;
            break;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
    if (buffer) buffer->size = bytes;
    return buffer ? buffer : rn_vk_buffer_create(vk, bytes);
}

void rn_vk_upload_release(rn_vk *vk, rn_vk_buffer *buffer) {
    if (!vk || !buffer || vk->quarantined) return;
    if (!vk->closing && !vk->deviceFailed && buffer_capacity(buffer) <= RN_VK_UPLOAD_CACHE_LIMIT) {
        pthread_mutex_lock(&vk->renderPoolLock);
        // Keep the most recent sizes if an alternating workload fills the cache.
        rn_vk_buffer *evicted = vk->uploadCache[RN_VK_UPLOAD_CACHE_COUNT - 1];
        memmove(vk->uploadCache + 1, vk->uploadCache, sizeof(vk->uploadCache) - sizeof(buffer));
        vk->uploadCache[0] = buffer;
        pthread_mutex_unlock(&vk->renderPoolLock);
        buffer = evicted;
    }
    if (buffer) rn_vk_buffer_destroy(vk, buffer);
}

static VkSamplerCreateInfo sampler_info(const rn_vk *vk, const rn_vk_sampler_desc *d, VkSamplerReductionModeCreateInfo *redOut) {
    const VkSamplerAddressMode mirrorClamp = (vk && vk->mirrorClampToEdge)
        ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    const VkSamplerAddressMode am[6] = {VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                        VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, mirrorClamp};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.minFilter = d->min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.magFilter = d->mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = d->mip_filter == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    int anyZero = 0, anyBorder = 0;
    for (int i = 0; i < 3; i++) {
        (&si.addressModeU)[i] = am[d->address[i] < 6 ? d->address[i] : 1];
        if (d->address[i] == 0) anyZero = 1;
        if (d->address[i] == 4) anyBorder = 1;
    }
    // Metal's clamp_to_zero is transparent black; preserve explicit borderColor when ClampToBorderColor is also used.
    si.borderColor = d->border == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : d->border == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (anyZero && !anyBorder) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (d->mip_filter == 0) {
        si.minLod = 0.0f;
        si.maxLod = 0.0f;
    } else {
        si.minLod = d->lod_min;
        si.maxLod = d->lod_max > 1000.0f ? 1000.0f : d->lod_max;
    }
    if (d->compare_enable) {
        si.compareEnable = VK_TRUE;
        si.compareOp = (VkCompareOp)d->compare_op;
    }
    if (!d->pixel_coords && isfinite(d->lod_bias) && d->lod_bias != 0.0f) {
        float bias = d->lod_bias;
        if (vk && vk->maxSamplerLodBias > 0.0f) {
            if (bias > vk->maxSamplerLodBias) bias = vk->maxSamplerLodBias;
            if (bias < -vk->maxSamplerLodBias) bias = -vk->maxSamplerLodBias;
        }
        si.mipLodBias = bias;
    }
    if (!d->pixel_coords && vk && vk->maxAnisotropy > 1.0f && d->max_anisotropy > 1.0f) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = d->max_anisotropy > vk->maxAnisotropy ? vk->maxAnisotropy : d->max_anisotropy;
    }
    if (redOut && d->reduction_mode && !d->compare_enable && vk && vk->samplerFilterMinmax) {
        memset(redOut, 0, sizeof(*redOut));
        redOut->sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO;
        redOut->reductionMode = d->reduction_mode == 1 ? VK_SAMPLER_REDUCTION_MODE_MIN :
            d->reduction_mode == 2 ? VK_SAMPLER_REDUCTION_MODE_MAX : VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
        si.pNext = redOut;
    }
    if (d->pixel_coords) {                      // what Vulkan allows of unnormalized coordinates: one level, no repeat, same filter for magnification and minification
        si.unnormalizedCoordinates = VK_TRUE;
        si.minFilter = si.magFilter;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.minLod = si.maxLod = 0.0f;
        for (int i = 0; i < 3; i++) if ((&si.addressModeU)[i] != VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) (&si.addressModeU)[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
    return si;
}

int rn_vk_supports_mirror_clamp_to_edge(const rn_vk *vk) { return vk && vk->mirrorClampToEdge != 0; }
int rn_vk_supports_vertex_divisor(const rn_vk *vk) { return vk && vk->vertexDivisor != 0; }
int rn_vk_supports_zero_divisor(const rn_vk *vk) { return vk && vk->vertexZeroDivisor != 0; }
int rn_vk_supports_provoking_vertex(const rn_vk *vk) { return vk && vk->provokingVertexLast != 0; }
int rn_vk_supports_multi_viewport(const rn_vk *vk) {
    return vk && vk->multiViewport != 0 && vk->eds && vk->CmdSetViewportWithCountEXT && vk->CmdSetScissorWithCountEXT;
}
int rn_vk_supports_depth_bounds(const rn_vk *vk) {
    return vk && vk->depthBounds != 0 && vk->CmdSetDepthBounds != NULL;
}
int rn_vk_supports_dynamic_depth_bounds(const rn_vk *vk) {
    return rn_vk_supports_depth_bounds(vk) && rn_vk_supports_dynamic_render_state(vk) &&
           vk->CmdSetDepthBoundsTestEnableEXT;
}
static int occlusion_commands(const rn_vk *vk) {
    return vk && vk->CreateQueryPool && vk->DestroyQueryPool && vk->CmdResetQueryPool && vk->CmdBeginQuery && vk->CmdEndQuery && vk->CmdCopyQueryPoolResults;
}
static int occlusion_mode_ok(const rn_vk *vk, unsigned mode) {
    return occlusion_commands(vk) && (mode == 1 || (mode == 2 && vk->occlusionQueryPrecise));
}
int rn_vk_supports_sample_rate_shading(const rn_vk *vk) { return vk && vk->sampleRateShading; }
int rn_vk_supports_ordered_fetch(const rn_vk *vk) { return vk && vk->orderedFetch && vk->fetchInputLimit; }
int rn_vk_probe_supports_ordered_fetch(const rn_vk_probe_info *info) { return info && info->supports_ordered_fetch; }
int rn_vk_supports_occlusion_query(const rn_vk *vk) {
    return vk && vk->occlusionQueryPrecise != 0 && occlusion_commands(vk);
}
int rn_vk_supports_sampler_reduction_mode(const rn_vk *vk) { return vk && vk->samplerFilterMinmax != 0; }
uint32_t rn_vk_max_compute_threads(const rn_vk *vk) {
    if (!vk) return 0;
    return vk->maxComputeInvocations < 1024 ? vk->maxComputeInvocations : 1024;
}
// A threadgroup shape the device runs: no zero axis, no wrapped or oversized product, and the layout per axis, or (flat) the whole product on the first axis when the module takes
// one flattened WorkgroupSize. Unknown (zero) device limits fail: they are never read as unlimited.
static int compute_local_fits(const rn_vk *vk, const uint32_t l[3], int flat) {
    if (!vk || !l[0] || !l[1] || !l[2] || !vk->maxComputeInvocations) return 0;
    const uint64_t xy = (uint64_t)l[0] * l[1];                       // the third axis is divided out, never multiplied in: no wrap
    if (xy > vk->maxComputeInvocations / l[2]) return 0;
    const uint32_t product = (uint32_t)(xy * l[2]);
    if (flat) return product <= vk->maxComputeLocalSize[0];
    return l[0] <= vk->maxComputeLocalSize[0] && l[1] <= vk->maxComputeLocalSize[1] && l[2] <= vk->maxComputeLocalSize[2];
}
int rn_vk_compute_local_size_fits(const rn_vk *vk, const rn_vk_compute *c, const uint32_t local[3]) {
    return c && local && compute_local_fits(vk, local, c->flat_spec_id >= 0);
}
// Direct group counts must be within the device's per-axis maximum.
static int compute_groups_fit(const rn_vk *vk, const uint32_t g[3]) {
    return g[0] <= vk->maxComputeGroupCount[0] && g[1] <= vk->maxComputeGroupCount[1] && g[2] <= vk->maxComputeGroupCount[2];
}
int rn_vk_supports_depth_stencil_resolve(const rn_vk *vk) { return vk && vk->depthStencilResolve != 0; }
int rn_vk_supports_independent_resolve_none(const rn_vk *vk) { return vk && vk->depthStencilResolve && (vk->independentResolveNone || vk->independentResolve); }
int rn_vk_supports_dynamic_vstride(const rn_vk *vk) { return vk && vk->eds && vk->CmdBindVertexBuffers2EXT != NULL; }
uint32_t rn_vk_max_vertex_stride(const rn_vk *vk) { return vk ? vk->maxVertexInputBindingStride : 0; }

unsigned rn_vk_vertex_format_size(unsigned format) {
    // Contiguous Vulkan color formats are ordered by component count, with
    // seven numeric types per 8/16-bit group and three per 32-bit group.
    if (format >= VK_FORMAT_R8_UNORM && format <= VK_FORMAT_R8G8B8_SRGB)
        return 1 + (format - VK_FORMAT_R8_UNORM) / 7;
    if (format >= VK_FORMAT_R8G8B8A8_UNORM && format <= VK_FORMAT_A2B10G10R10_SINT_PACK32)
        return 4;
    if (format >= VK_FORMAT_R16_UNORM && format <= VK_FORMAT_R16G16B16A16_SFLOAT)
        return 2 * (1 + (format - VK_FORMAT_R16_UNORM) / 7);
    if (format >= VK_FORMAT_R32_UINT && format <= VK_FORMAT_R32G32B32A32_SFLOAT)
        return 4 * (1 + (format - VK_FORMAT_R32_UINT) / 3);
    if (format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32)
        return 4;
    return 0;
}
int rn_vk_supports_dynamic_render_state(const rn_vk *vk) {
    return vk && vk->dynamicRenderState &&
        vk->CmdSetCullModeEXT && vk->CmdSetFrontFaceEXT && vk->CmdSetPrimitiveTopologyEXT &&
        vk->CmdSetDepthTestEnableEXT && vk->CmdSetDepthWriteEnableEXT && vk->CmdSetDepthCompareOpEXT &&
        vk->CmdSetStencilTestEnableEXT && vk->CmdSetStencilOpEXT &&
        vk->CmdSetStencilCompareMask && vk->CmdSetStencilWriteMask;
}
int rn_vk_supports_dynamic_prim_restart(const rn_vk *vk) {
    return rn_vk_supports_dynamic_render_state(vk) && vk->dynamicPrimRestart &&
        vk->CmdSetPrimitiveRestartEnableEXT != NULL;
}
int rn_vk_supports_dynamic_depth_clamp(const rn_vk *vk) {
    return rn_vk_supports_dynamic_render_state(vk) && vk->dynamicDepthClamp &&
        vk->CmdSetDepthClampEnableEXT != NULL;
}
int rn_vk_supports_dynamic_polygon_mode(const rn_vk *vk) {
    return rn_vk_supports_dynamic_render_state(vk) && vk->dynamicPolygonMode &&
        vk->CmdSetPolygonModeEXT != NULL;
}
int rn_vk_supports_dynamic_provoking_vertex(const rn_vk *vk) {
    return rn_vk_supports_dynamic_render_state(vk) && vk->dynamicProvokingVertex &&
        vk->CmdSetProvokingVertexModeEXT != NULL;
}
int rn_vk_supports_dynamic_patch_control_points(const rn_vk *vk) {
    return rn_vk_supports_dynamic_render_state(vk) && vk->dynamicPatchControlPoints &&
        vk->CmdSetPatchControlPointsEXT != NULL;
}
int rn_vk_supports_dynamic_rendering(const rn_vk *vk) {
    return vk && vk->dynamicRendering && vk->CmdBeginRendering && vk->CmdEndRendering;
}
int rn_vk_supports_dynamic_rendering_local_read(const rn_vk *vk) {
    return rn_vk_supports_dynamic_rendering(vk) && vk->dynamicRenderingLocalRead &&
        vk->CmdSetRenderingAttachmentLocations && vk->CmdSetRenderingInputAttachmentIndices;
}
int rn_vk_supports_fp16(const rn_vk *vk) { return vk && vk->shaderFloat16 != 0; }
int rn_vk_supports_subgroup_size_control(const rn_vk *vk) { return vk && vk->subgroupSizeControl != 0; }
int rn_vk_supports_simd_group(const rn_vk *vk) {
    return vk && vk->subgroupSize >= 32 && (vk->subgroupOps & VK_SUBGROUP_FEATURE_BASIC_BIT) != 0 &&
        (vk->subgroupOps & VK_SUBGROUP_FEATURE_VOTE_BIT) != 0 && (vk->subgroupOps & VK_SUBGROUP_FEATURE_BALLOT_BIT) != 0;
}
int rn_vk_supports_simd_reduction(const rn_vk *vk) {
    return rn_vk_supports_simd_group(vk) && (vk->subgroupOps & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) != 0;
}
int rn_vk_supports_simd_shuffle(const rn_vk *vk) {
    return rn_vk_supports_simd_group(vk) && (vk->subgroupOps & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) != 0;
}
int rn_vk_supports_d24s8(const rn_vk *vk) { return vk != NULL; } // native or D32S8-emulated
int rn_vk_supports_descriptor_indexing(const rn_vk *vk) { return vk && vk->descriptorIndexing != 0; }
int rn_vk_supports_pixel_interlock(const rn_vk *vk) { return vk && vk->pixelInterlock != 0; }
int rn_vk_supports_barycentric(const rn_vk *vk) { return vk && vk->barycentric != 0; }
int rn_vk_supports_tessellation(const rn_vk *vk) { return vk && vk->tessellationShader != 0; }
int rn_vk_supports_mesh_shader(const rn_vk *vk) { return vk && vk->meshShader != 0; }
int rn_vk_supports_ray_tracing(const rn_vk *vk) { return vk && vk->accelerationStructure && vk->rayQuery; }
int rn_vk_supports_sparse_residency(const rn_vk *vk) { return vk && vk->sparseResidency != 0; }
int rn_vk_supports_shading_rate(const rn_vk *vk) { return vk && vk->shadingRate != 0; }
int rn_vk_supports_sample_locations(const rn_vk *vk) { return vk && vk->sampleLocations != 0; }
int rn_vk_supports_stencil_export(const rn_vk *vk) { return vk && vk->stencilExport != 0; }
int rn_vk_supports_atomic_float(const rn_vk *vk) { return vk && vk->atomicFloat != 0; }
int rn_vk_supports_depth_clip_enable(const rn_vk *vk) { return vk && vk->depthClipEnable != 0; }
int rn_vk_supports_custom_border_color(const rn_vk *vk) { return vk && vk->customBorderColor != 0; }
int rn_vk_supports_subgroup_ext(const rn_vk *vk) { return vk && vk->subgroupExt != 0; }
int rn_vk_supports_timeline_semaphore(const rn_vk *vk) { return vk && vk->timelineSemaphore != 0 && vk->submitTimeline != VK_NULL_HANDLE; }
int rn_vk_supports_queue_submit2(const rn_vk *vk) { return vk && vk->queueSubmit2 != 0 && vk->QueueSubmit2 != NULL; }
int rn_vk_supports_host_buffer_import(const rn_vk *vk) { return vk && vk->hostimport && vk->GetMemoryHostPointerPropertiesEXT; }
int rn_vk_supports_host_image_copy(const rn_vk *vk) { return vk && vk->hostImageCopy != 0; }
int rn_vk_supports_attachment_shading_rate(const rn_vk *vk) { return vk && vk->attachmentShadingRate != 0; }
int rn_vk_supports_gpl(const rn_vk *vk) { return vk && vk->gpl != 0; }
int rn_vk_supports_descriptor_buffer(const rn_vk *vk) { return vk && vk->descriptorBuffer != 0; }
uint64_t rn_vk_submitted_serial(const rn_vk *vk) { return vk ? __atomic_load_n(&vk->submitted, __ATOMIC_ACQUIRE) : 0; }
uint64_t rn_vk_completed_serial(const rn_vk *vk) { return vk ? __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE) : 0; }
int rn_vk_wait_timeline_serial(rn_vk *vk, uint64_t serial, uint64_t timeout_ns) {
    if (!vk) return 1;
    if (serial == 0) return 0;
    if (__atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE) >= serial) return 0;
    if (!vk->timelineSemaphore || vk->submitTimeline == VK_NULL_HANDLE ||
        !vk->GetSemaphoreCounterValue || !vk->WaitSemaphores)
        return 1;
    if (atomic_load_explicit(&vk->deviceFailed, memory_order_acquire) ||
        atomic_load_explicit(&vk->quarantined, memory_order_acquire))
        return 1;
    uint64_t val = 0;
    if (vk->GetSemaphoreCounterValue(vk->dev, vk->submitTimeline, &val) == VK_SUCCESS && val >= serial) {
        uint64_t cur = __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE);
        while (val > cur && !__atomic_compare_exchange_n(&vk->completed, &cur, val, 1, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {}
        return 0;
    }
    VkSemaphoreWaitInfo wi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &vk->submitTimeline,
        .pValues = &serial,
    };
    VkResult wr = vk->WaitSemaphores(vk->dev, &wi, timeout_ns);
    if (wr == VK_SUCCESS) {
        uint64_t cur = __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE);
        while (serial > cur && !__atomic_compare_exchange_n(&vk->completed, &cur, serial, 1, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {}
        return 0;
    }
    if (wr == VK_ERROR_DEVICE_LOST) atomic_store_explicit(&vk->deviceFailed, 1, memory_order_release);
    return 1;
}
int rn_vk_supports_rw_texture_tier2(const rn_vk *vk) { return vk && vk->rwTextureTier2 != 0; }
uint64_t rn_vk_device_local_memory_bytes(const rn_vk *vk) { return vk ? vk->deviceLocalMemoryBytes : 0; }
uint32_t rn_vk_max_uab_samplers(const rn_vk *vk) { return vk ? vk->maxUabSamplers : 0; }
uint32_t rn_vk_max_uab_sampled_images(const rn_vk *vk) { return vk ? vk->maxUabSampledImages : 0; }
uint32_t rn_vk_max_custom_sample_positions(const rn_vk *vk) { return vk ? vk->maxCustomSamplePositions : 0; }
uint32_t rn_vk_gpu_core_count(const rn_vk *vk) { return vk && vk->gpuCoreCount ? vk->gpuCoreCount : 32; }
uint32_t rn_vk_max_texel_buffer_elements(const rn_vk *vk) { return vk ? vk->maxTexelBufferElements : 0; }
float rn_vk_timestamp_period(const rn_vk *vk) { return vk ? vk->timestampPeriod : 0.0f; }
uint32_t rn_vk_timestamp_valid_bits(const rn_vk *vk) { return vk ? vk->timestampValidBits : 0; }

static rn_vk_sampler_desc canonical_sampler_desc(const rn_vk_sampler_desc *d) {
    rn_vk_sampler_desc k;
    memset(&k, 0, sizeof(k));
    k.min_filter = d->min_filter != 0;
    k.mag_filter = d->mag_filter != 0;
    k.mip_filter = d->mip_filter <= 2 ? d->mip_filter : 0;
    for (int i = 0; i < 3; i++) k.address[i] = d->address[i] < 6 ? d->address[i] : 1;
    k.pixel_coords = d->pixel_coords != 0;
    k.border = d->border <= 2 ? d->border : 0;
    if (k.mip_filter == 0) {
        k.lod_min = 0.0f;
        k.lod_max = 0.0f;
    } else {
        k.lod_min = d->lod_min == 0.0f ? 0.0f : d->lod_min;
        const float lmax = d->lod_max > 1000.0f ? 1000.0f : d->lod_max;
        k.lod_max = lmax == 0.0f ? 0.0f : lmax;
    }
    k.compare_enable = d->compare_enable != 0;
    k.compare_op = k.compare_enable ? d->compare_op : 0;
    k.max_anisotropy = d->max_anisotropy <= 1.0f ? 0.0f : d->max_anisotropy;
    k.reduction_mode = d->reduction_mode <= 2 ? d->reduction_mode : 0;
    k.lod_bias = (k.pixel_coords || !isfinite(d->lod_bias) || d->lod_bias == 0.0f) ? 0.0f : d->lod_bias;
    return k;
}

rn_vk_sampler *rn_vk_sampler_create(rn_vk *vk, const rn_vk_sampler_desc *d) {
    if (!vk || !d) return NULL;
    const rn_vk_sampler_desc key = canonical_sampler_desc(d);
    pthread_mutex_lock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_SAMPLER_CACHE_SLOTS; i++) {
        rn_vk_sampler *e = vk->samplerCache[i];
        if (e && memcmp(&e->key, &key, sizeof(key)) == 0) {
            e->refs++;
            pthread_mutex_unlock(&vk->renderPoolLock);
            return e;
        }
    }
    pthread_mutex_unlock(&vk->renderPoolLock);

    rn_vk_sampler *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    VkSamplerReductionModeCreateInfo red;
    VkSamplerCreateInfo si = sampler_info(vk, d, &red);
    if (vk->CreateSampler(vk->dev, &si, NULL, &s->s) != VK_SUCCESS) { free(s); return NULL; }
    s->key = key;
    s->refs = 1;

    rn_vk_sampler *evicted = NULL;
    if (!vk->closing) {
        pthread_mutex_lock(&vk->renderPoolLock);
        int freeSlot = -1;
        int evictSlot = -1;
        for (unsigned i = 0; i < RN_VK_SAMPLER_CACHE_SLOTS; i++) {
            rn_vk_sampler *e = vk->samplerCache[i];
            if (!e) {
                if (freeSlot < 0) freeSlot = (int)i;
            } else if (memcmp(&e->key, &key, sizeof(key)) == 0) {
                e->refs++;
                pthread_mutex_unlock(&vk->renderPoolLock);
                if (!vk->quarantined && s->s) vk->DestroySampler(vk->dev, s->s, NULL);
                free(s);
                return e;
            } else if (e->refs == 0 && evictSlot < 0) {
                evictSlot = (int)i;
            }
        }
        const int target = freeSlot >= 0 ? freeSlot : evictSlot;
        if (target >= 0) {
            evicted = vk->samplerCache[target];
            vk->samplerCache[target] = s;
            s->cached = 1;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
    if (evicted) {
        if (!vk->quarantined && evicted->s) vk->DestroySampler(vk->dev, evicted->s, NULL);
        free(evicted);
    }
    return s;
}

void rn_vk_sampler_destroy(rn_vk *vk, rn_vk_sampler *s) {
    if (!vk || !s || vk->quarantined) return;
    if (s->cached) {
        pthread_mutex_lock(&vk->renderPoolLock);
        if (s->refs > 0) s->refs--;
        pthread_mutex_unlock(&vk->renderPoolLock);
        return;
    }
    if (s->heapSlot) rn_vk_heap_unregister_sampler(vk, s);
    if (s->s) vk->DestroySampler(vk->dev, s->s, NULL);
    if (s->sCmp) vk->DestroySampler(vk->dev, s->sCmp, NULL);
    free(s);
}

static void sampler_cache_clear(rn_vk *vk) {
    if (!vk) return;
    rn_vk_sampler *entries[RN_VK_SAMPLER_CACHE_SLOTS];
    pthread_mutex_lock(&vk->renderPoolLock);
    memcpy(entries, vk->samplerCache, sizeof(entries));
    memset(vk->samplerCache, 0, sizeof(vk->samplerCache));
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_SAMPLER_CACHE_SLOTS; i++) {
        if (!entries[i]) continue;
        if (entries[i]->heapSlot) rn_vk_heap_unregister_sampler(vk, entries[i]);
        if (!vk->quarantined && entries[i]->s) vk->DestroySampler(vk->dev, entries[i]->s, NULL);
        if (!vk->quarantined && entries[i]->sCmp) vk->DestroySampler(vk->dev, entries[i]->sCmp, NULL);
        free(entries[i]);
    }
}

static VkDescriptorType desc_type(unsigned kind) {
    switch (kind) {
    case RN_VK_SAMPLED_IMAGE: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    case RN_VK_STORAGE_IMAGE:
    case RN_VK_TILE_ATTACHMENT:
    case RN_VK_IMAGEBLOCK:
    case RN_VK_SHADOW_STENCIL: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    case RN_VK_INPUT_ATTACHMENT: return VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    case RN_VK_SAMPLER: case RN_VK_STATIC_SAMPLER: return VK_DESCRIPTOR_TYPE_SAMPLER;
    case RN_VK_UNIFORM_TEXEL_BUFFER: return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    case RN_VK_STORAGE_TEXEL_BUFFER: return VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    case RN_VK_UNIFORM_BUFFER: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    case RN_VK_STORAGE_MIP_CHAIN: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    case RN_VK_ACCELERATION_STRUCTURE: return VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    default: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
}

static int can_use_required_subgroup_size(const rn_vk *vk, VkShaderStageFlagBits stage, uint32_t sz) {
    return vk && vk->subgroupSizeControl && sz != 0 &&
        (vk->requiredSubgroupSizeStages & stage) != 0 &&
        sz >= vk->minSubgroupSize && sz <= vk->maxSubgroupSize;
}

// Inspect a compute SPIR-V module for a flattened WorkgroupSize (OpSpecConstantComposite(sn, 1, 1)
// where sn has a SpecId and y,z are plain constants): returns sn's SpecId, or -1 for 3-axis (0,1,2).
// The SpecId of a flattened WorkgroupSize, or -1: only the shape WorkgroupSize = SpecConstantComposite(x, 1, 1) is recognized, with x carrying a SpecId and y and z plain OpConstants
// of the literal 1. Three bounded passes over the module, no allocation, no limit on the number of decorations.
static int spirv_flat_workgroup_spec_id(const uint32_t *words, size_t bytes) {
    if (!words || bytes < 20 || (bytes & 3)) return -1;
    const size_t nwords = bytes / 4;
    uint32_t wg_id = 0, c0 = 0, c1 = 0, c2 = 0;
    for (size_t i = 5; i < nwords;) {                   // pass 1: the id decorated BuiltIn WorkgroupSize
        const uint32_t wc = words[i] >> 16;
        if (wc == 0 || wc > nwords - i) return -1;
        if ((words[i] & 0xffffu) == 71 && wc >= 4 && words[i + 2] == 11 && words[i + 3] == 25) wg_id = words[i + 1];
        i += wc;
    }
    if (!wg_id) return -1;
    for (size_t i = 5; i < nwords;) {                   // pass 2: its OpSpecConstantComposite of exactly three components
        const uint32_t wc = words[i] >> 16;
        if (wc == 0 || wc > nwords - i) return -1;
        if ((words[i] & 0xffffu) == 51 && wc == 6 && words[i + 2] == wg_id) {
            c0 = words[i + 3]; c1 = words[i + 4]; c2 = words[i + 5];
            break;
        }
        i += wc;
    }
    if (!c0) return -1;
    int sid = -1;
    unsigned ones = 0;
    for (size_t i = 5; i < nwords;) {                   // pass 3: x's SpecId, and y and z as OpConstant 1
        const uint32_t wc = words[i] >> 16;
        if (wc == 0 || wc > nwords - i) return -1;
        const uint32_t op = words[i] & 0xffffu;
        if (op == 71 && wc >= 4 && words[i + 1] == c0 && words[i + 2] == 1) sid = words[i + 3] <= INT_MAX ? (int)words[i + 3] : -1;
        if (op == 43 && wc == 4 && words[i + 3] == 1) {
            if (words[i + 2] == c1) ones |= 1u;
            if (words[i + 2] == c2) ones |= 2u;
        }
        i += wc;
    }
    return ones == 3 ? sid : -1;
}

// Keep the translated kernel's dispatch ABI, including any mip counts. An
// indirect variant reads the same block from a uniform buffer that the GPU
// fills. The variable ID and all access chains stay the same.
static int indirect_dispatch_block(uint32_t *words, size_t bytes) {
    enum { OpVariable = 59, OpTypePointer = 32, OpDecorate = 71, OpMemberDecorate = 72,
           Uniform = 2, PushConstant = 9, Binding = 33, DescriptorSet = 34 };
    const size_t count = bytes / sizeof(*words);
    size_t annotations = 0;
    uint32_t block = 0;
    for (size_t i = 5; i < count;) {
        const unsigned n = words[i] >> 16, op = words[i] & 0xffffu;
        if (!n || n > count - i) return 0;
        if (!annotations && (op == OpDecorate || op == OpMemberDecorate)) annotations = i;
        if (op == OpVariable && n >= 4 && words[i + 3] == PushConstant) {
            if (block) return 0;
            block = words[i + 2];
            words[i + 3] = Uniform;
        }
        if (op == OpTypePointer && n == 4 && words[i + 2] == PushConstant) words[i + 2] = Uniform;
        i += n;
    }
    if (!annotations || !block) return 0;
    const uint32_t decorations[] = {
        (4u << 16) | OpDecorate, block, DescriptorSet, 1,
        (4u << 16) | OpDecorate, block, Binding, 0,
    };
    memmove(words + annotations + 8, words + annotations, (count - annotations) * sizeof(*words));
    memcpy(words + annotations, decorations, sizeof(decorations));
    return 1;
}

// The pointer is operand 1 for the two no-result instructions, and operand 3 for the rest.
static unsigned spirv_atomic_pointer(unsigned op) {
    if (op == 228 || op == 319) return 1; // OpAtomicStore, OpAtomicFlagClear
    if ((op >= 227 && op <= 242) || op == 318 || op == 5614 || op == 5615 || op == 6035) return 3;
    return 0;
}

// Returns a bitmask of set-0 bindings touched by OpAtomic* on storage/uniform buffers.
// Returns 0 if no storage-buffer atomics exist, or ~0ull conservatively if a pointer cannot be traced to a binding < 64.
static uint64_t spirv_storage_buffer_atomic_mask(const uint32_t *words, size_t bytes) {
    if (!words || bytes < 20 || bytes % 4 || words[0] != 0x07230203u) return 0;
    const size_t count = bytes / 4;
    int atomic = 0;
    for (size_t i = 5; i < count;) {
        const unsigned n = words[i] >> 16;
        if (!n || n > count - i) return 0;
        atomic |= spirv_atomic_pointer(words[i] & 0xffffu) != 0;
        i += n;
    }
    if (!atomic) return 0;
    const uint32_t bound = words[3];
    if (!bound || bound > 0x400000u) return ~0ull;
    enum {
        OpTypePointer = 32, OpVariable = 59, OpAccessChain = 65, OpInBoundsAccessChain = 66,
        OpPtrAccessChain = 67, OpInBoundsPtrAccessChain = 70, OpDecorate = 71,
        OpCopyObject = 83, OpBitcast = 124, OpPhi = 245,
        Uniform = 2, StorageBuffer = 12, Binding = 33, DescriptorSet = 34,
        OtherPointer = 1, BufferPointer = 2
    };
    uint8_t *classes = calloc(bound, sizeof(*classes));
    uint8_t *pointers = calloc(bound, sizeof(*pointers));
    uint32_t *rootVar = calloc(bound, sizeof(*rootVar));
    int32_t *varBind = malloc((size_t)bound * sizeof(*varBind));
    uint32_t *varSet = calloc(bound, sizeof(*varSet));
    uint64_t mask = ~0ull; // conservative if pointer resolution is unavailable
    if (classes && pointers && rootVar && varBind && varSet) {
        memset(varBind, -1, (size_t)bound * sizeof(*varBind));
        for (size_t i = 5; i < count; i += words[i] >> 16) {
            const unsigned n = words[i] >> 16, op = words[i] & 0xffffu;
            if (op == OpDecorate && n >= 4 && words[i + 1] < bound) {
                if (words[i + 2] == Binding) varBind[words[i + 1]] = (int32_t)words[i + 3];
                else if (words[i + 2] == DescriptorSet) varSet[words[i + 1]] = words[i + 3];
            } else if (op == OpTypePointer && n == 4 && words[i + 1] < bound) {
                const unsigned sc = words[i + 2];
                classes[words[i + 1]] = sc == StorageBuffer || sc == Uniform ? BufferPointer : OtherPointer;
            } else if (op == OpVariable && n >= 4 && words[i + 1] < bound && words[i + 2] < bound) {
                if (classes[words[i + 1]]) {
                    pointers[words[i + 2]] = classes[words[i + 1]];
                    rootVar[words[i + 2]] = words[i + 2];
                }
            } else if (n >= 3 && words[i + 1] < bound && words[i + 2] < bound && classes[words[i + 1]]) {
                const uint32_t res = words[i + 2];
                pointers[res] = classes[words[i + 1]];
                if ((op == OpAccessChain || op == OpInBoundsAccessChain || op == OpPtrAccessChain ||
                     op == OpInBoundsPtrAccessChain || op == OpCopyObject || op == OpBitcast) &&
                    n >= 4 && words[i + 3] < bound) {
                    rootVar[res] = rootVar[words[i + 3]];
                } else if (op == OpPhi && n >= 5) {
                    uint32_t common = 0;
                    for (unsigned k = 3; k + 1 < n; k += 2) {
                        const uint32_t v = words[i + k] < bound ? rootVar[words[i + k]] : 0;
                        if (!v || (common && common != v)) { common = 0; break; }
                        common = v;
                    }
                    rootVar[res] = common;
                }
            }
        }
        mask = 0;
        for (size_t i = 5; i < count; i += words[i] >> 16) {
            const unsigned at = spirv_atomic_pointer(words[i] & 0xffffu);
            if (!at) continue;
            if (at >= (words[i] >> 16) || words[i + at] >= bound) { mask = ~0ull; break; }
            const uint32_t ptrId = words[i + at];
            if (pointers[ptrId] == OtherPointer) continue;
            const uint32_t rv = rootVar[ptrId];
            if (rv && rv < bound && varSet[rv] == 0 && varBind[rv] >= 0 && varBind[rv] < 64) {
                mask |= (1ull << (unsigned)varBind[rv]);
            } else {
                mask = ~0ull;
                break;
            }
        }
    }
    free(classes);
    free(pointers);
    free(rootVar);
    free(varBind);
    free(varSet);
    return mask;
}

rn_vk_compute *rn_vk_compute_create_full(rn_vk *vk, const uint32_t *spirv, size_t bytes, unsigned nbind, const rn_vk_binding *binds, unsigned push_bytes, int specialize_local_size, uint32_t required_subgroup_size, int require_full_subgroups, int uses_heap, unsigned npush_fields, const rn_vk_push_field *push_fields) {
    if (nbind > RN_VK_MAX_BINDINGS) return NULL;
    if (uses_heap && !rn_vk_heap_ensure(vk)) return NULL;
    rn_vk_compute *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->nbind = nbind; c->push = push_bytes; c->spec = specialize_local_size != 0; c->dyn = specialize_local_size == 2;
    c->usesHeap = uses_heap != 0;
    int explicitDispatchRegion = 0;
    int hasFieldIn0_16 = 0;
    int hasFieldIn0_32 = 0;
    int hasFieldIn16_48 = 0;
    if (npush_fields && push_fields) {
        c->npushFields = npush_fields < RN_VK_MAX_PUSH_FIELDS ? npush_fields : RN_VK_MAX_PUSH_FIELDS;
        memcpy(c->pushFields, push_fields, c->npushFields * sizeof(rn_vk_push_field));
        for (unsigned i = 0; i < c->npushFields; i++) {
            const uint32_t off = c->pushFields[i].offset;
            const uint64_t end = (uint64_t)off + (uint64_t)c->pushFields[i].size;
            if (c->pushFields[i].kind == RN_PUSH_ROOT_TABLE_ADDR) c->hasRootTable = 1;
            if (c->pushFields[i].kind == RN_PUSH_DISPATCH_REGION &&
                c->pushFields[i].size == 32u && (off % 4u) == 0u && off <= 96u) {
                explicitDispatchRegion = 1;
                c->hasDispatchRegion = 1;
                c->dispatchRegionOffset = off;
            }
            if (off < 16u && end > 0u) hasFieldIn0_16 = 1;
            if (off < 32u && end > 0u) hasFieldIn0_32 = 1;
            if (off < 48u && end > 16u) hasFieldIn16_48 = 1;
        }
    }
    if (!explicitDispatchRegion && c->dyn) {
        if (c->push >= 32u && !hasFieldIn0_32) {
            c->hasDispatchRegion = 1;
            c->dispatchRegionOffset = 0u;
        } else if (c->push >= 48u && hasFieldIn0_16 && !hasFieldIn16_48) {
            c->hasDispatchRegion = 1;
            c->dispatchRegionOffset = 16u;
        }
    }
    c->flat_spec_id = spirv_flat_workgroup_spec_id(spirv, bytes);
    c->required_subgroup_size = required_subgroup_size;
    c->require_full_subgroups = require_full_subgroups != 0;
    c->atomicBindingMask = vk->stageComputeBufferAtomics ? spirv_storage_buffer_atomic_mask(spirv, bytes) : 0ull;
    c->storageBufferAtomics = c->atomicBindingMask != 0ull;
    VkShaderModuleCreateInfo smi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = spirv};
    if (vk->CreateShaderModule(vk->dev, &smi, NULL, &c->sm) != VK_SUCCESS) goto fail;
    if (c->dyn && push_bytes && push_bytes <= 128 && bytes <= SIZE_MAX - 32 && !uses_heap && !c->npushFields) {
        c->indirectSpirv = malloc(bytes + 32);
        if (c->indirectSpirv) {
            memcpy(c->indirectSpirv, spirv, bytes);
            if (indirect_dispatch_block(c->indirectSpirv, bytes)) c->indirectSpirvBytes = bytes + 32;
            else { free(c->indirectSpirv); c->indirectSpirv = NULL; }
        }
    }
    VkDescriptorSetLayoutBinding b[RN_VK_MAX_BINDINGS];
    VkDescriptorPoolSize ps[10] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 0}, {VK_DESCRIPTOR_TYPE_SAMPLER, 0},
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 0}, {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 0},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 0}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 0},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 0}
    };
    unsigned totalElems = 0;
    int hasAccelStruct = 0;
    for (unsigned i = 0; i < nbind; i++) {
        const unsigned cnt = binds[i].count ? binds[i].count : 1;
        if (cnt > RN_VK_MAX_BINDINGS - totalElems) goto fail;
        totalElems += cnt;
        if (binds[i].kind == RN_VK_ACCELERATION_STRUCTURE) hasAccelStruct = 1;
    }
    c->argCount = totalElems;
    // Push-descriptor set layouts cannot contain *_DYNAMIC descriptor types (VUID-00280).
    c->pushDesc = (nbind && !hasAccelStruct && vk->pushDescriptor && vk->CmdPushDescriptorSetKHR &&
                   totalElems <= vk->maxPushDescriptors) ? 1 : 0;
    uint32_t remDynStorage = c->pushDesc ? 0 : vk->maxDynStorage;
    uint32_t remDynUniform = c->pushDesc ? 0 : vk->maxDynUniform;
    unsigned dynBinds[RN_VK_MAX_BINDINGS];
    uint8_t dynArgs[RN_VK_MAX_BINDINGS], dynUbo[RN_VK_MAX_BINDINGS];
    unsigned ndyn = 0;
    unsigned nelem = 0;
    for (unsigned i = 0; i < nbind; i++) {
        c->binds[i] = binds[i].binding;
        c->kinds[i] = binds[i].kind;
        c->metalIndex[i] = binds[i].metal_index;
        {
            const int atomicWrite = c->storageBufferAtomics &&
                (binds[i].binding >= 64u || ((c->atomicBindingMask >> binds[i].binding) & 1ull) != 0);
            c->writable[i] = (binds[i].writable || atomicWrite) ? 1u : 0u;
        }
        if (binds[i].kind == RN_VK_ROOT_TABLE) c->hasRootTable = 1;
        const unsigned cnt = binds[i].count ? binds[i].count : 1;
        if (binds[i].kind == RN_VK_STATIC_SAMPLER && cnt != 1) goto fail;   // a static sampler has no elements the app can set: arrays of it are refused
        if (cnt > RN_VK_MAX_BINDINGS - nelem) goto fail;                    // the write arrays hold this many elements
        const unsigned argStart = nelem;
        nelem += cnt;
        c->counts[i] = cnt;
        if (binds[i].kind == RN_VK_STORAGE_MIP_CHAIN) {
            const uint32_t off = binds[i].level_count_offset;
            if (cnt < 2 || cnt > 32 || specialize_local_size != 2 || push_bytes < 36 || push_bytes > 128 || off < 32 || off % 4 || off > push_bytes - 4) goto fail;
            c->levelCountOffsets[i] = off;
            c->hasMipViews = 1;
        }
        VkDescriptorType t = desc_type(binds[i].kind);
        if (!c->pushDesc && cnt == 1) {
            if (binds[i].kind == RN_VK_BUFFER && remDynStorage) {
                remDynStorage--;
                c->isDyn[i] = 1;
                t = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
                dynBinds[ndyn] = binds[i].binding;
                dynArgs[ndyn] = (uint8_t)argStart;
                dynUbo[ndyn] = 0;
                ndyn++;
            } else if (binds[i].kind == RN_VK_UNIFORM_BUFFER && remDynUniform) {
                remDynUniform--;
                c->isDyn[i] = 1;
                t = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                dynBinds[ndyn] = binds[i].binding;
                dynArgs[ndyn] = (uint8_t)argStart;
                dynUbo[ndyn] = 1;
                ndyn++;
            }
        }
        b[i] = (VkDescriptorSetLayoutBinding){.binding = binds[i].binding, .descriptorType = t, .descriptorCount = cnt, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
        for (int k = 0; k < 10; k++) if (ps[k].type == t) ps[k].descriptorCount += cnt;
        if (binds[i].kind == RN_VK_STATIC_SAMPLER) {
            if (!binds[i].sampler) goto fail;
            VkSamplerReductionModeCreateInfo red;
            VkSamplerCreateInfo si = sampler_info(vk, binds[i].sampler, &red);
            if (vk->CreateSampler(vk->dev, &si, NULL, &c->statics[i]) != VK_SUCCESS) goto fail;
        }
    }
    for (unsigned i = 1; i < ndyn; i++) {
        const unsigned kb = dynBinds[i];
        const uint8_t ka = dynArgs[i], ku = dynUbo[i];
        unsigned j = i;
        while (j > 0 && dynBinds[j - 1] > kb) {
            dynBinds[j] = dynBinds[j - 1];
            dynArgs[j] = dynArgs[j - 1];
            dynUbo[j] = dynUbo[j - 1];
            j--;
        }
        dynBinds[j] = kb;
        dynArgs[j] = ka;
        dynUbo[j] = ku;
    }
    c->dynCount = (uint8_t)ndyn;
    for (unsigned i = 0; i < ndyn; i++) {
        c->dynArgIdx[i] = dynArgs[i];
        c->dynIsUbo[i] = dynUbo[i];
    }
    VkDescriptorSetLayoutCreateInfo dsl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = c->pushDesc ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
        .bindingCount = nbind, .pBindings = nbind ? b : NULL};
    if (vk->CreateDescriptorSetLayout(vk->dev, &dsl, NULL, &c->dsl) != VK_SUCCESS) goto fail;
    VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = push_bytes};
    VkDescriptorSetLayout setLayouts[3] = {c->dsl, rn_vk_heap_empty_dsl(vk), rn_vk_heap_dsl(vk)};
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = c->usesHeap ? 3u : (nbind ? 1u : 0u),
        .pSetLayouts = c->usesHeap ? setLayouts : (nbind ? &c->dsl : NULL),
        .pushConstantRangeCount = push_bytes ? 1 : 0,
        .pPushConstantRanges = &pcr,
    };
    if (vk->CreatePipelineLayout(vk->dev, &plci, NULL, &c->pl) != VK_SUCCESS) goto fail;
    if (nbind && !c->pushDesc) {
        VkDescriptorPoolSize used[10];
        uint32_t nps = 0;
        for (int k = 0; k < 10; k++) if (ps[k].descriptorCount) used[nps++] = ps[k];
        VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = nps, .pPoolSizes = used};
        if (vk->CreateDescriptorPool(vk->dev, &dpi, NULL, &c->dp) != VK_SUCCESS) goto fail;
        VkDescriptorSetAllocateInfo dsa = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = c->dp, .descriptorSetCount = 1, .pSetLayouts = &c->dsl};
        if (vk->AllocateDescriptorSets(vk->dev, &dsa, &c->ds) != VK_SUCCESS) goto fail;
    }
    // the pipeline of the module's own local size is built now so that a module RADV refuses is found at creation, not at the first dispatch
    uint32_t own[3] = {1, 1, 1};
    if (!c->spec) {
        c->variants = calloc(1, sizeof(*c->variants));
        if (!c->variants) goto fail;
        c->variantsCap = 1;
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
            .requiredSubgroupSize = c->required_subgroup_size,
        };
        const int useRss = can_use_required_subgroup_size(vk, VK_SHADER_STAGE_COMPUTE_BIT, c->required_subgroup_size);
        VkComputePipelineCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                           .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                     .pNext = useRss ? &rss : NULL,
                                                     .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = c->sm, .pName = "main"},
                                           .layout = c->pl};
        const uint64_t buildStart = rn_profile_start();
        const VkResult result = vk->CreateComputePipelines(vk->dev, pipeline_cache_for(vk), 1, &cpi, NULL, &c->variants[0].pipe);
        rn_profile_end("pipeline", "vk_compute", buildStart, 0, result);
        if (result != VK_SUCCESS) goto fail;
        pipecache_note(vk);
        memcpy(c->variants[0].l, own, sizeof(own));
        c->nvariants = 1;
    }
    return c;
fail:
    rn_vk_compute_destroy(vk, c);
    return NULL;
}
rn_vk_compute *rn_vk_compute_create_ex(rn_vk *vk, const uint32_t *spirv, size_t bytes, unsigned nbind, const rn_vk_binding *binds, unsigned push_bytes, int specialize_local_size, uint32_t required_subgroup_size, int require_full_subgroups) {
    return rn_vk_compute_create_full(vk, spirv, bytes, nbind, binds, push_bytes, specialize_local_size, required_subgroup_size, require_full_subgroups, 0, 0, NULL);
}
rn_vk_compute *rn_vk_compute_create(rn_vk *vk, const uint32_t *spirv, size_t bytes, unsigned nbind, const rn_vk_binding *binds, unsigned push_bytes, int specialize_local_size) {
    return rn_vk_compute_create_ex(vk, spirv, bytes, nbind, binds, push_bytes, specialize_local_size, 0, 0);
}
unsigned rn_vk_compute_binding_count(const rn_vk_compute *c) { return c->nbind; }
int rn_vk_compute_uses_push_descriptors(const rn_vk_compute *c) { return c && c->pushDesc != 0; }

void rn_vk_compute_set_tile_specs(rn_vk_compute *c, const uint32_t local_spec_ids[4],
                                  const uint32_t render_area_spec_ids[2], const uint32_t imageblock_spec_ids[2]) {
    if (!c) return;
    c->hasTileSpecIds = 1u;
    if (local_spec_ids) memcpy(c->tileLocalSpecIds, local_spec_ids, sizeof(c->tileLocalSpecIds));
    else memset(c->tileLocalSpecIds, 0xff, sizeof(c->tileLocalSpecIds));
    if (render_area_spec_ids) memcpy(c->tileRenderAreaSpecIds, render_area_spec_ids, sizeof(c->tileRenderAreaSpecIds));
    else memset(c->tileRenderAreaSpecIds, 0xff, sizeof(c->tileRenderAreaSpecIds));
    if (imageblock_spec_ids) memcpy(c->tileImageblockSpecIds, imageblock_spec_ids, sizeof(c->tileImageblockSpecIds));
    else memset(c->tileImageblockSpecIds, 0xff, sizeof(c->tileImageblockSpecIds));
}

void rn_vk_compute_set_tile_runtime(rn_vk_compute *c, uint32_t pass_w, uint32_t pass_h, uint32_t ib_w, uint32_t ib_h) {
    if (!c) return;
    c->tileRenderArea[0] = pass_w;
    c->tileRenderArea[1] = pass_h;
    c->tileImageblock[0] = ib_w;
    c->tileImageblock[1] = ib_h;
}

// The pipeline for a local size (specialization constants 0, 1, 2, or tile spec IDs), made on first use (unbounded dynamic array).
static VkPipeline pipeline_for_mode(rn_vk *vk, rn_vk_compute *c, const uint32_t l[3], int indirect) {
    for (unsigned i = 0; i < c->nvariants; i++) {
        if (!c->spec) return c->variants[0].pipe;
        if (c->variants[i].indirect == indirect && !memcmp(c->variants[i].l, l, 12) &&
            (!c->hasTileSpecIds ||
             (!memcmp(c->variants[i].renderArea, c->tileRenderArea, 8) &&
              !memcmp(c->variants[i].imageblock, c->tileImageblock, 8))))
            return c->variants[i].pipe;
    }
    if (c->nvariants >= c->variantsCap) {
        const unsigned nextCap = c->variantsCap ? c->variantsCap * 2 : 16;
        rn_vk_compute_variant *grown = realloc(c->variants, nextCap * sizeof(*grown));
        if (!grown) return VK_NULL_HANDLE;
        c->variants = grown;
        c->variantsCap = nextCap;
    }
    VkSpecializationMapEntry entries[8];
    uint32_t data[8];
    uint32_t nentries = 0;
    if (c->hasTileSpecIds) {
        const uint32_t lvals[4] = {l[0], l[1], l[2], l[0] * l[1] * l[2]};
        const uint32_t ids[8] = {
            c->tileLocalSpecIds[0], c->tileLocalSpecIds[1], c->tileLocalSpecIds[2], c->tileLocalSpecIds[3],
            c->tileRenderAreaSpecIds[0], c->tileRenderAreaSpecIds[1],
            c->tileImageblockSpecIds[0], c->tileImageblockSpecIds[1],
        };
        const uint32_t vals[8] = {
            lvals[0], lvals[1], lvals[2], lvals[3],
            c->tileRenderArea[0], c->tileRenderArea[1],
            c->tileImageblock[0], c->tileImageblock[1],
        };
        for (unsigned k = 0; k < 8; k++) {
            if (ids[k] == UINT32_MAX) continue;
            int dup = 0;
            for (unsigned j = 0; j < nentries; j++) {
                if (entries[j].constantID == ids[k]) { data[j] = vals[k]; dup = 1; break; }
            }
            if (!dup) {
                entries[nentries] = (VkSpecializationMapEntry){ids[k], nentries * 4u, 4u};
                data[nentries] = vals[k];
                nentries++;
            }
        }
    } else {
        entries[0] = (VkSpecializationMapEntry){0, 0, 4};
        entries[1] = (VkSpecializationMapEntry){1, 4, 4};
        entries[2] = (VkSpecializationMapEntry){2, 8, 4};
        entries[3] = (VkSpecializationMapEntry){0, 12, 4};
        data[0] = l[0]; data[1] = l[1]; data[2] = l[2]; data[3] = l[0] * l[1] * l[2];
        nentries = 3;
        if (c->flat_spec_id >= 0) {
            if (c->flat_spec_id <= 2) data[c->flat_spec_id] = data[3];       // the flattened size takes the entry of that id: no two entries share a constantID
            else {
                entries[3].constantID = (uint32_t)c->flat_spec_id;
                nentries = 4;
            }
        }
    }
    VkSpecializationInfo si = {.mapEntryCount = nentries, .pMapEntries = entries, .dataSize = nentries * 4, .pData = data};
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
        .requiredSubgroupSize = c->required_subgroup_size,
    };
    const int useRss = can_use_required_subgroup_size(vk, VK_SHADER_STAGE_COMPUTE_BIT, c->required_subgroup_size);
    const uint32_t subSz = useRss ? c->required_subgroup_size : (vk->maxSubgroupSize ? vk->maxSubgroupSize : vk->subgroupSize);
    VkPipelineShaderStageCreateFlags stageFlags = 0;
    if (vk->computeFullSubgroups && c->require_full_subgroups && subSz > 0 && (l[0] % subSz) == 0)
        stageFlags |= VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
    VkComputePipelineCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                       .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                 .pNext = useRss ? &rss : NULL,
                                                 .flags = stageFlags,
                                                 .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = indirect ? c->indirectModule : c->sm, .pName = "main",
                                                 .pSpecializationInfo = nentries ? &si : NULL},
                                       .layout = indirect ? c->indirectLayout : c->pl};
    VkPipeline p;
    const uint64_t buildStart = rn_profile_start();
    const VkResult result = vk->CreateComputePipelines(vk->dev, pipeline_cache_for(vk), 1, &cpi, NULL, &p);
    rn_profile_end("pipeline", "vk_compute_variant", buildStart, 0, result);
    if (result != VK_SUCCESS) return VK_NULL_HANDLE;
    pipecache_note(vk);
    memcpy(c->variants[c->nvariants].l, l, 12);
    memcpy(c->variants[c->nvariants].renderArea, c->tileRenderArea, 8);
    memcpy(c->variants[c->nvariants].imageblock, c->tileImageblock, 8);
    c->variants[c->nvariants].indirect = indirect;
    c->variants[c->nvariants].pipe = p;
    c->nvariants++;
    return p;
}

static VkPipeline pipeline_for(rn_vk *vk, rn_vk_compute *c, const uint32_t l[3]) {
    return pipeline_for_mode(vk, c, l, 0);
}

int rn_vk_archive_prime_compute(rn_vk *vk, rn_vk_compute *pipeline, const uint32_t local[3]) {
    if (!vk || !pipeline || vk->quarantined || vk->deviceFailed ||
        !rn_vk_compute_local_size_fits(vk, pipeline, local)) return 0;
    pthread_mutex_lock(&vk->submitLock);
    const int ready = pipeline_for(vk, pipeline, local) != VK_NULL_HANDLE;
    pthread_mutex_unlock(&vk->submitLock);
    return ready;
}

void rn_vk_compute_destroy(rn_vk *vk, rn_vk_compute *c) {
    if (!c || vk->quarantined) return;
    for (unsigned i = 0; i < c->nbind; i++) if (c->statics[i]) vk->DestroySampler(vk->dev, c->statics[i], NULL);
    if (c->dp) vk->DestroyDescriptorPool(vk->dev, c->dp, NULL);
    for (unsigned i = 0; i < c->nvariants; i++) if (c->variants[i].pipe) vk->DestroyPipeline(vk->dev, c->variants[i].pipe, NULL);
    free(c->variants);
    if (c->pl) vk->DestroyPipelineLayout(vk->dev, c->pl, NULL);
    if (c->indirectLayout) vk->DestroyPipelineLayout(vk->dev, c->indirectLayout, NULL);
    if (c->dsl) vk->DestroyDescriptorSetLayout(vk->dev, c->dsl, NULL);
    if (c->sm) vk->DestroyShaderModule(vk->dev, c->sm, NULL);
    if (c->indirectModule) vk->DestroyShaderModule(vk->dev, c->indirectModule, NULL);
    free(c->indirectSpirv);
    if (c->constants) rn_vk_buffer_destroy(vk, c->constants);
    free(c);
}

rn_vk_buffer *rn_vk_compute_constants(const rn_vk_compute *c) { return c ? c->constants : NULL; }

rn_vk_buffer *rn_vk_constants_create(rn_vk *vk, const void *data, size_t size) {
    if (!vk || !data || !size || size > ((size_t)64 << 20)) return NULL;
    rn_vk_buffer *b = rn_vk_buffer_create(vk, (size + 15) & ~(size_t)15);
    if (!b) return NULL;
    uint8_t *map = rn_vk_buffer_contents(b);
    const size_t length = rn_vk_buffer_length(b);
    if (!map || length < size) {
        rn_vk_buffer_destroy(vk, b);
        return NULL;
    }
    memcpy(map, data, size);
    memset(map + size, 0, length - size);
    return b;
}

int rn_vk_compute_set_constants(rn_vk *vk, rn_vk_compute *c, const void *data, size_t size) {
    if (!c || c->constants) return 1;
    c->constants = rn_vk_constants_create(vk, data, size);
    return c->constants ? 0 : 1;
}

uint64_t rn_vk_storage_offset_alignment(const rn_vk *vk) { return vk->storageAlign; }
uint64_t rn_vk_uniform_offset_alignment(const rn_vk *vk) { return vk && vk->uniformAlign ? vk->uniformAlign : 4; }

// ---------------------------------------------------------------------------------------------------------------------------------------- images

unsigned rn_vk_format_block_dim(int f) {
    switch (f) {
    case RN_VK_BC1_RGBA: case RN_VK_BC1_RGBA_SRGB:
    case RN_VK_BC2_RGBA: case RN_VK_BC2_RGBA_SRGB:
    case RN_VK_BC3_RGBA: case RN_VK_BC3_RGBA_SRGB:
    case RN_VK_BC4_R: case RN_VK_BC4_R_SNORM:
    case RN_VK_BC5_RG: case RN_VK_BC5_RG_SNORM:
    case RN_VK_BC6H_RGBF: case RN_VK_BC6H_RGBUF:
    case RN_VK_BC7_RGBA: case RN_VK_BC7_RGBA_SRGB:
        return 4;
    default:
        return rn_vk_format_texel_bytes(f) ? 1 : 0;
    }
}

unsigned rn_vk_format_texel_bytes(int f) {
    switch (f) {
    case RN_VK_R8: case RN_VK_A8: case RN_VK_STENCIL8:
    case RN_VK_R8_SNORM: case RN_VK_R8_SRGB: case RN_VK_R8U: case RN_VK_R8I:
        return 1;
    case RN_VK_RG8: case RN_VK_R16F: case RN_VK_R16: case RN_VK_DEPTH16:
    case RN_VK_RG8_SNORM: case RN_VK_R16_SNORM: case RN_VK_RG8_SRGB:
    case RN_VK_RG8U: case RN_VK_RG8I: case RN_VK_R16U: case RN_VK_R16I:
    case RN_VK_B5G6R5: case RN_VK_A1BGR5: case RN_VK_ABGR4: case RN_VK_BGR5A1:
        return 2;
    case RN_VK_DEPTH32:
    case RN_VK_RGBA8: case RN_VK_BGRA8: case RN_VK_RGBA8_SRGB: case RN_VK_BGRA8_SRGB:
    case RN_VK_RGB10A2: case RN_VK_BGR10A2: case RN_VK_RG16F: case RN_VK_RG16:
    case RN_VK_R32F: case RN_VK_R32U: case RN_VK_R32I: case RN_VK_RGBA8U:
    case RN_VK_RGBA8_SNORM: case RN_VK_RG16_SNORM: case RN_VK_RGBA8I:
    case RN_VK_RG16U: case RN_VK_RG16I: case RN_VK_RGB10A2U:
    case RN_VK_RG11B10F: case RN_VK_RGB9E5F:
        return 4;
    case RN_VK_DEPTH32_STENCIL8: case RN_VK_X32_STENCIL8:
    case RN_VK_DEPTH24_STENCIL8: case RN_VK_X24_STENCIL8:
    case RN_VK_RGBA16F: case RN_VK_RG32F: case RN_VK_RGBA16:
    case RN_VK_RGBA16_SNORM: case RN_VK_RGBA16U: case RN_VK_RGBA16I:
    case RN_VK_RG32U: case RN_VK_RG32I:
    case RN_VK_BC1_RGBA: case RN_VK_BC1_RGBA_SRGB: case RN_VK_BC4_R: case RN_VK_BC4_R_SNORM:
        return 8;
    case RN_VK_RGBA32F: case RN_VK_RGBA32U: case RN_VK_RGBA32I:
    case RN_VK_BC2_RGBA: case RN_VK_BC2_RGBA_SRGB:
    case RN_VK_BC3_RGBA: case RN_VK_BC3_RGBA_SRGB:
    case RN_VK_BC5_RG: case RN_VK_BC5_RG_SNORM:
    case RN_VK_BC6H_RGBF: case RN_VK_BC6H_RGBUF:
    case RN_VK_BC7_RGBA: case RN_VK_BC7_RGBA_SRGB:
        return 16;
    default: return 0;
    }
}
static VkFormat vk_format(int f) {
    switch (f) {
    case RN_VK_RGBA8: return VK_FORMAT_R8G8B8A8_UNORM;
    case RN_VK_BGRA8: return VK_FORMAT_B8G8R8A8_UNORM;
    case RN_VK_RGBA8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case RN_VK_RGB10A2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case RN_VK_BGR10A2: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case RN_VK_RG16F: return VK_FORMAT_R16G16_SFLOAT;
    case RN_VK_R16: return VK_FORMAT_R16_UNORM;
    case RN_VK_RG16: return VK_FORMAT_R16G16_UNORM;
    case RN_VK_RGBA16: return VK_FORMAT_R16G16B16A16_UNORM;
    case RN_VK_BGRA8_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case RN_VK_R8: case RN_VK_A8: return VK_FORMAT_R8_UNORM;
    case RN_VK_RG8: return VK_FORMAT_R8G8_UNORM;
    case RN_VK_R16F: return VK_FORMAT_R16_SFLOAT;
    case RN_VK_RGBA16F: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RN_VK_R32F: return VK_FORMAT_R32_SFLOAT;
    case RN_VK_RG32F: return VK_FORMAT_R32G32_SFLOAT;
    case RN_VK_RGBA32F: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RN_VK_R32U: return VK_FORMAT_R32_UINT;
    case RN_VK_R32I: return VK_FORMAT_R32_SINT;
    case RN_VK_RGBA8U: return VK_FORMAT_R8G8B8A8_UINT;
    case RN_VK_DEPTH16: return VK_FORMAT_D16_UNORM;
    case RN_VK_DEPTH32: return VK_FORMAT_D32_SFLOAT;
    case RN_VK_STENCIL8: return VK_FORMAT_S8_UINT;
    case RN_VK_DEPTH32_STENCIL8: case RN_VK_X32_STENCIL8: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    case RN_VK_DEPTH24_STENCIL8: case RN_VK_X24_STENCIL8: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    case RN_VK_R8_SNORM: return VK_FORMAT_R8_SNORM;
    case RN_VK_RG8_SNORM: return VK_FORMAT_R8G8_SNORM;
    case RN_VK_RGBA8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case RN_VK_R16_SNORM: return VK_FORMAT_R16_SNORM;
    case RN_VK_RG16_SNORM: return VK_FORMAT_R16G16_SNORM;
    case RN_VK_RGBA16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case RN_VK_R8_SRGB: return VK_FORMAT_R8_SRGB;
    case RN_VK_RG8_SRGB: return VK_FORMAT_R8G8_SRGB;
    case RN_VK_R8U: return VK_FORMAT_R8_UINT;
    case RN_VK_R8I: return VK_FORMAT_R8_SINT;
    case RN_VK_RG8U: return VK_FORMAT_R8G8_UINT;
    case RN_VK_RG8I: return VK_FORMAT_R8G8_SINT;
    case RN_VK_RGBA8I: return VK_FORMAT_R8G8B8A8_SINT;
    case RN_VK_R16U: return VK_FORMAT_R16_UINT;
    case RN_VK_R16I: return VK_FORMAT_R16_SINT;
    case RN_VK_RG16U: return VK_FORMAT_R16G16_UINT;
    case RN_VK_RG16I: return VK_FORMAT_R16G16_SINT;
    case RN_VK_RGBA16U: return VK_FORMAT_R16G16B16A16_UINT;
    case RN_VK_RGBA16I: return VK_FORMAT_R16G16B16A16_SINT;
    case RN_VK_RG32U: return VK_FORMAT_R32G32_UINT;
    case RN_VK_RG32I: return VK_FORMAT_R32G32_SINT;
    case RN_VK_RGBA32U: return VK_FORMAT_R32G32B32A32_UINT;
    case RN_VK_RGBA32I: return VK_FORMAT_R32G32B32A32_SINT;
    case RN_VK_RGB10A2U: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case RN_VK_B5G6R5: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case RN_VK_A1BGR5: return VK_FORMAT_R5G5B5A1_UNORM_PACK16;
    case RN_VK_ABGR4: return VK_FORMAT_R4G4B4A4_UNORM_PACK16;
    case RN_VK_BGR5A1: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case RN_VK_RG11B10F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case RN_VK_RGB9E5F: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case RN_VK_BC1_RGBA: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case RN_VK_BC1_RGBA_SRGB: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case RN_VK_BC2_RGBA: return VK_FORMAT_BC2_UNORM_BLOCK;
    case RN_VK_BC2_RGBA_SRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
    case RN_VK_BC3_RGBA: return VK_FORMAT_BC3_UNORM_BLOCK;
    case RN_VK_BC3_RGBA_SRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
    case RN_VK_BC4_R: return VK_FORMAT_BC4_UNORM_BLOCK;
    case RN_VK_BC4_R_SNORM: return VK_FORMAT_BC4_SNORM_BLOCK;
    case RN_VK_BC5_RG: return VK_FORMAT_BC5_UNORM_BLOCK;
    case RN_VK_BC5_RG_SNORM: return VK_FORMAT_BC5_SNORM_BLOCK;
    case RN_VK_BC6H_RGBF: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
    case RN_VK_BC6H_RGBUF: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case RN_VK_BC7_RGBA: return VK_FORMAT_BC7_UNORM_BLOCK;
    case RN_VK_BC7_RGBA_SRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
    default: return VK_FORMAT_UNDEFINED;
    }
}

static VkFormat vk_format_for(const rn_vk *vk, int f) {
    if ((f == RN_VK_DEPTH24_STENCIL8 || f == RN_VK_X24_STENCIL8) && vk && vk->d24s8Native)
        return VK_FORMAT_D24_UNORM_S8_UINT;
    return vk_format(f);
}

static VkImageAspectFlags image_aspect(int format) {
    switch (format) {
    case RN_VK_DEPTH16: case RN_VK_DEPTH32: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case RN_VK_STENCIL8: case RN_VK_X32_STENCIL8: case RN_VK_X24_STENCIL8: return VK_IMAGE_ASPECT_STENCIL_BIT;
    case RN_VK_DEPTH32_STENCIL8: case RN_VK_DEPTH24_STENCIL8: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

rn_vk_image *rn_vk_image_create(rn_vk *vk, int format, uint32_t w, uint32_t h) { return rn_vk_image_create3d(vk, format, w, h, 1); }
static __thread const char *g_image_err = "";
const char *rn_vk_image_last_error(void) { return g_image_err; }
uint64_t rn_vk_imgstat[3];                                     // reused, made, kept on free; read by the commit statistics
uint64_t rn_vk_fence_ticks;                                  // mach_absolute_time spent inside fence waits
int rn_vk_snap_on, rn_vk_snap_small;                           // pass-capture switches, inert until the draw path honours them
unsigned rn_vk_snap_seq;
void (*rn_vk_snap_hook)(unsigned seq, unsigned draw, uint32_t w, uint32_t h, const uint8_t *bgra);
static int stage_pool_put(rn_vk *vk, rn_vk_buffer *stage) {
    if (!stage || vk->closing || !vk_surface_recycle || vk->deviceFailed || vk->quarantined ||
        buffer_capacity(stage) < RN_VK_STAGE_POOL_MIN_BYTES || buffer_capacity(stage) > RN_VK_STAGE_POOL_BYTES) return 0;
    rn_vk_buffer *evicted[RN_VK_STAGE_POOL_COUNT];
    unsigned n = 0, slot;
    pthread_mutex_lock(&vk->renderPoolLock);
    for (;;) {
        slot = RN_VK_STAGE_POOL_COUNT;
        unsigned oldest = RN_VK_STAGE_POOL_COUNT;
        for (unsigned i = 0; i < RN_VK_STAGE_POOL_COUNT; i++) {
            if (!vk->stagePool[i]) slot = i;
            else if (oldest == RN_VK_STAGE_POOL_COUNT || vk->stagePoolAge[i] < vk->stagePoolAge[oldest]) oldest = i;
        }
        if (slot < RN_VK_STAGE_POOL_COUNT && buffer_capacity(stage) <= RN_VK_STAGE_POOL_BYTES - vk->stagePoolBytes) break;
        if (oldest == RN_VK_STAGE_POOL_COUNT) {
            pthread_mutex_unlock(&vk->renderPoolLock);
            for (unsigned i = 0; i < n; i++) buffer_destroy_async(vk, evicted[i]);
            return 0;
        }
        evicted[n++] = vk->stagePool[oldest];
        vk->stagePoolBytes -= buffer_capacity(vk->stagePool[oldest]);
        vk->stagePool[oldest] = NULL;
        vk->stagePoolAge[oldest] = 0;
        vk->stagePoolParkNs[oldest] = 0;
    }
    vk->stagePool[slot] = stage;
    vk->stagePoolAge[slot] = ++vk->imageCacheClock;
    vk->stagePoolParkNs[slot] = rn_profile_now();
    vk->stagePoolBytes += buffer_capacity(stage);
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < n; i++) buffer_destroy_async(vk, evicted[i]);
    return 1;
}

static int stage_pool_purge(rn_vk *vk) {
    rn_vk_buffer *idle[RN_VK_STAGE_POOL_COUNT];
    pthread_mutex_lock(&vk->renderPoolLock);
    const int had = vk->stagePoolBytes != 0;
    memcpy(idle, vk->stagePool, sizeof(idle));
    memset(vk->stagePool, 0, sizeof(vk->stagePool));
    memset(vk->stagePoolAge, 0, sizeof(vk->stagePoolAge));
    memset(vk->stagePoolParkNs, 0, sizeof(vk->stagePoolParkNs));
    vk->stagePoolBytes = 0;
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_STAGE_POOL_COUNT; i++) if (idle[i]) rn_vk_buffer_destroy(vk, idle[i]);
    return had;
}

static void retire_defer_framebuffer(rn_vk *vk, VkFramebuffer fb) {
    if (!vk || !fb || vk->quarantined || !vk->DestroyFramebuffer) return;
    if (!vk->retireInit) {
        vk->DestroyFramebuffer(vk->dev, fb, NULL);
        return;
    }
    pthread_mutex_lock(&vk->retireLock);
    const int inFlight = vk->retireSubmitted > vk->retireCompleted;
    const int anyActive = vk->submitHolders > 0 || vk->recordHolders > 0;
    if (!inFlight && !anyActive) {
        pthread_mutex_unlock(&vk->retireLock);
        vk->DestroyFramebuffer(vk->dev, fb, NULL);
        return;
    }
    const uint64_t afterSerial = anyActive ? (vk->retireSubmitted + 1) : vk->retireSubmitted;
    rn_vk_retired *node = calloc(1, sizeof(*node));
    if (node) {
        node->afterSerial = afterSerial;
        node->framebuffer = fb;
        if (vk->retiredTail) vk->retiredTail->next = node;
        else __atomic_store_n(&vk->retiredHead, node, __ATOMIC_RELEASE);
        vk->retiredTail = node;
    } else {
        note_retire_oom_leak("framebuffer");
    }
    pthread_mutex_unlock(&vk->retireLock);
}

static void fb_cache_clear(rn_vk *vk) {
    if (!vk || !vk->DestroyFramebuffer) return;
    VkFramebuffer dead[RN_VK_FB_CACHE_SLOTS];
    unsigned ndead = 0;
    pthread_mutex_lock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_FB_CACHE_SLOTS; i++) {
        if (vk->fbCache[i].fb) {
            dead[ndead++] = vk->fbCache[i].fb;
            memset(&vk->fbCache[i], 0, sizeof(vk->fbCache[i]));
        }
    }
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < ndead; i++) vk->DestroyFramebuffer(vk->dev, dead[i], NULL);
}

static void fb_cache_invalidate_image(rn_vk *vk, const rn_vk_image *im) {
    if (!vk || !im || !vk->DestroyFramebuffer) return;
    VkFramebuffer dead[RN_VK_FB_CACHE_SLOTS];
    unsigned ndead = 0;
    pthread_mutex_lock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_FB_CACHE_SLOTS; i++) {
        if (!vk->fbCache[i].fb) continue;
        int match = 0;
        for (uint8_t k = 0; k < vk->fbCache[i].nviews; k++) {
            if (vk->fbCache[i].imgs[k] == im) { match = 1; break; }
        }
        if (match) {
            dead[ndead++] = vk->fbCache[i].fb;
            memset(&vk->fbCache[i], 0, sizeof(vk->fbCache[i]));
        }
    }
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < ndead; i++) retire_defer_framebuffer(vk, dead[i]);
}

static void fb_cache_invalidate_rp(rn_vk *vk, VkRenderPass rp) {
    if (!vk || !rp || !vk->DestroyFramebuffer) return;
    VkFramebuffer dead[RN_VK_FB_CACHE_SLOTS];
    unsigned ndead = 0;
    pthread_mutex_lock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_FB_CACHE_SLOTS; i++) {
        if (vk->fbCache[i].fb && vk->fbCache[i].rp == rp) {
            dead[ndead++] = vk->fbCache[i].fb;
            memset(&vk->fbCache[i], 0, sizeof(vk->fbCache[i]));
        }
    }
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < ndead; i++) retire_defer_framebuffer(vk, dead[i]);
}

static VkFramebuffer fb_cache_lookup(rn_vk *vk, VkRenderPass rp, uint32_t w, uint32_t h, uint32_t layers,
                                     unsigned nviews, const VkImageView *views) {
    if (!vk || !vk->DestroyFramebuffer || nviews > 9) return VK_NULL_HANDLE;
    VkFramebuffer found = VK_NULL_HANDLE;
    pthread_mutex_lock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_FB_CACHE_SLOTS; i++) {
        if (vk->fbCache[i].fb && vk->fbCache[i].rp == rp && vk->fbCache[i].w == w &&
            vk->fbCache[i].h == h && vk->fbCache[i].layers == layers && vk->fbCache[i].nviews == nviews &&
            (!nviews || memcmp(vk->fbCache[i].views, views, nviews * sizeof(views[0])) == 0)) {
            vk->fbCache[i].lru = ++vk->fbCacheTick;
            found = vk->fbCache[i].fb;
            break;
        }
    }
    pthread_mutex_unlock(&vk->renderPoolLock);
    return found;
}

static int fb_cache_insert(rn_vk *vk, VkFramebuffer fb, VkRenderPass rp, uint32_t w, uint32_t h, uint32_t layers,
                           unsigned nviews, const VkImageView *views, const rn_vk_image *const *imgs) {
    if (!vk || !fb || !vk->DestroyFramebuffer || nviews > 9) return 0;
    VkFramebuffer evicted = VK_NULL_HANDLE;
    pthread_mutex_lock(&vk->renderPoolLock);
    int emptySlot = -1;
    unsigned slot = 0;
    uint64_t bestLru = UINT64_MAX;
    for (unsigned i = 0; i < RN_VK_FB_CACHE_SLOTS; i++) {
        if (!vk->fbCache[i].fb) { emptySlot = (int)i; break; }
        if (vk->fbCache[i].lru < bestLru) { bestLru = vk->fbCache[i].lru; slot = i; }
    }
    if (emptySlot >= 0) {
        slot = (unsigned)emptySlot;
    } else {
        evicted = vk->fbCache[slot].fb;
    }
    vk->fbCache[slot].fb = fb;
    vk->fbCache[slot].rp = rp;
    vk->fbCache[slot].w = w;
    vk->fbCache[slot].h = h;
    vk->fbCache[slot].layers = layers;
    vk->fbCache[slot].nviews = (uint8_t)nviews;
    if (nviews) {
        memcpy(vk->fbCache[slot].views, views, nviews * sizeof(views[0]));
        memcpy(vk->fbCache[slot].imgs, imgs, nviews * sizeof(imgs[0]));
    }
    vk->fbCache[slot].lru = ++vk->fbCacheTick;
    pthread_mutex_unlock(&vk->renderPoolLock);
    if (evicted) retire_defer_framebuffer(vk, evicted);
    return 1;
}

static void image_release_surface_owner(rn_vk_image *im) {
    if (!im->surfaceOwner) return;
    im->releaseSurfaceOwner(im->surfaceOwner);
    im->surfaceOwner = NULL;
    im->retainSurfaceOwner = NULL;
    im->releaseSurfaceOwner = NULL;
    im->surfaceOwnerBytes = 0;
}

static VkDeviceSize image_cache_bytes(const rn_vk_image *im) {
    VkDeviceSize total = im->allocationBytes;
    if (im->surfaceOwnerBytes > UINT64_MAX - total) return UINT64_MAX;
    total += im->surfaceOwnerBytes;
    for (unsigned i = 0; i < RN_VK_SHARED_VRAM_SLOTS; i++) {
        if (!im->sharedVram[i]) continue;
        if (im->sharedVramBytes[i] > UINT64_MAX - total) return UINT64_MAX;
        total += im->sharedVramBytes[i];
    }
    return total;
}

static void rn_sparse_image_cleanup(rn_vk_image *im);

static void image_destroy_now(rn_vk *vk, rn_vk_image *im) {
    if (!im || vk->quarantined) return;
    fb_cache_invalidate_image(vk, im);
    if (im->storeProxy) {
        rn_vk_image *proxy = im->storeProxy;
        im->storeProxy = NULL;
        image_destroy_now(vk, proxy);
    }
    if (im->bufView && vk->DestroyBufferView) vk->DestroyBufferView(vk->dev, im->bufView, NULL);
    if (im->atomicBufView) vk->DestroyBufferView(vk->dev, im->atomicBufView, NULL);
    if (im->singleFramebuffer) vk->DestroyFramebuffer(vk->dev, im->singleFramebuffer, NULL);
    if (im->clearFramebuffer) vk->DestroyFramebuffer(vk->dev, im->clearFramebuffer, NULL);
    if (im->clearPass) vk->DestroyRenderPass(vk->dev, im->clearPass, NULL);
    if (im->attachView) vk->DestroyImageView(vk->dev, im->attachView, NULL);
    if (im->depthSampleView) vk->DestroyImageView(vk->dev, im->depthSampleView, NULL);
    if (im->view) vk->DestroyImageView(vk->dev, im->view, NULL);
    for (unsigned i = 0; i < 32; i++) if (im->storageLevels[i]) vk->DestroyImageView(vk->dev, im->storageLevels[i], NULL);
    if (!im->base) {
        if (im->isSparse && im->sparseTable) rn_sparse_image_cleanup(im);
        if (im->img) vk->DestroyImage(vk->dev, im->img, NULL);
        if (im->heap) {
            rn_vk_heap *heap = im->heap;
            im->heap = NULL;
            heap_give(heap, &im->region);
            heap_release(vk, heap);
        }
        if (im->slab) slab_free(vk, im->slab, &im->slabRegion);
        if (im->mem) {
            if (!(im->memSize && image_mem_keep(vk, im->mem, im->memSize, im->memType)))
                vk->FreeMemory(vk->dev, im->mem, NULL);
            im->mem = VK_NULL_HANDLE;
            im->memSize = 0;
        }
        if (!stage_pool_put(vk, im->stage)) buffer_destroy_now(vk, im->stage);
        rn_vk_buffer *hi = im->hostImport;
        im->hostImport = NULL;
        if (hi && hi->hostImportShared) {
            pthread_mutex_lock(&vk->renderPoolLock);
            const int destroy = rn_host_import_table_release(&vk->hostImportTable, hi, NULL);
            pthread_mutex_unlock(&vk->renderPoolLock);
            if (!destroy) hi = NULL;
        }
        buffer_destroy_now(vk, hi);
        buffer_destroy_now(vk, im->hostWriteback);
        for (unsigned i = 0; i < RN_VK_SHARED_VRAM_SLOTS; i++)
            buffer_destroy_now(vk, im->sharedVram[i]);
        free(im->dirtyRects);
        image_release_surface_owner(im);
    }
    free(im);
}

static void image_destroy(rn_vk *vk, rn_vk_image *im) {
    if (!im || vk->quarantined) return;
    if (retire_try_defer(vk, NULL, im, NULL)) return;
    image_destroy_now(vk, im);
}

static void image_destroy_async(rn_vk *vk, rn_vk_image *im) {
    if (!im || vk->quarantined) return;
    if (retire_try_defer(vk, NULL, im, NULL)) return;
#ifdef __APPLE__
    if (vk->reclaimQueue && !vk->closing && !vk->deviceFailed && !rn_in_reclaim_queue) {
        if (!im->base && im->stage && stage_pool_put(vk, im->stage)) im->stage = NULL;
        dispatch_async(vk->reclaimQueue, ^{
            rn_in_reclaim_queue = 1;
            image_destroy_now(vk, im);
            rn_in_reclaim_queue = 0;
        });
        return;
    }
#endif
    image_destroy_now(vk, im);
}

static int image_has_shared_vram(const rn_vk_image *im) {
    if (!im) return 0;
    for (unsigned i = 0; i < RN_VK_SHARED_VRAM_SLOTS; i++)
        if (im->sharedVram[i]) return 1;
    return 0;
}

// Planar Y/UV video surfaces (NV12/P010: R8/R16/RG8/RG16 or secondary plane > 0)
// come from finite CVPixelBufferPools; expire them promptly on idle so consumers
// never pin dead video IOSurfaces or kernel shared-surface VRAM BOs.
static int image_is_planar_video(const rn_vk_image *im) {
    if (!im) return 0;
    return im->surfPlane > 0u ||
           im->format == RN_VK_R8 || im->format == RN_VK_R16 ||
           im->format == RN_VK_RG8 || im->format == RN_VK_RG16;
}

// Keep desktop GPU-authoritative and shared-VRAM surfaces protected across idle
// (matching navi33_shared_surface::isVramAuthoritative), while letting transient
// planar video surfaces (NV12/P010 Y/UV planes) expire promptly so consumers never
// pin dead video IOSurfaces or kernel shared-surface VRAM BOs.
static int image_holds_gpu_authority(const rn_vk_image *im) {
    if (!im || image_is_planar_video(im)) return 0;
    return im->gpuSeedValid || im->sharedVramGen != 0 ||
           im->sharedDirectBuf != NULL || image_has_shared_vram(im);
}

static size_t image_host_binding_bytes(const rn_vk_image *im) {
    if (!im) return 0;
    size_t total = 0;
    if (im->hostImport) total += im->hostImport->size;
    if (im->hostWriteback) total += im->hostWriteback->size;
    return total;
}

static size_t image_cache_host_enter_locked(rn_vk *vk, const rn_vk_image *im) {
    if (!im) return 0;
    size_t delta = 0;
    if (im->hostImport) {
        delta += im->hostImport->hostImportShared
            ? rn_host_import_table_cache_enter(&vk->hostImportTable, im->hostImport, im->hostImport->size)
            : im->hostImport->size;
    }
    if (im->hostWriteback) delta += im->hostWriteback->size;
    vk->imageCacheHostImportBytes += delta;
    return delta;
}

static size_t image_cache_host_leave_locked(rn_vk *vk, const rn_vk_image *im) {
    if (!im) return 0;
    size_t delta = 0;
    if (im->hostImport) {
        delta += im->hostImport->hostImportShared
            ? rn_host_import_table_cache_leave(&vk->hostImportTable, im->hostImport, im->hostImport->size)
            : im->hostImport->size;
    }
    if (im->hostWriteback) delta += im->hostWriteback->size;
    vk->imageCacheHostImportBytes = (vk->imageCacheHostImportBytes >= delta)
        ? (vk->imageCacheHostImportBytes - delta) : 0;
    return delta;
}

static rn_vk_buffer *host_import_release_locked(rn_vk *vk, rn_vk_buffer *b) {
    if (!b) return NULL;
    if (!b->hostImportShared) return b;
    return rn_host_import_table_release(&vk->hostImportTable, b, NULL) ? b : NULL;
}

static rn_vk_buffer *host_import_release(rn_vk *vk, rn_vk_buffer *b) {
    if (!b) return NULL;
    if (!b->hostImportShared) return b;
    pthread_mutex_lock(&vk->renderPoolLock);
    rn_vk_buffer *destroy = host_import_release_locked(vk, b);
    pthread_mutex_unlock(&vk->renderPoolLock);
    return destroy;
}
static void image_destroy_host_buffer_async(rn_vk *vk, const rn_vk_image *root, rn_vk_buffer *b);

typedef struct {
    rn_vk_buffer *hostImport;
    rn_vk_buffer *hostWriteback;
    const void *surfaceOwner;
    const void *(*retainSurfaceOwner)(const void *);
    void (*releaseSurfaceOwner)(const void *);
} rn_detached_host_bindings;

static size_t image_detach_cached_host_bindings_locked(rn_vk *vk, rn_vk_image *im, rn_detached_host_bindings *out) {
    memset(out, 0, sizeof(*out));
    if (!im || (!im->hostImport && !im->hostWriteback)) return 0;
    const size_t freed = image_cache_host_leave_locked(vk, im);
    out->hostImport = host_import_release_locked(vk, im->hostImport);
    out->hostWriteback = im->hostWriteback;
    im->hostImport = NULL;
    im->hostImportAddress = NULL;
    im->hostImportBytes = 0;
    im->hostImportRefused = 0;
    im->hostImported = 0;
    im->hostDigestValid = 0;
    im->hostWriteback = NULL;
    im->hostWritebackAddress = NULL;
    im->hostWritebackBytes = 0;
    im->hostWritebackRefused = 0;
    if (im->surfaceOwner && !im->gpuSeedValid && !im->scanoutSource && !image_has_shared_vram(im)) {
        out->surfaceOwner = im->surfaceOwner;
        out->retainSurfaceOwner = im->retainSurfaceOwner;
        out->releaseSurfaceOwner = im->releaseSurfaceOwner;
        vk->imageCacheBytes -= im->surfaceOwnerBytes;
        im->surfaceOwner = NULL;
        im->retainSurfaceOwner = NULL;
        im->releaseSurfaceOwner = NULL;
        im->surfaceOwnerBytes = 0;
    }
    return freed;
}

static void destroy_detached_host_bindings(rn_vk *vk, const rn_detached_host_bindings *d, int async) {
    rn_vk_buffer *hi = d->hostImport;
    rn_vk_buffer *hw = d->hostWriteback;
    const void *owner = d->surfaceOwner;
    const void *(*retain)(const void *) = d->retainSurfaceOwner;
    void (*release)(const void *) = d->releaseSurfaceOwner;
    if (owner && release) {
        if (hi && hw && retain) {
            buffer_bind_host_owner(hi, owner, retain, release);
            buffer_bind_host_owner(hw, owner, NULL, release);
            owner = NULL;
        } else if (hw) {
            buffer_bind_host_owner(hw, owner, NULL, release);
            owner = NULL;
        } else if (hi) {
            buffer_bind_host_owner(hi, owner, NULL, release);
            owner = NULL;
        }
    }
    if (async) {
        buffer_destroy_async(vk, hi);
        buffer_destroy_async(vk, hw);
    } else {
        rn_vk_buffer_destroy(vk, hi);
        rn_vk_buffer_destroy(vk, hw);
    }
    if (owner && release) release(owner);
}

static void image_cache_trim_host_bindings(rn_vk *vk) {
    const size_t limit = image_cache_host_import_limit(vk);
    for (;;) {
        rn_detached_host_bindings detached[16];
        unsigned dn = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        while (vk->imageCacheHostImportBytes > limit && dn < 16) {
            unsigned oldestHost = RN_VK_IMAGE_CACHE_COUNT;
            for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
                rn_vk_image *idle = vk->imageCache[i];
                if (!idle || !image_host_binding_bytes(idle)) continue;
                if (oldestHost == RN_VK_IMAGE_CACHE_COUNT ||
                    idle->cacheAge < vk->imageCache[oldestHost]->cacheAge)
                    oldestHost = i;
            }
            if (oldestHost == RN_VK_IMAGE_CACHE_COUNT) break;
            image_detach_cached_host_bindings_locked(vk, vk->imageCache[oldestHost], &detached[dn++]);
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        if (!dn) break;
        for (unsigned i = 0; i < dn; i++)
            destroy_detached_host_bindings(vk, &detached[i], 1);
    }
}

static int image_cache_purge_host_bindings(rn_vk *vk, size_t minFreeBytes) {
    int freedAny = 0;
    size_t freedBytes = 0;
    for (;;) {
        rn_detached_host_bindings detached[32];
        unsigned dn = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        if (minFreeBytes == SIZE_MAX) {
            for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT && dn < 32; i++) {
                rn_vk_image *idle = vk->imageCache[i];
                if (!idle || !image_host_binding_bytes(idle)) continue;
                freedBytes += image_detach_cached_host_bindings_locked(vk, idle, &detached[dn++]);
            }
        } else {
            while (freedBytes < minFreeBytes && dn < 32) {
                unsigned oldestHost = RN_VK_IMAGE_CACHE_COUNT;
                for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
                    rn_vk_image *idle = vk->imageCache[i];
                    if (!idle || !image_host_binding_bytes(idle)) continue;
                    if (oldestHost == RN_VK_IMAGE_CACHE_COUNT ||
                        idle->cacheAge < vk->imageCache[oldestHost]->cacheAge)
                        oldestHost = i;
                }
                if (oldestHost == RN_VK_IMAGE_CACHE_COUNT) break;
                freedBytes += image_detach_cached_host_bindings_locked(vk, vk->imageCache[oldestHost], &detached[dn++]);
            }
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        if (!dn) break;
        freedAny = 1;
        for (unsigned i = 0; i < dn; i++)
            destroy_detached_host_bindings(vk, &detached[i], 0);
        if (freedBytes >= minFreeBytes) break;
    }
    const int drained = reclaim_drain(vk);
    return freedAny || drained;
}

static int image_cache_purge(rn_vk *vk) {
    rn_vk_image *idle[RN_VK_IMAGE_CACHE_COUNT];
    pthread_mutex_lock(&vk->renderPoolLock);
    const int had_images = vk->imageCacheBytes != 0;
    memcpy(idle, vk->imageCache, sizeof(idle));
    memset(vk->imageCache, 0, sizeof(vk->imageCache));
    vk->imageCacheBytes = 0;
    vk->imageCacheStageBytes = 0;
    vk->imageCacheHostImportBytes = 0;
    rn_host_import_table_cache_clear(&vk->hostImportTable);
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) if (idle[i]) image_destroy(vk, idle[i]);
    const int had_stages = stage_pool_purge(vk);
    const int had_bufs = buf_cache_purge(vk);
    const int had_big_bufs = big_buf_cache_purge(vk);
    const int had_img_mem = img_mem_pool_purge(vk);
    const int had_uploads = upload_cache_purge(vk);
    const int purged_slabs = slab_purge_empty(vk, 0, 0);
    const int drained = reclaim_drain(vk);
    return had_images || had_stages || had_bufs || had_big_bufs || had_img_mem || had_uploads || purged_slabs || drained;
}

static int bounce_reclaim_idle(rn_vk *vk, uint64_t nowNs, uint64_t ttlNs);

static void shared_surface_release_id(rn_vk *vk, uint32_t surfId) {
    if (!vk || !surfId || !vk->bridgeSharedSurfaceV2 || vk->closing || vk->quarantined || vk->deviceFailed)
        return;
    struct rn_uc_shared_surface_req_v2 req = {
        .op = RN_SHARED_SURF_RELEASE,
        .iosurface_id = surfId,
    };
    struct rn_uc_shared_surface_resp_v2 resp = {0};
    (void)vk->bridgeSharedSurfaceV2(&req, &resp);
}

static void image_cache_trim_shared_backup_slots(rn_vk *vk) {
    rn_vk_buffer *toDrop[RN_VK_IMAGE_CACHE_COUNT];
    unsigned n = 0;
    pthread_mutex_lock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
        rn_vk_image *idle = vk->imageCache[i];
        if (!idle) continue;
        unsigned liveCount = 0;
        for (unsigned s = 0; s < RN_VK_SHARED_VRAM_SLOTS; s++)
            if (idle->sharedVram[s]) liveCount++;
        if (liveCount <= 1u) continue;
        // Keep the most recently inserted slot (prior to sharedVramNext) and any
        // slot referenced by sharedDirectBuf; drop older ping-pong duplicates.
        const unsigned keepSlot = (idle->sharedVramNext + RN_VK_SHARED_VRAM_SLOTS - 1u) % RN_VK_SHARED_VRAM_SLOTS;
        for (unsigned s = 0; s < RN_VK_SHARED_VRAM_SLOTS; s++) {
            if (!idle->sharedVram[s] || s == keepSlot || idle->sharedVram[s] == idle->sharedDirectBuf)
                continue;
            toDrop[n++] = idle->sharedVram[s];
            vk->imageCacheBytes -= idle->sharedVramBytes[s];
            idle->sharedVram[s] = NULL;
            idle->sharedVramToken[s] = 0;
            idle->sharedVramBytes[s] = 0;
            if (n >= RN_VK_IMAGE_CACHE_COUNT) break;
        }
        if (n >= RN_VK_IMAGE_CACHE_COUNT) break;
    }
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < n; i++) buffer_destroy_async(vk, toDrop[i]);
}

// Periodic & memory-pressure dynamic cache shrinker:
//  1. Probes a bounded batch of cached IOSurfaces outside renderPoolLock and immediately
//     reaps entries whose backing IOSurface has already been destroyed.
//  2. Reaps cached images parked unused >= imageTtlNs (also freeing their staging buffers
//     directly rather than re-parking them into stagePool).
//  3. Detaches wired hostImport / hostWriteback userptr bindings parked >= hostImportTtlNs
//     to return wired host RAM promptly while keeping the VRAM image warm a little longer.
//  4. Reaps idle stagePool buffers parked >= stageTtlNs, optional aux caches, and empty slabs.
static int rn_vk_reclaim_idle(rn_vk *vk, uint64_t nowNs, uint64_t imageTtlNs,
                              uint64_t hostImportTtlNs, uint64_t stageTtlNs, int purgeAuxCaches) {
    if (!vk || vk->quarantined || vk->deviceFailed || !nowNs) return 0;
    int reclaimed = 0;

    // 1. Lock-free dead IOSurface probe on a bounded rolling slice of imageCache[].
    const rn_vk_surface_alive_fn alive = atomic_load_explicit(&surface_alive_fn, memory_order_acquire);
    if (alive) {
        struct { unsigned slot; uint32_t surfId; rn_vk_image *im; } probes[RN_VK_RECLAIM_ALIVE_BATCH];
        unsigned pn = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        const unsigned start = vk->reclaimProbeCursor % RN_VK_IMAGE_CACHE_COUNT;
        unsigned scanned = 0;
        for (; scanned < RN_VK_IMAGE_CACHE_COUNT && pn < RN_VK_RECLAIM_ALIVE_BATCH; scanned++) {
            const unsigned idx = (start + scanned) % RN_VK_IMAGE_CACHE_COUNT;
            rn_vk_image *idle = vk->imageCache[idx];
            if (idle && idle->surfId) {
                probes[pn].slot = idx;
                probes[pn].surfId = idle->surfId;
                probes[pn].im = idle;
                pn++;
            }
        }
        vk->reclaimProbeCursor = (start + (scanned ? scanned : 1u)) % RN_VK_IMAGE_CACHE_COUNT;
        pthread_mutex_unlock(&vk->renderPoolLock);

        unsigned deadCount = 0;
        for (unsigned i = 0; i < pn; i++) {
            if (!alive(probes[i].surfId)) {
                probes[deadCount++] = probes[i];
            }
        }
        if (deadCount) {
            rn_vk_image *deadImgs[RN_VK_RECLAIM_ALIVE_BATCH];
            unsigned dn = 0;
            pthread_mutex_lock(&vk->renderPoolLock);
            for (unsigned i = 0; i < deadCount; i++) {
                const unsigned slot = probes[i].slot;
                rn_vk_image *idle = vk->imageCache[slot];
                if (idle && idle == probes[i].im && idle->surfId == probes[i].surfId) {
                    vk->imageCache[slot] = NULL;
                    vk->imageCacheBytes -= image_cache_bytes(idle);
                    if (idle->stage) vk->imageCacheStageBytes -= buffer_capacity(idle->stage);
                    image_cache_host_leave_locked(vk, idle);
                    deadImgs[dn++] = idle;
                }
            }
            pthread_mutex_unlock(&vk->renderPoolLock);
            uint32_t deadSids[RN_VK_RECLAIM_ALIVE_BATCH];
            unsigned deadSidCount = 0;
            for (unsigned i = 0; i < dn; i++) {
                const uint32_t deadSid = deadImgs[i]->sharedExported ? deadImgs[i]->surfId : 0u;
                if (deadSid) {
                    int dup = 0;
                    for (unsigned j = 0; j < deadSidCount; j++) {
                        if (deadSids[j] == deadSid) { dup = 1; break; }
                    }
                    if (!dup && deadSidCount < RN_VK_RECLAIM_ALIVE_BATCH)
                        deadSids[deadSidCount++] = deadSid;
                }
                rn_vk_buffer *st = deadImgs[i]->stage;
                deadImgs[i]->stage = NULL;
                if (st) st->noCache = 1;
                rn_vk_buffer_destroy(vk, st);
                image_destroy(vk, deadImgs[i]);
                reclaimed = 1;
            }
            for (unsigned i = 0; i < deadSidCount; i++)
                shared_surface_release_id(vk, deadSids[i]);
        }
    }

    // 2. TTL sweep over imageCache[]: expire whole idle images, or detach idle host bindings.
    for (;;) {
        rn_vk_image *expiredImgs[32];
        rn_detached_host_bindings expiredHosts[32];
        unsigned en = 0, hn = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT && en < 32 && hn < 32; i++) {
            rn_vk_image *idle = vk->imageCache[i];
            if (!idle) continue;
            const int hasPark = idle->cacheParkNs && nowNs > idle->cacheParkNs;
            const uint64_t ageNs = hasPark ? (nowNs - idle->cacheParkNs) : 0ull;
            const uint64_t effImageTtlNs = (image_is_planar_video(idle) && hostImportTtlNs < imageTtlNs)
                ? hostImportTtlNs : imageTtlNs;
            const int imgExpired = (effImageTtlNs == 0) || (hasPark && ageNs >= effImageTtlNs);
            const int hostExpired = (hostImportTtlNs == 0) || (hasPark && ageNs >= hostImportTtlNs);
            if (imgExpired && !image_holds_gpu_authority(idle)) {
                vk->imageCache[i] = NULL;
                vk->imageCacheBytes -= image_cache_bytes(idle);
                if (idle->stage) vk->imageCacheStageBytes -= buffer_capacity(idle->stage);
                image_cache_host_leave_locked(vk, idle);
                expiredImgs[en++] = idle;
            } else if (hostExpired && image_host_binding_bytes(idle) > 0) {
                image_detach_cached_host_bindings_locked(vk, idle, &expiredHosts[hn++]);
            }
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        if (!en && !hn) break;
        reclaimed = 1;
        for (unsigned i = 0; i < en; i++) {
            rn_vk_buffer *st = expiredImgs[i]->stage;
            expiredImgs[i]->stage = NULL;
            if (st) st->noCache = 1;
            rn_vk_buffer_destroy(vk, st);
            image_destroy(vk, expiredImgs[i]);
        }
        for (unsigned i = 0; i < hn; i++)
            destroy_detached_host_bindings(vk, &expiredHosts[i], 0);
        if (en < 32 && hn < 32) break;
    }

    // 3. TTL sweep over stagePool[].
    {
        rn_vk_buffer *expiredStages[RN_VK_STAGE_POOL_COUNT];
        unsigned sn = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        for (unsigned i = 0; i < RN_VK_STAGE_POOL_COUNT; i++) {
            if (!vk->stagePool[i]) continue;
            const int stageExpired = (stageTtlNs == 0) ||
                (vk->stagePoolParkNs[i] && nowNs > vk->stagePoolParkNs[i] &&
                 nowNs - vk->stagePoolParkNs[i] >= stageTtlNs);
            if (stageExpired) {
                expiredStages[sn++] = vk->stagePool[i];
                vk->stagePoolBytes -= buffer_capacity(vk->stagePool[i]);
                vk->stagePool[i] = NULL;
                vk->stagePoolAge[i] = 0;
                vk->stagePoolParkNs[i] = 0;
            }
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        for (unsigned i = 0; i < sn; i++) {
            expiredStages[i]->noCache = 1;
            rn_vk_buffer_destroy(vk, expiredStages[i]);
            reclaimed = 1;
        }
    }

    // 3b. TTL sweep over bigBufCache[] and imgMemPool[].
    {
        rn_vk_buffer *expiredBig[RN_BIG_BUF_CACHE_SLOTS];
        unsigned bn = 0;
        VkDeviceMemory expiredMem[RN_IMG_MEM_POOL_SLOTS];
        unsigned mn = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        for (unsigned i = 0; i < vk->bigBufCacheCount; ) {
            if (vk->bigBufCacheParkNs[i] && nowNs > vk->bigBufCacheParkNs[i] &&
                nowNs - vk->bigBufCacheParkNs[i] >= stageTtlNs) {
                expiredBig[bn++] = vk->bigBufCache[i];
                vk->bigBufCacheBytes -= buffer_capacity(vk->bigBufCache[i]);
                const unsigned last = --vk->bigBufCacheCount;
                vk->bigBufCache[i] = vk->bigBufCache[last];
                vk->bigBufCacheParkNs[i] = vk->bigBufCacheParkNs[last];
                vk->bigBufCache[last] = NULL;
                vk->bigBufCacheParkNs[last] = 0;
            } else {
                i++;
            }
        }
        for (unsigned i = 0; i < vk->imgMemPoolCount; ) {
            if (vk->imgMemPool[i].parkNs && nowNs > vk->imgMemPool[i].parkNs &&
                nowNs - vk->imgMemPool[i].parkNs >= imageTtlNs) {
                expiredMem[mn++] = vk->imgMemPool[i].mem;
                vk->imgMemPoolBytes -= vk->imgMemPool[i].size;
                const unsigned last = --vk->imgMemPoolCount;
                vk->imgMemPool[i] = vk->imgMemPool[last];
                memset(&vk->imgMemPool[last], 0, sizeof(vk->imgMemPool[last]));
            } else {
                i++;
            }
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        for (unsigned i = 0; i < bn; i++) {
            expiredBig[i]->noCache = 1;
            rn_vk_buffer_destroy(vk, expiredBig[i]);
            reclaimed = 1;
        }
        for (unsigned i = 0; i < mn; i++) {
            vk->FreeMemory(vk->dev, expiredMem[i], NULL);
            reclaimed = 1;
        }
    }

    if (purgeAuxCaches) {
        if (buf_cache_purge(vk)) reclaimed = 1;
        if (big_buf_cache_purge(vk)) reclaimed = 1;
        if (img_mem_pool_purge(vk)) reclaimed = 1;
        if (upload_cache_purge(vk)) reclaimed = 1;
    }
    if (bounce_reclaim_idle(vk, nowNs, purgeAuxCaches >= 2 ? 0 : stageTtlNs)) reclaimed = 1;
    if (purgeAuxCaches >= 2) image_cache_trim_shared_backup_slots(vk);
    if (slab_purge_empty(vk, nowNs, purgeAuxCaches ? 0 : imageTtlNs)) reclaimed = 1;
    return reclaimed;
}

static uint32_t mip_size(uint32_t size, uint32_t level) {
    const uint32_t reduced = size >> level;
    return reduced ? reduced : 1;
}

// A 2D view of one Z plane of a 3D image: the generic host mirror addresses a 3D mip as one volume, so such a view has no host path.
static int is_3d_slice_view(const rn_vk_image *im) {
    return im && im->base && im->base->viewType == VK_IMAGE_VIEW_TYPE_3D && im->viewType != VK_IMAGE_VIEW_TYPE_3D;
}
// The raw host mirror is a packed copy of the texels: it exists for single-sample images that are not a combined depth/stencil pair.
static int image_allows_raw_mirror(const rn_vk_image *im) {
    const rn_vk_image *r = im->base ? im->base : im;
    return r->samples == VK_SAMPLE_COUNT_1_BIT && r->aspect != (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
}
static VkExtent3D mip_extent(const rn_vk_image *root, uint32_t level) {
    return (VkExtent3D){mip_size(root->w, level), mip_size(root->h, level), mip_size(root->d, level)};
}

static size_t mip_slice_bytes(const rn_vk_image *root, uint32_t level) {
    const VkExtent3D e = mip_extent(root, level);
    const uint32_t bd = rn_vk_format_block_dim(root->format);
    const uint32_t bw = bd > 1 ? (e.width + bd - 1) / bd : e.width;
    const uint32_t bh = bd > 1 ? (e.height + bd - 1) / bd : e.height;
    return (size_t)bw * bh * e.depth * root->texel;
}

static size_t mip_offset(const rn_vk_image *root, uint32_t level) {
    size_t offset = 0;
    for (uint32_t mip = 0; mip < level; mip++) offset += (mip_slice_bytes(root, mip) * root->layers + 15) & ~(size_t)15;
    return offset;
}

static VkImageSubresourceRange image_range(const rn_vk_image *im) {
    return (VkImageSubresourceRange){im->aspect, im->level, im->levels, im->layer, im->layers};
}

static VkImageSubresourceLayers image_subresource(const rn_vk_image *im) {
    return (VkImageSubresourceLayers){im->aspect, im->level, im->layer, im->layers};
}

static VkImageViewType image_view_type(rn_vk_image_type type) {
    switch (type) {
    case RN_IMAGE_1D: return VK_IMAGE_VIEW_TYPE_1D;
    case RN_IMAGE_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case RN_IMAGE_2D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case RN_IMAGE_3D: return VK_IMAGE_VIEW_TYPE_3D;
    case RN_IMAGE_CUBE: return VK_IMAGE_VIEW_TYPE_CUBE;
    case RN_IMAGE_CUBE_ARRAY: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

static VkImageType image_storage_type(VkImageViewType view) {
    switch (view) {
    case VK_IMAGE_VIEW_TYPE_1D: case VK_IMAGE_VIEW_TYPE_1D_ARRAY: return VK_IMAGE_TYPE_1D;
    case VK_IMAGE_VIEW_TYPE_3D: return VK_IMAGE_TYPE_3D;
    default: return VK_IMAGE_TYPE_2D;
    }
}

static int cube_view(VkImageViewType type) {
    return type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
}

static int valid_view_layers(const rn_vk *vk, VkImageViewType type, uint32_t layers) {
    if (!layers) return 0;
    if (type == VK_IMAGE_VIEW_TYPE_CUBE) return layers == 6;
    if (type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) return vk->cubeArray && layers % 6 == 0;
    return type == VK_IMAGE_VIEW_TYPE_1D_ARRAY || type == VK_IMAGE_VIEW_TYPE_2D_ARRAY || layers == 1;
}

static int swizzle_is_identity(const unsigned swizzle[4]) {
    if (!swizzle) return 1;
    static const unsigned identity[4] = {
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A
    };
    for (int i = 0; i < 4; i++)
        if (swizzle[i] != VK_COMPONENT_SWIZZLE_IDENTITY && swizzle[i] != identity[i]) return 0;
    return 1;
}

static int canonicalize_swizzle(const unsigned swizzle[4], unsigned out[4]) {
    if (!swizzle || swizzle_is_identity(swizzle)) {
        memset(out, 0, sizeof(unsigned) * 4);
        return 0;
    }
    memcpy(out, swizzle, sizeof(unsigned) * 4);
    return 1;
}

static VkComponentMapping image_view_components(int format, const unsigned swizzle[4], int has_swizzle) {
    if (format != RN_VK_A8) {
        if (!has_swizzle)
            return (VkComponentMapping){VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
        return (VkComponentMapping){swizzle[0], swizzle[1], swizzle[2], swizzle[3]};
    }
    static const VkComponentSwizzle base[4] = {
        VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R
    };
    if (!has_swizzle) return (VkComponentMapping){base[0], base[1], base[2], base[3]};
    VkComponentSwizzle mapped[4];
    for (int i = 0; i < 4; i++) {
        switch (swizzle[i]) {
        case VK_COMPONENT_SWIZZLE_IDENTITY: mapped[i] = base[i]; break;
        case VK_COMPONENT_SWIZZLE_ZERO: mapped[i] = VK_COMPONENT_SWIZZLE_ZERO; break;
        case VK_COMPONENT_SWIZZLE_ONE: mapped[i] = VK_COMPONENT_SWIZZLE_ONE; break;
        case VK_COMPONENT_SWIZZLE_A: mapped[i] = VK_COMPONENT_SWIZZLE_R; break;
        default: mapped[i] = VK_COMPONENT_SWIZZLE_ZERO; break;
        }
    }
    return (VkComponentMapping){mapped[0], mapped[1], mapped[2], mapped[3]};
}

static int prepare_image_storage(rn_vk *vk, rn_vk_image *im, VkMemoryRequirements mr, rn_vk_heap *heap, uint64_t offset) {
    if (!im->mem && !im->heap && !im->slab) {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize bindOffset = 0;
        VkDeviceSize memSize = 0;
        uint32_t memType = 0;
        rn_vk_slab *slab = NULL;
        if (heap) {
            if (!heap_take(vk, heap, mr, offset, &im->region)) { g_image_err = "heap space or memory type"; return 0; }
            memory = heap->memory;
            bindOffset = im->region.offset;
        } else if (!im->hostTransfer && slab_alloc(vk, mr, 0, 1, &slab, &im->slabRegion)) {
            memory = slab->memory;
            bindOffset = im->slabRegion.offset;
        } else {
            const int mt = im->hostTransfer
                ? host_memory_type(vk, mr.memoryTypeBits)
                : device_local_memory_type(vk, mr.memoryTypeBits);
            if (mt < 0) { g_image_err = im->hostTransfer ? "no host-visible memory type" : "no device-local memory type"; return 0; }
            memType = (uint32_t)mt;
            if (image_mem_alloc(vk, mr.size, memType, &memory, &memSize) != VK_SUCCESS) {
                g_image_err = "vkAllocateMemory of the image";
                return 0;
            }
        }
        if (vk->BindImageMemory(vk->dev, im->img, memory, bindOffset) != VK_SUCCESS) {
            g_image_err = "vkBindImageMemory";
            if (heap) heap_give(heap, &im->region);
            else if (slab) slab_free(vk, slab, &im->slabRegion);
            else vk->FreeMemory(vk->dev, memory, NULL);
            return 0;
        }
        if (heap) { im->heap = heap; heap_retain(heap); }
        else if (slab) im->slab = slab;
        else { im->mem = memory; im->memSize = memSize; im->memType = memType; }
    }
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = im->viewType, .format = im->fmt, .subresourceRange = image_range(im),
        .components = image_view_components(im->format, im->swizzle, im->hasSwizzle)};
    if (vk->CreateImageView(vk->dev, &vci, NULL, &im->view) != VK_SUCCESS) {
        g_image_err = "vkCreateImageView";
        return 0;
    }
    return 1;
}

static VkImageView image_attachment_view(rn_vk *vk, rn_vk_image *im) {
    if (!im) return VK_NULL_HANDLE;
    if (!im->hasSwizzle) return im->view;
    if (im->attachView) return im->attachView;
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = im->viewType, .format = im->fmt, .subresourceRange = image_range(im),
        .components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                       VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY}};
    if (vk->CreateImageView(vk->dev, &vci, NULL, &im->attachView) != VK_SUCCESS)
        im->attachView = VK_NULL_HANDLE;
    return im->attachView;
}

static VkImageView image_sampled_view(rn_vk *vk, rn_vk_image *im) {
    if (!im) return VK_NULL_HANDLE;
    rn_vk_image *root = im->base ? im->base : im;
    if (root->sharedDirectBuf && root->sharedDirectBuf->sharedView &&
        im->viewType == VK_IMAGE_VIEW_TYPE_2D) {
        const int sel = rn_shared_direct_view_select(
            im->hasSwizzle, im->level, im->levels, im->layer, im->layers,
            (uint32_t)im->fmt, (uint32_t)root->sharedDirectBuf->sharedImgFmt,
            (uint32_t)root->sharedDirectBuf->sharedAltFmt);
        if (sel == 1) return root->sharedDirectBuf->sharedView;
        if (sel == 2 && root->sharedDirectBuf->sharedAltView)
            return root->sharedDirectBuf->sharedAltView;
    }
    if (im->aspect != (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return im->view;
    if (im->depthSampleView) return im->depthSampleView;
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = im->viewType, .format = im->fmt,
        .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, im->level, im->levels, im->layer, im->layers},
        .components = image_view_components(im->format, im->swizzle, im->hasSwizzle)};
    if (vk->CreateImageView(vk->dev, &vci, NULL, &im->depthSampleView) != VK_SUCCESS)
        im->depthSampleView = VK_NULL_HANDLE;
    return im->depthSampleView;
}

static VkImageUsageFlags color_target_usage(const rn_vk *vk) {
    return VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (vk->fetchInputLimit ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0);
}
// A live IOSurface object can remain idle without reserving GPU VM leaf pages.
static int realize_surface(rn_vk *vk, rn_vk_image *root) {
    if (root->view) return 1;
    VkMemoryRequirements requirements;
    vk->GetImageMemoryRequirements(vk->dev, root->img, &requirements);
    if (prepare_image_storage(vk, root, requirements, NULL, 0)) return 1;
    return image_cache_purge(vk) && prepare_image_storage(vk, root, requirements, NULL, 0);
}

static int srgb_unorm_pair(VkFormat fmt, VkFormat out[2]) {
    switch (fmt) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        out[0] = VK_FORMAT_B8G8R8A8_UNORM;
        out[1] = VK_FORMAT_B8G8R8A8_SRGB;
        return 2;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
        out[0] = VK_FORMAT_R8G8B8A8_UNORM;
        out[1] = VK_FORMAT_R8G8B8A8_SRGB;
        return 2;
    default:
        return 0;
    }
}

static int rn_vk_format_supports_host_transfer(rn_vk *vk, VkFormat fmt) {
    if (!vk || !vk->hostImageCopy || !vk->GetPhysicalDeviceFormatProperties2 || fmt == VK_FORMAT_UNDEFINED)
        return 0;
    VkFormatProperties3 fp3 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 fp2 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &fp3};
    vk->GetPhysicalDeviceFormatProperties2(vk->pd, fmt, &fp2);
    return (fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT) != 0;
}

static rn_vk_image *image_create(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d, unsigned texel,
    VkSampleCountFlagBits samples, uint32_t levels, uint32_t layers, VkImageViewType type, rn_vk_heap *heap, uint64_t offset,
    rn_vk_size_alignment *requirements, int lazy_staging, const unsigned swizzle[4], uint32_t mtl_usage) {
    rn_vk_image *im = calloc(1, sizeof(*im));
    if (!im) return NULL;
    im->format = format;
    im->mtlUsage = mtl_usage;
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    im->hasSwizzle = canonicalize_swizzle(swizzle, im->swizzle);
    im->lazySurface = lazy_staging;
    im->samples = samples;
    im->aspect = image_aspect(format);
    im->viewType = type;
    im->levels = levels;
    im->layers = layers;
    im->fmt = vk_format_for(vk, format); im->w = w; im->h = h; im->d = d; im->texel = texel;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, im->fmt, &fp);
    const VkFormatFeatureFlags f = fp.optimalTilingFeatures;
    const int color = im->aspect == VK_IMAGE_ASPECT_COLOR_BIT;
    const VkFormatFeatureFlags need = (color ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT : VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((f & need) != need) { g_image_err = "format features"; goto fail; }
    const int wantStorage = (mtl_usage == RN_VK_IMG_USAGE_UNKNOWN) || ((mtl_usage & RN_VK_IMG_USAGE_SHADER_WRITE) != 0);
    const int wantRenderTarget = (mtl_usage == RN_VK_IMG_USAGE_UNKNOWN) || ((mtl_usage & RN_VK_IMG_USAGE_RENDER_TARGET) != 0);
    const int wantPixelFormatView = (mtl_usage & RN_VK_IMG_USAGE_PIXEL_FORMAT_VIEW) != 0;
    const int wantMutable = color && (mtl_usage == RN_VK_IMG_USAGE_UNKNOWN || wantPixelFormatView || lazy_staging == 1);
    im->storage = color && wantStorage && format != RN_VK_A8 && samples == VK_SAMPLE_COUNT_1_BIT && !im->hasSwizzle && (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    // Swizzled color images still attach through image_attachment_view()'s identity-swizzle view.
    im->color = color && wantRenderTarget && format != RN_VK_A8 && (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    im->linearBlit = (f & blit) == blit;
    const int allowCube = cube_view(type) || (type == VK_IMAGE_VIEW_TYPE_2D_ARRAY && w == h && layers >= 6 && samples == VK_SAMPLE_COUNT_1_BIT && color);
    const int allow3dSlice = type == VK_IMAGE_VIEW_TYPE_3D && color && samples == VK_SAMPLE_COUNT_1_BIT;
    VkFormat pairFormats[2];
    VkImageFormatListCreateInfo fmtList = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .viewFormatCount = 2,
        .pViewFormats = pairFormats,
    };
    // Narrow MUTABLE_FORMAT_BIT with VK_KHR_image_format_list for sRGB/UNORM pairs
    // when full PixelFormatView reinterpretation wasn't requested, so RADV retains DCC.
    const int useFmtList = wantMutable && !wantPixelFormatView &&
        vk->apiVersion >= VK_API_VERSION_1_2 && srgb_unorm_pair(im->fmt, pairFormats) == 2;
    // Enable Vulkan 1.4 hostImageCopy only on CPU-accessible sampled-only color textures
    // (<= 16 MiB) so render targets and storage images retain full device-local DCC/HTILE.
    int tryHostTransfer = vk->hostImageCopy && vk->CopyMemoryToImage && vk->CopyImageToMemory &&
        vk->TransitionImageLayout && !lazy_staging && !heap && !requirements &&
        color && samples == VK_SAMPLE_COUNT_1_BIT && !im->hasSwizzle &&
        mtl_usage != RN_VK_IMG_USAGE_UNKNOWN && !wantRenderTarget && !wantStorage &&
        image_allows_raw_mirror(im) && mip_offset(im, im->levels) <= (16u << 20) &&
        rn_vk_format_supports_host_transfer(vk, im->fmt);
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = useFmtList ? &fmtList : NULL,
                             .imageType = image_storage_type(type), .format = im->fmt, .extent = {w, h, d}, .mipLevels = levels, .arrayLayers = im->layers,
                             .samples = samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                             .flags = (wantMutable ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0) | (heap || requirements ? VK_IMAGE_CREATE_ALIAS_BIT : 0) |
                                 (allowCube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) |
                                 (allow3dSlice ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0),
                             .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                 ((f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ? VK_IMAGE_USAGE_SAMPLED_BIT : 0) |
                                 (im->storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0) | (im->color ? color_target_usage(vk) : 0) |
                                 (color ? 0 : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) |
                                 (tryHostTransfer ? VK_IMAGE_USAGE_HOST_TRANSFER_BIT : 0)};
    VkImageFormatProperties limits;
    if (vk->GetPhysicalDeviceImageFormatProperties(vk->pd, ici.format, ici.imageType, ici.tiling, ici.usage, ici.flags, &limits) != VK_SUCCESS ||
        !(limits.sampleCounts & samples) || levels > limits.maxMipLevels || im->layers > limits.maxArrayLayers ||
        w > limits.maxExtent.width || h > limits.maxExtent.height || d > limits.maxExtent.depth) {
        if (tryHostTransfer) {
            tryHostTransfer = 0;
            ici.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
        }
        // Retry without optional 3D-slice / cube-compat flags if the format doesn't allow them.
        ici.flags &= ~(VkImageCreateFlags)(VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT | (!cube_view(type) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0));
        if (type == VK_IMAGE_VIEW_TYPE_3D) { im->color = 0; ici.usage &= ~(VkImageUsageFlags)(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT); }
        if (vk->GetPhysicalDeviceImageFormatProperties(vk->pd, ici.format, ici.imageType, ici.tiling, ici.usage, ici.flags, &limits) != VK_SUCCESS ||
            !(limits.sampleCounts & samples) || levels > limits.maxMipLevels || im->layers > limits.maxArrayLayers ||
            w > limits.maxExtent.width || h > limits.maxExtent.height || d > limits.maxExtent.depth) {
            g_image_err = "format, sample count, subresources or extent";
            goto fail;
        }
    }
    if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) {
        if (!tryHostTransfer) { g_image_err = "vkCreateImage"; goto fail; }
        tryHostTransfer = 0;
        ici.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
        if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) { g_image_err = "vkCreateImage"; goto fail; }
    }
    im->hostTransfer = tryHostTransfer ? 1u : 0u;
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->dev, im->img, &mr);
    im->allocationBytes = mr.size;
    if (requirements) { *requirements = heap_requirements(vk, mr); goto fail; }
    if (lazy_staging == 1) return im;
    if (!prepare_image_storage(vk, im, mr, heap, offset)) {
        if (tryHostTransfer) {
            vk->DestroyImage(vk->dev, im->img, NULL);
            im->img = VK_NULL_HANDLE;
            im->hostTransfer = 0;
            tryHostTransfer = 0;
            ici.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
            if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) { g_image_err = "vkCreateImage"; goto fail; }
            vk->GetImageMemoryRequirements(vk->dev, im->img, &mr);
            im->allocationBytes = mr.size;
            if (!prepare_image_storage(vk, im, mr, heap, offset)) goto fail;
        } else {
            goto fail;
        }
    }
    if (!lazy_staging && !im->hostTransfer && image_allows_raw_mirror(im)) {
        im->stage = rn_vk_buffer_create(vk, mip_offset(im, im->levels));
        if (!im->stage) { g_image_err = "the host copy of the image (buffer allocation failed)"; goto fail; }
        if (im->stage->slab) atomic_store_explicit(&im->stageNeedsZero, 1, memory_order_release);
        im->allocationBytes += buffer_capacity(im->stage);
    }
    return im;
fail:
    image_destroy(vk, im);
    return NULL;
}

rn_vk_image *rn_vk_image_create3d(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d) {
    return rn_vk_image_create_samples(vk, format, w, h, d, 1);
}

int rn_vk_supports_sample_count(rn_vk *vk, uint32_t samples) {
    return vk && samples && !(samples & (samples - 1)) && (vk->sampleCounts & samples);
}

int rn_vk_supports_bc(const rn_vk *vk) {
    return vk && vk->textureCompressionBC != 0;
}

rn_vk_image *rn_vk_image_create_samples(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d, uint32_t samples) {
    return rn_vk_image_create_layout(vk, format, w, h, d, samples, 1, 1, d > 1 ? RN_IMAGE_3D : RN_IMAGE_2D);
}

static int valid_image_layout(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d, uint32_t samples, uint32_t levels,
    uint32_t layers, VkImageViewType type) {
    uint32_t max_extent = w > h ? w : h;
    if (d > max_extent) max_extent = d;
    const unsigned bdim = rn_vk_format_block_dim(format);
    if (!bdim || format == RN_VK_X32_STENCIL8 || format == RN_VK_X24_STENCIL8) return 0;
    if (bdim > 1 && (!vk->textureCompressionBC || image_storage_type(type) != VK_IMAGE_TYPE_2D || samples > 1)) return 0;
    return rn_vk_format_texel_bytes(format) && w && h && d && levels && levels <= 32 && (max_extent >> (levels - 1)) &&
        rn_vk_supports_sample_count(vk, samples) && valid_view_layers(vk, type, layers) &&
        (image_storage_type(type) != VK_IMAGE_TYPE_1D || (h == 1 && samples == 1)) &&
        (type == VK_IMAGE_VIEW_TYPE_3D ? samples == 1 && image_aspect(format) == VK_IMAGE_ASPECT_COLOR_BIT : d == 1) &&
        (!cube_view(type) || (w == h && samples == 1)) && (samples == 1 || levels == 1);
}

static void clear_image_upload(rn_vk_image *im) {
    im->dirty = 0;
    im->dirtyFirst = im->dirtyEnd = im->dirtyRectCount = 0;
}

static rn_vk_image *init_image_contents(rn_vk_image *image) {
    if (image && image->stage) {
        // A mirror that is valid is the content of the surface as of the last sync: it is the baseline of the next comparison and must not
        // be wiped. Surface images with an invalid mirror are populated by syncFromSurface or cleared as write-only targets, so zeroing
        // their staging buffer here is unnecessary. Non-surface images are zeroed and marked for upload.
        if (!image->mirrorValid && !image->surfId) {
            memset(rn_vk_buffer_contents(image->stage), 0, buffer_capacity(image->stage));
            image->dirty = 1;
            image->dirtyFirst = 0;
            image->dirtyEnd = 0;
        }
        if (!image->surfId || image->mirrorValid) {
            image->gpuSeedValid = 0;
            image->hostStale = 0;
        }
        image->deferReadback = 0;
    }
    return image;
}

// A cached image whose surface is gone can be handed to a new surface. Recycling is off without the alive
// callback or with RN_VK_SURFACE_RECYCLE=0, and only when the card has nothing left to finish: the donor's
// last use must be retired.
static rn_vk_surface_alive_fn surface_recycle_alive(void) {
    if (!vk_surface_recycle) return NULL;
    return atomic_load_explicit(&surface_alive_fn, memory_order_acquire);
}

static int recycle_idle(rn_vk *vk) {
    if (!vk->retireInit) return 1;
    pthread_mutex_lock(&vk->retireLock);
    const int idle = vk->retireSubmitted == vk->retireCompleted;
    pthread_mutex_unlock(&vk->retireLock);
    return idle;
}

// A retained surface or authoritative GPU content keeps the cached image with its original backing.
// The alive callback runs only for a candidate that passes this and every other test.
static int image_recyclable_candidate(const rn_vk_image *idle) {
    return idle->surfId && !idle->gpuSeedValid && !idle->surfaceOwner;
}

// The host copy of a retired or dead surface's image can serve a new image whose staging need is close to its size.
static rn_vk_buffer *stage_take_recycled(rn_vk *vk, size_t bytes) {
    if (bytes < RN_VK_STAGE_POOL_MIN_BYTES || !vk_surface_recycle) return NULL;
    rn_vk_buffer *stage = NULL;
    int slot = -1;
    pthread_mutex_lock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_STAGE_POOL_COUNT; i++) {
        rn_vk_buffer *cand = vk->stagePool[i];
        if (!cand) continue;
        const size_t have = buffer_capacity(cand);
        if (have < bytes || have - bytes > bytes / 2) continue;
        if (stage && (have > buffer_capacity(stage) || (have == buffer_capacity(stage) && vk->stagePoolAge[i] >= vk->stagePoolAge[slot]))) continue;
        stage = cand;
        slot = (int)i;
    }
    if (stage) {
        vk->stagePool[slot] = NULL;
        vk->stagePoolAge[slot] = 0;
        vk->stagePoolParkNs[slot] = 0;
        vk->stagePoolBytes -= buffer_capacity(stage);
        atomic_fetch_add(&vk->recycledStages, 1);
    }
    pthread_mutex_unlock(&vk->renderPoolLock);
    if (stage) { stage->size = bytes; return stage; }
    const rn_vk_surface_alive_fn alive = surface_recycle_alive();
    if (!alive || !recycle_idle(vk)) return NULL;
    rn_vk_image *donor = NULL;
    slot = -1;
    struct {
        int slot;
        rn_vk_image *idle;
        rn_vk_buffer *stage;
        uint32_t surfId;
        size_t have;
        uint64_t age;
    } cands[RN_VK_RECYCLE_LOOKUPS];
    unsigned ncands = 0;
    pthread_mutex_lock(&vk->renderPoolLock);
    for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
        rn_vk_image *idle = vk->imageCache[i];
        if (!idle || !idle->stage || !image_recyclable_candidate(idle)) continue;
        const size_t have = buffer_capacity(idle->stage);
        if (have < bytes || have - bytes > bytes / 2) continue;
        // Keep the RN_VK_RECYCLE_LOOKUPS best-fitting (oldest tie-break) candidates,
        // then probe kernel liveness outside renderPoolLock.
        unsigned pos = ncands;
        while (pos > 0 && (have < cands[pos - 1].have ||
               (have == cands[pos - 1].have && idle->cacheAge < cands[pos - 1].age))) {
            pos--;
        }
        if (pos >= RN_VK_RECYCLE_LOOKUPS) continue;
        const unsigned end = ncands < RN_VK_RECYCLE_LOOKUPS ? ncands : RN_VK_RECYCLE_LOOKUPS - 1u;
        for (unsigned k = end; k > pos; k--) cands[k] = cands[k - 1];
        cands[pos].slot = (int)i;
        cands[pos].idle = idle;
        cands[pos].stage = idle->stage;
        cands[pos].surfId = idle->surfId;
        cands[pos].have = have;
        cands[pos].age = idle->cacheAge;
        if (ncands < RN_VK_RECYCLE_LOOKUPS) ncands++;
    }
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned k = 0; k < ncands; k++) {
        if (alive(cands[k].surfId)) continue;
        pthread_mutex_lock(&vk->renderPoolLock);
        rn_vk_image *cur = vk->imageCache[cands[k].slot];
        if (cur == cands[k].idle && cur->stage == cands[k].stage &&
            cur->surfId == cands[k].surfId && image_recyclable_candidate(cur)) {
            stage = cur->stage;
            donor = cur;
            slot = cands[k].slot;
            vk->imageCache[slot] = NULL;
            vk->imageCacheBytes -= image_cache_bytes(donor);
            vk->imageCacheStageBytes -= buffer_capacity(stage);
            image_cache_host_leave_locked(vk, donor);
            atomic_store_explicit(&donor->stage, NULL, memory_order_release);
            atomic_store_explicit(&donor->stageNeedsZero, 0, memory_order_release);
            donor->allocationBytes -= buffer_capacity(stage);
            atomic_fetch_add(&vk->recycledStages, 1);
            pthread_mutex_unlock(&vk->renderPoolLock);
            break;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
    if (donor) image_destroy(vk, donor);
    if (stage) stage->size = bytes;
    return stage;
}

static rn_vk_image *create_image_layout(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type image_type, int lazy_staging, uint32_t surfId, uint32_t plane, size_t pitch,
    const unsigned swizzle[4], uint32_t mtl_usage) {
    const unsigned texel = rn_vk_format_texel_bytes(format);
    g_image_err = "bad size or format";
    const VkImageViewType type = image_view_type(image_type);
    if (!valid_image_layout(vk, format, w, h, d, samples, levels, layers, type)) return NULL;
    unsigned canonical[4];
    const int hasSwizzle = canonicalize_swizzle(swizzle, canonical);
    rn_vk_image *im = NULL;
    ensure_vk_env();
    if (!vk_disable_image_cache) {
        pthread_mutex_lock(&vk->renderPoolLock);
        for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
            rn_vk_image *idle = vk->imageCache[i];
            // The image of a surface is only reused for that surface: its host copy is the baseline of the comparison of that surface.
            if (!idle || idle->format != format || idle->w != w || idle->h != h || idle->d != d || idle->samples != samples ||
                idle->levels != levels || idle->layers != layers || idle->viewType != type || idle->lazySurface != lazy_staging ||
                idle->surfId != surfId || idle->surfPlane != plane || idle->surfPitch != pitch ||
                idle->mtlUsage != mtl_usage ||
                idle->hasSwizzle != hasSwizzle || memcmp(idle->swizzle, canonical, sizeof(canonical)) != 0) continue;
            im = idle;
            im->cacheParkNs = 0;
            vk->imageCache[i] = NULL;
            vk->imageCacheBytes -= image_cache_bytes(im);
            if (im->stage) vk->imageCacheStageBytes -= buffer_capacity(im->stage);
            image_cache_host_leave_locked(vk, im);
            __atomic_fetch_add(&rn_vk_imgstat[0], 1, __ATOMIC_RELAXED);
            break;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
    if (im && !surfId) {
        // Non-surface images came from an unrelated dead MTLTexture: reset all
        // content/tracking state so stale VRAM (especially on stage-less private
        // images) never appears initialized or hostStale to a new texture.
        im->initialized = 0;
        im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        clear_image_upload(im);
        im->gpudirty = 0;
        atomic_store_explicit(&im->hostStale, 0, memory_order_release);
        im->deferReadback = 0;
        im->mirrorValid = 0;
        im->gpuSeed = 0;
        im->gpuSeedValid = 0;
        im->surfSeed = 0;
        im->surfSeedValid = 0;
        im->seedUntrusted = 0;
        im->surfaceMergePending = 0;
        im->seedClean = 0;
        im->scanoutSource = 0;
        atomic_store_explicit(&im->stageNeedsZero, 0, memory_order_release);
    }
    // No image of this surface: a cached image of a surface that is gone can take its place. The donor is the
    // oldest matching one; its state is reset below, outside the lock.
    rn_vk_image *recycled = NULL;
    const rn_vk_surface_alive_fn alive = surface_recycle_alive();
    if (!im && surfId && !vk_disable_image_cache && alive && recycle_idle(vk)) {
        struct {
            int slot;
            rn_vk_image *idle;
            uint32_t surfId;
            uint64_t age;
        } cands[RN_VK_RECYCLE_LOOKUPS];
        unsigned ncands = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
            rn_vk_image *idle = vk->imageCache[i];
            if (!idle || idle->surfId == surfId || !image_recyclable_candidate(idle)) continue;
            if (idle->format != format || idle->w != w || idle->h != h || idle->d != d || idle->samples != samples ||
                idle->levels != levels || idle->layers != layers || idle->viewType != type || idle->lazySurface != lazy_staging ||
                idle->surfPlane != plane || idle->surfPitch != pitch ||
                idle->mtlUsage != mtl_usage ||
                idle->hasSwizzle != hasSwizzle || memcmp(idle->swizzle, canonical, sizeof(canonical)) != 0) continue;
            unsigned pos = ncands;
            while (pos > 0 && idle->cacheAge < cands[pos - 1].age) pos--;
            if (pos >= RN_VK_RECYCLE_LOOKUPS) continue;
            const unsigned end = ncands < RN_VK_RECYCLE_LOOKUPS ? ncands : RN_VK_RECYCLE_LOOKUPS - 1u;
            for (unsigned k = end; k > pos; k--) cands[k] = cands[k - 1];
            cands[pos].slot = (int)i;
            cands[pos].idle = idle;
            cands[pos].surfId = idle->surfId;
            cands[pos].age = idle->cacheAge;
            if (ncands < RN_VK_RECYCLE_LOOKUPS) ncands++;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        for (unsigned k = 0; k < ncands; k++) {
            if (alive(cands[k].surfId)) continue;
            pthread_mutex_lock(&vk->renderPoolLock);
            rn_vk_image *cur = vk->imageCache[cands[k].slot];
            if (cur == cands[k].idle && cur->surfId == cands[k].surfId &&
                image_recyclable_candidate(cur) &&
                cur->format == format && cur->w == w && cur->h == h && cur->d == d &&
                cur->samples == samples && cur->levels == levels && cur->layers == layers &&
                cur->viewType == type && cur->lazySurface == lazy_staging &&
                cur->surfPlane == plane && cur->surfPitch == pitch && cur->mtlUsage == mtl_usage &&
                cur->hasSwizzle == hasSwizzle && memcmp(cur->swizzle, canonical, sizeof(canonical)) == 0) {
                recycled = cur;
                recycled->cacheParkNs = 0;
                vk->imageCache[cands[k].slot] = NULL;
                vk->imageCacheBytes -= image_cache_bytes(recycled);
                if (recycled->stage) vk->imageCacheStageBytes -= buffer_capacity(recycled->stage);
                image_cache_host_leave_locked(vk, recycled);
                atomic_fetch_add(&vk->recycledImages, 1);
                pthread_mutex_unlock(&vk->renderPoolLock);
                break;
            }
            pthread_mutex_unlock(&vk->renderPoolLock);
        }
    }
    if (recycled) {
        if (recycled->sharedExported && recycled->surfId)
            shared_surface_release_id(vk, recycled->surfId);
        recycled->sharedExported = 0;
        image_destroy_host_buffer_async(vk, recycled, host_import_release(vk, recycled->hostImport));
        buffer_destroy_async(vk, recycled->hostWriteback);
        for (unsigned i = 0; i < RN_VK_SHARED_VRAM_SLOTS; i++) {
            buffer_destroy_async(vk, recycled->sharedVram[i]);
            recycled->sharedVram[i] = NULL;
            recycled->sharedVramToken[i] = 0;
            recycled->sharedVramBytes[i] = 0;
        }
        recycled->hostImport = NULL;
        recycled->hostImportAddress = NULL;
        recycled->hostImportBytes = 0;
        recycled->hostImportRefused = 0;
        recycled->hostImported = 0;
        recycled->hostDigestLo = 0;
        recycled->hostDigestHi = 0;
        recycled->hostDigestValid = 0;
        recycled->hostWriteback = NULL;
        recycled->hostWritebackAddress = NULL;
        recycled->hostWritebackBytes = 0;
        recycled->hostWritebackRefused = 0;
        recycled->sharedVramNext = 0;
        recycled->sharedVramGen = 0;
        recycled->sharedDirectBuf = NULL;
        recycled->sharedDirectGen = 0;
        recycled->sharedExportSkip = 0;
        recycled->sharedExportMisses = 0;
        recycled->sharedExportHasMissSeed = 0;
        recycled->sharedExportLastMissSeed = 0;
        recycled->sharedQuerySkip = 0;
        recycled->sharedQueryMisses = 0;
        recycled->sharedQueryHasMissSeed = 0;
        recycled->sharedQueryEverHit = 0;
        recycled->sharedQueryLastMissSeed = 0;
        recycled->mirrorValid = 0;
        recycled->gpuSeed = 0;
        recycled->gpuSeedValid = 0;
        recycled->surfSeed = 0;
        recycled->surfSeedValid = 0;
        recycled->seedUntrusted = 0;
        recycled->surfaceMergePending = 0;
        recycled->seedClean = 0;
        recycled->deferReadback = 0;
        recycled->initialized = 0;
        recycled->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        recycled->gpudirty = 0;
        atomic_store_explicit(&recycled->hostStale, 0, memory_order_release);
        clear_image_upload(recycled);
        recycled->scanoutSource = 0;
        if (recycled->stage) {
            atomic_store_explicit(&recycled->stageNeedsZero, 1, memory_order_release);
            recycled->dirty = 1;
        } else {
            atomic_store_explicit(&recycled->stageNeedsZero, 0, memory_order_release);
            recycled->dirty = 0;
        }
        im = recycled;
        if (im) __atomic_fetch_add(&rn_vk_imgstat[0], 1, __ATOMIC_RELAXED);
    }
    if (im) {
        profile_choice("cache", "image_hit");
#ifdef RN_VK_CARET_TRACE
        im->caretGen++;
#endif
    } else {
        im = image_create(vk, format, w, h, d, texel, samples, levels, layers, type, NULL, 0, NULL, lazy_staging, hasSwizzle ? canonical : NULL, mtl_usage);
        if (!im && image_cache_purge(vk)) im = image_create(vk, format, w, h, d, texel, samples, levels, layers, type, NULL, 0, NULL, lazy_staging, hasSwizzle ? canonical : NULL, mtl_usage);
        if (im) {
            __atomic_fetch_add(&rn_vk_imgstat[1], 1, __ATOMIC_RELAXED);
            profile_choice("cache", "image_new");
        }
    }
    if (im) {
        if (surfId && !im->surfaceImageId) {
            static _Atomic uint64_t nextSurfaceImageId;
            im->surfaceImageId = atomic_fetch_add_explicit(&nextSurfaceImageId, 1, memory_order_relaxed) + 1;
        }
        im->surfId = surfId;
        im->surfPlane = plane;
        im->surfPitch = pitch;
    }
    return init_image_contents(im);
}

rn_vk_image *rn_vk_image_create_layout(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type image_type) {
    return create_image_layout(vk, format, w, h, d, samples, levels, layers, image_type, 0, 0, 0, 0, NULL, RN_VK_IMG_USAGE_UNKNOWN);
}

rn_vk_image *rn_vk_image_create_layout_swizzle(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type image_type, const unsigned swizzle[4]) {
    return create_image_layout(vk, format, w, h, d, samples, levels, layers, image_type, 0, 0, 0, 0, swizzle, RN_VK_IMG_USAGE_UNKNOWN);
}

rn_vk_image *rn_vk_image_create_layout_usage(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type image_type, const unsigned swizzle[4], uint32_t mtl_usage) {
    return create_image_layout(vk, format, w, h, d, samples, levels, layers, image_type, 0, 0, 0, 0, swizzle, mtl_usage);
}

rn_vk_image *rn_vk_image_create_private_swizzle(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type image_type, const unsigned swizzle[4]) {
    return create_image_layout(vk, format, w, h, d, samples, levels, layers, image_type, 2, 0, 0, 0, swizzle, RN_VK_IMG_USAGE_UNKNOWN);
}

rn_vk_image *rn_vk_image_create_private_usage(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type image_type, const unsigned swizzle[4], uint32_t mtl_usage) {
    return create_image_layout(vk, format, w, h, d, samples, levels, layers, image_type, 2, 0, 0, 0, swizzle, mtl_usage);
}

rn_vk_image *rn_vk_image_create_surface(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t surface_id) {
    return rn_vk_image_create_surface_plane(vk, format, width, height, surface_id, 0, 0);
}

rn_vk_image *rn_vk_image_create_surface_plane(rn_vk *vk, int format, uint32_t width, uint32_t height,
    uint32_t surface_id, uint32_t plane, size_t pitch) {
    return create_image_layout(vk, format, width, height, 1, 1, 1, 1, RN_IMAGE_2D, 1, surface_id, plane, pitch, NULL, RN_VK_IMG_USAGE_UNKNOWN);
}

rn_vk_image *rn_vk_image_create_surface_plane_swizzle(rn_vk *vk, int format, uint32_t width, uint32_t height,
    uint32_t surface_id, uint32_t plane, size_t pitch, const unsigned swizzle[4]) {
    return create_image_layout(vk, format, width, height, 1, 1, 1, 1, RN_IMAGE_2D, 1, surface_id, plane, pitch, swizzle, RN_VK_IMG_USAGE_UNKNOWN);
}

rn_vk_image *rn_vk_image_create_surface_plane_usage(rn_vk *vk, int format, uint32_t width, uint32_t height,
    uint32_t surface_id, uint32_t plane, size_t pitch, const unsigned swizzle[4], uint32_t mtl_usage) {
    return create_image_layout(vk, format, width, height, 1, 1, 1, 1, RN_IMAGE_2D, 1, surface_id, plane, pitch, swizzle, mtl_usage);
}

rn_vk_size_alignment rn_vk_heap_image_requirements(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type image_type) {
    rn_vk_size_alignment layout = {0};
    const VkImageViewType type = image_view_type(image_type);
    if (valid_image_layout(vk, format, w, h, d, samples, levels, layers, type))
        image_create(vk, format, w, h, d, rn_vk_format_texel_bytes(format), samples, levels, layers, type, NULL, 0, &layout, 0, NULL, RN_VK_IMG_USAGE_UNKNOWN);
    return layout;
}

rn_vk_image *rn_vk_heap_image_create(rn_vk *vk, rn_vk_heap *heap, uint64_t offset, int format, uint32_t w, uint32_t h, uint32_t d,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type image_type) {
    return rn_vk_heap_image_create_swizzle(vk, heap, offset, format, w, h, d, samples, levels, layers, image_type, NULL);
}

rn_vk_image *rn_vk_heap_image_create_swizzle(rn_vk *vk, rn_vk_heap *heap, uint64_t offset, int format, uint32_t w, uint32_t h, uint32_t d,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type image_type, const unsigned swizzle[4]) {
    g_image_err = "bad heap texture size or format";
    const VkImageViewType type = image_view_type(image_type);
    if (!heap || !valid_image_layout(vk, format, w, h, d, samples, levels, layers, type)) return NULL;
    unsigned canonical[4];
    const int hasSwizzle = canonicalize_swizzle(swizzle, canonical);
    return init_image_contents(image_create(vk, format, w, h, d, rn_vk_format_texel_bytes(format), samples, levels, layers, type, heap, offset, NULL, heap->deviceLocal ? 2 : 0, hasSwizzle ? canonical : NULL, RN_VK_IMG_USAGE_UNKNOWN));
}

uint64_t rn_vk_image_heap_offset(const rn_vk_image *image) { return (image->base ? image->base : image)->region.offset; }
uint32_t rn_vk_image_levels(const rn_vk_image *image) { return image->levels; }
uint32_t rn_vk_image_layers(const rn_vk_image *image) { return image->layers; }
int rn_vk_image_make_aliasable(rn_vk_image *image) { return !image->base && image->heap && heap_give(image->heap, &image->region); }
// A view of an image with another format of the same texel size and optionally swizzled components: an alias that shares the image, its memory and its host copy with the root
// (state that changes - dirty, initialized - is the root's). The root must outlive its views.
rn_vk_image *rn_vk_image_view_range(rn_vk *vk, rn_vk_image *image, int format, const unsigned swizzle[4],
    uint32_t level, uint32_t levels, uint32_t layer, uint32_t layers, rn_vk_image_type image_type) {
    const VkImageViewType type = image_view_type(image_type);
    if (!image || !levels || !layers || level >= image->levels || levels > image->levels - level ||
        layer >= image->layers || layers > image->layers - layer || !valid_view_layers(vk, type, layers)) return NULL;
    rn_vk_image *root = image->base ? image->base : image;
    unsigned canonical[4];
    const int hasSwizzle = canonicalize_swizzle(swizzle, canonical);
    const int stencilView = (root->format == RN_VK_DEPTH32_STENCIL8 && format == RN_VK_X32_STENCIL8) ||
                            (root->format == RN_VK_DEPTH24_STENCIL8 && (format == RN_VK_X24_STENCIL8 || format == RN_VK_X32_STENCIL8));
    const int cubeOver2DArray = cube_view(type) && root->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY &&
                                root->w == root->h && root->layers >= 6 && root->samples == VK_SAMPLE_COUNT_1_BIT;
    if (rn_vk_format_texel_bytes(format) != root->texel ||
        rn_vk_format_block_dim(format) != rn_vk_format_block_dim(root->format) ||
        (!stencilView && image_aspect(format) != root->aspect) ||
        image_storage_type(root->viewType) != image_storage_type(type) ||
        (cube_view(type) && !cube_view(root->viewType) && !cubeOver2DArray) ||
        (root->aspect != VK_IMAGE_ASPECT_COLOR_BIT && !stencilView && format != root->format)) return NULL;
    VkFormatProperties fp;
    const VkFormat vf = vk_format_for(vk, format);
    vk->GetPhysicalDeviceFormatProperties(vk->pd, vf, &fp);
    if (!(fp.optimalTilingFeatures & (VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))) return NULL;
    if (root->lazySurface && !root->stage) {
        lock_submit(vk);
        const int ready = realize_surface(vk, root);
        unlock_submit(vk);
        if (!ready) return NULL;
    }
    rn_vk_image *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->base = root; v->fmt = vf; v->img = root->img;
    v->format = format; v->aspect = image_aspect(format); v->texel = root->texel; v->samples = root->samples;
    v->hasSwizzle = hasSwizzle;
    memcpy(v->swizzle, canonical, sizeof(canonical));
    v->level = image->level + level; v->levels = levels;
    v->layer = image->layer + layer; v->layers = layers;
    v->viewType = type;
    const VkExtent3D e = mip_extent(root, v->level);
    v->w = e.width; v->h = e.height; v->d = e.depth;
    v->storage = root->storage && format != RN_VK_A8 && !hasSwizzle && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    // Swizzled color views attach through image_attachment_view()'s identity-swizzle view (matching depth views).
    v->color = root->color && format != RN_VK_A8 && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = root->img, .viewType = v->viewType,
                                 .format = vf, .subresourceRange = image_range(v),
                                 .components = image_view_components(format, canonical, hasSwizzle)};
    if (vk->CreateImageView(vk->dev, &vci, NULL, &v->view) != VK_SUCCESS) { free(v); return NULL; }
    return v;
}

rn_vk_image *rn_vk_image_view_3d_slice(rn_vk *vk, rn_vk_image *image, int format, const unsigned swizzle[4],
    uint32_t level, uint32_t z_slice, uint32_t z_count) {
    if (!vk || !image || !z_count || level >= image->levels) return NULL;
    rn_vk_image *root = image->base ? image->base : image;
    if (root->viewType != VK_IMAGE_VIEW_TYPE_3D || root->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return NULL;
    const uint32_t rlevel = image->level + level;
    const VkExtent3D e = mip_extent(root, rlevel);
    if (z_slice >= e.depth || z_count > e.depth - z_slice) return NULL;
    unsigned canonical[4];
    const int hasSwizzle = canonicalize_swizzle(swizzle, canonical);
    const int fmt = format ? format : root->format;
    const VkFormat vf = vk_format_for(vk, fmt);
    if (vf == VK_FORMAT_UNDEFINED || rn_vk_format_texel_bytes(fmt) != root->texel) return NULL;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, vf, &fp);
    rn_vk_image *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->base = root; v->fmt = vf; v->img = root->img;
    v->format = fmt; v->aspect = VK_IMAGE_ASPECT_COLOR_BIT; v->texel = root->texel; v->samples = root->samples;
    v->hasSwizzle = hasSwizzle;
    memcpy(v->swizzle, canonical, sizeof(canonical));
    v->level = rlevel; v->levels = 1;
    v->layer = z_slice; v->layers = z_count;
    v->viewType = z_count > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    v->w = e.width; v->h = e.height; v->d = 1;
    v->storage = root->storage && fmt != RN_VK_A8 && !hasSwizzle && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    v->color = root->color && fmt != RN_VK_A8 && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = root->img, .viewType = v->viewType,
        .format = vf, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, rlevel, 1, z_slice, z_count},
        .components = image_view_components(fmt, canonical, hasSwizzle)};
    if (vk->CreateImageView(vk->dev, &vci, NULL, &v->view) != VK_SUCCESS) { free(v); return NULL; }
    return v;
}

rn_vk_image *rn_vk_image_create_buffer_view(rn_vk *vk, rn_vk_buffer *buffer, int format, uint64_t offset, uint64_t bytes, uint32_t width) {
    if (!vk || !buffer || !vk->CreateBufferView || !width || !bytes || offset > buffer->size || bytes > buffer->size - offset) return NULL;
    const unsigned texel = rn_vk_format_texel_bytes(format);
    if (!texel || rn_vk_format_block_dim(format) != 1) return NULL;
    const VkFormat vf = vk_format_for(vk, format);
    if (vf == VK_FORMAT_UNDEFINED) return NULL;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, vf, &fp);
    if (!(fp.bufferFeatures & (VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT | VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT))) return NULL;
    rn_vk_image *im = calloc(1, sizeof(*im));
    if (!im) return NULL;
    VkBufferViewCreateInfo bvci = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buffer->buf,
        .format = vf, .offset = offset, .range = bytes};
    if (vk->CreateBufferView(vk->dev, &bvci, NULL, &im->bufView) != VK_SUCCESS) { free(im); return NULL; }
    im->isBufferView = 1;
    im->bufBacking = buffer;
    im->bufViewOffset = offset;
    im->bufViewBytes = bytes;
    im->format = format;
    im->fmt = vf;
    im->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    im->samples = VK_SAMPLE_COUNT_1_BIT;
    im->w = width; im->h = 1; im->d = 1; im->levels = 1; im->layers = 1; im->texel = texel;
    im->storage = (fp.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT) != 0;
    im->uniformTexel = (fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT) != 0;
    im->initialized = 1;
    return im;
}
static pthread_mutex_t g_stage_zero_lock = PTHREAD_MUTEX_INITIALIZER;
static inline void ensure_stage_zeroed(rn_vk_image *root) {
    rn_vk_buffer *stage = root ? atomic_load_explicit(&root->stage, memory_order_acquire) : NULL;
    if (!stage || !atomic_load_explicit(&root->stageNeedsZero, memory_order_acquire)) return;
    pthread_mutex_lock(&g_stage_zero_lock);
    stage = atomic_load_explicit(&root->stage, memory_order_acquire);
    if (stage && atomic_load_explicit(&root->stageNeedsZero, memory_order_relaxed)) {
        memset(rn_vk_buffer_contents(stage), 0, buffer_capacity(stage));
        atomic_store_explicit(&root->stageNeedsZero, 0, memory_order_release);
    }
    pthread_mutex_unlock(&g_stage_zero_lock);
}

void *rn_vk_image_subresource(rn_vk_image *im, uint32_t level, uint32_t layer, uint32_t extent[3]) {
    if (!im || level >= im->levels || layer >= im->layers || is_3d_slice_view(im) || !image_allows_raw_mirror(im)) return NULL;
    rn_vk_image *root = im->base ? im->base : im;
    if (!atomic_load_explicit(&root->stage, memory_order_acquire)) return NULL;
    ensure_stage_zeroed(root);
    level += im->level;
    layer += im->layer;
    const VkExtent3D e = mip_extent(root, level);
    if (extent) { extent[0] = e.width; extent[1] = e.height; extent[2] = e.depth; }
    return (uint8_t *)rn_vk_buffer_contents(root->stage) + mip_offset(root, level) + mip_slice_bytes(root, level) * layer;
}


int rn_vk_image_ensure_staging_ex(rn_vk *vk, rn_vk_image *image, int zero) {
    if (!vk || vk->deviceFailed || !image || !image_allows_raw_mirror(image)) return 0;
    rn_vk_image *root = image->base ? image->base : image;
    if (atomic_load_explicit(&root->stage, memory_order_acquire)) {
        if (zero) ensure_stage_zeroed(root);
        return 1;
    }
    if (!root->lazySurface && !root->hostTransfer) return 0;
    const size_t bytes = mip_offset(root, root->levels);
    rn_vk_buffer *stage = NULL;
    lock_submit(vk);
    if (!root->stage && (root->hostTransfer ? (root->img != VK_NULL_HANDLE) : realize_surface(vk, root))) {
        stage = stage_take_recycled(vk, bytes);
        if (!stage) {
            unlock_submit(vk);
            stage = rn_vk_buffer_create(vk, bytes);
            lock_submit(vk);
            if (!stage && !root->stage && image_cache_purge(vk)) {
                unlock_submit(vk);
                stage = rn_vk_buffer_create(vk, bytes);
                lock_submit(vk);
            }
        }
        if (stage && !root->stage) {
            if (zero) {
                unlock_submit(vk);
                memset(rn_vk_buffer_contents(stage), 0, buffer_capacity(stage));
                lock_submit(vk);
            }
            if (!root->stage) {
                atomic_store_explicit(&root->stageNeedsZero, zero ? 0 : 1, memory_order_release);
                root->allocationBytes += buffer_capacity(stage);
                // A surface imported by the GPU can get a CPU mirror on its first readback.
                root->dirty = !root->initialized;
                root->hostStale = root->initialized;
                atomic_store_explicit(&root->stage, stage, memory_order_release);
                stage = NULL;
            }
        } else if (!root->stage) {
            g_image_err = "the host copy of the image (buffer allocation failed)";
        }
    }
    const int ready = atomic_load_explicit(&root->stage, memory_order_acquire) != NULL;
    unlock_submit(vk);
    if (stage) rn_vk_buffer_destroy(vk, stage);
    if (ready && zero) ensure_stage_zeroed(root);
    return ready;
}

int rn_vk_image_ensure_staging(rn_vk *vk, rn_vk_image *image) {
    return rn_vk_image_ensure_staging_ex(vk, image, 1);
}

void *rn_vk_image_staging_unzeroed(rn_vk_image *im) {
    if (!im || is_3d_slice_view(im) || !image_allows_raw_mirror(im)) return NULL;
    rn_vk_image *root = im->base ? im->base : im;
    if (root->hostmem) return root->hostptr;
    rn_vk_buffer *stage = atomic_load_explicit(&root->stage, memory_order_acquire);
    if (!stage) return NULL;
    return (uint8_t *)rn_vk_buffer_contents(stage) + mip_offset(root, im->level) + mip_slice_bytes(root, im->level) * im->layer;
}

void rn_vk_image_clear_stage_needs_zero(rn_vk_image *im) {
    if (!im) return;
    rn_vk_image *root = im->base ? im->base : im;
    if (atomic_load_explicit(&root->stageNeedsZero, memory_order_acquire)) {
        pthread_mutex_lock(&g_stage_zero_lock);
        atomic_store_explicit(&root->stageNeedsZero, 0, memory_order_release);
        pthread_mutex_unlock(&g_stage_zero_lock);
    }
    root->gpudirty = 0;
}

int rn_vk_image_prepare_gpu_target(rn_vk *vk, rn_vk_image *image) {
    if (!vk || vk->deviceFailed || !image) return 0;
    rn_vk_image *root = image->base ? image->base : image;
    if (root->view) return 1;
    lock_submit(vk);
    const int ready = realize_surface(vk, root);
    if (!ready) g_image_err = "the VRAM image backing could not be realized";
    unlock_submit(vk);
    return ready;
}
int rn_vk_image_prepare_target(rn_vk *vk, rn_vk_image *image) {
    if (!vk || vk->deviceFailed || !image) return 0;
    rn_vk_image *root = image->base ? image->base : image;
    if (!image_allows_raw_mirror(image)) {              // a combined or multisampled target is realized on the card and has no raw host mirror
        if (!rn_vk_image_prepare_gpu_target(vk, image)) return 0;
    } else if (!root->stage && root->lazySurface) {
        lock_submit(vk);
        if (!root->stage && realize_surface(vk, root)) {
            const size_t bytes = mip_offset(root, root->levels);
            rn_vk_buffer *stage = stage_take_recycled(vk, bytes);
            const int recycled = stage != NULL;
            if (!stage) stage = rn_vk_buffer_create(vk, bytes);
            if (!stage && image_cache_purge(vk)) stage = rn_vk_buffer_create(vk, bytes);
            if (stage) {
                atomic_store_explicit(&root->stageNeedsZero, (recycled || stage->slab != NULL) ? 1 : 0, memory_order_release);
                root->allocationBytes += buffer_capacity(stage);
                atomic_store_explicit(&root->stage, stage, memory_order_release);
            } else g_image_err = "the host copy of the image (buffer allocation failed)";
        }
        const int ready = root->stage != NULL;
        unlock_submit(vk);
        if (!ready) return 0;
    }
    clear_image_upload(root);
    root->mirrorValid = 0;
    root->gpuSeedValid = 0;
    root->hostDigestValid = 0;
    return 1;
}
int rn_vk_image_has_host_upload(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->stage && root->dirty;
}
int rn_vk_image_is_device_only(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    // lazySurface == 2 is a standalone image with lazy staging.
    return root->img && root->deferReadback && !root->stage && !root->hostmem && !root->hostTransfer &&
        !root->surfId && root->lazySurface != 1 && !root->heap && !root->isBufferView;
}
int rn_vk_image_is_host_transfer(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->hostTransfer != 0 && root->img != VK_NULL_HANDLE &&
        atomic_load_explicit(&root->stage, memory_order_acquire) == NULL;
}
static int rn_vk_host_zero_image_locked(rn_vk *vk, rn_vk_image *root, VkImageLayout dstLayout) {
    VkHostImageLayoutTransitionInfo tr = {
        .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
        .image = root->img,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = dstLayout,
        .subresourceRange = image_range(root),
    };
    if (vk->TransitionImageLayout(vk->dev, 1u, &tr) != VK_SUCCESS) return 0;
    root->layout = dstLayout;
    const unsigned bdim = rn_vk_format_block_dim(root->format);
    const unsigned bd = bdim ? bdim : 1u;
    const size_t maxMipBytes = mip_slice_bytes(root, 0);
    void *zeros = calloc(1, maxMipBytes ? maxMipBytes : 1u);
    if (!zeros) return 0;
    int ok = 1;
    for (uint32_t lv = 0; lv < root->levels && ok; lv++) {
        const uint32_t mw = mip_size(root->w, lv);
        const uint32_t mh = mip_size(root->h, lv);
        const uint32_t md = mip_size(root->d, lv);
        (void)bd;
        for (uint32_t ly = 0; ly < root->layers && ok; ly++) {
            VkMemoryToImageCopy reg = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY,
                .pHostPointer = zeros,
                .memoryRowLength = 0,
                .memoryImageHeight = 0,
                .imageSubresource = {root->aspect, lv, ly, 1u},
                .imageOffset = {0, 0, 0},
                .imageExtent = {mw, mh, md},
            };
            VkCopyMemoryToImageInfo ci = {
                .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
                .dstImage = root->img,
                .dstImageLayout = dstLayout,
                .regionCount = 1u,
                .pRegions = &reg,
            };
            if (vk->CopyMemoryToImage(vk->dev, &ci) != VK_SUCCESS) ok = 0;
        }
    }
    free(zeros);
    if (ok) root->initialized = 1;
    return ok;
}
int rn_vk_image_host_copy_to_image(rn_vk *vk, rn_vk_image *img, uint32_t level, uint32_t slice,
    uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
    const void *src, size_t bpr, size_t bpi) {
    if (!vk || vk->deviceFailed || !vk->hostImageCopy || !vk->CopyMemoryToImage || !vk->TransitionImageLayout ||
        !img || !src || !w || !h || !d || is_3d_slice_view(img))
        return 0;
    rn_vk_image *root = img->base ? img->base : img;
    if (!root->hostTransfer || !root->img || atomic_load_explicit(&root->stage, memory_order_acquire) != NULL)
        return 0;
    const uint32_t absLevel = img->level + level;
    const uint32_t absSlice = img->layer + slice;
    if (absLevel >= root->levels || absSlice >= root->layers) return 0;
    const uint32_t mw = mip_size(root->w, absLevel);
    const uint32_t mh = mip_size(root->h, absLevel);
    const uint32_t md = mip_size(root->d, absLevel);
    if (ox > mw || oy > mh || oz > md || w > mw - ox || h > mh - oy || d > md - oz) return 0;
    const unsigned bdim = rn_vk_format_block_dim(root->format);
    const unsigned bd = bdim ? bdim : 1u;
    if ((ox % bd) || (oy % bd)) return 0;
    const size_t bw = (w + bd - 1u) / bd;
    const size_t bh = (h + bd - 1u) / bd;
    const size_t texel = root->texel;
    if (!texel) return 0;
    const size_t rowBytes = bw * texel;
    if (!bpr) bpr = rowBytes;
    if (!bpi) bpi = bpr * bh;
    if (bpr < rowBytes || (d > 1u && bpi < bpr * bh)) return 0;

    const VkImageLayout targetLayout = root->layout != VK_IMAGE_LAYOUT_UNDEFINED
        ? root->layout
        : (root->storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const int fullImage = root->levels == 1u && root->layers == 1u &&
        ox == 0u && oy == 0u && oz == 0u && w == mw && h == mh && d == md;
    if (root->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        if (!root->initialized && !fullImage) {
            if (!rn_vk_host_zero_image_locked(vk, root, targetLayout)) return 0;
        } else {
            VkHostImageLayoutTransitionInfo tr = {
                .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
                .image = root->img,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = targetLayout,
                .subresourceRange = image_range(root),
            };
            if (vk->TransitionImageLayout(vk->dev, 1u, &tr) != VK_SUCCESS) return 0;
            root->layout = targetLayout;
        }
    }

    const int directStride = (bpr % texel == 0) && (d == 1u || (bpi % bpr == 0));
    const void *copyPtr = src;
    uint8_t *packed = NULL;
    uint32_t memRowLen = 0, memImgH = 0;
    if (directStride) {
        if (bpr != rowBytes) memRowLen = (uint32_t)((bpr / texel) * bd);
        if (d > 1u && bpi != bpr * bh) memImgH = (uint32_t)((bpi / bpr) * bd);
    } else {
        const size_t total = rowBytes * bh * (size_t)d;
        packed = (uint8_t *)malloc(total);
        if (!packed) return 0;
        for (uint32_t z = 0; z < d; z++) {
            for (size_t y = 0; y < bh; y++) {
                memcpy(packed + ((size_t)z * bh + y) * rowBytes,
                    (const uint8_t *)src + (size_t)z * bpi + y * bpr, rowBytes);
            }
        }
        copyPtr = packed;
    }

    VkMemoryToImageCopy reg = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY,
        .pHostPointer = copyPtr,
        .memoryRowLength = memRowLen,
        .memoryImageHeight = memImgH,
        .imageSubresource = {root->aspect, absLevel, absSlice, 1u},
        .imageOffset = {(int32_t)ox, (int32_t)oy, (int32_t)oz},
        .imageExtent = {w, h, d},
    };
    VkCopyMemoryToImageInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
        .dstImage = root->img,
        .dstImageLayout = root->layout,
        .regionCount = 1u,
        .pRegions = &reg,
    };
    const VkResult res = vk->CopyMemoryToImage(vk->dev, &ci);
    free(packed);
    if (res != VK_SUCCESS) return 0;
    root->initialized = 1;
    clear_image_upload(root);
    root->gpudirty = 0;
    atomic_store_explicit(&root->hostStale, 0, memory_order_release);
    return 1;
}
int rn_vk_image_host_copy_from_image(rn_vk *vk, rn_vk_image *img, uint32_t level, uint32_t slice,
    uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
    void *dst, size_t bpr, size_t bpi) {
    if (!vk || vk->deviceFailed || !vk->hostImageCopy || !vk->CopyImageToMemory ||
        !img || !dst || !w || !h || !d || is_3d_slice_view(img))
        return 0;
    rn_vk_image *root = img->base ? img->base : img;
    if (!root->hostTransfer || !root->img || atomic_load_explicit(&root->stage, memory_order_acquire) != NULL)
        return 0;
    const uint32_t absLevel = img->level + level;
    const uint32_t absSlice = img->layer + slice;
    if (absLevel >= root->levels || absSlice >= root->layers) return 0;
    const uint32_t mw = mip_size(root->w, absLevel);
    const uint32_t mh = mip_size(root->h, absLevel);
    const uint32_t md = mip_size(root->d, absLevel);
    if (ox > mw || oy > mh || oz > md || w > mw - ox || h > mh - oy || d > md - oz) return 0;
    const unsigned bdim = rn_vk_format_block_dim(root->format);
    const unsigned bd = bdim ? bdim : 1u;
    if ((ox % bd) || (oy % bd)) return 0;
    const size_t bw = (w + bd - 1u) / bd;
    const size_t bh = (h + bd - 1u) / bd;
    const size_t texel = root->texel;
    if (!texel) return 0;
    const size_t rowBytes = bw * texel;
    if (!bpr) bpr = rowBytes;
    if (!bpi) bpi = bpr * bh;
    if (bpr < rowBytes || (d > 1u && bpi < bpr * bh)) return 0;

    if (!root->initialized || root->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        for (uint32_t z = 0; z < d; z++)
            for (size_t y = 0; y < bh; y++)
                memset((uint8_t *)dst + (size_t)z * bpi + y * bpr, 0, rowBytes);
        return 1;
    }

    const int directStride = (bpr % texel == 0) && (d == 1u || (bpi % bpr == 0));
    void *copyPtr = dst;
    uint8_t *packed = NULL;
    uint32_t memRowLen = 0, memImgH = 0;
    if (directStride) {
        if (bpr != rowBytes) memRowLen = (uint32_t)((bpr / texel) * bd);
        if (d > 1u && bpi != bpr * bh) memImgH = (uint32_t)((bpi / bpr) * bd);
    } else {
        const size_t total = rowBytes * bh * (size_t)d;
        packed = (uint8_t *)malloc(total);
        if (!packed) return 0;
        copyPtr = packed;
    }

    VkImageToMemoryCopy reg = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY,
        .pHostPointer = copyPtr,
        .memoryRowLength = memRowLen,
        .memoryImageHeight = memImgH,
        .imageSubresource = {root->aspect, absLevel, absSlice, 1u},
        .imageOffset = {(int32_t)ox, (int32_t)oy, (int32_t)oz},
        .imageExtent = {w, h, d},
    };
    VkCopyImageToMemoryInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO,
        .srcImage = root->img,
        .srcImageLayout = root->layout,
        .regionCount = 1u,
        .pRegions = &reg,
    };
    const VkResult res = vk->CopyImageToMemory(vk->dev, &ci);
    if (res == VK_SUCCESS && packed) {
        for (uint32_t z = 0; z < d; z++) {
            for (size_t y = 0; y < bh; y++) {
                memcpy((uint8_t *)dst + (size_t)z * bpi + y * bpr,
                    packed + ((size_t)z * bh + y) * rowBytes, rowBytes);
            }
        }
    }
    free(packed);
    return res == VK_SUCCESS ? 1 : 0;
}
int rn_vk_image_host_copy_current(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->stage && !root->hostStale;
}
void rn_vk_image_bind_surface_owner(rn_vk_image *img, const void *owner, size_t bytes,
                                    const void *(*retain)(const void *), void (*release)(const void *)) {
    if (!img || img->base || img->surfaceOwner || !owner || !retain || !release) return;
    img->surfaceOwner = retain(owner);
    img->retainSurfaceOwner = retain;
    img->releaseSurfaceOwner = release;
    img->surfaceOwnerBytes = bytes;
}

int rn_vk_image_mirror_valid(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->mirrorValid;
}
void rn_vk_image_set_mirror_valid(rn_vk_image *img, int valid) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->mirrorValid = valid ? 1 : 0;
}
int rn_vk_image_surface_merge_pending(const rn_vk_image *img) {
    return img && (img->base ? img->base : img)->surfaceMergePending;
}
void rn_vk_image_set_surface_merge_pending(rn_vk_image *img, int pending) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->surfaceMergePending = pending != 0;
}
void rn_vk_image_set_gpu_seed(rn_vk_image *img, uint32_t seed) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->gpuSeed = seed;
    root->gpuSeedValid = 1;
}
void rn_vk_image_clear_gpu_seed(rn_vk_image *img) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->gpuSeedValid = 0;
}
uint64_t rn_vk_surface_image_id(const rn_vk_image *img) {
    if (!img) return 0;
    return (img->base ? img->base : img)->surfaceImageId;
}

int rn_vk_image_gpu_seed_matches(const rn_vk_image *img, uint32_t seed) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->gpuSeedValid && root->initialized && !root->dirty && root->gpuSeed == seed;
}
int rn_vk_image_surface_seed(const rn_vk_image *img, uint32_t *seed, int *untrusted, unsigned *clean) {
    if (!img) {
        if (seed) *seed = 0;
        if (untrusted) *untrusted = 0;
        if (clean) *clean = 0;
        return 0;
    }
    const rn_vk_image *root = img->base ? img->base : img;
    if (seed) *seed = root->surfSeed;
    if (untrusted) *untrusted = root->seedUntrusted;
    if (clean) *clean = root->seedClean;
    return root->surfSeedValid;
}
void rn_vk_image_set_surface_seed(rn_vk_image *img, uint32_t seed, int valid, int untrusted, unsigned clean) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->surfSeed = seed;
    root->surfSeedValid = valid ? 1 : 0;
    if (valid) root->surfaceMergePending = 0;
    root->seedUntrusted = untrusted ? 1 : 0;
    root->seedClean = clean;
}
// Under renderPoolLock, remember only that *no* plane of this ID was parked.
// Removal preserves a miss; the single insertion site forgets it. Collisions
// only cost another scan, never a skipped invalidation.
static uint32_t *image_cache_miss_slot(rn_vk *vk, uint32_t id) {
    return &vk->absentSurfaceIds[(id ^ (id >> 8)) % RN_VK_SURFACE_MISS_SLOTS];
}

void rn_vk_invalidate_cached_surface(rn_vk *vk, uint32_t surface_id, uint32_t plane) {
    if (!vk || !surface_id) return;
    pthread_mutex_lock(&vk->renderPoolLock);
    uint32_t *miss = image_cache_miss_slot(vk, surface_id);
    if (*miss == surface_id) {
        pthread_mutex_unlock(&vk->renderPoolLock);
        return;
    }
    int found = 0;
    for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
        rn_vk_image *idle = vk->imageCache[i];
        if (!idle || idle->surfId != surface_id) continue;
        found = 1;
        if (idle->surfPlane != plane) continue;
        idle->surfSeedValid = 0;
        idle->seedClean = 0;
        idle->gpuSeedValid = 0;
        idle->hostImported = 0;
        idle->hostDigestValid = 0;
        idle->sharedVramGen = 0;
        idle->sharedDirectBuf = NULL;
        idle->sharedDirectGen = 0;
        idle->sharedQuerySkip = 0;
        idle->sharedQueryMisses = 0;
        idle->sharedQueryHasMissSeed = 0;
        idle->sharedQueryLastMissSeed = 0;
    }
    if (!found) *miss = surface_id;
    pthread_mutex_unlock(&vk->renderPoolLock);
}

typedef enum {
    RN_IMPORT_SCANOUT, RN_IMPORT_READ_ONLY, RN_IMPORT_SHARED_VRAM, RN_IMPORT_WRITEBACK,
    RN_IMPORT_HOST_BUFFER_RW, RN_IMPORT_HOST_BUFFER_RW_ADDRESSABLE,
} rn_host_import;
typedef enum { RN_IMPORT_STATUS_OK, RN_IMPORT_STATUS_INELIGIBLE, RN_IMPORT_STATUS_TRANSIENT } rn_import_status;
static rn_vk_buffer *import_surface_buffer_status(rn_vk *vk, void *address, size_t bytes, rn_host_import kind,
                                                  rn_import_status *status);

static void image_destroy_host_buffer_async(rn_vk *vk, const rn_vk_image *root, rn_vk_buffer *b) {
    if (!b) return;
    if (root && root->surfaceOwner && root->retainSurfaceOwner && root->releaseSurfaceOwner)
        buffer_bind_host_owner(b, root->surfaceOwner, root->retainSurfaceOwner, root->releaseSurfaceOwner);
    buffer_destroy_async(vk, b);
}

static int host_import_in_backoff(const rn_vk *vk) {
    const uint64_t until = atomic_load_explicit(&vk->hostImportBackoffUntilNs, memory_order_relaxed);
    if (!until) return 0;
    return rn_profile_now() < until;
}

static void host_import_note_exhausted(rn_vk *vk) {
    const unsigned streak = atomic_fetch_add_explicit(&vk->hostImportTransientStreak, 1u, memory_order_relaxed) + 1u;
    if (streak >= RN_VK_HOST_IMPORT_BACKOFF_STREAK) {
        atomic_store_explicit(&vk->hostImportBackoffUntilNs, rn_profile_now() + RN_VK_HOST_IMPORT_BACKOFF_NS,
                              memory_order_relaxed);
    }
}

static void host_import_clear_backoff(rn_vk *vk) {
    if (atomic_load_explicit(&vk->hostImportTransientStreak, memory_order_relaxed))
        atomic_store_explicit(&vk->hostImportTransientStreak, 0u, memory_order_relaxed);
    if (atomic_load_explicit(&vk->hostImportBackoffUntilNs, memory_order_relaxed))
        atomic_store_explicit(&vk->hostImportBackoffUntilNs, 0ull, memory_order_relaxed);
}

rn_vk_buffer *rn_vk_image_host_import(rn_vk *vk, rn_vk_image *img, void *address, size_t bytes) {
    if (!vk || !img || !address || !bytes) return NULL;
    rn_vk_image *root = img->base ? img->base : img;
    // Reuse an active RW writeback binding for the same host range instead of pinning a duplicate BO.
    if (root->hostWriteback && root->hostWritebackAddress == address && root->hostWritebackBytes == bytes) {
        if (root->hostImport) {
            image_destroy_host_buffer_async(vk, root, host_import_release(vk, root->hostImport));
            root->hostImport = NULL;
            root->hostImportAddress = NULL;
            root->hostImportBytes = 0;
        }
        return root->hostWriteback;
    }
    if (root->hostImportRefused) return NULL;
    if (root->hostImport && (root->hostImportAddress != address || root->hostImportBytes < bytes)) {
        image_destroy_host_buffer_async(vk, root, host_import_release(vk, root->hostImport));
        root->hostImport = NULL;
        root->hostImported = 0;
        root->hostDigestValid = 0;
    }
    if (!root->hostImport) {
        if (root->surfId) {
            pthread_mutex_lock(&vk->renderPoolLock);
            rn_vk_buffer *shared = (rn_vk_buffer *)rn_host_import_table_acquire(
                &vk->hostImportTable, root->surfId, (uintptr_t)address, bytes);
            pthread_mutex_unlock(&vk->renderPoolLock);
            if (shared) {
                root->hostImport = shared;
                root->hostImportAddress = address;
                root->hostImportBytes = shared->size;
                root->hostImportRefused = 0;
                return root->hostImport;
            }
        }
        if (host_import_in_backoff(vk)) return NULL;
        rn_import_status status = RN_IMPORT_STATUS_INELIGIBLE;
        rn_vk_buffer *created = import_surface_buffer_status(vk, address, bytes, RN_IMPORT_READ_ONLY, &status);
        if (!created && status == RN_IMPORT_STATUS_TRANSIENT) {
            const size_t targetFree = (bytes <= (SIZE_MAX / 4u) && bytes * 4u > (64u << 20))
                ? bytes * 4u : (64u << 20);
            if (image_cache_purge_host_bindings(vk, targetFree))
                created = import_surface_buffer_status(vk, address, bytes, RN_IMPORT_READ_ONLY, &status);
            if (!created && status == RN_IMPORT_STATUS_TRANSIENT &&
                image_cache_purge_host_bindings(vk, SIZE_MAX))
                created = import_surface_buffer_status(vk, address, bytes, RN_IMPORT_READ_ONLY, &status);
            if (!created && status == RN_IMPORT_STATUS_TRANSIENT)
                host_import_note_exhausted(vk);
        }
        if (created) host_import_clear_backoff(vk);
        if (created && root->surfId) {
            void *existing = NULL;
            pthread_mutex_lock(&vk->renderPoolLock);
            const int ins = rn_host_import_table_insert(
                &vk->hostImportTable, root->surfId, (uintptr_t)address, bytes, created, &existing);
            if (ins == 1) {
                created->hostImportShared = 1;
                root->hostImport = created;
                root->hostImportBytes = created->size;
            } else if (ins == 0 && existing) {
                root->hostImport = (rn_vk_buffer *)existing;
                root->hostImportBytes = root->hostImport->size;
            } else {
                root->hostImport = created;
                root->hostImportBytes = created->size;
            }
            pthread_mutex_unlock(&vk->renderPoolLock);
            if (ins == 0 && existing) {
                image_destroy_host_buffer_async(vk, root, created);
            }
        } else {
            root->hostImport = created;
            root->hostImportBytes = created ? created->size : bytes;
        }
        root->hostImportAddress = address;
        root->hostImportRefused = !root->hostImport && status == RN_IMPORT_STATUS_INELIGIBLE;
    }
    return root->hostImport;
}
int rn_vk_image_host_import_refused(const rn_vk_image *img) {
    if (!img) return 1;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->hostImportRefused != 0;
}
rn_vk_buffer *rn_vk_image_host_writeback(rn_vk *vk, rn_vk_image *img, void *address, size_t bytes) {
    if (!vk || !img || !address || !bytes || (((uintptr_t)address | bytes) & 4095)) return NULL;
    rn_vk_image *root = img->base ? img->base : img;
    if (root->hostWritebackRefused) return NULL;
    if (root->hostWriteback && (root->hostWritebackAddress != address || root->hostWritebackBytes != bytes)) {
        image_destroy_host_buffer_async(vk, root, root->hostWriteback);
        root->hostWriteback = NULL;
    }
    if (!root->hostWriteback) {
        if (host_import_in_backoff(vk)) return NULL;
        rn_import_status status = RN_IMPORT_STATUS_INELIGIBLE;
        root->hostWriteback = import_surface_buffer_status(vk, address, bytes, RN_IMPORT_WRITEBACK, &status);
        if (!root->hostWriteback && status == RN_IMPORT_STATUS_TRANSIENT) {
            const size_t targetFree = (bytes <= (SIZE_MAX / 4u) && bytes * 4u > (64u << 20))
                ? bytes * 4u : (64u << 20);
            if (image_cache_purge_host_bindings(vk, targetFree))
                root->hostWriteback = import_surface_buffer_status(vk, address, bytes, RN_IMPORT_WRITEBACK, &status);
            if (!root->hostWriteback && status == RN_IMPORT_STATUS_TRANSIENT &&
                image_cache_purge_host_bindings(vk, SIZE_MAX))
                root->hostWriteback = import_surface_buffer_status(vk, address, bytes, RN_IMPORT_WRITEBACK, &status);
            if (!root->hostWriteback && status == RN_IMPORT_STATUS_TRANSIENT)
                host_import_note_exhausted(vk);
        }
        if (root->hostWriteback) host_import_clear_backoff(vk);
        root->hostWritebackAddress = address;
        root->hostWritebackBytes = bytes;
        root->hostWritebackRefused = !root->hostWriteback && status == RN_IMPORT_STATUS_INELIGIBLE;
        // Release any redundant read-only binding covering the same host range now that RW writeback covers both.
        if (root->hostWriteback && root->hostImport &&
            root->hostImportAddress == address && root->hostImportBytes == bytes) {
            image_destroy_host_buffer_async(vk, root, host_import_release(vk, root->hostImport));
            root->hostImport = NULL;
            root->hostImportAddress = NULL;
            root->hostImportBytes = 0;
        }
    }
    return root->hostWriteback;
}
int rn_vk_image_host_writeback_refused(const rn_vk_image *img) {
    if (!img) return 1;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->hostWritebackRefused != 0;
}
void rn_vk_image_invalidate_host_bindings(rn_vk *vk, rn_vk_image *img) {
    if (!vk || !img) return;
    rn_vk_image *root = img->base ? img->base : img;
    if (root->hostImport) {
        image_destroy_host_buffer_async(vk, root, host_import_release(vk, root->hostImport));
        root->hostImport = NULL;
    }
    root->hostImportAddress = NULL;
    root->hostImportBytes = 0;
    root->hostImportRefused = 0;
    root->hostImported = 0;
    root->hostDigestValid = 0;
    if (root->hostWriteback) {
        image_destroy_host_buffer_async(vk, root, root->hostWriteback);
        root->hostWriteback = NULL;
    }
    root->hostWritebackAddress = NULL;
    root->hostWritebackBytes = 0;
    root->hostWritebackRefused = 0;
    for (unsigned i = 0; i < RN_VK_SHARED_VRAM_SLOTS; i++) {
        if (root->sharedVram[i]) {
            buffer_destroy_async(vk, root->sharedVram[i]);
            root->sharedVram[i] = NULL;
        }
        root->sharedVramToken[i] = 0;
        root->sharedVramBytes[i] = 0;
    }
    root->sharedVramNext = 0;
    root->sharedVramGen = 0;
    root->sharedDirectBuf = NULL;
    root->sharedDirectGen = 0;
    root->sharedExportSkip = 0;
    root->sharedExportMisses = 0;
    root->sharedExportHasMissSeed = 0;
    root->sharedExportLastMissSeed = 0;
    root->sharedQuerySkip = 0;
    root->sharedQueryMisses = 0;
    root->sharedQueryHasMissSeed = 0;
    root->sharedQueryEverHit = 0;
    root->sharedQueryLastMissSeed = 0;
}
int rn_vk_image_host_imported(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->hostImported != 0;
}
void rn_vk_image_set_host_imported(rn_vk_image *img, int imported) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->hostImported = imported ? 1 : 0;
    if (!imported) root->hostDigestValid = 0;
}
int rn_vk_image_host_digest(const rn_vk_image *img, uint64_t *lo, uint64_t *hi) {
    if (!img) {
        if (lo) *lo = 0;
        if (hi) *hi = 0;
        return 0;
    }
    const rn_vk_image *root = img->base ? img->base : img;
    if (lo) *lo = root->hostDigestLo;
    if (hi) *hi = root->hostDigestHi;
    return root->hostDigestValid != 0;
}
void rn_vk_image_set_host_digest(rn_vk_image *img, uint64_t lo, uint64_t hi, int valid) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->hostDigestLo = valid ? lo : 0;
    root->hostDigestHi = valid ? hi : 0;
    root->hostDigestValid = valid ? 1 : 0;
}
int rn_vk_image_is_initialized(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->initialized;
}
void rn_vk_image_defer_readback(rn_vk_image *im, int enabled) {
    rn_vk_image *root = im->base ? im->base : im;
    root->deferReadback = enabled;
}
void rn_vk_image_host_wrote(rn_vk_image *im) {
    rn_vk_image *root = im->base ? im->base : im;
    root->hostDigestValid = 0;
    if (root->stage) {
        root->dirty = 1;
        root->dirtyFirst = root->dirtyEnd = root->dirtyRectCount = 0;
        root->hostStale = 0;
        root->gpuSeedValid = 0;
    }
}

// Allocated only for sub-row or disjoint updates. Coalesce overlaps and adjoining strips
// of equal width/height so the destination regions of one copy are disjoint.
enum { RN_VK_MAX_DIRTY_RECTS = 256 };
static int add_dirty_rect(rn_vk_image *im, uint32_t x, uint32_t y, uint32_t right, uint32_t bottom) {
    while ((x * im->texel) & 3u) x--; // packed rows are already four-byte aligned
    for (uint32_t i = 0; i < im->dirtyRectCount;) {
        const VkBufferImageCopy *r = &im->dirtyRects[i];
        const uint32_t x0 = r->imageOffset.x, y0 = r->imageOffset.y;
        const uint32_t x1 = x0 + r->imageExtent.width, y1 = y0 + r->imageExtent.height;
        const int overlap = x < x1 && right > x0 && y < y1 && bottom > y0;
        const int adjacent = (x == x0 && right == x1 && (y == y1 || bottom == y0)) ||
                             (y == y0 && bottom == y1 && (x == x1 || right == x0));
        if (!overlap && !adjacent) { i++; continue; }
        if (x >= x0 && right <= x1 && y >= y0 && bottom <= y1) return 1;
        if (x0 < x) x = x0;
        if (y0 < y) y = y0;
        if (x1 > right) right = x1;
        if (y1 > bottom) bottom = y1;
        im->dirtyRects[i] = im->dirtyRects[--im->dirtyRectCount];
        i = 0; // growing the box can bring previously disjoint regions into it
    }
    if (im->dirtyRectCount == im->dirtyRectCapacity) {
        if (im->dirtyRectCount == RN_VK_MAX_DIRTY_RECTS) return 0;
        const uint32_t cap = im->dirtyRectCapacity ? 2 * im->dirtyRectCapacity : 8;
        VkBufferImageCopy *p = realloc(im->dirtyRects, cap * sizeof(*p));
        if (!p) return 0;
        im->dirtyRects = p;
        im->dirtyRectCapacity = cap;
    }
    im->dirtyRects[im->dirtyRectCount++] = (VkBufferImageCopy){
        .bufferOffset = ((VkDeviceSize)y * im->w + x) * im->texel, .bufferRowLength = im->w,
        .imageSubresource = {im->aspect, 0, 0, 1}, .imageOffset = {(int32_t)x, (int32_t)y, 0},
        .imageExtent = {right - x, bottom - y, 1}};
    return 1;
}

void rn_vk_surface_host_wrote_rect(rn_vk_image *im, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (!im || !width || !height || x >= im->w || width > im->w - x || y >= im->h || height > im->h - y) return;
    if (im->base || !im->surfId || !im->stage || im->levels != 1 || im->layers != 1 || im->d != 1 ||
        im->samples != VK_SAMPLE_COUNT_1_BIT || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        rn_vk_format_block_dim(im->format) != 1 || !im->initialized || !im->mirrorValid || (im->dirty && !im->dirtyEnd)) {
        rn_vk_image_host_wrote(im);
        return;
    }
    const uint32_t end = y + height;
    if (!im->dirty) im->dirtyRectCount = 0;
    const int gap = im->dirty && (y > im->dirtyEnd || end < im->dirtyFirst);
    if ((width != im->w || im->dirtyRectCount || gap) && !((im->w * im->texel) & 3u)) {
        // Preserve rows changed by another IOSurface writer before replaceRegion.
        if ((im->dirty && !im->dirtyRectCount && !add_dirty_rect(im, 0, im->dirtyFirst, im->w, im->dirtyEnd)) ||
            !add_dirty_rect(im, x, y, x + width, end)) {
            rn_vk_image_host_wrote(im);
            return;
        }
    }
    if (!im->dirty || y < im->dirtyFirst) im->dirtyFirst = y;
    if (!im->dirty || end > im->dirtyEnd) im->dirtyEnd = end;
    im->dirty = 1;
    im->hostStale = 0;
    im->gpuSeedValid = 0;
    im->hostDigestValid = 0;
}

void rn_vk_surface_host_wrote_rows(rn_vk_image *im, uint32_t first, uint32_t end) {
    if (im && first < end) rn_vk_surface_host_wrote_rect(im, 0, first, im->w, end - first);
}

void rn_vk_image_set_scanout_source(rn_vk_image *img) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->scanoutSource = 1;
}
int rn_vk_image_scanout_source(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->scanoutSource;
}
void rn_vk_set_surface_alive(rn_vk_surface_alive_fn fn) {
    atomic_store_explicit(&surface_alive_fn, fn, memory_order_release);
}
void rn_vk_set_vram_pressure_fn(rn_vk_vram_pressure_fn fn) {
    atomic_store_explicit(&vram_pressure_fn, fn, memory_order_release);
}
void rn_vk_recycle_stats(rn_vk *vk, unsigned *images, unsigned *stages) {
    if (!vk) { if (images) *images = 0; if (stages) *stages = 0; return; }
    if (images) *images = (unsigned)atomic_load(&vk->recycledImages);
    if (stages) *stages = (unsigned)atomic_load(&vk->recycledStages);
}

static void rn_sparse_image_cleanup(rn_vk_image *im);

void rn_vk_image_destroy(rn_vk *vk, rn_vk_image *im) {
    if (!im || vk->quarantined) return;
    if (im->heapSlot) rn_vk_heap_unregister_image(vk, im);
    if (im->isSparse) rn_sparse_image_cleanup(im);
    const size_t stageBytes = im->stage ? buffer_capacity(im->stage) : 0;
    ensure_vk_env();
    // An unassociated image cannot park an IOSurface in the generic cache.
    if (im->surfaceOwner && !im->surfId) {
        image_destroy(vk, im);
        return;
    }
    // A staging mirror can be compared on the next wrap. Authority and external
    // bindings are reusable only while the same backing object stays alive.
    if (im->surfaceOwner && !im->gpuSeedValid && !im->scanoutSource &&
        !im->hostImport && !im->hostWriteback && !image_has_shared_vram(im)) {
        image_release_surface_owner(im);
        im->hostImportRefused = 0;
        im->hostWritebackRefused = 0;
    }
    const VkDeviceSize cacheBytes = image_cache_bytes(im);
    if (im->base || im->hostmem || im->heap || im->isBufferView || cacheBytes > image_cache_limit(vk, 0) ||
        stageBytes > image_cache_limit(vk, 1) || vk->deviceFailed || vk_disable_image_cache) {
        image_destroy(vk, im);
        return;
    }
    rn_vk_image *evicted[RN_VK_IMAGE_CACHE_COUNT];
    unsigned n = 0, slot;
    pthread_mutex_lock(&vk->renderPoolLock);
    for (;;) {
        slot = RN_VK_IMAGE_CACHE_COUNT;
        unsigned oldest = RN_VK_IMAGE_CACHE_COUNT;
        unsigned oldestUnpinned = RN_VK_IMAGE_CACHE_COUNT;
        for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
            rn_vk_image *idle = vk->imageCache[i];
            if (!idle) slot = i;
            else {
                if (oldest == RN_VK_IMAGE_CACHE_COUNT || idle->cacheAge < vk->imageCache[oldest]->cacheAge)
                    oldest = i;
                if (!image_holds_gpu_authority(idle) &&
                    (oldestUnpinned == RN_VK_IMAGE_CACHE_COUNT || idle->cacheAge < vk->imageCache[oldestUnpinned]->cacheAge))
                    oldestUnpinned = i;
            }
        }
        if (slot < RN_VK_IMAGE_CACHE_COUNT &&
            cacheBytes <= image_cache_limit(vk, 0) - vk->imageCacheBytes &&
            stageBytes <= image_cache_limit(vk, 1) - vk->imageCacheStageBytes) break;
        const unsigned victim = oldestUnpinned < RN_VK_IMAGE_CACHE_COUNT ? oldestUnpinned : oldest;
        rn_vk_image *idle = vk->imageCache[victim];
        vk->imageCache[victim] = NULL;
        vk->imageCacheBytes -= image_cache_bytes(idle);
        if (idle->stage) vk->imageCacheStageBytes -= buffer_capacity(idle->stage);
        image_cache_host_leave_locked(vk, idle);
        evicted[n++] = idle;
    }
    im->cacheAge = ++vk->imageCacheClock;
    im->cacheParkNs = rn_profile_now();
    vk->imageCache[slot] = im;
    if (im->surfId) *image_cache_miss_slot(vk, im->surfId) = 0;
    __atomic_fetch_add(&rn_vk_imgstat[2], 1, __ATOMIC_RELAXED);
    vk->imageCacheBytes += cacheBytes;
    vk->imageCacheStageBytes += stageBytes;
    image_cache_host_enter_locked(vk, im);
    const int trimHost = vk->imageCacheHostImportBytes > image_cache_host_import_limit(vk);
    pthread_mutex_unlock(&vk->renderPoolLock);
    for (unsigned i = 0; i < n; i++) image_destroy_async(vk, evicted[i]);
    if (trimHost) image_cache_trim_host_bindings(vk);
}

static int import_result_transient(VkResult result) {
    return result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_TOO_MANY_OBJECTS;
}

static rn_import_status import_host_buffer(rn_vk *vk, void *address, size_t bytes, rn_host_import kind,
                                           VkBuffer *outBuffer, VkDeviceMemory *outMemory, uint32_t *outMemType) {
    const int privateImport = kind == RN_IMPORT_READ_ONLY || kind == RN_IMPORT_SHARED_VRAM;
    if (!vk->GetMemoryHostPointerPropertiesEXT || (privateImport && !vk->bridgeReadOnlyHostImport)) return RN_IMPORT_STATUS_INELIGIBLE;
    const int addressable = kind == RN_IMPORT_HOST_BUFFER_RW_ADDRESSABLE;
    const int hostBuffer = kind == RN_IMPORT_HOST_BUFFER_RW || addressable;
    const VkExternalMemoryHandleTypeFlagBits handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkExternalMemoryBufferCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = handleType};
    VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (kind == RN_IMPORT_WRITEBACK)
        usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    else if (kind == RN_IMPORT_SHARED_VRAM)
        usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    else if (kind == RN_IMPORT_READ_ONLY) usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    else if (hostBuffer)
        usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (addressable) {
        if (!rn_vk_supports_buffer_address(vk) || !vk->GetPhysicalDeviceExternalBufferProperties || !vk->GetPhysicalDeviceProperties2) return RN_IMPORT_STATUS_INELIGIBLE;
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host};
        vk->GetPhysicalDeviceProperties2(vk->pd, &properties);
        const VkDeviceSize alignment = host.minImportedHostPointerAlignment;
        if (!alignment || (uintptr_t)address % alignment || bytes % alignment) return RN_IMPORT_STATUS_INELIGIBLE;
        usage = buffer_info(bytes).usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        const VkPhysicalDeviceExternalBufferInfo query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
            .usage = usage, .handleType = handleType};
        VkExternalBufferProperties capabilities = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vk->GetPhysicalDeviceExternalBufferProperties(vk->pd, &query, &capabilities);
        const VkExternalMemoryFeatureFlags supported = capabilities.externalMemoryProperties.externalMemoryFeatures;
        if (!(supported & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ||
            (supported & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)) return RN_IMPORT_STATUS_INELIGIBLE;
    }
    VkMemoryHostPointerPropertiesEXT pointer = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (vk->GetMemoryHostPointerPropertiesEXT(vk->dev, handleType, address, &pointer) != VK_SUCCESS) return RN_IMPORT_STATUS_INELIGIBLE;
    VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &external,
        .size = bytes, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    rn_import_status failure = RN_IMPORT_STATUS_INELIGIBLE;
    const VkResult created = vk->CreateBuffer(vk->dev, &info, NULL, &buffer);
    if (created != VK_SUCCESS) return import_result_transient(created) ? RN_IMPORT_STATUS_TRANSIENT : RN_IMPORT_STATUS_INELIGIBLE;
    VkMemoryRequirements requirements;
    vk->GetBufferMemoryRequirements(vk->dev, buffer, &requirements);
    const uint32_t types = requirements.memoryTypeBits & pointer.memoryTypeBits;
    if (requirements.size > bytes || !types) goto fail;
    const int type = (kind == RN_IMPORT_WRITEBACK || hostBuffer) ? host_memory_type(vk, types) : __builtin_ctz(types);
    if (type < 0) goto fail;
    VkImportMemoryHostPointerInfoEXT import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = handleType, .pHostPointer = address};
    const VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = &import,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = addressable ? (const void *)&flags : &import,
        .allocationSize = bytes, .memoryTypeIndex = (uint32_t)type};
    static const char *const labels[] = {"scanout", "iosurface_host", "iosurface_vram", "iosurface_writeback", "nocopy_host", "nocopy_host_addressable"};
    if (privateImport) vk->bridgeReadOnlyHostImport(address, bytes);
    const VkResult allocated = allocate_memory(vk, labels[kind], &allocation, &memory);
    if (privateImport) vk->bridgeReadOnlyHostImport(NULL, 0);
    if (allocated != VK_SUCCESS) {
        // RADV maps -ENOMEM from kernel userptr/host-import budget exhaustion to
        // VK_ERROR_INVALID_EXTERNAL_HANDLE even after GetMemoryHostPointerPropertiesEXT succeeded.
        failure = (import_result_transient(allocated) || allocated == VK_ERROR_INVALID_EXTERNAL_HANDLE)
            ? RN_IMPORT_STATUS_TRANSIENT : RN_IMPORT_STATUS_INELIGIBLE;
        goto fail;
    }
    const VkResult bound = vk->BindBufferMemory(vk->dev, buffer, memory, 0);
    if (bound != VK_SUCCESS) {
        failure = import_result_transient(bound) ? RN_IMPORT_STATUS_TRANSIENT : RN_IMPORT_STATUS_INELIGIBLE;
        goto fail;
    }
    *outBuffer = buffer;
    *outMemory = memory;
    if (outMemType) *outMemType = (uint32_t)type;
    return RN_IMPORT_STATUS_OK;
fail:
    vk->DestroyBuffer(vk->dev, buffer, NULL);
    if (memory) vk->FreeMemory(vk->dev, memory, NULL);
    return failure;
}

static int import_scanout(rn_vk *vk, uint32_t surface) {
    const unsigned slot = surface - 1;
    if (vk->scanout[slot].buffer) return 1;
    if (!vk->bridgeScanout) return 0;
    void *address = NULL;
    size_t bytes = 0;
    uint32_t width = 0, height = 0, pitch = 0;
    if (vk->bridgeScanout(surface, &width, &height, &pitch, &address, &bytes) ||
        !address || !width || !height || pitch % 4 || pitch < (uint64_t)width * 4 || bytes < (uint64_t)pitch * height)
        return 0;
    if (import_host_buffer(vk, address, bytes, RN_IMPORT_SCANOUT, &vk->scanout[slot].buffer, &vk->scanout[slot].memory, NULL) != RN_IMPORT_STATUS_OK) return 0;
    vk->scanout[slot].width = width;
    vk->scanout[slot].height = height;
    vk->scanout[slot].pitch = pitch;
    return 1;
}

static rn_vk_buffer *import_surface_buffer_status(rn_vk *vk, void *address, size_t bytes, rn_host_import kind,
                                                  rn_import_status *status) {
    if (!vk || vk->deviceFailed || !address || !bytes) {
        if (status) *status = RN_IMPORT_STATUS_INELIGIBLE;
        return NULL;
    }
    rn_vk_buffer *buffer = calloc(1, sizeof(*buffer));
    if (!buffer) {
        if (status) *status = RN_IMPORT_STATUS_TRANSIENT;
        return NULL;
    }
    const rn_import_status result = import_host_buffer(vk, address, bytes, kind, &buffer->buf, &buffer->mem, &buffer->memTypeIndex);
    if (result != RN_IMPORT_STATUS_OK) {
        free(buffer);
        if (status) *status = result;
        return NULL;
    }
    buffer->size = bytes;
    buffer->externalHost = 1;
    buffer->inVram = (kind == RN_IMPORT_SHARED_VRAM || kind == RN_IMPORT_SCANOUT);
    if (kind == RN_IMPORT_HOST_BUFFER_RW_ADDRESSABLE && !set_buffer_address(vk, buffer)) {
        rn_vk_buffer_destroy(vk, buffer);
        if (status) *status = RN_IMPORT_STATUS_INELIGIBLE;
        return NULL;
    }
    if (status) *status = RN_IMPORT_STATUS_OK;
    return buffer;
}

static rn_vk_buffer *import_surface_buffer(rn_vk *vk, void *address, size_t bytes, rn_host_import kind) {
    return import_surface_buffer_status(vk, address, bytes, kind, NULL);
}

rn_vk_buffer *rn_vk_import_read_only_host(rn_vk *vk, void *address, size_t bytes) {
    return import_surface_buffer(vk, address, bytes, RN_IMPORT_READ_ONLY);
}

rn_vk_buffer *rn_vk_import_writeback_host(rn_vk *vk, void *address, size_t bytes) {
    if (((uintptr_t)address | bytes) & 4095) return NULL;
    return import_surface_buffer(vk, address, bytes, RN_IMPORT_WRITEBACK);
}

rn_vk_buffer *rn_vk_import_host_buffer_rw(rn_vk *vk, void *address, size_t bytes) {
    if (((uintptr_t)address | bytes) & 4095) return NULL;
    rn_vk_buffer *b = import_surface_buffer(vk, address, bytes, RN_IMPORT_HOST_BUFFER_RW);
    if (b) b->map = address;
    return b;
}

int rn_vk_bridge_caps(const rn_vk *vk, uint32_t *out_caps) {
    if (!vk || !vk->bridgeCaps || !out_caps) return -1;
    return vk->bridgeCaps(out_caps);
}

int rn_vk_has_shared_surface(const rn_vk *vk) {
    return vk && vk->bridgeSharedSurface;
}

int rn_vk_shared_surface_call(rn_vk *vk, const struct rn_uc_shared_surface_req *req,
                              struct rn_uc_shared_surface_resp *resp) {
    if (!vk || !vk->bridgeSharedSurface || !req || !resp) return -1;
    return vk->bridgeSharedSurface(req, resp);
}

int rn_vk_has_shared_surface_v2(const rn_vk *vk) {
    return vk && vk->bridgeSharedSurfaceV2 && vk->bridgeCaps;
}

int rn_vk_shared_surface_call_v2(rn_vk *vk, const struct rn_uc_shared_surface_req_v2 *req,
                                 struct rn_uc_shared_surface_resp_v2 *resp) {
    if (!vk || !vk->bridgeSharedSurfaceV2 || !req || !resp) return -1;
    return vk->bridgeSharedSurfaceV2(req, resp);
}

rn_vk_buffer *rn_vk_import_host_buffer_rw_addressable(rn_vk *vk, void *address, size_t bytes) {
    if (((uintptr_t)address | bytes) & 4095) return NULL;
    rn_vk_buffer *b = import_surface_buffer(vk, address, bytes, RN_IMPORT_HOST_BUFFER_RW_ADDRESSABLE);
    if (b) b->map = address;
    return b;
}

rn_vk_buffer *rn_vk_import_host_buffer_rw_best(rn_vk *vk, void *address, size_t bytes, int prefer_addressable) {
    if (!vk || !address || !bytes || (((uintptr_t)address | bytes) & 4095)) return NULL;
    if (host_import_in_backoff(vk)) return NULL;
    const int tryAddr = prefer_addressable && rn_vk_supports_buffer_address(vk);
    rn_host_import kind = tryAddr ? RN_IMPORT_HOST_BUFFER_RW_ADDRESSABLE : RN_IMPORT_HOST_BUFFER_RW;
    rn_import_status status = RN_IMPORT_STATUS_INELIGIBLE;
    rn_vk_buffer *b = import_surface_buffer_status(vk, address, bytes, kind, &status);
    if (!b && tryAddr && status == RN_IMPORT_STATUS_INELIGIBLE) {
        kind = RN_IMPORT_HOST_BUFFER_RW;
        b = import_surface_buffer_status(vk, address, bytes, kind, &status);
    }
    if (!b && status == RN_IMPORT_STATUS_TRANSIENT) {
        const size_t targetFree = (bytes <= (SIZE_MAX / 4u) && bytes * 4u > (64u << 20))
            ? bytes * 4u : (64u << 20);
        if (image_cache_purge_host_bindings(vk, targetFree))
            b = import_surface_buffer_status(vk, address, bytes, kind, &status);
        if (!b && status == RN_IMPORT_STATUS_TRANSIENT &&
            image_cache_purge_host_bindings(vk, SIZE_MAX))
            b = import_surface_buffer_status(vk, address, bytes, kind, &status);
        if (!b && status == RN_IMPORT_STATUS_TRANSIENT)
            host_import_note_exhausted(vk);
    }
    if (b) {
        host_import_clear_backoff(vk);
        b->map = address;
    }
    return b;
}

rn_vk_buffer *rn_vk_import_shared_vram(rn_vk *vk, uint64_t token, size_t bytes) {
    if ((token | bytes) & 4095) return NULL;
    return import_surface_buffer(vk, (void *)(uintptr_t)token, bytes, RN_IMPORT_SHARED_VRAM);
}

rn_vk_buffer *rn_vk_image_shared_vram(rn_vk *vk, rn_vk_image *img, uint64_t token, size_t bytes) {
    if (!vk || !img || !token || !bytes) return NULL;
    rn_vk_image *root = img->base ? img->base : img;
    for (unsigned i = 0; i < RN_VK_SHARED_VRAM_SLOTS; i++) {
        if (root->sharedVram[i] && root->sharedVramToken[i] == token && root->sharedVramBytes[i] == bytes)
            return root->sharedVram[i];
    }
    // Size change invalidates any cached ping-pong slots from the previous geometry.
    for (unsigned i = 0; i < RN_VK_SHARED_VRAM_SLOTS; i++) {
        if (root->sharedVram[i] && root->sharedVramBytes[i] != bytes) {
            if (root->sharedDirectBuf == root->sharedVram[i]) {
                root->sharedDirectBuf = NULL;
                root->sharedDirectGen = 0;
            }
            buffer_destroy_async(vk, root->sharedVram[i]);
            root->sharedVram[i] = NULL;
            root->sharedVramToken[i] = 0;
            root->sharedVramBytes[i] = 0;
            root->sharedVramGen = 0;
        }
    }
    unsigned slot = RN_VK_SHARED_VRAM_SLOTS;
    for (unsigned i = 0; i < RN_VK_SHARED_VRAM_SLOTS; i++) {
        if (!root->sharedVram[i]) { slot = i; break; }
    }
    if (slot == RN_VK_SHARED_VRAM_SLOTS) {
        slot = root->sharedVramNext % RN_VK_SHARED_VRAM_SLOTS;
        if (root->sharedDirectBuf == root->sharedVram[slot]) {
            root->sharedDirectBuf = NULL;
            root->sharedDirectGen = 0;
        }
        buffer_destroy_async(vk, root->sharedVram[slot]);
        root->sharedVram[slot] = NULL;
        root->sharedVramToken[slot] = 0;
        root->sharedVramBytes[slot] = 0;
    }
    rn_vk_buffer *imported = rn_vk_import_shared_vram(vk, token, bytes);
    if (!imported) {
        for (unsigned i = 0; i < RN_VK_SHARED_VRAM_SLOTS; i++) {
            if (root->sharedVram[i]) {
                buffer_destroy_async(vk, root->sharedVram[i]);
                root->sharedVram[i] = NULL;
            }
            root->sharedVramToken[i] = 0;
            root->sharedVramBytes[i] = 0;
        }
        root->sharedVramNext = 0;
        root->sharedVramGen = 0;
        root->sharedDirectBuf = NULL;
        root->sharedDirectGen = 0;
        return NULL;
    }
    root->sharedVramNext = (slot + 1u) % RN_VK_SHARED_VRAM_SLOTS;
    root->sharedVram[slot] = imported;
    root->sharedVramToken[slot] = token;
    root->sharedVramBytes[slot] = bytes;
    return imported;
}

uint64_t rn_vk_image_shared_vram_gen(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->sharedVramGen;
}

void rn_vk_image_set_shared_vram_gen(rn_vk_image *img, uint64_t gen) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->sharedVramGen = gen;
    if (gen == 0) {
        root->sharedDirectBuf = NULL;
        root->sharedDirectGen = 0;
    }
}

void rn_vk_image_clear_shared_direct(rn_vk_image *img) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->sharedDirectBuf = NULL;
    root->sharedDirectGen = 0;
}

int rn_vk_image_is_shared_direct(const rn_vk_image *img) {
    if (!img) return 0;
    const rn_vk_image *root = img->base ? img->base : img;
    return root->sharedDirectBuf != NULL && root->sharedDirectBuf->sharedView != VK_NULL_HANDLE;
}

rn_vk_buffer *rn_vk_image_shared_direct_buf(const rn_vk_image *img, uint64_t *outGen) {
    if (outGen) *outGen = 0;
    if (!img) return NULL;
    const rn_vk_image *root = img->base ? img->base : img;
    if (!root->sharedDirectBuf || root->sharedDirectBuf->sharedView == VK_NULL_HANDLE || !root->sharedDirectGen)
        return NULL;
    if (outGen) *outGen = root->sharedDirectGen;
    return root->sharedDirectBuf;
}

int rn_vk_image_try_bind_shared_direct(rn_vk *vk, rn_vk_image *img, rn_vk_buffer *vramBuf, uint64_t gen) {
    if (!vk || !img || !vramBuf || !vramBuf->inVram || !vramBuf->mem || !gen) return 0;
    rn_vk_image *root = img->base ? img->base : img;
    if (root->d != 1 || root->levels != 1 || root->layers != 1 ||
        root->samples != VK_SAMPLE_COUNT_1_BIT || root->hasSwizzle ||
        root->aspect != VK_IMAGE_ASPECT_COLOR_BIT || root->viewType != VK_IMAGE_VIEW_TYPE_2D ||
        root->heapSlot != 0 || root->isBufferView)
        return 0;
    if (vramBuf->sharedImg && vramBuf->sharedView &&
        vramBuf->sharedImgW == root->w && vramBuf->sharedImgH == root->h &&
        (vramBuf->sharedImgFmt == root->fmt ||
         (vramBuf->sharedAltFmt != VK_FORMAT_UNDEFINED &&
          vramBuf->sharedAltFmt == root->fmt && vramBuf->sharedAltView))) {
        root->sharedDirectBuf = vramBuf;
        root->sharedDirectGen = gen;
        return 1;
    }
    if (vramBuf->sharedImgTried) return 0;
    vramBuf->sharedImgTried = 1;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, root->fmt, &fp);
    if (!(fp.linearTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return 0;
    VkFormat altFmt = (VkFormat)rn_shared_direct_alt_vk_format((uint32_t)root->fmt);
    if (altFmt != VK_FORMAT_UNDEFINED) {
        VkFormatProperties altFp;
        vk->GetPhysicalDeviceFormatProperties(vk->pd, altFmt, &altFp);
        if (!(altFp.linearTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            altFmt = VK_FORMAT_UNDEFINED;
    }
    const VkExternalMemoryImageCreateInfo ext = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    const VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &ext,
        .flags = altFmt != VK_FORMAT_UNDEFINED ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = root->fmt,
        .extent = {root->w, root->h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
    };
    VkImage directImg = VK_NULL_HANDLE;
    if (vk->CreateImage(vk->dev, &ici, NULL, &directImg) != VK_SUCCESS) return 0;
    const VkImageSubresource sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout sl = {0};
    vk->GetImageSubresourceLayout(vk->dev, directImg, &sr, &sl);
    VkMemoryRequirements mr = {0};
    vk->GetImageMemoryRequirements(vk->dev, directImg, &mr);
    if (!rn_shared_direct_layout_matches(sl.offset, sl.rowPitch, mr.size,
                                         root->w, root->texel, vramBuf->size,
                                         mr.memoryTypeBits, vramBuf->memTypeIndex)) {
        vk->DestroyImage(vk->dev, directImg, NULL);
        return 0;
    }
    if (vk->BindImageMemory(vk->dev, directImg, vramBuf->mem, 0) != VK_SUCCESS) {
        vk->DestroyImage(vk->dev, directImg, NULL);
        return 0;
    }
    const VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = directImg,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = root->fmt,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkImageView directView = VK_NULL_HANDLE;
    if (vk->CreateImageView(vk->dev, &vci, NULL, &directView) != VK_SUCCESS) {
        vk->DestroyImage(vk->dev, directImg, NULL);
        return 0;
    }
    VkImageView directAltView = VK_NULL_HANDLE;
    if (altFmt != VK_FORMAT_UNDEFINED) {
        VkImageViewCreateInfo avci = vci;
        avci.format = altFmt;
        if (vk->CreateImageView(vk->dev, &avci, NULL, &directAltView) != VK_SUCCESS) {
            directAltView = VK_NULL_HANDLE;
            altFmt = VK_FORMAT_UNDEFINED;
        }
    }
    vramBuf->sharedImg = directImg;
    vramBuf->sharedView = directView;
    vramBuf->sharedAltView = directAltView;
    vramBuf->sharedImgFmt = root->fmt;
    vramBuf->sharedAltFmt = altFmt;
    vramBuf->sharedImgW = root->w;
    vramBuf->sharedImgH = root->h;
    vramBuf->sharedImgInit = 0;
    root->sharedDirectBuf = vramBuf;
    root->sharedDirectGen = gen;
    return 1;
}

int rn_vk_image_shared_export_try_probe(rn_vk_image *img, uint32_t seed) {
    if (!img) return 0;
    rn_vk_image *root = img->base ? img->base : img;
    // Same IOSurface seed means another render pass within the same frame
    // (e.g., Chromium/Electron multi-pass rendering before Frame 1 is presented).
    // Skip redundant RESERVE calls without advancing the per-frame miss backoff.
    if (root->sharedExportHasMissSeed && root->sharedExportLastMissSeed == seed)
        return 0;
    if (root->sharedExportSkip > 0u) {
        root->sharedExportSkip--;
        root->sharedExportLastMissSeed = seed;
        root->sharedExportHasMissSeed = 1u;
        return 0;
    }
    return 1;
}

void rn_vk_image_shared_export_note_result(rn_vk_image *img, int accepted, uint32_t seed) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    if (accepted) {
        root->sharedExportSkip = 0;
        root->sharedExportMisses = 0;
        root->sharedExportHasMissSeed = 0;
        root->sharedExported = 1u;
        return;
    }
    root->sharedExportLastMissSeed = seed;
    root->sharedExportHasMissSeed = 1u;
    if (root->sharedExportMisses < 5u) root->sharedExportMisses++;
    // Allow Frame 1, Frame 2, and Frame 3 (distinct seeds) to probe immediately so
    // double/triple-buffered window surfaces promote as soon as WindowServer queries
    // them; internal offscreen surfaces back off 2 -> 4 -> 8 distinct frames.
    static const uint8_t backoff[6] = {0u, 0u, 0u, 2u, 4u, 8u};
    root->sharedExportSkip = backoff[root->sharedExportMisses];
}

int rn_vk_image_shared_query_try_probe(rn_vk_image *img, uint32_t seed, int eager) {
    if (!img) return 0;
    rn_vk_image *root = img->base ? img->base : img;
    // Never re-query the exact same seed that already missed (also eliminates
    // duplicate QUERY calls across rn_import_segment_dma and syncFromLockedSurface).
    if (root->sharedQueryHasMissSeed && root->sharedQueryLastMissSeed == seed)
        return 0;
    // Surfaces that have ever hit shared VRAM (or when eager mode is enabled) must
    // always query on every new seed so a producer skipping host writeback is never missed.
    if (eager || root->sharedQueryEverHit)
        return 1;
    if (root->sharedQuerySkip > 0u) {
        root->sharedQuerySkip--;
        root->sharedQueryLastMissSeed = seed;
        root->sharedQueryHasMissSeed = 1u;
        return 0;
    }
    return 1;
}

void rn_vk_image_shared_query_note_result(rn_vk_image *img, int hit, uint32_t seed) {
    if (!img) return;
    rn_vk_image *root = img->base ? img->base : img;
    if (hit) {
        root->sharedQueryEverHit = 1u;
        root->sharedQuerySkip = 0;
        root->sharedQueryMisses = 0;
        root->sharedQueryHasMissSeed = 0;
        return;
    }
    root->sharedQueryLastMissSeed = seed;
    root->sharedQueryHasMissSeed = 1u;
    if (root->sharedQueryEverHit) return;
    if (root->sharedQueryMisses < 5u) root->sharedQueryMisses++;
    // Probe immediately on the first 3 distinct seeds so genuine GPU producer surfaces
    // register interest and hit on Frame 2/3, then throttle non-GPU/CPU/NV12 surfaces
    // (3 -> 7 -> 15 distinct frames).
    static const uint8_t backoff[6] = {0u, 0u, 0u, 3u, 7u, 15u};
    root->sharedQuerySkip = backoff[root->sharedQueryMisses];
}

void rn_vk_shared_surface_note_known(rn_vk *vk, uint32_t surfId) {
    if (!vk || !surfId) return;
    for (unsigned i = 0; i < 1024u; i++) {
        if (__atomic_load_n(&vk->sharedKnownSurfIds[i], __ATOMIC_RELAXED) == surfId)
            return;
    }
    const uint32_t slot = __atomic_fetch_add(&vk->sharedKnownSurfCursor, 1u, __ATOMIC_RELAXED) & 1023u;
    __atomic_store_n(&vk->sharedKnownSurfIds[slot], surfId, __ATOMIC_RELEASE);
}

int rn_vk_shared_surface_is_known(const rn_vk *vk, uint32_t surfId) {
    if (!vk || !surfId) return 0;
    for (unsigned i = 0; i < 1024u; i++) {
        if (__atomic_load_n(&vk->sharedKnownSurfIds[i], __ATOMIC_ACQUIRE) == surfId)
            return 1;
    }
    return 0;
}

static int ensure_scanout_blit_image(rn_vk *vk, unsigned slot, uint32_t w, uint32_t h, VkFormat fmt) {
    if (!vk->CmdBlitImage) return 0;
    if (vk->scanout[slot].blitImg && vk->scanout[slot].blitW == w &&
        vk->scanout[slot].blitH == h && vk->scanout[slot].blitFmt == fmt)
        return 1;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, fmt, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    if ((fp.optimalTilingFeatures & need) != need) return 0;
    if (vk->scanout[slot].blitImg) {
        vk->DestroyImage(vk->dev, vk->scanout[slot].blitImg, NULL);
        vk->scanout[slot].blitImg = VK_NULL_HANDLE;
    }
    if (vk->scanout[slot].blitMem) {
        vk->FreeMemory(vk->dev, vk->scanout[slot].blitMem, NULL);
        vk->scanout[slot].blitMem = VK_NULL_HANDLE;
    }
    vk->scanout[slot].blitW = 0;
    vk->scanout[slot].blitH = 0;
    vk->scanout[slot].blitFmt = VK_FORMAT_UNDEFINED;
    const VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    if (vk->CreateImage(vk->dev, &ici, NULL, &img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->dev, img, &mr);
    const int mt = device_local_memory_type(vk, mr.memoryTypeBits);
    if (mt < 0) {
        vk->DestroyImage(vk->dev, img, NULL);
        return 0;
    }
    const VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = (uint32_t)mt,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vk->AllocateMemory(vk->dev, &mai, NULL, &mem) != VK_SUCCESS) {
        vk->DestroyImage(vk->dev, img, NULL);
        return 0;
    }
    if (vk->BindImageMemory(vk->dev, img, mem, 0) != VK_SUCCESS) {
        vk->DestroyImage(vk->dev, img, NULL);
        vk->FreeMemory(vk->dev, mem, NULL);
        return 0;
    }
    vk->scanout[slot].blitImg = img;
    vk->scanout[slot].blitMem = mem;
    vk->scanout[slot].blitW = w;
    vk->scanout[slot].blitH = h;
    vk->scanout[slot].blitFmt = fmt;
    return 1;
}

static inline VkImageLayout sampled_layout_for(const rn_vk_image *im) {
    if (!im) return VK_IMAGE_LAYOUT_GENERAL;
    const rn_vk_image *r = im->base ? im->base : im;
    if (r->storage || r->heapSlot || (r->sharedDirectBuf && r->sharedDirectBuf->sharedImg))
        return VK_IMAGE_LAYOUT_GENERAL;
    return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

typedef struct {
    VkImageMemoryBarrier barriers[64];
    VkPipelineStageFlags srcStage;
    VkPipelineStageFlags dstStage;
    unsigned count;
} rn_img_barrier_batch;

static void image_transition_params(VkImageLayout newLayout, VkAccessFlags *dstAccessOut, VkPipelineStageFlags *dstStageOut) {
    VkAccessFlags dstAccess = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    switch (newLayout) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        dstAccess = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dstStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        dstAccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dstStage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        break;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        dstAccess = VK_ACCESS_SHADER_READ_BIT;
        dstStage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        dstAccess = VK_ACCESS_TRANSFER_READ_BIT;
        dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        dstAccess = VK_ACCESS_TRANSFER_WRITE_BIT;
        dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        break;
    default:
        break;
    }
    *dstAccessOut = dstAccess;
    *dstStageOut = dstStage;
}

static inline VkPipelineStageFlags rn_stage2_to_1(VkPipelineStageFlags2 s, int isSrc) {
    VkPipelineStageFlags out = (VkPipelineStageFlags)(s & 0xffffffffu);
    if (s & (VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_RESOLVE_BIT |
             VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT))
        out |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (!out) out = isSrc ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    return out;
}

static inline VkAccessFlags rn_access2_to_1(VkAccessFlags2 a) {
    VkAccessFlags out = (VkAccessFlags)(a & 0xffffffffu);
    if (a & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT))
        out |= VK_ACCESS_SHADER_READ_BIT;
    if (a & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
        out |= VK_ACCESS_SHADER_WRITE_BIT;
    return out;
}

static inline VkPipelineStageFlags2 rn_sampled_shader_stages2(const rn_vk *vk) {
    VkPipelineStageFlags2 st = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    if (vk->tessellationShader)
        st |= VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT;
    if (vk->meshShader)
        st |= VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | (vk->taskShader ? VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT : 0);
    return st;
}

static void rn_cmd_mem_barrier2(rn_vk *vk, VkCommandBuffer cb,
    VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
    VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess,
    VkDependencyFlags depFlags) {
    if (vk->sync2 && vk->CmdPipelineBarrier2) {
        const VkMemoryBarrier2 mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = srcStage, .srcAccessMask = srcAccess,
            .dstStageMask = dstStage, .dstAccessMask = dstAccess,
        };
        const VkDependencyInfo di = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .dependencyFlags = depFlags,
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &mb,
        };
        vk->CmdPipelineBarrier2(cb, &di);
        return;
    }
    if (!vk->CmdPipelineBarrier) return;
    const VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = rn_access2_to_1(srcAccess),
        .dstAccessMask = rn_access2_to_1(dstAccess),
    };
    const int hasMem = (srcAccess || dstAccess) ? 1 : 0;
    vk->CmdPipelineBarrier(cb, rn_stage2_to_1(srcStage, 1), rn_stage2_to_1(dstStage, 0),
        depFlags, hasMem ? 1u : 0u, hasMem ? &mb : NULL, 0, NULL, 0, NULL);
}

static void image_transition_src_params2(const rn_vk *vk, VkImageLayout oldLayout,
    VkAccessFlags2 *srcAccessOut, VkPipelineStageFlags2 *srcStageOut) {
    switch (oldLayout) {
    case VK_IMAGE_LAYOUT_UNDEFINED:
        *srcAccessOut = VK_ACCESS_2_NONE;
        *srcStageOut = VK_PIPELINE_STAGE_2_NONE;
        break;
    case VK_IMAGE_LAYOUT_PREINITIALIZED:
        *srcAccessOut = VK_ACCESS_2_HOST_WRITE_BIT;
        *srcStageOut = VK_PIPELINE_STAGE_2_HOST_BIT;
        break;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        *srcAccessOut = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        *srcStageOut = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        *srcAccessOut = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        *srcStageOut = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        *srcAccessOut = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        *srcStageOut = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        *srcAccessOut = VK_ACCESS_2_NONE;
        *srcStageOut = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        break;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        *srcAccessOut = VK_ACCESS_2_NONE;
        *srcStageOut = rn_sampled_shader_stages2(vk);
        break;
    default:
        *srcAccessOut = VK_ACCESS_2_MEMORY_WRITE_BIT;
        *srcStageOut = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        break;
    }
}

static void image_transition_dst_params2(const rn_vk *vk, VkImageLayout newLayout,
    VkAccessFlags2 *dstAccessOut, VkPipelineStageFlags2 *dstStageOut) {
    switch (newLayout) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        *dstAccessOut = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        *dstStageOut = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        *dstAccessOut = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        *dstStageOut = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        break;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        *dstAccessOut = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        *dstStageOut = rn_sampled_shader_stages2(vk);
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        *dstAccessOut = VK_ACCESS_2_TRANSFER_READ_BIT;
        *dstStageOut = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        *dstAccessOut = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        *dstStageOut = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        break;
    default:
        *dstAccessOut = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        *dstStageOut = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        break;
    }
}

static void img_barrier_batch_flush(rn_vk *vk, VkCommandBuffer cb, rn_img_barrier_batch *bb) {
    if (!bb || !bb->count) return;
    if (vk && vk->sync2 && vk->CmdPipelineBarrier2) {
        VkImageMemoryBarrier2 b2[64];
        for (unsigned i = 0; i < bb->count; i++) {
            const VkImageMemoryBarrier *src = &bb->barriers[i];
            VkAccessFlags2 sa, da;
            VkPipelineStageFlags2 ss, ds;
            image_transition_src_params2(vk, src->oldLayout, &sa, &ss);
            image_transition_dst_params2(vk, src->newLayout, &da, &ds);
            b2[i] = (VkImageMemoryBarrier2){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = ss, .srcAccessMask = sa,
                .dstStageMask = ds, .dstAccessMask = da,
                .oldLayout = src->oldLayout, .newLayout = src->newLayout,
                .srcQueueFamilyIndex = src->srcQueueFamilyIndex,
                .dstQueueFamilyIndex = src->dstQueueFamilyIndex,
                .image = src->image,
                .subresourceRange = src->subresourceRange,
            };
        }
        const VkDependencyInfo di = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = bb->count,
            .pImageMemoryBarriers = b2,
        };
        vk->CmdPipelineBarrier2(cb, &di);
    } else if (vk && vk->CmdPipelineBarrier) {
        vk->CmdPipelineBarrier(cb, bb->srcStage, bb->dstStage, 0, 0, NULL, 0, NULL, bb->count, bb->barriers);
    }
    bb->count = 0;
    bb->srcStage = 0;
    bb->dstStage = 0;
}

static void image_transition(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *im, VkImageLayout newLayout, int discardOld) {
    if (!im) return;
    rn_vk_image *r = im->base ? im->base : im;
    if (r->isBufferView || !r->img || (r->sharedDirectBuf && r->sharedDirectBuf->sharedImg)) return;
    if (r->initialized && r->layout == newLayout) return;
    const VkImageLayout oldLayout = (!r->initialized || discardOld) ? VK_IMAGE_LAYOUT_UNDEFINED : r->layout;
    if (vk->sync2 && vk->CmdPipelineBarrier2) {
        VkAccessFlags2 sa, da;
        VkPipelineStageFlags2 ss, ds;
        image_transition_src_params2(vk, oldLayout, &sa, &ss);
        image_transition_dst_params2(vk, newLayout, &da, &ds);
        const VkImageMemoryBarrier2 b2 = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = ss, .srcAccessMask = sa,
            .dstStageMask = ds, .dstAccessMask = da,
            .oldLayout = oldLayout, .newLayout = newLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = r->img,
            .subresourceRange = image_range(r),
        };
        const VkDependencyInfo di = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 1u,
            .pImageMemoryBarriers = &b2,
        };
        vk->CmdPipelineBarrier2(cb, &di);
    } else if (vk->CmdPipelineBarrier) {
        VkAccessFlags dstAccess;
        VkPipelineStageFlags dstStage;
        image_transition_params(newLayout, &dstAccess, &dstStage);
        const VkImageMemoryBarrier b = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = oldLayout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = dstAccess,
            .oldLayout = oldLayout,
            .newLayout = newLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = r->img,
            .subresourceRange = image_range(r),
        };
        vk->CmdPipelineBarrier(cb,
            oldLayout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            dstStage, 0, 0, NULL, 0, NULL, 1, &b);
    }
    r->layout = newLayout;
    r->initialized = 1;
}

// A new texture reads as zeros until something writes it. Its storage is a slice of a slab or a pooled allocation that
// an earlier texture used; only render targets and host uploads cleared it, so a texture whose first write was a copy
// into one level, one slice or one rectangle showed the earlier texture everywhere else.
#define RN_VK_ZERO_FILL_BYTES (256u << 10)
#define RN_VK_ZERO_FILL_REGIONS 64u

// Images whose pixels come from elsewhere (an IOSurface, the caller's host memory, shared VRAM), images placed in a
// caller's heap (their first contents are the caller's business) and images with unbound pages keep their own paths.
static int image_format_zero_fills(const rn_vk *vk, const rn_vk_image *r) {
    const unsigned block = rn_vk_format_block_dim(r->format);
    if (block == 1) return vk->CmdClearColorImage != NULL;
    return block > 1 && r->texel && vk->CmdCopyBufferToImage != NULL &&
        (uint64_t)((r->w + block - 1) / block) * r->texel <= RN_VK_ZERO_FILL_BYTES;
}

static int image_takes_zero_fill(const rn_vk *vk, const rn_vk_image *r) {
    if (!r->img || r->isBufferView || r->hostmem || r->surfId || r->isSparse || r->heap || r->sharedDirectBuf ||
        r->aspect != VK_IMAGE_ASPECT_COLOR_BIT || r->samples != VK_SAMPLE_COUNT_1_BIT) return 0;
    return image_format_zero_fills(vk, r);
}

static rn_vk_buffer *zero_fill_source(rn_vk *vk) {
    rn_vk_buffer *have = atomic_load_explicit(&vk->zeroFill, memory_order_acquire);
    if (have) return have;
    rn_vk_buffer *made = create_host_buffer(vk, RN_VK_ZERO_FILL_BYTES, 1, NULL);
    if (!made) return NULL;
    if (atomic_compare_exchange_strong_explicit(&vk->zeroFill, &have, made, memory_order_acq_rel, memory_order_acquire))
        return made;
    rn_vk_buffer_destroy(vk, made);
    return have;
}

// Writes zeros to every level and layer of `r`, which is in TRANSFER_DST_OPTIMAL. A block-compressed format cannot be
// cleared, so its levels are copied in bands of block rows from one small buffer of zeros.
static int zero_fill_image(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *r) {
    const unsigned block = rn_vk_format_block_dim(r->format);
    if (block == 1) {
        const VkClearColorValue zero = {0};
        const VkImageSubresourceRange range = image_range(r);
        vk->CmdClearColorImage(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        return 1;
    }
    rn_vk_buffer *zeros = zero_fill_source(vk);
    if (!zeros) return 0;
    VkBufferImageCopy regions[RN_VK_ZERO_FILL_REGIONS];
    uint32_t count = 0;
    for (uint32_t level = 0; level < r->levels; level++) {
        const VkExtent3D e = mip_extent(r, level);
        const uint64_t rowBytes = (uint64_t)((e.width + block - 1) / block) * r->texel;
        const uint32_t blockRows = (e.height + block - 1) / block;
        const uint32_t band = (uint32_t)(RN_VK_ZERO_FILL_BYTES / rowBytes);
        for (uint32_t layer = 0; layer < r->layers; layer++) {
            for (uint32_t z = 0; z < e.depth; z++) {
                for (uint32_t row = 0; row < blockRows; row += band) {
                    const uint32_t rows = blockRows - row < band ? blockRows - row : band;
                    const uint32_t y = row * block;
                    regions[count++] = (VkBufferImageCopy){
                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1},
                        .imageOffset = {0, (int32_t)y, (int32_t)z},
                        .imageExtent = {e.width, row + rows == blockRows ? e.height - y : rows * block, 1},
                    };
                    if (count == RN_VK_ZERO_FILL_REGIONS) {
                        vk->CmdCopyBufferToImage(cb, zeros->buf, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions);
                        count = 0;
                    }
                }
            }
        }
    }
    if (count) vk->CmdCopyBufferToImage(cb, zeros->buf, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions);
    return 1;
}

static int encode_scanout_copy(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *root, uint32_t surface, int target10Bit) {
    if (!root || root->base || surface < 1 || surface > sizeof(vk->scanout) / sizeof(vk->scanout[0]) || root->d != 1 || root->samples != VK_SAMPLE_COUNT_1_BIT ||
        !root->initialized || root->dirty || root->levels != 1 || root->layers != 1)
        return 0;
    const int isBgra8 = (root->fmt == VK_FORMAT_B8G8R8A8_UNORM || root->fmt == VK_FORMAT_B8G8R8A8_SRGB);
    const int isRgb10 = (root->fmt == VK_FORMAT_A2R10G10B10_UNORM_PACK32);
    if (!isBgra8 && !isRgb10) return 0;
    const unsigned slot = surface - 1;
    if (!import_scanout(vk, surface)) return 0;
    const uint32_t dstW = vk->scanout[slot].width;
    const uint32_t dstH = vk->scanout[slot].height;
    const int sameSize = (root->w == dstW && root->h == dstH);
    const int directCopy = sameSize && (target10Bit ? isRgb10 : isBgra8);
    // Transition root to TRANSFER_SRC_OPTIMAL in the same barrier so RADV decompresses any DCC metadata.
    const int needRootTrans = root->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkImageMemoryBarrier rootTrans = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = root->layout,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = root->img,
        .subresourceRange = image_range(root),
    };
    VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 1, &before, 0, NULL, needRootTrans ? 1 : 0, needRootTrans ? &rootTrans : NULL);
    if (needRootTrans) root->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImage copySrc = root->img;
    if (!directCopy) {
        VkFormatProperties srcFp;
        vk->GetPhysicalDeviceFormatProperties(vk->pd, root->fmt, &srcFp);
        if (!(srcFp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return 0;
        const VkFormat dstFmt = target10Bit
            ? VK_FORMAT_A2R10G10B10_UNORM_PACK32
            : (root->fmt == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM);
        if (!ensure_scanout_blit_image(vk, slot, dstW, dstH, dstFmt)) return 0;
        const VkImageMemoryBarrier prep = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk->scanout[slot].blitImg,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 0, NULL, 1, &prep);
        const VkImageBlit blit = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .srcOffsets = {{0, 0, 0}, {(int32_t)root->w, (int32_t)root->h, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstOffsets = {{0, 0, 0}, {(int32_t)dstW, (int32_t)dstH, 1}},
        };
        vk->CmdBlitImage(cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            vk->scanout[slot].blitImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
            sameSize ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        const VkImageMemoryBarrier mid = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk->scanout[slot].blitImg,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 0, NULL, 1, &mid);
        copySrc = vk->scanout[slot].blitImg;
    }
    VkBufferImageCopy copy = {.bufferRowLength = vk->scanout[slot].pitch / 4,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {dstW, dstH, 1}};
    vk->CmdCopyImageToBuffer(cb, copySrc, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vk->scanout[slot].buffer, 1, &copy);
    VkMemoryBarrier after = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &after, 0, NULL, 0, NULL);
    return 1;
}
// An image over host memory the caller owns (an IOSurface's pixels): linear, in the pages the kext wires for the GPU (RN_UC_BO_USERPTR through VK_EXT_external_memory_host), so the GPU
// samples and renders in them and nothing is copied. `pitch` is the surface's bytes per row and must be the one the driver gives the linear image; `bytes` its size. NULL (and
// rn_vk_image_last_error says why): the caller keeps copying.
rn_vk_image *rn_vk_image_from_host(rn_vk *vk, int format, uint32_t w, uint32_t h, void *ptr, size_t pitch, size_t bytes) {
    g_image_err = "bad size or format";
    const unsigned texel = rn_vk_format_texel_bytes(format);
    if (!vk->hostimport) { g_image_err = "no VK_EXT_external_memory_host"; return NULL; }
    if (!texel || !w || !h || !ptr || ((uintptr_t)ptr & 4095) || !bytes) return NULL;
    rn_vk_image *im = calloc(1, sizeof(*im));
    if (!im) return NULL;
    im->fmt = vk_format(format); im->format = format; im->w = w; im->h = h; im->d = 1; im->texel = texel; im->hostmem = 1;
    im->aspect = VK_IMAGE_ASPECT_COLOR_BIT; im->samples = VK_SAMPLE_COUNT_1_BIT; im->levels = 1; im->layers = 1; im->viewType = VK_IMAGE_VIEW_TYPE_2D; im->hostptr = ptr; im->hostpitch = pitch;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, im->fmt, &fp);
    const VkFormatFeatureFlags f = fp.linearTilingFeatures;
    if (!(f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) { g_image_err = "linear format features"; goto fail; }
    im->storage = format != RN_VK_A8 && (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    im->color = format != RN_VK_A8 && (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = im->fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                             .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR, .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                             .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                             .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (im->color ? color_target_usage(vk) : 0) | (im->storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0)};
    if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) { g_image_err = "vkCreateImage (linear)"; goto fail; }
    VkImageSubresource sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout sl;
    vk->GetImageSubresourceLayout(vk->dev, im->img, &sr, &sl);
    if (sl.offset != 0 || sl.rowPitch != pitch) { g_image_err = "the surface's row pitch is not the linear image's"; goto fail; }
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->dev, im->img, &mr);
    if (mr.size > bytes) { g_image_err = "the image is larger than the surface"; goto fail; }
    VkMemoryHostPointerPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (vk->GetMemoryHostPointerPropertiesEXT(vk->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hp) != VK_SUCCESS) { g_image_err = "vkGetMemoryHostPointerPropertiesEXT"; goto fail; }
    int mt = -1;
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & hp.memoryTypeBits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { mt = (int)i; break; }
    if (mt < 0) { g_image_err = "no memory type for the host pointer"; goto fail; }
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = ptr};
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = (bytes + 4095) & ~(size_t)4095, .memoryTypeIndex = (uint32_t)mt};
    if (vk->AllocateMemory(vk->dev, &mai, NULL, &im->mem) != VK_SUCCESS) { g_image_err = "vkAllocateMemory of the host pointer"; goto fail; }
    if (vk->BindImageMemory(vk->dev, im->img, im->mem, 0) != VK_SUCCESS) { g_image_err = "vkBindImageMemory (host)"; goto fail; }
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = im->fmt,
                                 .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS}};
    if (format == RN_VK_A8) { vci.components = (VkComponentMapping){VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R}; im->color = 0; im->storage = 0; }
    if (vk->CreateImageView(vk->dev, &vci, NULL, &im->view) != VK_SUCCESS) { g_image_err = "vkCreateImageView (host)"; goto fail; }
    return im;
fail:
    rn_vk_image_destroy(vk, im);
    return NULL;
}
int rn_vk_image_is_host(rn_vk_image *im) { return (im->base ? im->base : im)->hostmem; }
size_t rn_vk_image_row_bytes(rn_vk_image *im) { rn_vk_image *r = im->base ? im->base : im; return r->hostmem ? r->hostpitch : (size_t)im->w * im->texel; }
static void image_readback_now(rn_vk *vk, rn_vk_image *r);
void *rn_vk_image_staging(rn_vk_image *im) {
    rn_vk_image *r = im->base ? im->base : im;
    // The readback uses the shared recording scratch and queue: acquire recordLock before submitLock
    // so readbacks from other threads (replaceRegion, getBytes) serialize against async recording.
    rn_vk *rbvk = __atomic_load_n(&g_readback_vk, __ATOMIC_ACQUIRE);
    if (r->gpudirty && !r->hostmem && rbvk) {
        lock_record(rbvk);
        lock_submit(rbvk);
        if (r->gpudirty) image_readback_now(rbvk, r);
        unlock_submit(rbvk);
        unlock_record(rbvk);
    }
    return r->hostmem ? r->hostptr : rn_vk_image_subresource(im, 0, 0, NULL);
}

// Metal lets a kernel write a texture whose format Vulkan cannot bind as a storage image: the sRGB formats (the wallpaper blur of the iOS simulator writes BGRA8Unorm_sRGB) and
// BGR10A2. Such a texture gets a linear RGBA16F stand-in of the same shape. The kernel reads and writes the stand-in; the texture is blitted into it before the dispatch and
// out of it afterwards, and the blit converts the format both ways (the sRGB encoding included, which is what Metal does for a write to an sRGB texture).
static atomic_ullong store_proxies_made;
uint64_t rn_vk_store_proxies_made(void) { return atomic_load(&store_proxies_made); }
static int store_proxy_format(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_B8G8R8A8_UNORM: return 1;
    default: return 0;
    }
}
static int store_proxy_allowed(const rn_vk_image *im) {
    // The conversion blits use the backing image's own format, so a view that reinterprets it cannot be converted faithfully.
    return im && (!im->base || im->fmt == im->base->fmt) && (!im->storage || vk_force_store_proxy) && !im->isBufferView && !im->hasSwizzle && im->samples == VK_SAMPLE_COUNT_1_BIT && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        (im->viewType == VK_IMAGE_VIEW_TYPE_2D || im->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY) && im->levels >= 1 && im->levels <= 32 && store_proxy_format(im->fmt);
}
int rn_vk_image_can_store_or_proxy(const rn_vk_image *im) {
    return im && !im->isBufferView && !im->hasSwizzle && (im->storage || store_proxy_allowed(im));
}
// Made before the submit lock is taken (an image is not created under it); fill_writes only uses what is there.
static void store_proxy_prepare(rn_vk *vk, rn_vk_image *im) {
    if (!store_proxy_allowed(im) || im->storeProxy) return;
    VkFormatProperties own, half;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, im->fmt, &own);
    vk->GetPhysicalDeviceFormatProperties(vk->pd, VK_FORMAT_R16G16B16A16_SFLOAT, &half);
    const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((own.optimalTilingFeatures & blit) != blit || (half.optimalTilingFeatures & (blit | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) != (blit | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) return;
    rn_vk_image *proxy = rn_vk_image_create_layout(vk, RN_VK_RGBA16F, im->w, im->h, 1, 1, im->levels, im->layers,
        im->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY ? RN_IMAGE_2D_ARRAY : RN_IMAGE_2D);
    if (!proxy) return;
    if (!proxy->storage || proxy->base) { rn_vk_image_destroy(vk, proxy); return; }
    im->storeProxy = proxy;
    atomic_fetch_add(&store_proxies_made, 1);
}
void rn_vk_image_prepare_store_proxy(rn_vk *vk, rn_vk_image *image) {
    if (!vk || !image) return;
    ensure_vk_env();
    store_proxy_prepare(vk, image);
}
static void store_proxies_prepare(rn_vk *vk, const rn_vk_compute *c, const rn_vk_arg *args);
// The blits of the stand-ins of one dispatch: into them (to_proxy) before the kernel runs, out of them after it. Every level and layer of the image, nearest.
static void store_proxies_blit(rn_vk *vk, VkCommandBuffer cb, int to_proxy) {
    if (!vk->nStoreProxies) return;
    VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, NULL, 0, NULL);
    for (unsigned i = 0; i < vk->nStoreProxies; i++) {
        rn_vk_image *real = vk->storeProxies[i].real, *proxy = vk->storeProxies[i].proxy;
        rn_vk_image *srcImg = to_proxy ? real : proxy;
        rn_vk_image *dstImg = to_proxy ? proxy : real;
        image_transition(vk, cb, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0);
        image_transition(vk, cb, dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, to_proxy);
        proxy->dirty = 0;                                             // its content is the texture's, never its own host copy
        for (uint32_t level = 0; level < real->levels; level++) {
            const int32_t w = (int32_t)(real->w >> level ? real->w >> level : 1), h = (int32_t)(real->h >> level ? real->h >> level : 1);
            const VkImageSubresourceLayers realLayers = {VK_IMAGE_ASPECT_COLOR_BIT, real->level + level, real->layer, real->layers};
            const VkImageSubresourceLayers proxyLayers = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, real->layers};
            const VkImageBlit blit = {.srcSubresource = to_proxy ? realLayers : proxyLayers, .srcOffsets = {{0, 0, 0}, {w, h, 1}},
                .dstSubresource = to_proxy ? proxyLayers : realLayers, .dstOffsets = {{0, 0, 0}, {w, h, 1}}};
            vk->CmdBlitImage(cb, srcImg->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstImg->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        }
        if (to_proxy) image_transition(vk, cb, proxy, VK_IMAGE_LAYOUT_GENERAL, 0);
    }
    VkMemoryBarrier after = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &after, 0, NULL, 0, NULL);
}
// The image a storage binding of a kernel is given: the image itself, or its stand-in (noted for the blits of the dispatch). NULL: it cannot be written by a kernel.
static rn_vk_image *store_target(rn_vk *vk, const char *stage, rn_vk_image *im) {
    if (im->storage && !(vk_force_store_proxy && im->storeProxy)) return im;
    if (strcmp(stage, "compute") != 0 || !im->storeProxy || !store_proxy_allowed(im)) return NULL;
    for (unsigned i = 0; i < vk->nStoreProxies; i++) if (vk->storeProxies[i].real == im) return im->storeProxy;
    if (vk->nStoreProxies == RN_VK_MAX_BINDINGS) return NULL;
    vk->storeProxies[vk->nStoreProxies].real = im;
    vk->storeProxies[vk->nStoreProxies++].proxy = im->storeProxy;
    return im->storeProxy;
}

typedef struct { uint32_t local[3], groups[3], pc[32]; } region;

// Fills the descriptor writes of one set from the resources of a dispatch or a draw. Every image goes into `in` (it must be current on the card before the work), the ones the shader
// may write into `out` (copied back afterwards). 0, or 4 (buffer offset) or 6 (resource missing or unusable).
// The view of one mip level of a storage image, made on first use: callers hold the submit lock.
static VkImageView mip_level_view(rn_vk *vk, rn_vk_image *im, uint32_t level) {
    if (im->storageLevels[level]) return im->storageLevels[level];
    VkImageSubresourceRange range = image_range(im);
    range.baseMipLevel += level;
    range.levelCount = 1;
    const VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = im->viewType, .format = im->fmt, .subresourceRange = range,
        .components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY}};
    VkImageView view = VK_NULL_HANDLE;
    if (vk->CreateImageView(vk->dev, &vci, NULL, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    return im->storageLevels[level] = view;
}

static inline __attribute__((always_inline)) VkDeviceSize arg_dyn_range(const rn_vk *vk, int isUbo, const rn_vk_arg *a) {
    if (!a || !a->buffer || a->offset >= a->buffer->size || a->offset > UINT32_MAX) return 0;
    const VkDeviceSize align = isUbo ? vk->uniformAlign : vk->storageAlign;
    if (align && (((align & (align - 1)) == 0) ? ((a->offset & (align - 1)) != 0) : ((a->offset % align) != 0))) return 0;
    const VkDeviceSize avail = a->buffer->size - a->offset;
    VkDeviceSize range = 0;
    if (a->range) {
        if (a->range > avail) return 0;
        range = a->range;
    } else if (a->dynamic_range) {
        if (a->dynamic_range > avail) return 0;
        range = a->dynamic_range;
    } else {
        range = avail;
    }
    if (isUbo && vk->maxUniformBufferRange && range > vk->maxUniformBufferRange)
        range = vk->maxUniformBufferRange;
    return range;
}

static inline __attribute__((always_inline)) int arg_uses_dynamic_offset(const rn_vk *vk, int isUbo, const rn_vk_arg *a) {
    if (!a || !a->buffer || a->offset >= a->buffer->size || a->offset > UINT32_MAX) return 0;
    const VkDeviceSize align = isUbo ? vk->uniformAlign : vk->storageAlign;
    if (align && (((align & (align - 1)) == 0) ? ((a->offset & (align - 1)) != 0) : ((a->offset % align) != 0))) return 0;
    const VkDeviceSize avail = a->buffer->size - a->offset;
    if (a->range) return a->range <= avail;
    if (a->dynamic_range) return a->dynamic_range <= avail;
    return 1;
}

struct rn_vk_accel_struct {
    VkAccelerationStructureKHR handle;
    rn_vk_buffer *storage;
    uint64_t size;
    uint64_t deviceAddress;
    uint32_t isTlas;
};

typedef struct {
    rn_vk_image *target, *snapshot;
} rn_color_feedback;

static rn_vk_image *scratch_for_color_target(rn_vk *vk, const rn_vk_image *im,
    rn_vk_image *const used[8], unsigned nused);

static int snapshot_view_matches(const rn_vk_image *im, const rn_vk_image *target) {
    return (im->base ? im->base : im) == target && im->format == target->format &&
           im->fmt == target->fmt && !im->hasSwizzle && im->viewType == VK_IMAGE_VIEW_TYPE_2D;
}

// Only redirect the physical sampled descriptor. The original argument must
// remain in the input list for uploads, hazard detection and pass restarts.
static rn_vk_image *sampled_binding(rn_vk *vk, rn_vk_image *im, rn_color_feedback *feedback) {
    if (!feedback || !feedback->target || !snapshot_view_matches(im, feedback->target)) return im;
    if (!feedback->snapshot) {
        feedback->snapshot = scratch_for_color_target(vk, feedback->target, NULL, 0);
        if (!feedback->snapshot) vk_err(vk, "cannot allocate color feedback snapshot");
    }
    return feedback->snapshot;
}

static int fill_writes_ex(rn_vk *vk, const char *stage, unsigned n, const unsigned *kinds, const unsigned *binds, const unsigned *counts, const VkSampler *statics, const uint8_t *isDyn, const rn_vk_arg *args, VkDescriptorSet set, VkDescriptorSet inset,
                       VkDescriptorBufferInfo *bi, VkDescriptorImageInfo *ii, VkBufferView *views, VkWriteDescriptorSet *w, rn_vk_image **in, unsigned *nin, rn_vk_image **out, unsigned *nout, rn_color_feedback *feedback) {
    // args, bi and ii are per element: a binding of `counts[i]` descriptors consumes that many consecutive entries.
    unsigned ai = 0;
    for (unsigned i = 0; i < n; i++) {
        const unsigned cnt = counts ? counts[i] : 1;
        if (!cnt || cnt > RN_VK_MAX_BINDINGS - ai) return 6;
        const int dyn = isDyn && isDyn[i] != 0;
        VkDescriptorType dtype = desc_type(kinds[i]);
        if (dyn) {
            if (kinds[i] == RN_VK_UNIFORM_BUFFER) dtype = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            else if (kinds[i] == RN_VK_BUFFER) dtype = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        }
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = binds[i], .descriptorCount = cnt, .descriptorType = dtype};
        for (unsigned j = 0; j < cnt; j++) {
            const rn_vk_arg *a = &args[ai + j];
            switch (kinds[i]) {
            case RN_VK_BUFFER:
            case RN_VK_UNIFORM_BUFFER:
                if (!a->buffer) {
                    vk_err(vk, "the %s buffer at the binding %u is missing", stage, binds[i]);
                    return 6;
                }
                {
                    const int isUbo = kinds[i] == RN_VK_UNIFORM_BUFFER;
                    const VkDeviceSize align = isUbo ? vk->uniformAlign : vk->storageAlign;
                    if ((align & (align - 1)) == 0 ? (a->offset & (align - 1)) != 0 : (a->offset % align) != 0) {
                        vk_err(vk, "the %s buffer at the binding %u has the offset %llu, which is not a multiple of the %s buffer offset alignment %llu",
                            stage, binds[i], (unsigned long long)a->offset, isUbo ? "uniform" : "storage", (unsigned long long)align);
                        return 4;
                    }
                    if (a->offset >= a->buffer->size) {
                        vk_err(vk, "the %s buffer at the binding %u has the offset %llu, which is beyond its %llu bytes", stage, binds[i], (unsigned long long)a->offset, (unsigned long long)a->buffer->size);
                        return 4;
                    }
                    const VkDeviceSize dynRange = dyn ? arg_dyn_range(vk, isUbo, a) : 0;
                    if (dynRange) {
                        bi[ai + j] = (VkDescriptorBufferInfo){.buffer = a->buffer->buf, .offset = 0, .range = dynRange};
                    } else {
                        const VkDeviceSize avail = a->buffer->size - a->offset;
                        VkDeviceSize range = (a->range && a->range <= avail) ? a->range : avail;
                        if (isUbo && vk->maxUniformBufferRange && range > vk->maxUniformBufferRange)
                            range = vk->maxUniformBufferRange;
                        bi[ai + j] = (VkDescriptorBufferInfo){.buffer = a->buffer->buf, .offset = a->offset, .range = range};
                    }
                }
                w[i].pBufferInfo = &bi[ai];
                break;
            case RN_VK_SAMPLED_IMAGE:
            case RN_VK_STORAGE_IMAGE:
                if (!a->image || a->image->isBufferView) {
                    vk_err(vk, "the %s image at the binding %u %s", stage, binds[i], !a->image ? "is missing" : "is a texture buffer");
                    return 6;
                }
                {
                    rn_vk_image *bound = kinds[i] == RN_VK_STORAGE_IMAGE ? store_target(vk, stage, a->image)
                                                                         : sampled_binding(vk, a->image, feedback);
                    if (!bound && kinds[i] == RN_VK_SAMPLED_IMAGE) return 2;
                    if (!bound) {
                        vk_err(vk, "the %s image at the binding %u cannot be a storage image: Vulkan format %u, %u samples, swizzle %d", stage, binds[i], (unsigned)a->image->fmt, (unsigned)a->image->samples, a->image->hasSwizzle);
                        return 6;
                    }
                    VkImageView iv = kinds[i] == RN_VK_SAMPLED_IMAGE ? image_sampled_view(vk, bound) : bound->view;
                    if (!iv) {
                        vk_err(vk, "the %s image at the binding %u could not create its image view", stage, binds[i]);
                        return 6;
                    }
                    const VkImageLayout descLayout = (kinds[i] == RN_VK_SAMPLED_IMAGE) ? sampled_layout_for(bound) : VK_IMAGE_LAYOUT_GENERAL;
                    ii[ai + j] = (VkDescriptorImageInfo){.imageView = iv, .imageLayout = descLayout};
                }
                w[i].pImageInfo = &ii[ai];
                in[(*nin)++] = a->image;
                if (kinds[i] == RN_VK_STORAGE_IMAGE) out[(*nout)++] = a->image;
                break;
            case RN_VK_STORAGE_MIP_CHAIN: {
                // One descriptor per mip level of the same image: element j is the view of level j, the levels past the image's own count are null (with nullDescriptor).
                rn_vk_image *im = a->image;
                if (!im || (j && args[ai].image != im)) return 6;
                rn_vk_image *bound = store_target(vk, stage, im);       // the image, or the stand-in of a format that cannot be a storage image
                if (j == 0) {
                    if (cnt > 32 || im->isBufferView || !bound || im->hasSwizzle || im->samples != VK_SAMPLE_COUNT_1_BIT || im->levels < 1 || im->levels > cnt) {
                        vk_err(vk, "the %s mip chain at the binding %u cannot be bound: %u descriptors, Vulkan format %u, storage %d, %u levels, %u samples, swizzle %d, texture buffer %d",
                            stage, binds[i], cnt, (unsigned)im->fmt, im->storage, im->levels, (unsigned)im->samples, im->hasSwizzle, im->isBufferView);
                        return 6;
                    }
                    if (im->viewType == VK_IMAGE_VIEW_TYPE_CUBE || im->viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) return 6;
                    if (im->base && im->base->viewType == VK_IMAGE_VIEW_TYPE_3D && im->viewType != VK_IMAGE_VIEW_TYPE_3D) return 6;
                    in[(*nin)++] = im;
                    out[(*nout)++] = im;
                }
                VkImageView view = VK_NULL_HANDLE;
                if (j < im->levels) {
                    view = bound->levels == 1 ? bound->view : mip_level_view(vk, bound, j);
                    if (!view) return 6;
                } else if (!vk->nullDescriptor) {
                    vk_err(vk, "the %s mip chain at the binding %u has %u levels for %u descriptors, and the device has no null descriptors", stage, binds[i], im->levels, cnt);
                    return 6;
                }
                ii[ai + j] = (VkDescriptorImageInfo){.imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                w[i].pImageInfo = &ii[ai];
                break;
            }
            case RN_VK_UNIFORM_TEXEL_BUFFER:
            case RN_VK_STORAGE_TEXEL_BUFFER:
                if (!a->image || !a->image->isBufferView || !a->image->bufView) return 6;
                if (kinds[i] == RN_VK_STORAGE_TEXEL_BUFFER && !a->image->storage) return 6;
                if (kinds[i] == RN_VK_UNIFORM_TEXEL_BUFFER && !a->image->uniformTexel) return 6;
                views[ai + j] = a->buffer && a->buffer == a->image->bufBacking->atomicMirror ?
                    a->image->atomicBufView : a->image->bufView;
                w[i].pTexelBufferView = views + ai;
                break;
            case RN_VK_INPUT_ATTACHMENT:                              // framebuffer fetch: the render target itself (already part of the pass), in the input attachment set
                if (!a->image || !inset) {
                    vk_err(vk, "the %s input attachment at the binding %u is missing", stage, binds[i]);
                    return 6;
                }
                {
                    VkImageView iv = image_attachment_view(vk, a->image);
                    if (!iv) {
                        vk_err(vk, "the %s input attachment at the binding %u could not create its image view", stage, binds[i]);
                        return 6;
                    }
                    w[i].dstSet = inset;
                    ii[ai + j] = (VkDescriptorImageInfo){.imageView = iv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                }
                w[i].pImageInfo = &ii[ai];
                break;
            case RN_VK_SAMPLER:
                if (!a->sampler) {
                    vk_err(vk, "the %s sampler at the binding %u is missing", stage, binds[i]);
                    return 6;
                }
                ii[ai + j] = (VkDescriptorImageInfo){.sampler = a->sampler->s};
                w[i].pImageInfo = &ii[ai];
                break;
            case RN_VK_HANDLE_TABLE:
            case RN_VK_SAMPLER_TABLE:
            case RN_VK_ROOT_TABLE:
            case RN_VK_FUNC_TABLE_DIR:
            case RN_VK_EXEC_STATUS: {
                uint64_t synthOff = 0;
                rn_vk_buffer *sb = rn_vk_heap_synth_buffer(vk, kinds[i], &synthOff);
                if (!sb) return 6;
                bi[ai + j] = (VkDescriptorBufferInfo){.buffer = sb->buf, .offset = synthOff, .range = sb->size - synthOff};
                w[i].pBufferInfo = &bi[ai];
                break;
            }
            case RN_VK_TESS_FACTORS:
            case RN_VK_VISIBLE_FUNC_TABLE:
            case RN_VK_INTERSECTION_FUNC_TABLE: {
                rn_vk_buffer *fb = a->buffer ? a->buffer : rn_vk_heap_synth_buffer(vk, kinds[i], NULL);
                if (!fb) return 6;
                const uint64_t off = a->buffer ? a->offset : 0;
                if (off >= fb->size) return 4;
                bi[ai + j] = (VkDescriptorBufferInfo){.buffer = fb->buf, .offset = off, .range = fb->size - off};
                w[i].pBufferInfo = &bi[ai];
                break;
            }
            case RN_VK_TILE_ATTACHMENT:
            case RN_VK_IMAGEBLOCK:
            case RN_VK_SHADOW_STENCIL:
                if (!a->image || !a->image->view) return 6;
                ii[ai + j] = (VkDescriptorImageInfo){.imageView = a->image->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                w[i].pImageInfo = &ii[ai];
                in[(*nin)++] = a->image;
                out[(*nout)++] = a->image;
                break;
            case RN_VK_ACCELERATION_STRUCTURE:
                if (!vk->accelerationStructure || !a->accel || vk->asWriteUsed >= 256u) return 6;
                if (j == 0) {
                    const unsigned baseIdx = vk->asWriteUsed;
                    if (baseIdx + cnt > 256u) return 6;
                    vk->asWrites[baseIdx] = (VkWriteDescriptorSetAccelerationStructureKHR){
                        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                        .accelerationStructureCount = cnt,
                        .pAccelerationStructures = &vk->asHandles[baseIdx],
                    };
                    w[i].pNext = &vk->asWrites[baseIdx];
                    vk->asWriteUsed += cnt;
                }
                {
                    const VkWriteDescriptorSetAccelerationStructureKHR *aw = (const VkWriteDescriptorSetAccelerationStructureKHR *)w[i].pNext;
                    VkAccelerationStructureKHR *slotPtr = (VkAccelerationStructureKHR *)(uintptr_t)aw->pAccelerationStructures;
                    slotPtr[j] = a->accel->handle;
                }
                break;
            default:
                ii[ai + j] = (VkDescriptorImageInfo){.sampler = statics[i]};
                w[i].pImageInfo = &ii[ai];
                break;
            }
        }
        ai += cnt;
    }
    return 0;
}

static int fill_writes(rn_vk *vk, const char *stage, unsigned n, const unsigned *kinds, const unsigned *binds, const unsigned *counts, const VkSampler *statics, const uint8_t *isDyn, const rn_vk_arg *args, VkDescriptorSet set, VkDescriptorSet inset,
                       VkDescriptorBufferInfo *bi, VkDescriptorImageInfo *ii, VkBufferView *views, VkWriteDescriptorSet *w, rn_vk_image **in, unsigned *nin, rn_vk_image **out, unsigned *nout) {
    return fill_writes_ex(vk, stage, n, kinds, binds, counts, statics, isDyn, args, set, inset,
                          bi, ii, views, w, in, nin, out, nout, NULL);
}

static VkDeviceSize bounce_tier_bytes(size_t needBytes) {
    if (needBytes <= RN_VK_BOUNCE_SMALL_BYTES) return RN_VK_BOUNCE_SMALL_BYTES;
    if (needBytes <= RN_VK_BOUNCE_MED_BYTES) return RN_VK_BOUNCE_MED_BYTES;
    if (needBytes <= RN_VK_BOUNCE_LARGE_BYTES) return RN_VK_BOUNCE_LARGE_BYTES;
    return RN_VK_BOUNCE_BYTES;
}

static int bounce_reclaim_idle(rn_vk *vk, uint64_t nowNs, uint64_t ttlNs) {
    if (!vk || vk->closing || vk->quarantined || vk->deviceFailed) return 0;
    if (pthread_mutex_trylock(&vk->submitLock) != 0) return 0;
    int freed = 0;
    if (vk->bounce) {
        const int expired = (ttlNs == 0) ||
            (vk->bounceLastUseNs && nowNs > vk->bounceLastUseNs && nowNs - vk->bounceLastUseNs >= ttlNs);
        if (expired) {
            pthread_mutex_lock(&vk->renderPoolLock);
            const unsigned activeSlots = vk->frameSlots;
            pthread_mutex_unlock(&vk->renderPoolLock);
            const uint64_t sub = __atomic_load_n(&vk->submitted, __ATOMIC_ACQUIRE);
            const uint64_t comp = __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE);
            if (!activeSlots && sub == comp) {
                vk->DestroyBuffer(vk->dev, vk->bounce, NULL);
                if (vk->bounceMemory) vk->FreeMemory(vk->dev, vk->bounceMemory, NULL);
                vk->bounce = VK_NULL_HANDLE;
                vk->bounceMemory = VK_NULL_HANDLE;
                vk->bounceSize = 0;
                vk->bounceLastUseNs = 0;
                vk->bounceUsedSerial = 0;
                vk->bounceTried = 0;
                freed = 1;
            }
        }
    }
    pthread_mutex_unlock(&vk->submitLock);
    return freed;
}

// transfer. Callers hold submitLock. Sized dynamically in tiers (8/16/32/64 MiB)
// and grown only when the GPU is finished with the prior bounce buffer.
static VkBuffer bounce_buffer_for(rn_vk *vk, size_t needBytes) {
    ensure_vk_env();
    if (!vk->CmdCopyBuffer || vk_direct_transfer || vk->deviceFailed || !needBytes || needBytes > RN_VK_BOUNCE_BYTES)
        return VK_NULL_HANDLE;
    if (vk->bounce && vk->bounceSize >= needBytes) {
        vk->bounceLastUseNs = rn_profile_now();
        vk->bounceUsedSerial = __atomic_load_n(&vk->submitted, __ATOMIC_RELAXED) + 1;
        return vk->bounce;
    }
    if (vk->bounce) {
        // Grow only once the GPU has completed all submissions that referenced the smaller buffer.
        if (vk->quarantined) return VK_NULL_HANDLE;
        pthread_mutex_lock(&vk->renderPoolLock);
        const unsigned activeSlots = vk->frameSlots;
        pthread_mutex_unlock(&vk->renderPoolLock);
        const uint64_t sub = __atomic_load_n(&vk->submitted, __ATOMIC_ACQUIRE);
        const uint64_t comp = __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE);
        if (activeSlots || sub != comp || comp < vk->bounceUsedSerial) return VK_NULL_HANDLE;
        vk->DestroyBuffer(vk->dev, vk->bounce, NULL);
        if (vk->bounceMemory) vk->FreeMemory(vk->dev, vk->bounceMemory, NULL);
        vk->bounce = VK_NULL_HANDLE;
        vk->bounceMemory = VK_NULL_HANDLE;
        vk->bounceSize = 0;
        vk->bounceLastUseNs = 0;
        vk->bounceUsedSerial = 0;
        vk->bounceTried = 0;
    }
    if (vk->bounceTried) return VK_NULL_HANDLE;
    const VkDeviceSize wantBytes = bounce_tier_bytes(needBytes);
    vk->bounceTried = 1;
    const VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = wantBytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkMemoryRequirements mr;
    if (vk->CreateBuffer(vk->dev, &bci, NULL, &buf) != VK_SUCCESS) return VK_NULL_HANDLE;
    vk->GetBufferMemoryRequirements(vk->dev, buf, &mr);
    const int mt = device_local_memory_type(vk, mr.memoryTypeBits);
    if (mt < 0) goto fail;
    const VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt};
    if (allocate_memory(vk, "bounce", &mai, &mem) != VK_SUCCESS) goto fail;
    if (vk->BindBufferMemory(vk->dev, buf, mem, 0) != VK_SUCCESS) goto fail;
    vk->bounce = buf;
    vk->bounceMemory = mem;
    vk->bounceSize = wantBytes;
    vk->bounceLastUseNs = rn_profile_now();
    vk->bounceUsedSerial = __atomic_load_n(&vk->submitted, __ATOMIC_RELAXED) + 1;
    return buf;
fail:
    if (mem) vk->FreeMemory(vk->dev, mem, NULL);
    vk->DestroyBuffer(vk->dev, buf, NULL);
    return VK_NULL_HANDLE;
}

// The images of a submission: the first use takes an image out of UNDEFINED (its layout stays GENERAL, which sampling, storage and attachment use all accept) and what the host wrote goes in.
static void transfer_image(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *root, int upload) {
    uint64_t start = rn_profile_start();
    uint64_t bytes = 0;
    // Already device-local staging needs no second local copy or bounce barriers.
    const rn_vk_buffer *stage = atomic_load_explicit(&root->stage, memory_order_acquire);
    VkBufferImageCopy copies[32];
    for (uint32_t level = 0; level < root->levels; level++) {
        if (start) bytes += mip_slice_bytes(root, level) * root->layers;
        copies[level] = (VkBufferImageCopy){.bufferOffset = mip_offset(root, level),
            .imageSubresource = {root->aspect, level, 0, root->layers}, .imageExtent = mip_extent(root, level)};
    }
    // The timestamps are only a measurement: they are taken when the trace is on, and never when it is off. The desktop paid 1.84 ms
    // of every command buffer for a sample that nothing read.
    int sample = start && !upload && !vk->asyncRecording && vk->readbackQueries && !vk->sampledBytes &&
        __atomic_load_n(&vk->submitted, __ATOMIC_ACQUIRE) == __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE);
    if (sample) {
        vk->sampledBytes = bytes;
        vk->CmdResetQueryPool(cb, vk->readbackQueries, 0, 2);
        vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, vk->readbackQueries, 0);
    }
    // The byte range of the staging buffer this transfer covers: the dirty rows of an upload, else all of it.
    VkDeviceSize rangeOffset = 0, rangeSize = mip_offset(root, root->levels);
    if (upload) {
        if (root->dirtyEnd) {
            // Keep offsets suitable for drivers that prefer 4-byte alignment.
            uint32_t first = root->dirtyFirst;
            size_t row = (size_t)root->w * root->texel;
            while ((first * row) & 3) first--;
            copies[0].bufferOffset = first * row;
            copies[0].imageOffset.y = first;
            copies[0].imageExtent.height = root->dirtyEnd - first;
            bytes = row * copies[0].imageExtent.height;
            rangeOffset = copies[0].bufferOffset;
            rangeSize = bytes;
        }
        image_transition(vk, cb, root, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, root->dirtyEnd == 0);
        VkDeviceSize rectBytes = 0;
        if (root->dirtyEnd) {
            for (uint32_t i = 0; i < root->dirtyRectCount; i++) {
                const VkExtent3D e = root->dirtyRects[i].imageExtent;
                rectBytes += (VkDeviceSize)e.width * e.height * root->texel;
            }
        }
        VkBuffer bounce = VK_NULL_HANDLE;
        // Bouncing the bounding span would copy all the holes back in. Keep
        // dense updates on the existing single-span path.
        if (rectBytes && rectBytes <= rangeSize / 2) {
            vk->CmdCopyBufferToImage(cb, stage->buf, root->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     root->dirtyRectCount, root->dirtyRects);
            bytes = rectBytes;
        } else if (!stage->inVram && rangeSize >= RN_VK_BOUNCE_MIN_BYTES && rangeOffset + rangeSize <= RN_VK_BOUNCE_BYTES &&
                   (bounce = bounce_buffer_for(vk, (size_t)(rangeOffset + rangeSize))) != VK_NULL_HANDLE) {
            const VkMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &in, 0, NULL, 0, NULL);
            const VkBufferCopy step = {.srcOffset = rangeOffset, .dstOffset = rangeOffset, .size = rangeSize};
            vk->CmdCopyBuffer(cb, stage->buf, bounce, 1, &step);
            const VkMemoryBarrier out = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &out, 0, NULL, 0, NULL);
            vk->CmdCopyBufferToImage(cb, bounce, root->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, root->levels, copies);
        } else {
            vk->CmdCopyBufferToImage(cb, stage->buf, root->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, root->levels, copies);
        }
    }
    else {
        image_transition(vk, cb, root, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0);
        VkBuffer bounce = VK_NULL_HANDLE;
        if (!stage->inVram && rangeSize >= RN_VK_BOUNCE_MIN_BYTES && rangeOffset + rangeSize <= RN_VK_BOUNCE_BYTES &&
            (bounce = bounce_buffer_for(vk, (size_t)(rangeOffset + rangeSize))) != VK_NULL_HANDLE) {
            const VkMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &in, 0, NULL, 0, NULL);
            vk->CmdCopyImageToBuffer(cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bounce, root->levels, copies);
            const VkMemoryBarrier out = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &out, 0, NULL, 0, NULL);
            const VkBufferCopy step = {.srcOffset = rangeOffset, .dstOffset = rangeOffset, .size = rangeSize};
            vk->CmdCopyBuffer(cb, bounce, stage->buf, 1, &step);
        } else {
            vk->CmdCopyImageToBuffer(cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage->buf, root->levels, copies);
        }
    }
    if (sample) vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, vk->readbackQueries, 1);
    rn_profile_end(upload ? "upload_encode" : "readback_encode", root->surfId ? "surface" : "texture", start, bytes, 0);
}

static const VkAccessFlags kRnVkGpuDstAccessMask =
    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT |
    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
    VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
    VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT |
    VK_ACCESS_INDIRECT_COMMAND_READ_BIT;

static const VkAccessFlags kRnVkGpuWriteAccessMask =
    VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

static const VkPipelineStageFlags kRnVkGpuAllStageMask =
    VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
    VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;

// zeroNew: an image nobody has written is filled with zeros first. The copy paths ask for it; a render pass lists its
// attachments here too and clears what it needs itself (zero_init_uninitialized_targets, uninitInputs).
static int images_in_ex(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *const *im, unsigned n, int zeroNew) {
    // Only emit host/transfer barriers when at least one image needs layout initialization or dirty upload.
    int anyUninit = 0, anyDirty = 0, anyDirtyInitialized = 0;
    for (unsigned i = 0; i < n; i++) {
        rn_vk_image *r = im[i]->base ? im[i]->base : im[i];
        if (r->sharedDirectBuf && r->sharedDirectBuf->sharedImg) {
            if (!r->sharedDirectBuf->sharedImgInit) {
                const VkImageMemoryBarrier sb = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = 0,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = r->sharedDirectBuf->sharedImg,
                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                };
                vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                    0, 0, NULL, 0, NULL, 1, &sb);
                r->sharedDirectBuf->sharedImgInit = 1;
            }
            continue;
        }
        if (!r->initialized) anyUninit = 1;
        if (r->dirty) {
            anyDirty = 1;
            if (r->initialized) anyDirtyInitialized = 1;
        }
    }
    if (!anyUninit && !anyDirty) return 0;
    if (anyDirty) {
        VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | (vk->isNavi33 ? kRnVkGpuWriteAccessMask : VK_ACCESS_MEMORY_WRITE_BIT),
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | (anyDirtyInitialized ? VK_ACCESS_TRANSFER_WRITE_BIT : 0u) |
                             (vk->isNavi33 ? 0u : VK_ACCESS_MEMORY_READ_BIT)};
        vk->CmdPipelineBarrier(cb,
            VK_PIPELINE_STAGE_HOST_BIT | (vk->isNavi33 ? kRnVkGpuAllStageMask : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT),
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
    }
    if (anyUninit) {
        VkImageMemoryBarrier ibs[32];
        unsigned nib = 0;
        for (unsigned i = 0; i < n; i++) {
            rn_vk_image *r = im[i]->base ? im[i]->base : im[i];
            if (r->initialized || (r->sharedDirectBuf && r->sharedDirectBuf->sharedImg)) continue;
            if (zeroNew && !r->dirty && image_takes_zero_fill(vk, r)) {
                // Nothing is waiting to be uploaded, so what the image shows until it is written is zeros.
                image_transition(vk, cb, r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1);
                zero_fill_image(vk, cb, r);
                image_transition(vk, cb, r, sampled_layout_for(r), 0);
                continue;
            }
            const VkImageLayout initLayout = r->dirty ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                : (r->aspect != VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                   : sampled_layout_for(r));
            ibs[nib++] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = initLayout, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = r->img, .subresourceRange = image_range(r)};
            r->layout = initLayout;
            r->initialized = 1;
            if (nib == 32) {
                vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, nib, ibs);
                nib = 0;
            }
        }
        if (nib) vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, nib, ibs);
    }
    int copied = 0;
    if (anyDirty) {
        for (unsigned i = 0; i < n; i++) {
            rn_vk_image *r = im[i]->base ? im[i]->base : im[i];
            if (!r->dirty || (r->sharedDirectBuf && r->sharedDirectBuf->sharedImg)) continue;
            ensure_stage_zeroed(r);
            transfer_image(vk, cb, r, 1);
            clear_image_upload(r);
            copied = 1;
        }
    }
    if (copied) {                              // the uploads are made visible to every later stage
        VkMemoryBarrier ub = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = vk->isNavi33 ? kRnVkGpuDstAccessMask
                : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT)};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
            vk->isNavi33 ? kRnVkGpuAllStageMask : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0, 1, &ub, 0, NULL, 0, NULL);
    }
    return copied || anyUninit;
}
static int images_in(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *const *im, unsigned n) {
    return images_in_ex(vk, cb, im, n, 0);
}
// After the work: the images the shaders wrote are copied to their host copies. The caller has made the writes visible to the transfer stage.
static void images_out(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *const *im, unsigned n) {
    unsigned done = 0;
    for (unsigned i = 0; i < n; i++) {
        rn_vk_image *r = im[i]->base ? im[i]->base : im[i];
        if (!r->stage || r->deferReadback) continue;
        int seen = 0;
        for (unsigned j = 0; j < i; j++) seen |= (im[j]->base ? im[j]->base : im[j]) == r;
        if (seen || r->hostmem) continue;                            // an image over host memory is already where the host reads it
        transfer_image(vk, cb, r, 0);
        r->gpudirty = 0;
        atomic_store_explicit(&r->stageNeedsZero, 0, memory_order_release);
        done++;
    }
    if (done) {
        VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
    }
}
// Render passes do not read their targets back: the host copy is only needed when the host asks for the pixels (rn_vk_image_staging), and a full-image copy after every pass was
// a large part of the card time of a compositor frame. The image is marked and read back when the host looks at it.
static void images_mark_gpu(rn_vk_image *const *im, unsigned n) {
    for (unsigned i = 0; i < n; i++) { rn_vk_image *r = im[i]->base ? im[i]->base : im[i]; if (!r->hostmem) r->gpudirty = 1; }
}
static int resolve_fence_wait(rn_vk *vk, const char *path, VkFence fence, uint64_t serial,
                              VkResult wait, uint64_t start, uint64_t elapsed, int *executed);

static void image_readback_now(rn_vk *vk, rn_vk_image *r) {
    if (!vk || vk->deviceFailed || vk->quarantined) return;
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) return;
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    rn_vk_image *one[1] = {r};
    int unconfirmed = 0;
    if (vk->BeginCommandBuffer(cb, &cbb) == VK_SUCCESS) {
        images_out(vk, cb, one, 1);                                  // clears gpudirty
        if (vk->EndCommandBuffer(cb) == VK_SUCCESS && vk->CreateFence(vk->dev, &fci, NULL, &fence) == VK_SUCCESS) {
            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            if (vk->QueueSubmit(vk->queue, 1, &si, fence) == VK_SUCCESS) {
                const uint64_t serial = __atomic_add_fetch(&vk->submitted, 1, __ATOMIC_ACQ_REL);
                const uint64_t start = rn_profile_start();
                const VkResult wr = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull);
                const uint64_t elapsed = start ? rn_profile_now() - start : 0;
                int executed = 0;
                if (resolve_fence_wait(vk, "image_readback", fence, serial, wr, start, elapsed, &executed) == RN_VK_UNCONFIRMED)
                    unconfirmed = 1;
                if (!executed && !r->hostmem) r->gpudirty = 1;
            }
        }
    }
    if (!unconfirmed) {
        if (fence) vk->DestroyFence(vk->dev, fence, NULL);
        vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    }
}
// Debug aid for a pass capture: reads the image back from the card into a scratch buffer and compares it with the host copy it was uploaded from. 0 when compared (ndiff = bytes that differ,
// first = offset of the first), 1 when not (a view, an image over host memory, a host copy not uploaded yet, or the card's own newer data).
// The host copy at the last recorded upload and at its submit (only while a capture ran; NULL otherwise).
int rn_vk_image_hist(rn_vk_image *im, const uint8_t **rec, const uint8_t **sub, const uint8_t **aft) {
    (void)im;
    *rec = *sub = *aft = NULL;
    return 1;                                      // pass captures are not kept in this build
}
int rn_vk_image_verify(rn_vk *vk, rn_vk_image *im, size_t *ndiff, size_t *first, uint8_t **host, uint8_t **card) {
    *ndiff = 0; *first = 0; if (host) *host = NULL; if (card) *card = NULL;
    if (!im || im->base || im->hostmem || !im->stage || !im->img) return 1;
    int rc = 1;
    lock_record(vk);
    lock_submit(vk);
    if (!im->dirty && !im->gpudirty && im->initialized && !vk->deviceFailed && !vk->quarantined) {
        const size_t bytes = (size_t)im->w * im->h * im->d * im->texel;
        rn_vk_buffer *tmp = rn_vk_buffer_create(vk, bytes);
        VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
        int unconfirmed = 0;
        VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (tmp && vk->AllocateCommandBuffers(vk->dev, &cba, &cb) == VK_SUCCESS) {
            if (vk->BeginCommandBuffer(cb, &cbb) == VK_SUCCESS) {
                image_transition(vk, cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0);
                VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, im->layers}, .imageExtent = {im->w, im->h, im->d}};
                vk->CmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tmp->buf, 1, &bc);
                VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
                vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
                if (vk->EndCommandBuffer(cb) == VK_SUCCESS && vk->CreateFence(vk->dev, &fci, NULL, &fence) == VK_SUCCESS) {
                    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                    if (vk->QueueSubmit(vk->queue, 1, &si, fence) == VK_SUCCESS) {
                        const uint64_t serial = __atomic_add_fetch(&vk->submitted, 1, __ATOMIC_ACQ_REL);
                        const uint64_t start = rn_profile_start();
                        const VkResult wr = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull);
                        const uint64_t elapsed = start ? rn_profile_now() - start : 0;
                        int executed = 0;
                        if (resolve_fence_wait(vk, "image_verify", fence, serial, wr, start, elapsed, &executed) == RN_VK_UNCONFIRMED)
                            unconfirmed = 1;
                        if (executed) {
                            const uint8_t *a = rn_vk_buffer_contents(im->stage), *b = rn_vk_buffer_contents(tmp);
                            size_t n = 0, f = 0;
                            for (size_t k = 0; k < bytes; k++) if (a[k] != b[k]) { if (!n) f = k; n++; }
                            *ndiff = n; *first = f; rc = 0;
                            if (n && host && card) {        // copies of both, for the caller to look at (and free)
                                *host = malloc(bytes); *card = malloc(bytes);
                                if (*host && *card) { memcpy(*host, a, bytes); memcpy(*card, b, bytes); } else { free(*host); free(*card); *host = *card = NULL; }
                            }
                        }
                    }
                }
            }
            if (!unconfirmed) {
                if (fence) vk->DestroyFence(vk->dev, fence, NULL);
                vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
            }
        }
        if (tmp && !unconfirmed) rn_vk_buffer_destroy(vk, tmp);
    }
    unlock_submit(vk);
    unlock_record(vk);
    return rc;
}

static void mark_deferred_outputs(rn_vk_image *const *im, size_t count) {
    for (size_t i = 0; i < count; i++) {
        rn_vk_image *root = im[i]->base ? im[i]->base : im[i];
        if (root->stage && root->deferReadback) root->hostStale = 1;
    }
}

// Both callers keep submitLock through cleanup. Splitting these calls lets a
// host backend advance fences independently of submission. A later fence on
// this queue confirms all earlier submissions.
static _Thread_local rn_vk_submit_observer submitObserver;

rn_vk_submit_observer rn_vk_observe_submits(rn_vk_submit_observer observer) {
    rn_vk_submit_observer previous = submitObserver;
    submitObserver = observer;
    return previous;
}

static const uint64_t submit_timeout_ns = 8000000000ull;
static const uint64_t recovery_timeout_ns = 1000000000ull;

int rn_vk_device_quarantined(rn_vk *vk) {
    return vk && vk->quarantined;
}

int rn_vk_device_failed(rn_vk *vk) {
    return vk && vk->deviceFailed;
}

uint64_t rn_vk_last_gpu_duration_ns(const rn_vk *vk) {
    return vk ? atomic_load_explicit(&vk->lastBatchGpuNs, memory_order_acquire) : 0ull;
}

static inline uint64_t advance_completed_serial(rn_vk *vk, uint64_t serial) {
    if (vk->retireInit) {
        pthread_mutex_lock(&vk->retireLock);
        uint64_t cur = __atomic_load_n(&vk->completed, __ATOMIC_RELAXED);
        if (serial > cur) {
            __atomic_store_n(&vk->completed, serial, __ATOMIC_RELEASE);
            vk->retireCompleted = serial;
            cur = serial;
        }
        pthread_mutex_unlock(&vk->retireLock);
        return cur;
    }
    uint64_t cur = __atomic_load_n(&vk->completed, __ATOMIC_RELAXED);
    while (serial > cur && !__atomic_compare_exchange_n(&vk->completed, &cur, serial,
           1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    return cur > serial ? cur : serial;
}

// Attempt to recover a device after a transient GPU reset/timeout by probing queue responsiveness
// with a bounded fence-waited empty submit. Returns 1 if the queue recovered cleanly, 0 otherwise.
int rn_vk_try_recover(rn_vk *vk) {
    if (!vk || !vk->dev || !vk->queue || !vk->QueueSubmit || !vk->CreateFence || !vk->WaitForFences || !vk->DestroyFence)
        return 0;
    const char *noRec = getenv("RN_HANG_NO_RECOVER");
    if (noRec && strcmp(noRec, "1") == 0) return 0;
    if (!vk->deviceFailed && !vk->quarantined) return 1;
    lock_submit(vk);
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) {
        unlock_submit(vk);
        return 0;
    }
    VkResult sr = vk->QueueSubmit(vk->queue, 0, NULL, fence);
    VkResult wr = (sr == VK_SUCCESS) ? vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, recovery_timeout_ns) : sr;
    if (wr == VK_SUCCESS) {
        vk->DestroyFence(vk->dev, fence, NULL);
        vk->deviceFailed = 0;
        vk->quarantined = 0;
        advance_completed_serial(vk, __atomic_load_n(&vk->submitted, __ATOMIC_ACQUIRE));
        unlock_submit(vk);
        return 1;
    }
    if (sr != VK_SUCCESS) vk->DestroyFence(vk->dev, fence, NULL);
    unlock_submit(vk);
    return 0;
}

static VkResult submit_command(rn_vk *vk, const char *path, VkCommandBuffer cb,
                               VkFence fence, uint64_t *serial) {
    const uint64_t prevSub = __atomic_load_n(&vk->submitted, __ATOMIC_RELAXED);
    const uint64_t nextSub = prevSub + 1;
    if (vk->retireInit) {
        pthread_mutex_lock(&vk->retireLock);
        vk->retireSubmitted = nextSub;
        pthread_mutex_unlock(&vk->retireLock);
    }
    uint64_t start = rn_profile_start();
    VkResult result;
    if (vk->queueSubmit2 && vk->QueueSubmit2) {
        VkCommandBufferSubmitInfo cbi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = cb,
        };
        VkSemaphoreSubmitInfo sig = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = vk->submitTimeline,
            .value = nextSub,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
        VkSubmitInfo2 si2 = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .commandBufferInfoCount = 1,
            .pCommandBufferInfos = &cbi,
            .signalSemaphoreInfoCount = (vk->timelineSemaphore && vk->submitTimeline != VK_NULL_HANDLE) ? 1u : 0u,
            .pSignalSemaphoreInfos = (vk->timelineSemaphore && vk->submitTimeline != VK_NULL_HANDLE) ? &sig : NULL,
        };
        result = vk->QueueSubmit2(vk->queue, 1, &si2, fence);
    } else {
        VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                             .pCommandBuffers = &cb};
        result = vk->QueueSubmit(vk->queue, 1, &info, fence);
    }
    uint64_t curSub = prevSub;
    if (result == VK_SUCCESS) {
        curSub = nextSub;
        __atomic_store_n(&vk->submitted, curSub, __ATOMIC_RELEASE);
        *serial = curSub;
        if (submitObserver.accepted) submitObserver.accepted(submitObserver.context);
    } else {
        if (vk->retireInit) {
            pthread_mutex_lock(&vk->retireLock);
            vk->retireSubmitted = prevSub;
            pthread_mutex_unlock(&vk->retireLock);
        }
        if (result == VK_ERROR_DEVICE_LOST) vk->deviceFailed = 1;
    }
    if (start) {
        const uint64_t comp = __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE);
        rn_profile_emit("submit", path, rn_profile_now() - start, 0, result, curSub >= comp ? curSub - comp : 0);
    }
    return result;
}

// The plug-in writes down what the GPU was doing when it stopped: the recorder of the Metal layer, set by rn_vk_set_hang_reporter.
static rn_vk_hang_reporter g_hang_reporter;
static void *g_hang_ctx;

void rn_vk_set_hang_reporter(rn_vk_hang_reporter reporter, void *ctx) {
    g_hang_reporter = reporter;
    g_hang_ctx = ctx;
}

// Called with submitLock held. Recover the specific fence with another
// bounded wait. QueueWaitIdle has no deadline and can wedge the caller.
static int resolve_fence_wait(rn_vk *vk, const char *path, VkFence fence, uint64_t serial,
                              VkResult wait, uint64_t start, uint64_t elapsed, int *executed) {
    *executed = wait == VK_SUCCESS;
    uint64_t comp = *executed ? advance_completed_serial(vk, serial) : __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE);
    if (start) {
        const uint64_t sub = __atomic_load_n(&vk->submitted, __ATOMIC_ACQUIRE);
        rn_profile_emit("fence_wait", path, elapsed, 0, wait, sub >= comp ? sub - comp : 0);
    }
    if (elapsed) __atomic_fetch_add(&rn_vk_fence_ticks, elapsed, __ATOMIC_RELAXED);
    if (wait != VK_SUCCESS) {
        VkResult recovered = wait;
        if (wait != VK_ERROR_DEVICE_LOST) {
            start = rn_profile_start();
            recovered = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, recovery_timeout_ns);
            *executed = recovered == VK_SUCCESS;
            comp = *executed ? advance_completed_serial(vk, serial) : __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE);
            if (start) {
                const uint64_t sub = __atomic_load_n(&vk->submitted, __ATOMIC_ACQUIRE);
                rn_profile_emit("recovery_wait", path, rn_profile_now() - start, 0, recovered,
                    sub >= comp ? sub - comp : 0);
            }
        }
        if (!*executed) {
            // The GPU has stopped. The caller writes down what the command buffer was doing and what the card says about it, before the
            // device is marked as failed: after that the plug-in answers everything with "RADV is not available" and the reason is gone.
            if (g_hang_reporter) g_hang_reporter(g_hang_ctx, path, serial, (int)wait, (int)recovered);
            vk->deviceFailed = 1;
            if (recovered != VK_ERROR_DEVICE_LOST) {
                vk->quarantined = 1;
                return RN_VK_UNCONFIRMED;
            }
        }
        return 3;
    }
    return vk->deviceFailed ? 3 : 0;
}

static void profile_gpu_time(rn_vk *vk, const char *stage, const char *path, uint32_t first_query, uint64_t bytes) {
    uint64_t ticks[2] = {0, 0};
    VkResult result = vk->GetQueryPoolResults(vk->dev, vk->readbackQueries, first_query, 2, sizeof(ticks), ticks,
                                              sizeof(ticks[0]), VK_QUERY_RESULT_64_BIT);
    uint64_t ns = 0;
    if (result == VK_SUCCESS) {
        ns = (uint64_t)(((ticks[1] - ticks[0]) & vk->timestampMask) * (double)vk->timestampPeriod);
        if (first_query == 2) atomic_store_explicit(&vk->lastBatchGpuNs, ns, memory_order_release);
    }
    if (vk->profileRenderBatch || first_query == 0)
        rn_profile_emit(stage, path, ns, bytes, result, -1);
}

static VkResult wait_batch_fence(rn_vk *vk, VkFence fence, rn_vk_batch_timing *timing) {
    const uint64_t begin = timing ? rn_profile_now() : 0;
    VkResult wait = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, submit_timeout_ns);
    if (timing) {
        timing->fence_ns += rn_profile_now() - begin;
        ++timing->waits;
    }
    return wait;
}

static int wait_command_timed(rn_vk *vk, const char *path, VkFence fence, uint64_t serial, int *executed, rn_vk_batch_timing *timing) {
    uint64_t start = rn_profile_start();
    VkResult wait = wait_batch_fence(vk, fence, timing);
    const int rc = resolve_fence_wait(vk, path, fence, serial, wait, start,
        start ? rn_profile_now() - start : 0, executed);
    if (*executed && vk->sampledBytes)
        profile_gpu_time(vk, "readback_gpu_sample", path, 0, vk->sampledBytes);
    return rc;
}

static int wait_command(rn_vk *vk, const char *path, VkFence fence, uint64_t serial, int *executed) {
    return wait_command_timed(vk, path, fence, serial, executed, NULL);
}

#include "rn_vk_bindless.inc"
#include "rn_vk_raytracing.inc"
#include "rn_vk_sparse.inc"

typedef struct {
    rn_vk_image *image;
    int initialized, dirty;
    VkImageLayout layout;
    uint32_t dirtyFirst, dirtyEnd, dirtyRectCount;
} rn_image_state;

static rn_image_state save_image_state(rn_vk_image *im) {
    return (rn_image_state){im, im->initialized, im->dirty, im->layout, im->dirtyFirst, im->dirtyEnd, im->dirtyRectCount};
}

static void restore_image_state(const rn_image_state *state) {
    rn_vk_image *im = state->image;
    im->initialized = state->initialized;
    im->layout = state->layout;
    // Encoding clears the count, not the backing array. If a later host write
    // reused it, preserve the newer staging contents and cover both updates.
    if (im->dirty) {
        if (state->dirty || !im->initialized) rn_vk_image_host_wrote(im);
        return;
    }
    im->dirty = state->dirty;
    im->dirtyFirst = state->dirtyFirst;
    im->dirtyEnd = state->dirtyEnd;
    im->dirtyRectCount = state->dirtyRectCount;
}

// A recorded clear or full overwrite is not an initialization until it
// executes. Log each transition once, across all encoders in the batch.
typedef struct {
    rn_vk_buffer *local[4], **grown;
    unsigned count, capacity;
} rn_buffer_inits;

static int batch_push_buffer(rn_vk_buffer *buf, rn_vk_buffer **inlineArr, unsigned inlineCap,
    rn_vk_buffer ***heapArr, unsigned *count, unsigned *cap);

static void undo_buffer_inits(rn_vk *vk, rn_buffer_inits *log, unsigned checkpoint) {
    rn_vk_buffer **buffers = log->grown ? log->grown : log->local;
    while (log->count > checkpoint) mark_buffer_needs_zero(vk, buffers[--log->count]);
}

static int init_buffer(rn_vk *vk, VkCommandBuffer cb, rn_buffer_inits *log, rn_vk_buffer *b, int overwrite, int *cleared) {
    if (!b || !b->needsZero) return 1;
    if (!batch_push_buffer(b, log->local, 4, &log->grown, &log->count, &log->capacity)) return 0;
    if (!overwrite) {
        // Only freshly allocated private buffers carry needsZero.
        vk->CmdFillBuffer(cb, b->buf, 0, buffer_capacity(b), 0);
        if (cleared) *cleared = 1;
    }
    clear_buffer_needs_zero(vk, b);
    return 1;
}

static int init_bound_buffers(rn_vk *vk, VkCommandBuffer cb, rn_buffer_inits *log, unsigned n,
                              const unsigned *kinds, const unsigned *counts, const rn_vk_arg *args, int *cleared) {
    for (unsigned i = 0, ai = 0; i < n; i++) {
        const unsigned count = counts[i] ? counts[i] : 1;
        const int buffer = kinds[i] == RN_VK_BUFFER || kinds[i] == RN_VK_UNIFORM_BUFFER;
        const int texel = kinds[i] == RN_VK_UNIFORM_TEXEL_BUFFER || kinds[i] == RN_VK_STORAGE_TEXEL_BUFFER;
        if (buffer || texel) {
            for (unsigned j = 0; j < count; j++) {
                const rn_vk_arg *a = &args[ai + j];
                rn_vk_buffer *b = buffer ? a->buffer : (a->image ? a->image->bufBacking : NULL);
                if (!init_buffer(vk, cb, log, b, 0, cleared)) return 0;
            }
        }
        ai += count;
    }
    return 1;
}

typedef struct {
    rn_vk_buffer *originals[RN_VK_MAX_BINDINGS];
    uint64_t copyOff[RN_VK_MAX_BINDINGS];
    uint64_t copyEnd[RN_VK_MAX_BINDINGS];
    rn_vk_arg args[RN_VK_MAX_BINDINGS];
    unsigned count;
} rn_compute_atomic_buffers;

// Called under submitLock. The source buffer owns its mirror and survives through queue
// retirement. Track the exact bound subrange [copyOff, copyEnd) per buffer so subrange atomic
// bindings avoid copying the entire backing buffer, while giving all descriptors of the same
// Metal buffer the same mirrored backing.
static int prepare_compute_atomic_buffers(rn_vk *vk, const rn_vk_compute *c,
    const rn_vk_arg **args, rn_compute_atomic_buffers *staged) {
    staged->count = 0;
    if (!c->storageBufferAtomics) return 0;
    unsigned nelem = 0;
    for (unsigned i = 0; i < c->nbind; i++) {
        const int bindingNeedsAtomic = c->binds[i] >= 64 || ((c->atomicBindingMask >> c->binds[i]) & 1ull) != 0;
        if (c->kinds[i] == RN_VK_BUFFER && bindingNeedsAtomic) {
            for (unsigned j = 0; j < c->counts[i]; j++) {
                const rn_vk_arg *a = &(*args)[nelem + j];
                rn_vk_buffer *b = a->buffer;
                if (!b || b->inVram || !b->size) continue;
                uint64_t lo = a->offset < b->size ? a->offset : 0u;
                uint64_t hi = b->size;
                if (a->range && a->range <= b->size - lo) hi = lo + a->range;
                lo &= ~(uint64_t)3u;
                hi = (hi + 3u) & ~(uint64_t)3u;
                if (hi > b->size) hi = b->size;
                unsigned k = 0;
                while (k < staged->count && staged->originals[k] != b) k++;
                if (k < staged->count) {
                    if (lo < staged->copyOff[k]) staged->copyOff[k] = lo;
                    if (hi > staged->copyEnd[k]) staged->copyEnd[k] = hi;
                    continue;
                }
                if (!b->atomicMirror) {
                    b->atomicMirror = create_private_buffer(vk, buffer_capacity(b), 1);
                    if (!b->atomicMirror) {
                        vk_err(vk, "could not allocate VRAM for a %zu-byte compute atomic buffer", b->size);
                        return 2;
                    }
                    clear_buffer_needs_zero(vk, b->atomicMirror); // overwritten before each use
                }
                b->atomicMirror->size = b->size;
                staged->originals[staged->count] = b;
                staged->copyOff[staged->count] = lo;
                staged->copyEnd[staged->count] = hi;
                staged->count++;
            }
        }
        nelem += c->counts[i];
    }
    if (!staged->count) return 0;

    memcpy(staged->args, *args, nelem * sizeof(*staged->args));
    for (unsigned i = 0, ai = 0; i < c->nbind; i++) {
        for (unsigned j = 0; j < c->counts[i]; j++, ai++) {
            rn_vk_arg *arg = &staged->args[ai];
            const int buffer = c->kinds[i] == RN_VK_BUFFER || c->kinds[i] == RN_VK_UNIFORM_BUFFER;
            const int texel = c->kinds[i] == RN_VK_STORAGE_TEXEL_BUFFER || c->kinds[i] == RN_VK_UNIFORM_TEXEL_BUFFER;
            rn_vk_buffer *original = buffer ? arg->buffer : texel && arg->image ? arg->image->bufBacking : NULL;
            for (unsigned k = 0; original && k < staged->count; k++) {
                if (staged->originals[k] != original) continue;
                if (texel) {
                    const uint64_t tlo = arg->image->bufViewOffset & ~(uint64_t)3u;
                    uint64_t thi = arg->image->bufViewOffset + arg->image->bufViewBytes;
                    if (thi > original->size || thi < arg->image->bufViewOffset) thi = original->size;
                    if (tlo < staged->copyOff[k]) staged->copyOff[k] = tlo;
                    if (thi > staged->copyEnd[k]) staged->copyEnd[k] = thi;
                    if (!arg->image->atomicBufView) {
                        rn_vk_image *image = arg->image;
                        const VkBufferViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
                            .buffer = original->atomicMirror->buf, .format = image->fmt, .offset = image->bufViewOffset,
                            .range = image->bufViewBytes};
                        if (vk->CreateBufferView(vk->dev, &view, NULL, &image->atomicBufView) != VK_SUCCESS) {
                            vk_err(vk, "could not create a texel view of the compute atomic buffer mirror");
                            return 2;
                        }
                    }
                } else {
                    uint64_t lo = arg->offset < original->size ? (arg->offset & ~(uint64_t)3u) : 0u;
                    uint64_t hi = (arg->range && arg->range <= original->size - lo) ? (lo + arg->range) : original->size;
                    hi = (hi + 3u) & ~(uint64_t)3u;
                    if (hi > original->size) hi = original->size;
                    if (lo < staged->copyOff[k]) staged->copyOff[k] = lo;
                    if (hi > staged->copyEnd[k]) staged->copyEnd[k] = hi;
                }
                arg->buffer = original->atomicMirror;
                break;
            }
        }
    }
    *args = staged->args;
    return 0;
}

static void copy_compute_atomic_buffers(rn_vk *vk, VkCommandBuffer cb,
    const rn_compute_atomic_buffers *staged, int toVram) {
    if (!staged->count) return;
    if (toVram) {
        const VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, NULL, 0, NULL);
    }
    for (unsigned i = 0; i < staged->count; i++) {
        rn_vk_buffer *original = staged->originals[i];
        const VkBuffer local = original->atomicMirror->buf;
        const uint64_t off = staged->copyOff[i];
        const uint64_t len = staged->copyEnd[i] > off ? (staged->copyEnd[i] - off) : original->size;
        if (!len) continue;
        const VkBufferCopy copy = {.srcOffset = off, .dstOffset = off, .size = len};
        vk->CmdCopyBuffer(cb, toVram ? original->buf : local, toVram ? local : original->buf, 1, &copy);
    }
    if (!toVram) {
        const VkMemoryBarrier after = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &after, 0, NULL, 0, NULL);
    }
}

static int validate_compute_regions(rn_vk *vk, const rn_vk_compute *c, const region *regs, unsigned nregs) {
    if (nregs > 8) return 5;
    for (unsigned i = 0; i < nregs; i++) {                       // nothing is recorded for a dispatch the device cannot run
        if (c->spec && !rn_vk_compute_local_size_fits(vk, c, regs[i].local)) {
            vk_err(vk, "threadgroup %ux%ux%u does not fit the device (at most %u invocations, %ux%ux%u)", regs[i].local[0], regs[i].local[1], regs[i].local[2],
                vk->maxComputeInvocations, vk->maxComputeLocalSize[0], vk->maxComputeLocalSize[1], vk->maxComputeLocalSize[2]);
            return 5;
        }
        if (!compute_groups_fit(vk, regs[i].groups)) {
            vk_err(vk, "%ux%ux%u threadgroups exceed the device maximum %ux%ux%u", regs[i].groups[0], regs[i].groups[1], regs[i].groups[2],
                vk->maxComputeGroupCount[0], vk->maxComputeGroupCount[1], vk->maxComputeGroupCount[2]);
            return 5;
        }
    }
    return 0;
}

static void compute_collect_dyn_offsets(const rn_vk *vk, const rn_vk_compute *c, const rn_vk_arg *args, uint32_t *out) {
    for (unsigned i = 0; i < c->dynCount; i++) {
        const rn_vk_arg *a = &args[c->dynArgIdx[i]];
        out[i] = arg_uses_dynamic_offset(vk, c->dynIsUbo[i], a) ? (uint32_t)a->offset : 0u;
    }
}

static void collect_compute_slot_info(const rn_vk_compute *c, const rn_vk_arg *args,
                                      rn_vk_buffer *slotBufs[32], uint64_t slotOffsets[32], uint32_t slotTexLevels[32]) {
    memset(slotBufs, 0, 32 * sizeof(slotBufs[0]));
    memset(slotOffsets, 0, 32 * sizeof(slotOffsets[0]));
    for (unsigned s = 0; s < 32; s++) slotTexLevels[s] = 1;
    if (!args) return;
    for (unsigned i = 0, ai = 0; i < c->nbind; i++) {
        const unsigned cnt = c->counts[i] ? c->counts[i] : 1;
        const unsigned m = c->metalIndex[i];
        const unsigned k = c->kinds[i];
        if (k == RN_VK_BUFFER || k == RN_VK_UNIFORM_BUFFER) {
            for (unsigned j = 0; j < cnt && m + j < 32u; j++) {
                slotBufs[m + j] = args[ai + j].buffer;
                slotOffsets[m + j] = args[ai + j].offset;
            }
        } else if (k == RN_VK_SAMPLED_IMAGE || k == RN_VK_STORAGE_IMAGE || k == RN_VK_STORAGE_MIP_CHAIN) {
            for (unsigned j = 0; j < cnt && m + j < 32u; j++) {
                if (args[ai + j].image) slotTexLevels[m + j] = args[ai + j].image->levels ? args[ai + j].image->levels : 1u;
            }
        }
        ai += cnt;
    }
}

static void encode_compute_regions(rn_vk *vk, VkCommandBuffer cb, const rn_vk_compute *c, const rn_vk_arg *args,
    VkDescriptorSet set, const VkWriteDescriptorSet *pushWrites, int skipDesc, int skipPipe, int *pushValid,
    VkPipelineLayout *lastPushPl, uint32_t *lastPushLen, uint8_t lastPushData[128], const VkPipeline *pipes,
    const void *push, const region *regs, unsigned nregs) {
    if (c->nbind && !skipDesc) {
        if (c->pushDesc && pushWrites) {
            vk->CmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 0, c->nbind, pushWrites);
        } else if (set) {
            uint32_t dynOffs[RN_VK_MAX_BINDINGS];
            if (c->dynCount) compute_collect_dyn_offsets(vk, c, args, dynOffs);
            vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 0, 1, &set, c->dynCount, c->dynCount ? dynOffs : NULL);
        }
    }
    if (c->usesHeap) {
        VkDescriptorSet hset = rn_vk_heap_set(vk);
        if (hset) vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 2, 1, &hset, 0, NULL);
    }
    rn_vk_buffer *slotBufs[32];
    uint64_t slotOffsets[32];
    uint32_t slotTexLevels[32];
    uint64_t rootBda = 0;
    if (c->npushFields || c->hasRootTable) {
        collect_compute_slot_info(c, args, slotBufs, slotOffsets, slotTexLevels);
        if (c->hasRootTable) rn_vk_heap_prepare_root_table(vk, slotBufs, slotOffsets, 32, &rootBda, NULL);
    }
    for (unsigned i = 0; i < nregs; i++) {
        if (!(skipPipe && nregs == 1))
            vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[i]);
        region r = regs[i];
        for (unsigned k = 0, ai = 0; c->hasMipViews && k < c->nbind; ai += c->counts[k] ? c->counts[k] : 1, k++)
            if (c->kinds[k] == RN_VK_STORAGE_MIP_CHAIN) r.pc[c->levelCountOffsets[k] / 4] = args[ai].image->levels;
        uint8_t pbuf[128] = {0};
        const void *pSrc = NULL;
        uint32_t pBytes = 0;
        if (c->dyn && c->push) {
            const uint32_t cap = (c->hasMipViews || c->npushFields) ? (uint32_t)sizeof(r.pc) : 48u;
            pBytes = c->push <= cap ? c->push : cap;
            if (c->npushFields) {
                rn_vk_fill_push_fields(vk, (uint8_t *)r.pc, pBytes, c->npushFields, c->pushFields,
                    rootBda, slotBufs, slotOffsets, slotTexLevels, 0, 0, 1, 1, 1);
            }
            pSrc = r.pc;
        } else if (c->push && c->npushFields) {
            pBytes = c->push <= 128u ? c->push : 128u;
            if (push) memcpy(pbuf, push, pBytes);
            rn_vk_fill_push_fields(vk, pbuf, pBytes, c->npushFields, c->pushFields,
                rootBda, slotBufs, slotOffsets, slotTexLevels, 0, 0, 1, 1, 1);
            pSrc = pbuf;
        } else if (c->push && push) {
            pBytes = c->push;
            pSrc = push;
        }
        if (pSrc && pBytes) {
            const int samePush = pushValid && *pushValid && lastPushPl && *lastPushPl == c->pl &&
                lastPushLen && *lastPushLen == pBytes && lastPushData && pBytes <= 128 &&
                memcmp(lastPushData, pSrc, pBytes) == 0;
            if (!samePush) {
                vk->CmdPushConstants(cb, c->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, pBytes, pSrc);
                if (pushValid && lastPushPl && lastPushLen && lastPushData && pBytes <= 128) {
                    *pushValid = 1;
                    *lastPushPl = c->pl;
                    *lastPushLen = pBytes;
                    memcpy(lastPushData, pSrc, pBytes);
                } else if (pushValid) {
                    *pushValid = 0;
                }
            }
        }
        vk->CmdDispatch(cb, regs[i].groups[0], regs[i].groups[1], regs[i].groups[2]);
    }
}

static int dispatch_regions_locked(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push, const region *regs, unsigned nregs) {
    if (vk->deviceFailed) return 3;
    const int invalid = validate_compute_regions(vk, c, regs, nregs);
    if (invalid) return invalid;
    rn_compute_atomic_buffers staged;
    const rn_vk_arg *shaderArgs = args;
    const int stage = prepare_compute_atomic_buffers(vk, c, &shaderArgs, &staged);
    if (stage) return stage;
    VkDescriptorBufferInfo bi[RN_VK_MAX_BINDINGS];
    VkDescriptorImageInfo ii[RN_VK_MAX_BINDINGS];
    VkBufferView views[RN_VK_MAX_BINDINGS];
    VkWriteDescriptorSet w[RN_VK_MAX_BINDINGS];
    rn_vk_image *up[RN_VK_MAX_BINDINGS], *down[RN_VK_MAX_BINDINGS];
    unsigned nup = 0, ndown = 0;
    vk->nStoreProxies = 0;
    if (c->nbind) {
        vk->asWriteUsed = 0;
        int fr = fill_writes(vk, "compute", c->nbind, c->kinds, c->binds, c->counts, c->statics, c->isDyn, shaderArgs,
            c->pushDesc ? VK_NULL_HANDLE : c->ds, VK_NULL_HANDLE, bi, ii, views, w, up, &nup, down, &ndown);
        if (fr) return fr;
    }
    VkPipeline pipes[8];
    for (unsigned i = 0; i < nregs; i++) if (!(pipes[i] = pipeline_for(vk, c, regs[i].local))) return 5;
    if (c->nbind && !c->pushDesc) vk->UpdateDescriptorSets(vk->dev, c->nbind, w, 0, NULL);
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb;
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) return 1;
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    int rc = 2;
    VkFence fence = VK_NULL_HANDLE;
    uint64_t retire;
    int executed = 0;
    rn_image_state states[RN_VK_MAX_BINDINGS];
    unsigned saved = 0;
    rn_buffer_inits inits = {0};
    vk->sampledBytes = 0;
    uint64_t record = rn_profile_start();
    if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
    for (unsigned i = 0; i < nup; i++) {
        rn_vk_image *root = up[i]->base ? up[i]->base : up[i];
        states[saved++] = save_image_state(root);
    }
    if (__atomic_load_n(&vk->unzeroedBuffers, __ATOMIC_RELAXED) &&
        !init_bound_buffers(vk, cb, &inits, c->nbind, c->kinds, c->counts, args, NULL)) goto done;
    images_in(vk, cb, up, nup);
    for (unsigned i = 0; i < nup; i++) {
        rn_vk_image *root = up[i]->base ? up[i]->base : up[i];
        int isOut = 0;
        for (unsigned j = 0; j < ndown; j++) if ((down[j]->base ? down[j]->base : down[j]) == root) { isOut = 1; break; }
        image_transition(vk, cb, root, isOut ? VK_IMAGE_LAYOUT_GENERAL : sampled_layout_for(root), 0);
    }
    if (c->usesHeap) rn_vk_heap_flush_dirty_images(vk, cb);
    store_proxies_blit(vk, cb, 1);
    copy_compute_atomic_buffers(vk, cb, &staged, 1);
    VkMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &in, 0, NULL, 0, NULL);
    encode_compute_regions(vk, cb, c, shaderArgs, c->ds, c->pushDesc ? w : NULL, 0, 0, NULL, NULL, NULL, NULL, pipes, push, regs, nregs);
    VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    copy_compute_atomic_buffers(vk, cb, &staged, 0);
    store_proxies_blit(vk, cb, 0);
    images_out(vk, cb, down, ndown);
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) goto done;
    rn_profile_end("record", "compute", record, 0, 0);
    if (!(fence = fence_acquire(vk))) goto done;
    uint64_t serial;
    if (submit_command(vk, "compute", cb, fence, &serial) != VK_SUCCESS) goto done;
    rc = wait_command(vk, "compute", fence, serial, &executed);
    if (executed) {
        for (unsigned i = 0; i < ndown; i++) {
            rn_vk_image *root = down[i]->base ? down[i]->base : down[i];
            root->mirrorValid = 0;
            root->gpuSeedValid = 0;
            root->hostImported = 0;
            root->hostDigestValid = 0;
        }
        mark_deferred_outputs(down, ndown);
    }
done:
    if (!executed && rc != RN_VK_UNCONFIRMED) {
        undo_buffer_inits(vk, &inits, 0);
        for (unsigned i = 0; i < saved; i++) restore_image_state(&states[i]);
    }
    free(inits.grown);
    if (rc == RN_VK_UNCONFIRMED) return rc;
    retire = rn_profile_start();
    if (fence) fence_release(vk, fence, executed);
    vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    rn_profile_end("retire", "compute", retire, 0, rc);
    return rc;
}

static void store_proxies_prepare(rn_vk *vk, const rn_vk_compute *c, const rn_vk_arg *args) {
    ensure_vk_env();
    for (unsigned i = 0, ai = 0; i < c->nbind; ai += c->counts[i] ? c->counts[i] : 1, i++)
        if ((c->kinds[i] == RN_VK_STORAGE_IMAGE || c->kinds[i] == RN_VK_STORAGE_MIP_CHAIN) && ai < RN_VK_MAX_BINDINGS && args[ai].image)
            for (unsigned j = 0; j < (c->kinds[i] == RN_VK_STORAGE_IMAGE && c->counts[i] ? c->counts[i] : 1) && ai + j < RN_VK_MAX_BINDINGS; j++)
                if (args[ai + j].image) store_proxy_prepare(vk, args[ai + j].image);
}

static int dispatch_regions(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push, const region *regs, unsigned nregs) {
    store_proxies_prepare(vk, c, args);
    lock_record(vk);
    lock_submit(vk);
    const int rc = dispatch_regions_locked(vk, c, args, push, regs, nregs);
    unlock_submit(vk);
    unlock_record(vk);
    return rc;
}

int rn_vk_dispatch(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push, const uint32_t groups[3], const uint32_t local[3]) {
    if (c->dyn) return 6;
    region r = {.local = {1, 1, 1}, .groups = {groups[0], groups[1], groups[2]}};
    if (local) memcpy(r.local, local, 12);
    return dispatch_regions(vk, c, args, push, &r, 1);
}

// The grid of threads is split the way the translator's KernelDispatch::plan does it: the full threadgroups of the dimensions, and for every dimension whose size is not a multiple of
// the threadgroup a strip of one smaller threadgroup (up to 8 regions). The shader gets the grid, the region's thread base and threadgroup base and the threadgroup grid.
static int compute_thread_regions(rn_vk *vk, const rn_vk_compute *c, const uint32_t threads[3], const uint32_t tpt[3],
    region regs[8], unsigned *count) {
    if (!c->dyn || !threads[0] || !threads[1] || !threads[2] || !tpt[0] || !tpt[1] || !tpt[2]) return 6;
    // the whole threadgroup shape is checked, even when the tail strips are smaller; the native 32-byte ABI packs each axis of it in 10 bits
    if (!rn_vk_compute_local_size_fits(vk, c, tpt) || ((c->push == 32 || c->hasMipViews || c->npushFields) && (tpt[0] > 1024 || tpt[1] > 1024 || tpt[2] > 1024))) {
        vk_err(vk, "threadgroup %ux%ux%u does not fit the device or the dispatch encoding", tpt[0], tpt[1], tpt[2]);
        return 5;
    }
    unsigned n = 0;
    uint32_t tgg[3];
    for (int d = 0; d < 3; d++) tgg[d] = threads[d] / tpt[d] + (threads[d] % tpt[d] != 0);
    for (unsigned mask = 0; mask < 8; mask++) {
        region r;
        memset(&r, 0, sizeof(r));
        int nonempty = 1;
        uint32_t tbase[3] = {0, 0, 0}, gbase[3] = {0, 0, 0};
        for (int d = 0; d < 3; d++) {
            const uint32_t full = threads[d] / tpt[d], tail = threads[d] % tpt[d];
            r.local[d] = tpt[d];
            if (!(mask & (1u << d))) r.groups[d] = full;
            else if (!tail) nonempty = 0;
            else { r.local[d] = tail; r.groups[d] = 1; tbase[d] = full * tpt[d]; gbase[d] = full; }
            if (!r.groups[d]) nonempty = 0;
        }
        if (!nonempty) continue;
        if (c->push == 32 || c->hasMipViews || c->npushFields) {
            // Native metal2vulkan 0.2.0 DispatchRegion: uvec4[2] = {gbase.xyz, packed_L, threads.xyz, flags}.
            if (c->hasDispatchRegion && c->dispatchRegionOffset + 32u <= sizeof(r.pc)) {
                const uint32_t w = c->dispatchRegionOffset / 4u;
                r.pc[w + 0] = gbase[0]; r.pc[w + 1] = gbase[1]; r.pc[w + 2] = gbase[2];
                r.pc[w + 3] = ((tpt[0] - 1u) & 0x3ffu) | (((tpt[1] - 1u) & 0x3ffu) << 10) | (((tpt[2] - 1u) & 0x3ffu) << 20);
                r.pc[w + 4] = threads[0]; r.pc[w + 5] = threads[1]; r.pc[w + 6] = threads[2]; r.pc[w + 7] = 0;
            }
        } else {
            memcpy(&r.pc[0], threads, 12); memcpy(&r.pc[3], tbase, 12); memcpy(&r.pc[6], gbase, 12); memcpy(&r.pc[9], tgg, 12);
        }
        regs[n++] = r;
    }
    *count = n;
    return 0;
}

int rn_vk_dispatch_threads(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const uint32_t threads[3], const uint32_t tpt[3]) {
    region regs[8];
    unsigned count;
    const int invalid = compute_thread_regions(vk, c, threads, tpt, regs, &count);
    return invalid ? invalid : dispatch_regions(vk, c, args, NULL, regs, count);
}

// ---------------------------------------------------------------------------------------------------------------------------------------- render pipelines and passes

typedef struct {
    uint32_t key;
    VkRenderPass pass;
} rn_vk_rp_variant;

struct rn_vk_render {
#ifdef RN_VK_CARET_TRACE
    unsigned caretId;
    VkPipelineColorBlendAttachmentState caretBlend[8];
#endif
    VkShaderModule vs, fs, tcs, tes, ts, ms;
    VkDescriptorSetLayout dsl[2], dsl_empty, dsl_in;     // the pipeline layout has four sets: vertex/unified 0, fragment 1, heap/none 2, input attachments 3
    unsigned n_in;                                       // input attachment bindings of the fragment stage (framebuffer fetch)
    uint8_t fetchPass;                                   // 1 when this pipeline's render pass binds color attachments as input attachments
    unsigned inputColor[RN_VK_MAX_BINDINGS];             // per fragment binding: the colour target an input attachment reads
    VkPipelineLayout pl;
    VkRenderPass rp;
    rn_vk_rp_variant *rpVariants;
    unsigned rpVariantCount, rpVariantCap;
    VkPipeline pipe;
    unsigned n[2], kinds[2][RN_VK_MAX_BINDINGS], binds[2][RN_VK_MAX_BINDINGS], counts[2][RN_VK_MAX_BINDINGS];
    uint8_t isDyn[2][RN_VK_MAX_BINDINGS];
    uint8_t dynCount[2];
    uint8_t dynArgIdx[2][RN_VK_MAX_BINDINGS];
    uint8_t dynIsUbo[2][RN_VK_MAX_BINDINGS];
    uint16_t stageArgCount[2];
    uint8_t hasImageBind;
    uint8_t writesStorage;
    VkSampler statics[2][RN_VK_MAX_BINDINGS];
    unsigned nt;
    int blendEnabled;
    VkFormat fmts[8];
    VkFormat depthFormat;
    VkSampleCountFlagBits samples;
    unsigned nvl, vlbind[RN_VK_MAX_VERTEX_BINDINGS];  // the vertex buffer bindings the pipeline reads
    uint32_t vlstride[RN_VK_MAX_VERTEX_BINDINGS];
    uint8_t vlconstant[RN_VK_MAX_VERTEX_BINDINGS];       // constant step function: the stride stays 0 whatever a draw overrides
    uint8_t multiViewport;
    uint8_t dynamicVstride;
    uint8_t attachmentless;
    uint8_t dynamicState;
    uint8_t dynamicPrimRestart;
    uint8_t dynamicDepthClamp;
    uint8_t dynamicPolygonMode;
    uint8_t dynamicProvokingVertex;
    uint8_t dynamicPatchControlPoints;
    uint8_t dynamicDepthBounds;
    uint8_t depthBoundsTest;
    uint8_t topology;
    uint8_t frontClockwise;
    uint8_t depthClampDefault;
    uint8_t polygonLineDefault;
    uint8_t provokingLastDefault;
    VkCullModeFlags cullMode;
    VkImageAspectFlags depthAspects;
    rn_vk_depth_state defaultDepth;
    uint32_t metalIndex[2][RN_VK_MAX_BINDINGS];
    uint8_t usesHeap;
    uint8_t hasRootTable;
    uint8_t isTess;
    uint8_t isMesh;
    uint8_t unifiedSet0;
    uint8_t customSampleLocations;
    uint8_t hasShadingRate;
    uint8_t hasAttachmentShadingRate;
    uint8_t useDynamicRendering;
    uint8_t useDescBuf;
    uint8_t hasColorLocationMap;
    int8_t pushDescStage; // -1 = pooled sets only, 0 = set 0 push descriptor, 1 = set 1 push descriptor
    uint32_t colorLocationMap[8];
    uint32_t patchControlPoints;
    uint32_t tessPushOffset;
    VkShaderStageFlags set0Stages;
    VkShaderStageFlags pushStages;
    uint32_t pushBytes;
    unsigned npushFields[2];
    uint8_t pushNeedsStageSlots[2];  // bit 0: stageBufs/stageOffs, bit 1: stageLvls
    uint8_t pushStageCount[2];       // 1 for normal single-stage VS/FS, up to 5 for mesh/tess
    rn_vk_push_field pushFields[2][RN_VK_MAX_PUSH_FIELDS];
    VkDeviceSize dslSize[2];
    VkDeviceSize bindOff[2][RN_VK_MAX_BINDINGS];
    uint8_t staticDescBytes[2][RN_VK_MAX_BINDINGS][64];
};

#include "rn_vk_gpl.inc"
#include "rn_vk_descbuf.inc"

// A set layout from the bindings of one stage; the descriptors of each type are counted into `count`.
// Single-element UBO/SSBO bindings are promoted to *_DYNAMIC up to `*remDynStorage` / `*remDynUniform`
// so per-draw setBytes/upload-arena offsets reuse one VkDescriptorSet via pDynamicOffsets.
static int make_layout(rn_vk *vk, unsigned n, const rn_vk_binding *binds, VkShaderStageFlags stage, unsigned *kinds, unsigned *bn, unsigned *counts, VkSampler *statics,
                       uint8_t *isDyn, uint8_t *dynCountOut, uint8_t *dynArgIdx, uint8_t *dynIsUbo, uint32_t *remDynStorage, uint32_t *remDynUniform,
                       int isPush, int useDescBuf, uint32_t count[7], VkDescriptorSetLayout *out) {
    if (n > RN_VK_MAX_BINDINGS) return 0;
    VkDescriptorSetLayoutBinding b[RN_VK_MAX_BINDINGS];
    unsigned dynBinds[RN_VK_MAX_BINDINGS];
    uint8_t dynArgs[RN_VK_MAX_BINDINGS], dynUbo[RN_VK_MAX_BINDINGS];
    unsigned nb = 0, nelem = 0, ndyn = 0;
    for (unsigned i = 0; i < n; i++) {
        kinds[i] = binds[i].kind;
        bn[i] = binds[i].binding;
        if (isDyn) isDyn[i] = 0;
        const unsigned cnt = binds[i].count ? binds[i].count : 1;
        counts[i] = cnt;
        if (cnt > RN_VK_MAX_BINDINGS - nelem) return 0;
        const unsigned argStart = nelem;
        nelem += cnt;
        if (binds[i].kind == RN_VK_INPUT_ATTACHMENT) {
            if (cnt != 1 || stage != VK_SHADER_STAGE_FRAGMENT_BIT) return 0;               // a colour input is one attachment
            continue;                             // lives in set 3, see rn_vk_render_create
        }
        if (binds[i].kind == RN_VK_STATIC_SAMPLER && cnt != 1) return 0;
        VkDescriptorType t = desc_type(binds[i].kind);
        if (isDyn && cnt == 1) {
            if (binds[i].kind == RN_VK_BUFFER && remDynStorage && *remDynStorage) {
                (*remDynStorage)--;
                isDyn[i] = 1;
                t = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
                dynBinds[ndyn] = binds[i].binding;
                dynArgs[ndyn] = (uint8_t)argStart;
                dynUbo[ndyn] = 0;
                ndyn++;
            } else if (binds[i].kind == RN_VK_UNIFORM_BUFFER && remDynUniform && *remDynUniform) {
                (*remDynUniform)--;
                isDyn[i] = 1;
                t = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                dynBinds[ndyn] = binds[i].binding;
                dynArgs[ndyn] = (uint8_t)argStart;
                dynUbo[ndyn] = 1;
                ndyn++;
            }
        }
        b[nb++] = (VkDescriptorSetLayoutBinding){.binding = binds[i].binding, .descriptorType = t, .descriptorCount = cnt, .stageFlags = stage};
        const unsigned slot = (t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) ? 0 :
            t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? 1 :
            t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? 2 : t == VK_DESCRIPTOR_TYPE_SAMPLER ? 3 :
            t == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ? 4 : t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER ? 5 : 6;
        count[slot] += cnt;
        if (binds[i].kind == RN_VK_STATIC_SAMPLER) {
            if (!binds[i].sampler) return 0;
            VkSamplerReductionModeCreateInfo red;
            VkSamplerCreateInfo si = sampler_info(vk, binds[i].sampler, &red);
            if (vk->CreateSampler(vk->dev, &si, NULL, &statics[i]) != VK_SUCCESS) return 0;
        }
    }
    // Vulkan requires pDynamicOffsets ordered by ascending binding number.
    if (dynCountOut) {
        for (unsigned i = 1; i < ndyn; i++) {
            const unsigned kb = dynBinds[i];
            const uint8_t ka = dynArgs[i], ku = dynUbo[i];
            unsigned j = i;
            while (j > 0 && dynBinds[j - 1] > kb) {
                dynBinds[j] = dynBinds[j - 1];
                dynArgs[j] = dynArgs[j - 1];
                dynUbo[j] = dynUbo[j - 1];
                j--;
            }
            dynBinds[j] = kb;
            dynArgs[j] = ka;
            dynUbo[j] = ku;
        }
        *dynCountOut = (uint8_t)ndyn;
        for (unsigned i = 0; i < ndyn; i++) {
            dynArgIdx[i] = dynArgs[i];
            dynIsUbo[i] = dynUbo[i];
        }
    }
    VkDescriptorSetLayoutCreateInfo dsl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = (useDescBuf ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u) |
                 (isPush ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u),
        .bindingCount = nb, .pBindings = nb ? b : NULL};
    return vk->CreateDescriptorSetLayout(vk->dev, &dsl, NULL, out) == VK_SUCCESS;
}

static VkFormat render_vkformat(int f) { return vk_format(f); }

static VkStencilOpState stencil_state(const rn_vk_stencil_state *state) {
    return (VkStencilOpState){.failOp = state->fail, .passOp = state->pass, .depthFailOp = state->depth_fail,
        .compareOp = state->compare, .compareMask = state->read_mask, .writeMask = state->write_mask};
}

// 31-bit RenderPass variant key:
//   bits [0..15]  : 2 bits per color slot i (0=LOAD, 1=CLEAR, 2=DONT_CARE)
//   bits [16..23] : 1 bit per color slot i storeOp (0=STORE, 1=DONT_CARE)
//   bits [24..25] : depth loadOp (0=LOAD, 1=CLEAR, 2=DONT_CARE)
//   bit  [26]     : depth storeOp (0=STORE, 1=DONT_CARE)
//   bits [27..28] : stencil loadOp (0=LOAD, 1=CLEAR, 2=DONT_CARE)
//   bit  [29]     : stencil storeOp (0=STORE, 1=DONT_CARE)
//   bit  [30]     : force VK_IMAGE_LAYOUT_GENERAL (feedback / fetch compatibility)
#define RN_RP_KEY_GENERAL (1u << 30)

static VkAttachmentLoadOp rp_load_op(unsigned code) {
    if (code == 1u) return VK_ATTACHMENT_LOAD_OP_CLEAR;
    if (code == 2u) return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    return VK_ATTACHMENT_LOAD_OP_LOAD;
}

static VkRenderPass create_render_pass_key(rn_vk *vk, const rn_vk_render *r, uint32_t key) {
    VkAttachmentDescription attachments[9];
    VkAttachmentReference colors[8];
    unsigned count = 0;
    unsigned colorCount = 0;
    for (unsigned i = 0; i < r->nt; i++) {
        if (r->fmts[i] != VK_FORMAT_UNDEFINED) colorCount++;
    }
    const int fetchPass = r->n_in && r->nt && r->nt <= vk->fetchInputLimit && colorCount;
    const int useGeneral = fetchPass || ((key & RN_RP_KEY_GENERAL) != 0u);
    const VkImageLayout colorLayout = useGeneral ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkImageLayout depthLayout = useGeneral ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    for (unsigned i = 0; i < r->nt; i++) {
        if (r->fmts[i] == VK_FORMAT_UNDEFINED) {
            colors[i] = (VkAttachmentReference){VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
            continue;
        }
        const unsigned lcode = (key >> (2u * i)) & 3u;
        const int storeDc = ((key >> (16u + i)) & 1u) != 0u;
        attachments[count] = (VkAttachmentDescription){.format = r->fmts[i], .samples = r->samples,
            .loadOp = rp_load_op(lcode),
            .storeOp = storeDc ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = colorLayout, .finalLayout = colorLayout};
        colors[i] = (VkAttachmentReference){count, colorLayout};
        count++;
    }
    VkAttachmentReference depth = {count, depthLayout};
    VkSubpassDescription sub = {.flags = fetchPass && vk->orderedFetch ? VK_SUBPASS_DESCRIPTION_RASTERIZATION_ORDER_ATTACHMENT_COLOR_ACCESS_BIT_EXT : 0,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = r->nt, .pColorAttachments = colors,
        .inputAttachmentCount = fetchPass ? r->nt : 0, .pInputAttachments = fetchPass ? colors : NULL};
    if (r->depthFormat != VK_FORMAT_UNDEFINED) {
        const unsigned dl = (key >> 24u) & 3u;
        const int ds = ((key >> 26u) & 1u) != 0u;
        const unsigned sl = (key >> 27u) & 3u;
        const int ss = ((key >> 29u) & 1u) != 0u;
        attachments[count++] = (VkAttachmentDescription){.format = r->depthFormat, .samples = r->samples,
            .loadOp = rp_load_op(dl),
            .storeOp = ds ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = rp_load_op(sl),
            .stencilStoreOp = ss ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = depthLayout, .finalLayout = depthLayout};
        sub.pDepthStencilAttachment = &depth;
    }
    const VkPipelineStageFlags drawSyncStages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkPipelineStageFlags framebufferStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    VkSubpassDependency deps[2];
    unsigned ndeps = 0;
    if (fetchPass) {
        deps[ndeps++] = (VkSubpassDependency){.srcSubpass = 0, .dstSubpass = 0, .srcStageMask = framebufferStages, .dstStageMask = framebufferStages,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT};
    } else if (vk->orderedColorBlend && colorCount) {
        const VkPipelineStageFlags legacyStages = vk->fetchInputLimit ? framebufferStages : drawSyncStages;
        deps[ndeps++] = (VkSubpassDependency){.srcSubpass = 0, .dstSubpass = 0, .srcStageMask = legacyStages, .dstStageMask = legacyStages,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT};
    }
    deps[ndeps++] = (VkSubpassDependency){.srcSubpass = 0, .dstSubpass = 0, .srcStageMask = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT};
    VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = count,
        .pAttachments = attachments, .subpassCount = 1, .pSubpasses = &sub,
        .dependencyCount = ndeps, .pDependencies = ndeps ? deps : NULL};
    VkRenderPass pass;
    return vk->CreateRenderPass(vk->dev, &info, NULL, &pass) == VK_SUCCESS ? pass : VK_NULL_HANDLE;
}

static VkRenderPass create_render_pass(rn_vk *vk, const rn_vk_render *r, int clear_mask) {
    uint32_t key = 0u;
    if (clear_mask & 1) {
        for (unsigned i = 0; i < r->nt && i < 8u; i++) key |= (1u << (2u * i));
    }
    if (clear_mask & 2) key |= (1u << 24u);
    if (clear_mask & 4) key |= (1u << 27u);
    return create_render_pass_key(vk, r, key);
}

static VkRenderPass get_render_pass_variant(rn_vk *vk, rn_vk_render *r, uint32_t key) {
    if (key == 0u) return r->rp;
    for (unsigned i = 0; i < r->rpVariantCount; i++) {
        if (r->rpVariants[i].key == key) return r->rpVariants[i].pass;
    }
    VkRenderPass pass = create_render_pass_key(vk, r, key);
    if (!pass) return VK_NULL_HANDLE;
    if (r->rpVariantCount == r->rpVariantCap) {
        const unsigned nextCap = r->rpVariantCap ? r->rpVariantCap * 2u : 8u;
        if (nextCap <= 64u) {
            rn_vk_rp_variant *nv = realloc(r->rpVariants, nextCap * sizeof(*nv));
            if (nv) {
                r->rpVariants = nv;
                r->rpVariantCap = nextCap;
            }
        }
    }
    if (r->rpVariantCount < r->rpVariantCap) {
        r->rpVariants[r->rpVariantCount++] = (rn_vk_rp_variant){key, pass};
        return pass;
    }
    // Cache full: destroy and fall back to base rp.
    vk->DestroyRenderPass(vk->dev, pass, NULL);
    return VK_NULL_HANDLE;
}

static int fmt_has_depth_and_stencil(VkFormat f) {
    return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT;
}
static int fmt_has_depth(VkFormat f) {
    return fmt_has_depth_and_stencil(f) || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32;
}
static int fmt_has_stencil(VkFormat f) { return fmt_has_depth_and_stencil(f) || f == VK_FORMAT_S8_UINT; }

static int rn_vk_use_drawsync(const rn_vk *vk) {
    static int dsEnv = -2;
    if (dsEnv == -2) dsEnv = getenv("RN_VK_DRAWSYNC") ? atoi(getenv("RN_VK_DRAWSYNC")) : -1;
    return dsEnv >= 0 ? (dsEnv != 0) : !vk->isNavi33;
}

static int rn_vk_use_blendsync(const rn_vk *vk) {
    static int bsEnv = -2;
    if (bsEnv == -2) bsEnv = getenv("RN_VK_BLENDSYNC") ? atoi(getenv("RN_VK_BLENDSYNC")) : -1;
    return bsEnv >= 0 ? (bsEnv != 0) : !vk->isNavi33;
}

static int rn_vk_use_dynamic_rendering_for(const rn_vk *vk, int isFetch) {
    if (!rn_vk_supports_dynamic_rendering(vk)) return 0;
    if (vk->orderedAllDraws || rn_vk_use_drawsync(vk)) return 0;
    if ((vk->orderedColorBlend || rn_vk_use_blendsync(vk)) && !rn_vk_supports_dynamic_rendering_local_read(vk)) return 0;
    if (isFetch && (vk->orderedFetch || !rn_vk_supports_dynamic_rendering_local_read(vk))) return 0;
    return 1;
}

static rn_vk_render *rn_vk_render_create_internal(rn_vk *vk, const rn_vk_render_desc *d, int hasColorLocs, const uint32_t colorLocs[8]) {
    if ((!d->ntargets && !d->depth_stencil_format && !d->attachmentless) || d->ntargets > 8) return NULL;
    rn_vk_render *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->nt = d->ntargets;
    r->depthFormat = vk_format_for(vk, d->depth_stencil_format);
    r->samples = d->samples ? d->samples : VK_SAMPLE_COUNT_1_BIT;
    r->attachmentless = d->attachmentless && !r->nt && r->depthFormat == VK_FORMAT_UNDEFINED;
    r->isMesh = d->ms_bytes ? 1 : 0;
    r->isTess = (!r->isMesh && d->tcs_bytes && d->tes_bytes) ? 1 : 0;
    r->unifiedSet0 = (d->unified_set0 || r->isMesh || r->isTess) ? 1 : 0;
    r->patchControlPoints = d->patch_control_points ? d->patch_control_points : 1u;
    r->tessPushOffset = d->tess_push_offset;
    if (r->isMesh && (!vk->meshShader || !vk->CmdDrawMeshTasksEXT)) goto fail;
    if (r->isTess && !vk->tessellationShader) goto fail;
    r->multiViewport = d->multi_viewport && rn_vk_supports_multi_viewport(vk);
    r->dynamicVstride = (!r->isMesh) && d->dynamic_vstride && rn_vk_supports_dynamic_vstride(vk);
    r->dynamicState = d->dynamic_state && rn_vk_supports_dynamic_render_state(vk);
    r->dynamicPrimRestart = (!r->isMesh && !r->isTess) && r->dynamicState && rn_vk_supports_dynamic_prim_restart(vk);
    r->dynamicDepthClamp = r->dynamicState && rn_vk_supports_dynamic_depth_clamp(vk);
    r->dynamicPolygonMode = r->dynamicState && rn_vk_supports_dynamic_polygon_mode(vk);
    r->dynamicProvokingVertex = r->dynamicState && rn_vk_supports_dynamic_provoking_vertex(vk);
    r->dynamicPatchControlPoints = r->isTess && r->dynamicState && rn_vk_supports_dynamic_patch_control_points(vk);
    r->topology = (uint8_t)(d->topology < 5 ? d->topology : 3);
    r->cullMode = d->cull_mode;
    r->frontClockwise = d->front_clockwise ? 1 : 0;
    r->depthClampDefault = d->depth_clamp ? 1 : 0;
    r->polygonLineDefault = d->polygon_line ? 1 : 0;
    r->provokingLastDefault = d->provoking_last ? 1 : 0;
    r->depthAspects = d->ignore_depth ? 0 : image_aspect(d->depth_stencil_format);
    r->defaultDepth = d->depth;
    uint32_t count[7] = {0, 0, 0, 0, 0, 0, 0};
    VkShaderModuleCreateInfo sm = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    if (r->isMesh) {
        if (d->ts_bytes) {
            if (!vk->taskShader) goto fail;
            sm.codeSize = d->ts_bytes; sm.pCode = d->ts;
            if (vk->CreateShaderModule(vk->dev, &sm, NULL, &r->ts) != VK_SUCCESS) goto fail;
        }
        sm.codeSize = d->ms_bytes; sm.pCode = d->ms;
        if (vk->CreateShaderModule(vk->dev, &sm, NULL, &r->ms) != VK_SUCCESS) goto fail;
    } else {
        sm.codeSize = d->vs_bytes; sm.pCode = d->vs;
        if (!d->vs_bytes || vk->CreateShaderModule(vk->dev, &sm, NULL, &r->vs) != VK_SUCCESS) goto fail;
        if (r->isTess) {
            sm.codeSize = d->tcs_bytes; sm.pCode = d->tcs;
            if (vk->CreateShaderModule(vk->dev, &sm, NULL, &r->tcs) != VK_SUCCESS) goto fail;
            sm.codeSize = d->tes_bytes; sm.pCode = d->tes;
            if (vk->CreateShaderModule(vk->dev, &sm, NULL, &r->tes) != VK_SUCCESS) goto fail;
        }
    }
    sm.codeSize = d->fs_bytes; sm.pCode = d->fs;
    if (d->fs_bytes && vk->CreateShaderModule(vk->dev, &sm, NULL, &r->fs) != VK_SUCCESS) goto fail;
    r->n[0] = d->nvbind; r->n[1] = d->nfbind;
    r->usesHeap = d->uses_heap ? 1 : 0;
    if (r->usesHeap && !rn_vk_heap_ensure(vk)) goto fail;
    r->pushBytes = d->vs_push_bytes > d->fs_push_bytes ? d->vs_push_bytes : d->fs_push_bytes;
    if (r->isTess && r->pushBytes < r->tessPushOffset + 24u) r->pushBytes = r->tessPushOffset + 24u;
    if (r->pushBytes > 128u) r->pushBytes = 128u;
    if (d->nvs_push_fields && d->vs_push_fields) {
        r->npushFields[0] = d->nvs_push_fields < RN_VK_MAX_PUSH_FIELDS ? d->nvs_push_fields : RN_VK_MAX_PUSH_FIELDS;
        memcpy(r->pushFields[0], d->vs_push_fields, r->npushFields[0] * sizeof(rn_vk_push_field));
        uint8_t maxStage = 0;
        for (unsigned i = 0; i < r->npushFields[0]; i++) {
            const rn_vk_push_field *pf = &r->pushFields[0][i];
            if (pf->kind == RN_PUSH_ROOT_TABLE_ADDR) r->hasRootTable = 1;
            if (pf->kind == RN_PUSH_SLOT_BIND_OFFSET || pf->kind == RN_PUSH_SLOT_GUEST_BASE) {
                r->pushNeedsStageSlots[0] |= 1u;
                const uint32_t st = (pf->aux >> 16) & 0xffffu;
                if (st < 5u && st > maxStage) maxStage = (uint8_t)st;
            } else if (pf->kind == RN_PUSH_TEXTURE_LEVELS) {
                r->pushNeedsStageSlots[0] |= 2u;
                const uint32_t st = (pf->aux >> 16) & 0xffffu;
                if (st < 5u && st > maxStage) maxStage = (uint8_t)st;
            }
        }
        r->pushStageCount[0] = (uint8_t)(maxStage + 1u);
    }
    if (d->nfs_push_fields && d->fs_push_fields) {
        r->npushFields[1] = d->nfs_push_fields < RN_VK_MAX_PUSH_FIELDS ? d->nfs_push_fields : RN_VK_MAX_PUSH_FIELDS;
        memcpy(r->pushFields[1], d->fs_push_fields, r->npushFields[1] * sizeof(rn_vk_push_field));
        uint8_t maxStage = 0;
        for (unsigned i = 0; i < r->npushFields[1]; i++) {
            const rn_vk_push_field *pf = &r->pushFields[1][i];
            if (pf->kind == RN_PUSH_ROOT_TABLE_ADDR) r->hasRootTable = 1;
            if (pf->kind == RN_PUSH_SLOT_BIND_OFFSET || pf->kind == RN_PUSH_SLOT_GUEST_BASE) {
                r->pushNeedsStageSlots[1] |= 1u;
                const uint32_t st = (pf->aux >> 16) & 0xffffu;
                if (st < 5u && st > maxStage) maxStage = (uint8_t)st;
            } else if (pf->kind == RN_PUSH_TEXTURE_LEVELS) {
                r->pushNeedsStageSlots[1] |= 2u;
                const uint32_t st = (pf->aux >> 16) & 0xffffu;
                if (st < 5u && st > maxStage) maxStage = (uint8_t)st;
            }
        }
        r->pushStageCount[1] = (uint8_t)(maxStage + 1u);
    }
    for (unsigned i = 0; i < d->nvbind && i < RN_VK_MAX_BINDINGS; i++) {
        r->metalIndex[0][i] = d->vbinds[i].metal_index;
        if (d->vbinds[i].kind == RN_VK_ROOT_TABLE) r->hasRootTable = 1;
    }
    for (unsigned i = 0; i < d->nfbind && i < RN_VK_MAX_BINDINGS; i++) {
        r->metalIndex[1][i] = d->fbinds[i].metal_index;
        if (d->fbinds[i].kind == RN_VK_ROOT_TABLE) r->hasRootTable = 1;
    }
    VkShaderStageFlags set0Stages = VK_SHADER_STAGE_VERTEX_BIT;
    if (r->isMesh) {
        set0Stages = VK_SHADER_STAGE_MESH_BIT_EXT | (r->ts ? VK_SHADER_STAGE_TASK_BIT_EXT : 0) |
            (r->fs ? VK_SHADER_STAGE_FRAGMENT_BIT : 0);
    } else if (r->isTess) {
        set0Stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT |
            VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT | (r->fs ? VK_SHADER_STAGE_FRAGMENT_BIT : 0);
    } else if (r->unifiedSet0) {
        set0Stages = VK_SHADER_STAGE_VERTEX_BIT | (r->fs ? VK_SHADER_STAGE_FRAGMENT_BIT : 0);
    }
    r->set0Stages = set0Stages;
    r->useDescBuf = rn_vk_descbuf_render_eligible(vk, d, r->usesHeap, r->hasRootTable) ? 1u : 0u;
    r->pushDescStage = -1;
    if (!r->useDescBuf) {
        static int gfxPushEnv = -2;
        if (gfxPushEnv == -2) {
            const char *e = getenv("RN_VK_NO_GFX_PUSH_DESCRIPTOR");
            gfxPushEnv = (e && strcmp(e, "1") == 0) ? 0 : 1;
        }
        if (gfxPushEnv && vk->pushDescriptor && vk->CmdPushDescriptorSetKHR && vk->maxPushDescriptors > 0) {
            int elig[2] = {0, 0};
            for (int s = 0; s < 2; s++) {
                const unsigned nb = s ? d->nfbind : d->nvbind;
                const rn_vk_binding *bs = s ? d->fbinds : d->vbinds;
                if (!nb || nb > RN_VK_MAX_BINDINGS) continue;
                unsigned elems = 0;
                int bad = 0;
                for (unsigned i = 0; i < nb; i++) {
                    const unsigned cnt = bs[i].count ? bs[i].count : 1;
                    if (bs[i].kind == RN_VK_ACCELERATION_STRUCTURE || bs[i].kind == RN_VK_INPUT_ATTACHMENT) { bad = 1; break; }
                    if (cnt > RN_VK_MAX_BINDINGS - elems) { bad = 1; break; }
                    elems += cnt;
                }
                if (!bad && elems > 0 && elems <= vk->maxPushDescriptors) elig[s] = 1;
            }
            if (r->unifiedSet0) r->pushDescStage = elig[0] ? 0 : -1;
            else if (elig[1]) r->pushDescStage = 1;
            else if (elig[0]) r->pushDescStage = 0;
        }
    }
    uint32_t remDynStorage = vk->maxDynStorage, remDynUniform = vk->maxDynUniform;
    const int push0 = r->pushDescStage == 0;
    const int push1 = r->pushDescStage == 1;
    const int useDb = r->useDescBuf != 0;
    if (!make_layout(vk, d->nvbind, d->vbinds, set0Stages, r->kinds[0], r->binds[0], r->counts[0], r->statics[0],
        useDb ? NULL : r->isDyn[0], useDb ? NULL : &r->dynCount[0], useDb ? NULL : r->dynArgIdx[0], useDb ? NULL : r->dynIsUbo[0],
        (push0 || useDb) ? NULL : &remDynStorage, (push0 || useDb) ? NULL : &remDynUniform, push0, useDb, count, &r->dsl[0])) goto fail;
    if (!make_layout(vk, d->nfbind, d->fbinds, VK_SHADER_STAGE_FRAGMENT_BIT, r->kinds[1], r->binds[1], r->counts[1], r->statics[1],
        useDb ? NULL : r->isDyn[1], useDb ? NULL : &r->dynCount[1], useDb ? NULL : r->dynArgIdx[1], useDb ? NULL : r->dynIsUbo[1],
        (push1 || useDb) ? NULL : &remDynStorage, (push1 || useDb) ? NULL : &remDynUniform, push1, useDb, count, &r->dsl[1])) goto fail;
    if (r->useDescBuf && !rn_vk_descbuf_init_render(vk, r)) goto fail;
    for (int s = 0; s < 2; s++) {
        const rn_vk_binding *bs = s ? d->fbinds : d->vbinds;
        uint16_t ac = 0;
        for (unsigned i = 0; i < r->n[s]; i++) {
            const unsigned cnt = r->counts[s][i] ? r->counts[s][i] : 1;
            ac += (uint16_t)cnt;
            const unsigned k = r->kinds[s][i];
            if (k == RN_VK_SAMPLED_IMAGE || k == RN_VK_STORAGE_IMAGE) r->hasImageBind = 1;
            if ((bs && bs[i].writable) || k == RN_VK_STORAGE_IMAGE || k == RN_VK_STORAGE_TEXEL_BUFFER ||
                k == RN_VK_STORAGE_MIP_CHAIN || k == RN_VK_TILE_ATTACHMENT || k == RN_VK_IMAGEBLOCK)
                r->writesStorage = 1;
        }
        r->stageArgCount[s] = ac;
    }
    if (r->usesHeap || r->hasRootTable) r->writesStorage = 1;
    {   // sets 2 (empty) and 3 (the input attachments of a framebuffer-fetch fragment shader, bindings as the translator numbers them)
        VkDescriptorSetLayoutBinding ib[RN_VK_MAX_BINDINGS];
        unsigned ni = 0;
        for (unsigned i = 0; i < d->nfbind; i++) {
            if (d->fbinds[i].kind != RN_VK_INPUT_ATTACHMENT) continue;
            const unsigned ci = d->fbinds[i].input_attachment_index;
            if (!vk->fetchInputLimit || d->ntargets > vk->fetchInputLimit || ci >= d->ntargets || !d->target_formats[ci]) goto fail;
            r->inputColor[i] = ci;
        }
        for (unsigned i = 0; i < d->nvbind; i++) if (d->vbinds[i].kind == RN_VK_INPUT_ATTACHMENT) goto fail;
        for (unsigned i = 0; i < d->nfbind; i++)
            if (d->fbinds[i].kind == RN_VK_INPUT_ATTACHMENT) {
                if (ni >= vk->fetchInputLimit) goto fail;
                for (unsigned k = 0; k < ni; k++) if (ib[k].binding == d->fbinds[i].binding) goto fail;
                ib[ni++] = (VkDescriptorSetLayoutBinding){.binding = d->fbinds[i].binding, .descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
            }
        r->n_in = ni;
        const VkDescriptorSetLayoutCreateFlags dbFlag = r->useDescBuf ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u;
        VkDescriptorSetLayoutCreateInfo e = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = dbFlag},
            in = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = dbFlag, .bindingCount = ni, .pBindings = ni ? ib : NULL};
        if (vk->CreateDescriptorSetLayout(vk->dev, &e, NULL, &r->dsl_empty) != VK_SUCCESS) goto fail;
        if (vk->CreateDescriptorSetLayout(vk->dev, &in, NULL, &r->dsl_in) != VK_SUCCESS) goto fail;
    }
    VkDescriptorSetLayout all[4] = {r->dsl[0], r->dsl[1], r->usesHeap ? rn_vk_heap_dsl(vk) : r->dsl_empty, r->dsl_in};
    r->pushStages = r->isMesh
        ? (VK_SHADER_STAGE_MESH_BIT_EXT | (r->ts ? VK_SHADER_STAGE_TASK_BIT_EXT : 0) | VK_SHADER_STAGE_FRAGMENT_BIT)
        : VK_SHADER_STAGE_ALL_GRAPHICS;
    VkPushConstantRange gpcr = {.stageFlags = r->pushStages, .offset = 0, .size = r->pushBytes};
    const int useIndepSets = vk->gpl && !r->isMesh && !r->isTess && !r->unifiedSet0 && !r->usesHeap && !r->n_in;
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .flags = useIndepSets ? VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT : 0u,
        .setLayoutCount = 4,
        .pSetLayouts = all,
        .pushConstantRangeCount = r->pushBytes ? 1u : 0u,
        .pPushConstantRanges = r->pushBytes ? &gpcr : NULL,
    };
    if (vk->CreatePipelineLayout(vk->dev, &plci, NULL, &r->pl) != VK_SUCCESS) goto fail;
    // Compute which color attachments are written directly via interlocked storage images
    // (RN_VK_TILE_ATTACHMENT) so fixed-function color output does not overwrite them.
    uint32_t tileColorMask = 0;
    for (unsigned i = 0; i < d->nfbind; i++)
        if (d->fbinds[i].kind == RN_VK_TILE_ATTACHMENT) tileColorMask |= 1u << (d->fbinds[i].metal_index & 7u);
    if (r->unifiedSet0) {
        for (unsigned i = 0; i < d->nvbind; i++)
            if (d->vbinds[i].kind == RN_VK_TILE_ATTACHMENT) tileColorMask |= 1u << (d->vbinds[i].metal_index & 7u);
    }
    // The pass the pipeline is made for: every attachment is loaded and stored and stays in GENERAL (clears are done by the caller before the pass).
    VkPipelineColorBlendAttachmentState cba[8];
    unsigned anyColor = 0;
    for (unsigned i = 0; i < r->nt; i++) {
        if (!d->target_formats[i]) {
            r->fmts[i] = VK_FORMAT_UNDEFINED;
            cba[i] = (VkPipelineColorBlendAttachmentState){.blendEnable = VK_FALSE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
                .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .colorWriteMask = 0};
            continue;
        }
        r->fmts[i] = render_vkformat(d->target_formats[i]);
        if (r->fmts[i] == VK_FORMAT_UNDEFINED) goto fail;
        anyColor = 1;
        const int interlockedTile = ((tileColorMask >> i) & 1u) != 0;
        const rn_vk_blend *bl = &d->blend[i];
        const VkBool32 blend = !interlockedTile && r->fs && bl->enabled;
        r->blendEnabled |= blend;
        cba[i] = (VkPipelineColorBlendAttachmentState){.blendEnable = blend, .srcColorBlendFactor = bl->src_rgb, .dstColorBlendFactor = bl->dst_rgb, .colorBlendOp = bl->op_rgb,
                                                       .srcAlphaBlendFactor = bl->src_a, .dstAlphaBlendFactor = bl->dst_a, .alphaBlendOp = bl->op_a,
                                                       .colorWriteMask = (!interlockedTile && r->fs) ? bl->write_mask : 0};
    }
#ifdef RN_VK_CARET_TRACE
    memcpy(r->caretBlend, cba, r->nt * sizeof(cba[0]));
#endif
    if (!anyColor && r->depthFormat == VK_FORMAT_UNDEFINED && !r->attachmentless) goto fail;
    if (r->depthFormat != VK_FORMAT_UNDEFINED && image_aspect(d->depth_stencil_format) == VK_IMAGE_ASPECT_COLOR_BIT) goto fail;
    unsigned validColors = 0;
    for (unsigned i = 0; i < r->nt; i++) if (r->fmts[i] != VK_FORMAT_UNDEFINED) validColors++;
    r->fetchPass = (r->n_in && r->nt && r->nt <= vk->fetchInputLimit && validColors) ? 1 : 0;
    r->useDynamicRendering = (uint8_t)rn_vk_use_dynamic_rendering_for(vk, r->n_in != 0);
    if (r->useDynamicRendering) {
        if (hasColorLocs && colorLocs && r->nt) {
            r->hasColorLocationMap = 1;
            memcpy(r->colorLocationMap, colorLocs, sizeof(r->colorLocationMap));
        }
    } else {
        r->rp = create_render_pass(vk, r, 0);
        if (!r->rp) goto fail;
    }
    static const VkPrimitiveTopology topo[5] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                                VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo vsRss = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
        .requiredSubgroupSize = d->vs_required_subgroup_size,
    };
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo fsRss = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
        .requiredSubgroupSize = d->fs_required_subgroup_size,
    };
    const int useVsRss = r->vs && can_use_required_subgroup_size(vk, VK_SHADER_STAGE_VERTEX_BIT, d->vs_required_subgroup_size);
    const int useFsRss = r->fs && can_use_required_subgroup_size(vk, VK_SHADER_STAGE_FRAGMENT_BIT, d->fs_required_subgroup_size);
    VkSpecializationMapEntry objMap[4], meshMap[4];
    uint32_t objVals[4] = {d->obj_local[0] ? d->obj_local[0] : 1u, d->obj_local[1] ? d->obj_local[1] : 1u, d->obj_local[2] ? d->obj_local[2] : 1u, 1u};
    objVals[3] = objVals[0] * objVals[1] * objVals[2];
    uint32_t meshVals[4] = {d->mesh_local[0] ? d->mesh_local[0] : 1u, d->mesh_local[1] ? d->mesh_local[1] : 1u, d->mesh_local[2] ? d->mesh_local[2] : 1u, 1u};
    meshVals[3] = meshVals[0] * meshVals[1] * meshVals[2];
    unsigned nObjMap = 0, nMeshMap = 0;
    if (r->isMesh) {
        for (unsigned i = 0; i < 4; i++) {
            if (d->obj_local_spec_ids[i] != UINT32_MAX)
                objMap[nObjMap++] = (VkSpecializationMapEntry){d->obj_local_spec_ids[i], i * 4u, 4u};
            if (d->mesh_local_spec_ids[i] != UINT32_MAX)
                meshMap[nMeshMap++] = (VkSpecializationMapEntry){d->mesh_local_spec_ids[i], i * 4u, 4u};
        }
    }
    VkSpecializationInfo objSpec = {.mapEntryCount = nObjMap, .pMapEntries = objMap, .dataSize = sizeof(objVals), .pData = objVals};
    VkSpecializationInfo meshSpec = {.mapEntryCount = nMeshMap, .pMapEntries = meshMap, .dataSize = sizeof(meshVals), .pData = meshVals};
    VkPipelineShaderStageCreateInfo st[4];
    uint32_t nst = 0;
    if (r->isMesh) {
        if (r->ts) {
            st[nst++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_TASK_BIT_EXT, .module = r->ts, .pName = "main",
                .pSpecializationInfo = nObjMap ? &objSpec : NULL,
            };
        }
        st[nst++] = (VkPipelineShaderStageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_MESH_BIT_EXT, .module = r->ms, .pName = "main",
            .pSpecializationInfo = nMeshMap ? &meshSpec : NULL,
        };
    } else {
        st[nst++] = (VkPipelineShaderStageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = useVsRss ? &vsRss : NULL,
            .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = r->vs, .pName = "main",
        };
        if (r->isTess) {
            st[nst++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, .module = r->tcs, .pName = "main",
            };
            st[nst++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, .module = r->tes, .pName = "main",
            };
        }
    }
    if (r->fs) {
        st[nst++] = (VkPipelineShaderStageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = useFsRss ? &fsRss : NULL,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = r->fs, .pName = "main",
        };
    }
    VkVertexInputBindingDescription vb[RN_VK_MAX_VERTEX_BINDINGS];
    VkVertexInputAttributeDescription va[RN_VK_MAX_VERTEX_BINDINGS];
    VkVertexInputBindingDivisorDescriptionEXT vdiv[RN_VK_MAX_VERTEX_BINDINGS];
    unsigned ndiv = 0;
    if (d->nvlayout > RN_VK_MAX_VERTEX_BINDINGS || d->nvattr > RN_VK_MAX_VERTEX_BINDINGS) goto fail;
    for (unsigned i = 0; i < d->nvlayout; i++) {
        if (d->vlayouts[i].binding >= RN_VK_MAX_VERTEX_BINDINGS) goto fail;
        vb[i] = (VkVertexInputBindingDescription){d->vlayouts[i].binding, d->vlayouts[i].stride, d->vlayouts[i].per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        r->vlbind[r->nvl] = d->vlayouts[i].binding;
        r->vlstride[r->nvl] = d->vlayouts[i].stride;
        r->vlconstant[r->nvl] = d->vlayouts[i].constant_step != 0;
        r->nvl++;
        if (d->vlayouts[i].per_instance && d->vlayouts[i].has_divisor && d->vlayouts[i].divisor != 1) {
            if (!vk->vertexDivisor || (d->vlayouts[i].divisor == 0 && !vk->vertexZeroDivisor) || d->vlayouts[i].divisor > vk->maxVertexDivisor) goto fail;
            vdiv[ndiv++] = (VkVertexInputBindingDivisorDescriptionEXT){d->vlayouts[i].binding, d->vlayouts[i].divisor};
        }
    }
    for (unsigned i = 0; i < d->nvattr; i++) va[i] = (VkVertexInputAttributeDescription){d->vattrs[i].location, d->vattrs[i].binding, (VkFormat)d->vattrs[i].format, d->vattrs[i].offset};
    VkPipelineVertexInputDivisorStateCreateInfoEXT divInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
        .vertexBindingDivisorCount = ndiv, .pVertexBindingDivisors = vdiv
    };
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                               .pNext = ndiv ? &divInfo : NULL,
                                               .vertexBindingDescriptionCount = d->nvlayout, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = d->nvattr, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = r->isTess ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : topo[d->topology < 5 ? d->topology : 3],
        .primitiveRestartEnable = (r->dynamicPrimRestart || r->isTess) ? VK_FALSE : ((d->topology == 2 || d->topology == 4) ? VK_TRUE : VK_FALSE)};
    VkPipelineTessellationStateCreateInfo tessState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO,
        .patchControlPoints = r->patchControlPoints,
    };
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = r->multiViewport ? 0u : 1u, .scissorCount = r->multiViewport ? 0u : 1u};
    const VkImageAspectFlags aspects = d->ignore_depth ? 0 : image_aspect(d->depth_stencil_format);
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT,
        .provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT
    };
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .pNext = (d->provoking_last && vk->provokingVertexLast) ? &provInfo : NULL,
        .depthClampEnable = (d->depth_clamp && vk->depthClamp) ? VK_TRUE : VK_FALSE,
        .rasterizerDiscardEnable = d->rasterizer_discard ? VK_TRUE : VK_FALSE,
        .polygonMode = (d->polygon_line && vk->fillModeNonSolid) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL,
        .cullMode = d->cull_mode,
        .frontFace = d->front_clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f,
        .depthBiasEnable = (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0};
    const int useCustomSamples = d->custom_sample_locations && vk->sampleLocations &&
        ((vk->sampleLocationCounts & r->samples) != 0);
    r->customSampleLocations = useCustomSamples ? 1u : 0u;
    r->hasAttachmentShadingRate = (d->has_shading_rate && vk->attachmentShadingRate && r->useDynamicRendering) ? 1u : 0u;
    r->hasShadingRate = (d->has_shading_rate && (vk->pipelineShadingRate || vk->attachmentShadingRate) && vk->CmdSetFragmentShadingRateKHR) ? 1u : 0u;
    VkPipelineSampleLocationsStateCreateInfoEXT sampleLocState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT,
        .sampleLocationsEnable = VK_TRUE,
        .sampleLocationsInfo = {
            .sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT,
            .sampleLocationsPerPixel = r->samples,
            .sampleLocationGridSize = {1, 1},
            .sampleLocationsCount = 0,
        },
    };
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .pNext = useCustomSamples ? &sampleLocState : NULL,
        .rasterizationSamples = r->samples,
        .alphaToCoverageEnable = d->alpha_to_coverage ? VK_TRUE : VK_FALSE,
        .alphaToOneEnable = (d->alpha_to_one && vk->alphaToOne) ? VK_TRUE : VK_FALSE};
    VkPipelineDepthStencilStateCreateInfo zs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0,
        .depthWriteEnable = ((aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0 && d->depth.depth_write != 0),
        .depthCompareOp = d->depth.depth_compare, .stencilTestEnable = d->depth.stencil_test && (aspects & VK_IMAGE_ASPECT_STENCIL_BIT),
        .front = stencil_state(&d->depth.front), .back = stencil_state(&d->depth.back),
        .minDepthBounds = 0.0f, .maxDepthBounds = 1.0f};
    const int supportsDepthBounds = (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) && rn_vk_supports_depth_bounds(vk);
    r->dynamicDepthBounds = supportsDepthBounds && r->dynamicState && vk->CmdSetDepthBoundsTestEnableEXT;
    r->depthBoundsTest = supportsDepthBounds && !r->dynamicDepthBounds && d->depth_bounds_test;
    if (r->depthBoundsTest) zs.depthBoundsTestEnable = VK_TRUE;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .flags = (r->n_in && vk->orderedFetch && !r->useDynamicRendering) ? VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT : 0, .attachmentCount = r->nt, .pAttachments = cba};
    VkDynamicState dyn[32];
    uint32_t ndyn = 0;
    if (r->multiViewport) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT_EXT;
    } else {
        dyn[ndyn++] = VK_DYNAMIC_STATE_VIEWPORT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_SCISSOR;
    }
    dyn[ndyn++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
    dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
    dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
    if (r->dynamicVstride) dyn[ndyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT;
    if (r->dynamicState) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_CULL_MODE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_FRONT_FACE_EXT;
        if (!r->isMesh && !r->isTess) dyn[ndyn++] = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT;
        if (r->dynamicPrimRestart) dyn[ndyn++] = VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT;
        if (r->dynamicDepthClamp) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
        if (r->dynamicPolygonMode) dyn[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        if (r->dynamicProvokingVertex) dyn[ndyn++] = VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT;
        if (r->dynamicPatchControlPoints) dyn[ndyn++] = VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT;
        if (r->depthFormat != VK_FORMAT_UNDEFINED) {
            dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT;
            dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT;
            dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT;
            if (r->dynamicDepthBounds) {
                dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE_EXT;
                dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
            }
            dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT;
            dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_OP_EXT;
            dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
            dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
        }
    }
    if (r->depthBoundsTest) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
    if (r->customSampleLocations) dyn[ndyn++] = VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT;
    if (r->hasShadingRate) dyn[ndyn++] = VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR;
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo prci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = r->nt,
        .pColorAttachmentFormats = r->nt ? r->fmts : NULL,
        .depthAttachmentFormat = fmt_has_depth(r->depthFormat) ? r->depthFormat : VK_FORMAT_UNDEFINED,
        .stencilAttachmentFormat = fmt_has_stencil(r->depthFormat) ? r->depthFormat : VK_FORMAT_UNDEFINED,
    };
    VkRenderingAttachmentLocationInfo locInfo = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO,
        .pNext = &prci,
        .colorAttachmentCount = r->nt,
        .pColorAttachmentLocations = r->colorLocationMap,
    };
    VkPipelineCreateFlags pipeFlags = 0;
    if (r->useDescBuf) pipeFlags |= VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
    if (r->hasAttachmentShadingRate) pipeFlags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                       .pNext = r->useDynamicRendering ? (r->hasColorLocationMap ? (const void *)&locInfo : (const void *)&prci) : NULL,
                                       .flags = pipeFlags,
                                       .stageCount = nst, .pStages = st,
                                       .pVertexInputState = r->isMesh ? NULL : &vi,
                                       .pInputAssemblyState = r->isMesh ? NULL : &ia,
                                       .pTessellationState = r->isTess ? &tessState : NULL,
                                       .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = r->pl,
                                       .pDepthStencilState = r->depthFormat != VK_FORMAT_UNDEFINED ? &zs : NULL,
                                       .renderPass = r->useDynamicRendering ? VK_NULL_HANDLE : r->rp, .subpass = 0};
    const uint64_t buildStart = rn_profile_start();
    int linkedGpl = 0;
    if (nst == 2u && st[0].stage == VK_SHADER_STAGE_VERTEX_BIT && st[1].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
        linkedGpl = rn_vk_gpl_link_pipeline(vk, r, d, &st[0], &st[1], &vi, &ia, &vp, &rs, &ms,
            r->depthFormat != VK_FORMAT_UNDEFINED ? &zs : NULL, &cb, &prci);
    }
    const VkResult result = linkedGpl ? VK_SUCCESS : vk->CreateGraphicsPipelines(vk->dev, pipeline_cache_for(vk), 1, &gp, NULL, &r->pipe);
    rn_profile_end("pipeline", linkedGpl ? "vk_graphics_gpl" : "vk_graphics", buildStart, 0, result);
    if (result != VK_SUCCESS) goto fail;
    pipecache_note(vk);
    return r;
fail:
    rn_vk_render_destroy(vk, r);
    return NULL;
}

rn_vk_render *rn_vk_render_create(rn_vk *vk, const rn_vk_render_desc *d) {
    return rn_vk_render_create_internal(vk, d, 0, NULL);
}

// The Vulkan pass, clears, and resolves stay in physical order. Rewrite only
// fragment output decorations so a new draw can change the map in that pass.
static int remap_fragment_locations(uint32_t *code, size_t words, const unsigned physical[8]) {
    enum {
        OP_TYPE_POINTER = 32, OP_VARIABLE = 59, OP_DECORATE = 71, OP_MEMBER_DECORATE = 72,
        OP_DECORATION_GROUP = 73, OP_GROUP_DECORATE = 74, OP_GROUP_MEMBER_DECORATE = 75,
        STORAGE_OUTPUT = 3, DECORATION_LOCATION = 30, DECORATION_INDEX = 32,
    };
    const uint32_t outputVariable = 1u << 30, outputStruct = 1u << 31;
    if (words < 5 || code[0] != 0x07230203u || !code[3] || code[3] > (1u << 22)) return 0;
    const uint32_t bound = code[3];
    uint32_t *ids = calloc(bound, sizeof(*ids));
    if (!ids) return 0;
    int valid = 0;
    for (size_t i = 5; i < words;) {
        const unsigned op = code[i] & 0xffff, len = code[i] >> 16;
        if (!len || len > words - i) goto done;
        if (op == OP_TYPE_POINTER && len == 4 && code[i + 2] == STORAGE_OUTPUT) {
            if (code[i + 1] >= bound || code[i + 3] >= bound) goto done;
            ids[code[i + 1]] = code[i + 3];
        } else if (op == OP_VARIABLE && len >= 4 && code[i + 3] == STORAGE_OUTPUT) {
            if (code[i + 1] >= bound || code[i + 2] >= bound || !ids[code[i + 1]]) goto done;
            const uint32_t pointee = ids[code[i + 1]];
            if (pointee >= bound) goto done;
            ids[pointee] |= outputStruct;
            ids[code[i + 2]] = outputVariable;
        } else if (op == OP_DECORATION_GROUP || op == OP_GROUP_DECORATE || op == OP_GROUP_MEMBER_DECORATE) {
            // Output Locations in grouped decorations are not emitted by AIR.
            goto done;
        }
        i += len;
    }
    for (size_t i = 5; i < words;) {
        const unsigned op = code[i] & 0xffff, len = code[i] >> 16;
        if ((op == OP_DECORATE || op == OP_MEMBER_DECORATE) && len > 1) {
            const unsigned member = op == OP_MEMBER_DECORATE;
            const uint32_t target = code[i + 1];
            if (target >= bound) goto done;
            if (ids[target] & (member ? outputStruct : outputVariable)) {
                const unsigned dec = 2 + member;
                if (len <= dec) goto done;
                if (code[i + dec] == DECORATION_LOCATION) {
                    if (len != dec + 2 || code[i + dec + 1] >= 8) goto done;
                    code[i + dec + 1] = physical[code[i + dec + 1]];
                } else if (code[i + dec] == DECORATION_INDEX) {
                    if (len != dec + 2 || (code[i + dec + 1] && physical[0] != 0)) goto done;
                }
            }
        }
        i += len;
    }
    valid = 1;
done:
    free(ids);
    return valid;
}

rn_vk_render *rn_vk_render_create_mapped(rn_vk *vk, const rn_vk_render_desc *logical, const rn_vk_color_layout *layout) {
    if (!vk || !logical || !layout || (layout->mapping & ~RN_VK_COLOR_MAP_MASK) ||
        logical->ntargets > 8 || layout->count > 8) return NULL;
    vk->err[0] = 0;
    rn_vk_render_desc desc = *logical;
    desc.ntargets = layout->count;
    memcpy(desc.target_formats, layout->formats, sizeof(desc.target_formats));
    memset(desc.blend, 0, sizeof(desc.blend));
    unsigned physical[8], used = 0;
    for (unsigned i = 0; i < 8; i++) {
        const unsigned dst = (layout->mapping >> (3 * i)) & 7;
        physical[i] = dst;
        if (i >= logical->ntargets || !logical->target_formats[i]) continue;
        if ((used & (1u << dst)) || dst >= desc.ntargets || desc.target_formats[dst] != logical->target_formats[i]) {
            vk_err(vk, "logical color output %u cannot use physical attachment %u (format mismatch or duplicate destination)", i, dst);
            return NULL;
        }
        desc.blend[dst] = logical->blend[i];
        used |= 1u << dst;
    }
    // A shader can declare unused outputs. Keep their locations distinct
    // from active outputs, with writes masked off at their physical slots.
    int remap = 0;
    for (unsigned i = 0; i < 8; i++) {
        if (i >= logical->ntargets || !logical->target_formats[i]) {
            if (used & (1u << physical[i])) physical[i] = (unsigned)__builtin_ctz(~used & 0xffu);
            used |= 1u << physical[i];
        }
        remap |= physical[i] != i;
    }
    if (logical->alpha_to_coverage && physical[0] != 0) {
        vk_err(vk, "Vulkan alpha-to-coverage requires logical color output 0 at physical attachment 0");
        return NULL;
    }
    // Metal's mapping applies to fragment outputs. Framebuffer-fetch inputs
    // still address the physical attachments described by the pass.
    for (unsigned i = 0; i < logical->nfbind; i++) {
        if (logical->fbinds[i].kind != RN_VK_INPUT_ATTACHMENT) continue;
        const unsigned src = logical->fbinds[i].input_attachment_index;
        if (src >= desc.ntargets || desc.target_formats[src] != logical->target_formats[src]) {
            vk_err(vk, "physical framebuffer-fetch input %u does not match the pipeline's format", src);
            return NULL;
        }
    }
    int hasFetch = 0;
    for (unsigned i = 0; i < logical->nfbind; i++)
        if (logical->fbinds[i].kind == RN_VK_INPUT_ATTACHMENT) { hasFetch = 1; break; }
    int hasDualSrc = 0;
    for (unsigned i = 0; i < logical->ntargets; i++) {
        if (!logical->target_formats[i] || !logical->blend[i].enabled) continue;
        const rn_vk_blend *b = &logical->blend[i];
        if ((b->src_rgb >= VK_BLEND_FACTOR_SRC1_COLOR && b->src_rgb <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA) ||
            (b->dst_rgb >= VK_BLEND_FACTOR_SRC1_COLOR && b->dst_rgb <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA) ||
            (b->src_a >= VK_BLEND_FACTOR_SRC1_COLOR && b->src_a <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA) ||
            (b->dst_a >= VK_BLEND_FACTOR_SRC1_COLOR && b->dst_a <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA))
            hasDualSrc = 1;
    }
    uint32_t colorLocs[8];
    int useDynColorLocs = 0;
    if (remap && desc.ntargets && desc.fs_bytes &&
        rn_vk_use_dynamic_rendering_for(vk, hasFetch) &&
        rn_vk_supports_dynamic_rendering_local_read(vk) &&
        (!hasDualSrc || physical[0] == 0)) {
        for (unsigned i = 0; i < 8; i++) colorLocs[i] = VK_ATTACHMENT_UNUSED;
        for (unsigned i = 0; i < logical->ntargets; i++) {
            if (!logical->target_formats[i]) continue;
            colorLocs[physical[i]] = i;
        }
        useDynColorLocs = 1;
    }
    uint32_t *code = NULL;
    if (remap && desc.fs_bytes && !useDynColorLocs) {
        if (desc.fs_bytes % sizeof(*code) || !desc.fs || !(code = malloc(desc.fs_bytes))) return NULL;
        memcpy(code, desc.fs, desc.fs_bytes);
        if (!remap_fragment_locations(code, desc.fs_bytes / sizeof(*code), physical)) {
            vk_err(vk, "fragment module has unsupported color-output decorations for attachment mapping");
            free(code);
            return NULL;
        }
        desc.fs = code;
    }
    if (layout->depth_stencil_format) {
        if (!desc.depth_stencil_format) {
            desc.depth_stencil_format = layout->depth_stencil_format;
            desc.ignore_depth = 1;
            desc.depth = (rn_vk_depth_state){.depth_compare = 7};
        } else if (desc.depth_stencil_format != layout->depth_stencil_format) {
            vk_err(vk, "pipeline depth format %d does not match pass depth format %d",
                   desc.depth_stencil_format, layout->depth_stencil_format);
            free(code);
            return NULL;
        }
    }
    rn_vk_render *pipeline = rn_vk_render_create_internal(vk, &desc, useDynColorLocs, useDynColorLocs ? colorLocs : NULL);
    free(code);
    return pipeline;
}

void rn_vk_render_destroy(rn_vk *vk, rn_vk_render *r) {
    if (!r || vk->quarantined) return;
    if (r->rp) fb_cache_invalidate_rp(vk, r->rp);
    for (unsigned ci = 0; ci < r->rpVariantCount; ci++) if (r->rpVariants[ci].pass) fb_cache_invalidate_rp(vk, r->rpVariants[ci].pass);
    if (r->pipe) vk->DestroyPipeline(vk->dev, r->pipe, NULL);
    for (unsigned ci = 0; ci < r->rpVariantCount; ci++) if (r->rpVariants[ci].pass) vk->DestroyRenderPass(vk->dev, r->rpVariants[ci].pass, NULL);
    free(r->rpVariants);
    if (r->rp) vk->DestroyRenderPass(vk->dev, r->rp, NULL);
    if (r->pl) vk->DestroyPipelineLayout(vk->dev, r->pl, NULL);
    for (int s = 0; s < 2; s++) {
        for (unsigned i = 0; i < r->n[s]; i++) if (r->statics[s][i]) vk->DestroySampler(vk->dev, r->statics[s][i], NULL);
        if (r->dsl[s]) vk->DestroyDescriptorSetLayout(vk->dev, r->dsl[s], NULL);
    }
    if (r->dsl_empty) vk->DestroyDescriptorSetLayout(vk->dev, r->dsl_empty, NULL);
    if (r->dsl_in) vk->DestroyDescriptorSetLayout(vk->dev, r->dsl_in, NULL);
    if (r->vs) vk->DestroyShaderModule(vk->dev, r->vs, NULL);
    if (r->fs) vk->DestroyShaderModule(vk->dev, r->fs, NULL);
    if (r->tcs) vk->DestroyShaderModule(vk->dev, r->tcs, NULL);
    if (r->tes) vk->DestroyShaderModule(vk->dev, r->tes, NULL);
    if (r->ts) vk->DestroyShaderModule(vk->dev, r->ts, NULL);
    if (r->ms) vk->DestroyShaderModule(vk->dev, r->ms, NULL);
    free(r);
}

typedef struct {
    rn_vk_image *image;
    uint8_t skip;
    uint8_t discard;
} rn_batch_readback;

#define RN_VK_COMPUTE_DESC_CACHE_SIZE 64
#define RN_VK_TRANSFER_WRITTEN_MAX 128
#define RN_VK_PENDING_MIPS_MAX 64

typedef struct {
    const rn_vk_compute *pipe;
    VkDescriptorSet set;
    uint64_t hash;
    unsigned argCount;
    rn_vk_arg args[RN_VK_MAX_BINDINGS];
} rn_compute_desc_entry;

struct rn_vk_render_batch {
#ifdef RN_VK_CARET_TRACE
    unsigned caretId;
#endif
    rn_vk *vk;
    VkCommandBuffer cb;
    VkCommandPool pool;
    VkFence fence;
    uint64_t serial;
    unsigned slot; // 1-based for an asynchronous batch
    uint8_t cbCached;
    uint8_t dirtyCompute;
    uint8_t dirtyGfx;
    uint8_t dirtyTransfer;
    uint8_t dirtyGfxStorage;
    uint8_t dirtyGfxDepth;
    uint8_t dirtyGfxColorAll;
    uint8_t dirtyGfxColorCount;
    const rn_vk_image *dirtyGfxColorRoots[32];
    unsigned count;
    unsigned opCount; // non-pass GPU operations (blits, mipmaps, compute) in this batch
    int indirect;     // a terminal indirect dispatch that owns vk->indirect through retirement
    const rn_vk_compute *lastComputeC;
    VkPipeline lastComputePipe;
    int lastComputePushValid;
    VkPipelineLayout lastComputePushPl;
    uint32_t lastComputePushLen;
    uint8_t lastComputePushData[128];
    unsigned lastComputeArgCount;
    rn_vk_arg lastComputeArgs[RN_VK_MAX_BINDINGS];
    rn_buffer_inits inits;
    void *managedUploads;
    void (*restoreManaged)(void *);
    void (*releaseManaged)(void *);
    rn_descriptor_pool computePoolInline[2];
    rn_descriptor_pool *computePools;
    unsigned computePoolCount, computePoolCap;
    uint32_t computePoolRemSets;
    uint32_t computePoolRem[RN_VK_DESC_TYPE_COUNT];
    rn_compute_desc_entry *computeDescCache;
    VkPipelineLayout lastBoundComputePL;
    VkPipeline lastBoundComputePipe;
    VkDescriptorSet lastBoundComputeSet;
    uint8_t lastBoundComputeDynCount;
    uint32_t lastBoundComputeDynOffs[RN_VK_MAX_BINDINGS];
    uint8_t inComputeStream;
    uint8_t computeNeedsHostFlush;
    uint8_t computeNeedsBarrier;
    rn_vk_buffer *activeAtomicBufs[RN_VK_MAX_BINDINGS];
    uint64_t activeAtomicOff[RN_VK_MAX_BINDINGS];
    uint64_t activeAtomicEnd[RN_VK_MAX_BINDINGS];
    unsigned activeAtomicCount;
    uint8_t inTransferStream;
    uint8_t transferNeedsFlush;
    uint8_t transferWrittenOverflow;
    unsigned transferWrittenCount;
    const void *transferWritten[RN_VK_TRANSFER_WRITTEN_MAX];
    uint8_t transferReadOverflow;
    unsigned transferReadCount;
    const void *transferRead[RN_VK_TRANSFER_WRITTEN_MAX];
    rn_vk_image *pendingMipImages[RN_VK_PENDING_MIPS_MAX];
    rn_vk_image *pendingMipRoots[RN_VK_PENDING_MIPS_MAX];
    unsigned pendingMipCount;
    VkDeviceSize dbCursor;
    rn_vk_descbuf_chunk *dbOverflow;
    struct {
        VkFramebuffer framebuffer;
        VkRenderPass resolvePass;
        VkFramebuffer resolveFramebuffer;
        VkQueryPool occPool;
        VkQueryPool timestampPool;
        rn_descriptor_pool descriptors;
    } passes[RN_VK_RENDER_BATCH_LIMIT];
    rn_image_state *changed;
    size_t changedCount, changedCapacity;
    rn_batch_readback *readback;
    size_t readbackCount, readbackCapacity;
    int deferAllReadbacks;
    uint64_t recordStart;
    int gpuSample;
    rn_vk_image *hostSync;
    rn_vk_image *hostUploadInline[8];
    rn_vk_image **hostUploads;
    size_t hostUploadCount;
    rn_vk_buffer *arenaInline[4];
    rn_vk_buffer **arenas;
    unsigned arenaCount, arenaCap;
    rn_vk_buffer *curArena;
    uint64_t curArenaPos;
    rn_vk_buffer *extraUploadInline[4];
    rn_vk_buffer **extraUploads;
    unsigned extraUploadCount, extraUploadCap;
    unsigned exportPitchUsed;
};

static void batch_pool_clear(rn_vk *vk) {
    for (unsigned i = 0; i < vk->batchPoolCount; i++) {
        rn_vk_render_batch *pb = vk->batchPool[i];
        if (pb) {
            free(pb->changed);
            free(pb->readback);
            free(pb);
        }
        vk->batchPool[i] = NULL;
    }
    vk->batchPoolCount = 0;
}

static rn_vk_render_batch *batch_alloc(rn_vk *vk) {
    rn_vk_render_batch *batch = NULL;
    pthread_mutex_lock(&vk->renderPoolLock);
    if (vk->batchPoolCount) batch = vk->batchPool[--vk->batchPoolCount];
    pthread_mutex_unlock(&vk->renderPoolLock);
    if (!batch) return calloc(1, sizeof(*batch));
    rn_image_state *savedChanged = batch->changed;
    const size_t savedChangedCap = batch->changedCapacity;
    rn_batch_readback *savedReadback = batch->readback;
    const size_t savedReadbackCap = batch->readbackCapacity;
    // Zero header fields before passes[] and tail fields after passes[]; passes[] entries are zeroed on retire.
    memset(batch, 0, offsetof(rn_vk_render_batch, passes));
    memset(&batch->changed, 0, sizeof(*batch) - offsetof(rn_vk_render_batch, changed));
    batch->changed = savedChanged;
    batch->changedCapacity = savedChangedCap;
    batch->readback = savedReadback;
    batch->readbackCapacity = savedReadbackCap;
    return batch;
}

static void batch_free_or_pool(rn_vk *vk, rn_vk_render_batch *batch, int keep) {
    if (keep) {
        int pooled = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        if (vk->batchPoolCount < RN_VK_BATCH_POOL_COUNT) {
            vk->batchPool[vk->batchPoolCount++] = batch;
            pooled = 1;
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        if (pooled) return;
    }
    free(batch->changed);
    free(batch->readback);
    free(batch);
}

static inline int batch_realize_surface(rn_vk_render_batch *batch, rn_vk_image *root) {
    if (!root->lazySurface || root->view) return 1;
    rn_vk *vk = batch->vk;
    if (batch->slot) lock_submit(vk);
    const int ok = realize_surface(vk, root);
    if (batch->slot) unlock_submit(vk);
    return ok;
}

static rn_vk_render_batch *render_batch_begin(rn_vk *vk, int asynchronous) {
    rn_vk_render_batch *batch = batch_alloc(vk);
    if (!batch) return NULL;
    batch->vk = vk;
    lock_record(vk);
    int holdSubmit = 0;
    if (asynchronous) {
        // Async frame slots and cached command buffers are protected by the short-held
        // renderPoolLock rather than submitLock so recording never stalls behind an in-flight
        // QueueSubmit or concurrent batch retirement.
        if (atomic_load_explicit(&vk->deviceFailed, memory_order_acquire)) goto fail;
        unsigned i = 0;
        pthread_mutex_lock(&vk->renderPoolLock);
        while (i < RN_VK_FRAME_SLOTS && (vk->frameSlots & (1u << i))) i++;
        if (i < RN_VK_FRAME_SLOTS) {
            vk->frameSlots |= 1u << i;
            batch->pool = vk->framePools[i];
            if (vk->frameCbs[i] && vk->ResetCommandBuffer) {
                batch->cb = vk->frameCbs[i];
                vk->frameCbs[i] = VK_NULL_HANDLE;
                batch->cbCached = 1;
            }
        }
        pthread_mutex_unlock(&vk->renderPoolLock);
        if (i == RN_VK_FRAME_SLOTS) goto fail;
        batch->slot = i + 1;
        if (!batch->pool) {
            VkCommandPoolCreateInfo create = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk->family};
            if (vk->CreateCommandPool(vk->dev, &create, NULL, &batch->pool) != VK_SUCCESS) {
                pthread_mutex_lock(&vk->renderPoolLock);
                vk->frameSlots &= ~(1u << i);
                pthread_mutex_unlock(&vk->renderPoolLock);
                batch->slot = 0;
                goto fail;
            }
            pthread_mutex_lock(&vk->renderPoolLock);
            vk->framePools[i] = batch->pool;
            pthread_mutex_unlock(&vk->renderPoolLock);
        }
    } else {
        lock_submit(vk);
        holdSubmit = 1;
        if (atomic_load_explicit(&vk->deviceFailed, memory_order_acquire)) goto fail;
        batch->pool = vk->pool;
        if (vk->syncCb && vk->ResetCommandBuffer) {
            batch->cb = vk->syncCb;
            vk->syncCb = VK_NULL_HANDLE;
            batch->cbCached = 1;
        }
    }
    vk->asyncRecording = asynchronous;
    vk->sampledBytes = 0;
    batch->recordStart = rn_profile_start();
    if (batch->cb) {
        if (vk->ResetCommandBuffer(batch->cb, 0) != VK_SUCCESS) {
            vk->FreeCommandBuffers(vk->dev, batch->pool, 1, &batch->cb);
            batch->cb = VK_NULL_HANDLE;
            batch->cbCached = 0;
        }
    }
    if (!batch->cb) {
        VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = batch->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (vk->AllocateCommandBuffers(vk->dev, &allocate, &batch->cb) == VK_SUCCESS)
            batch->cbCached = (vk->ResetCommandBuffer != NULL);
        else
            batch->cb = VK_NULL_HANDLE;
    }
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (batch->cb) {
        if (vk->BeginCommandBuffer(batch->cb, &begin) == VK_SUCCESS) {
            if (!asynchronous) atomic_store_explicit(&vk->lastBatchGpuNs, 0ull, memory_order_release);
            batch->gpuSample = !asynchronous && vk->readbackQueries && (batch->recordStart || vk->forceBatchTimestamps) &&
                __atomic_load_n(&vk->submitted, __ATOMIC_ACQUIRE) == __atomic_load_n(&vk->completed, __ATOMIC_ACQUIRE);
            if (batch->gpuSample) {
                vk->CmdResetQueryPool(batch->cb, vk->readbackQueries, 2, 2);
                vk->CmdWriteTimestamp(batch->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk->readbackQueries, 2);
            }
            return batch;
        }
        vk->FreeCommandBuffers(vk->dev, batch->pool, 1, &batch->cb);
        batch->cb = VK_NULL_HANDLE;
    }
    if (batch->slot) {
        pthread_mutex_lock(&vk->renderPoolLock);
        vk->frameSlots &= ~(1u << (batch->slot - 1));
        pthread_mutex_unlock(&vk->renderPoolLock);
    }
fail:
    vk->asyncRecording = 0;
    const int keep = !__atomic_load_n(&vk->closing, __ATOMIC_ACQUIRE) &&
        !atomic_load_explicit(&vk->deviceFailed, memory_order_acquire);
    if (holdSubmit) unlock_submit(vk);
    unlock_record(vk);
    batch_free_or_pool(vk, batch, keep);
    return NULL;
}

rn_vk_render_batch *rn_vk_render_batch_begin(rn_vk *vk) { return render_batch_begin(vk, 0); }
rn_vk_render_batch *rn_vk_render_batch_begin_async(rn_vk *vk) { return render_batch_begin(vk, 1); }

int rn_vk_render_batch_track_managed(rn_vk_render_batch *batch, void *snapshot,
                                     void (*restore)(void *), void (*release)(void *)) {
    if (!batch || batch->managedUploads || !snapshot || !restore || !release) return 0;
    batch->managedUploads = snapshot;
    batch->restoreManaged = restore;
    batch->releaseManaged = release;
    return 1;
}

static void batch_flush_atomic_mirrors(rn_vk_render_batch *batch) {
    if (!batch || !batch->activeAtomicCount) return;
    rn_vk *vk = batch->vk;
    rn_cmd_mem_barrier2(vk, batch->cb,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, 0);
    for (unsigned i = 0; i < batch->activeAtomicCount; i++) {
        rn_vk_buffer *original = batch->activeAtomicBufs[i];
        const uint64_t off = batch->activeAtomicOff[i];
        const uint64_t len = batch->activeAtomicEnd[i] > off ? (batch->activeAtomicEnd[i] - off) : 0u;
        if (!original || !original->atomicMirror || !len) continue;
        const VkBufferCopy copy = {.srcOffset = off, .dstOffset = off, .size = len};
        vk->CmdCopyBuffer(batch->cb, original->atomicMirror->buf, original->buf, 1, &copy);
    }
    rn_cmd_mem_barrier2(vk, batch->cb,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT, 0);
    batch->activeAtomicCount = 0;
    batch->dirtyTransfer = 1;
    batch->dirtyCompute = 0;
}

static void batch_flush_compute_stream(rn_vk_render_batch *batch) {
    if (!batch) return;
    batch_flush_atomic_mirrors(batch);
    batch->inComputeStream = 0;
    batch->computeNeedsHostFlush = 0;
    batch->computeNeedsBarrier = 0;
    batch->lastComputeC = NULL;
    batch->lastComputePipe = VK_NULL_HANDLE;
    batch->lastComputePushValid = 0;
    batch->lastBoundComputePL = VK_NULL_HANDLE;
    batch->lastBoundComputePipe = VK_NULL_HANDLE;
    batch->lastBoundComputeSet = VK_NULL_HANDLE;
    batch->lastBoundComputeDynCount = 0;
}

static int batch_has_pending_mip(const rn_vk_render_batch *batch, const void *obj) {
    if (!batch || !obj) return 0;
    for (unsigned i = 0; i < batch->pendingMipCount; i++)
        if (batch->pendingMipRoots[i] == obj) return 1;
    return 0;
}

static void batch_flush_pending_mipmaps(rn_vk_render_batch *batch) {
    if (!batch || !batch->pendingMipCount) return;
    rn_vk *vk = batch->vk;
    VkCommandBuffer cb = batch->cb;
    const unsigned n = batch->pendingMipCount;
    if (!batch->inTransferStream) {
        const VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, NULL, 0, NULL);
        batch->inTransferStream = 1;
    } else {
        const VkMemoryBarrier t2t = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &t2t, 0, NULL, 0, NULL);
    }
    uint32_t maxSteps = 0;
    for (unsigned i = 0; i < n; i++) {
        const uint32_t steps = batch->pendingMipImages[i]->levels > 1u ? batch->pendingMipImages[i]->levels - 1u : 0u;
        if (steps > maxSteps) maxSteps = steps;
    }
    for (uint32_t step = 0; step < maxSteps; step++) {
        if (step > 0) {
            const VkMemoryBarrier mipBarrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mipBarrier, 0, NULL, 0, NULL);
        }
        for (unsigned i = 0; i < n; i++) {
            rn_vk_image *image = batch->pendingMipImages[i];
            if (step + 1u >= image->levels) continue;
            rn_vk_image *root = batch->pendingMipRoots[i];
            if (step == 0) image_transition(vk, cb, root, VK_IMAGE_LAYOUT_GENERAL, 0);
            const uint32_t level = image->level + step;
            const VkExtent3D src = mip_extent(root, level), dst = mip_extent(root, level + 1u);
            VkImageBlit mip = {
                .srcSubresource = {image->aspect, level, image->layer, image->layers},
                .srcOffsets = {{0, 0, 0}, {(int32_t)src.width, (int32_t)src.height, (int32_t)src.depth}},
                .dstSubresource = {image->aspect, level + 1u, image->layer, image->layers},
                .dstOffsets = {{0, 0, 0}, {(int32_t)dst.width, (int32_t)dst.height, (int32_t)dst.depth}}
            };
            vk->CmdBlitImage(cb, root->img, VK_IMAGE_LAYOUT_GENERAL, root->img, VK_IMAGE_LAYOUT_GENERAL, 1, &mip, VK_FILTER_LINEAR);
        }
    }
    batch->pendingMipCount = 0;
    batch->transferWrittenCount = 0;
    batch->transferWrittenOverflow = 1;
    batch->transferReadCount = 0;
    batch->transferReadOverflow = 1;
    batch->transferNeedsFlush = 1;
}

static void batch_flush_transfer_stream(rn_vk_render_batch *batch) {
    if (!batch) return;
    if (batch->pendingMipCount) batch_flush_pending_mipmaps(batch);
    if (batch->transferNeedsFlush) {
        // On Navi 33, RELEASE_MEM at submission end guarantees host visibility;
        // keep intra-batch transfer barriers GPU-only so the 32 MB Infinity Cache stays hot.
        const VkMemoryBarrier after = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = batch->vk->isNavi33 ? kRnVkGpuDstAccessMask
                : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT)};
        batch->vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
            batch->vk->isNavi33 ? kRnVkGpuAllStageMask : (VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT),
            0, 1, &after, 0, NULL, 0, NULL);
        batch->transferNeedsFlush = 0;
        batch->dirtyTransfer = 0;
        batch->dirtyCompute = 0;
        batch->dirtyGfx = 0;
        batch->dirtyGfxStorage = batch->dirtyGfxDepth = batch->dirtyGfxColorAll = batch->dirtyGfxColorCount = 0;
    }
    batch->inTransferStream = 0;
    batch->transferWrittenCount = 0;
    batch->transferWrittenOverflow = 0;
    batch->transferReadCount = 0;
    batch->transferReadOverflow = 0;
}

static void batch_begin_transfer_op(rn_vk_render_batch *batch, const void *src, const void *dst) {
    batch_flush_compute_stream(batch);
    if (batch->pendingMipCount && (batch_has_pending_mip(batch, src) || batch_has_pending_mip(batch, dst)))
        batch_flush_pending_mipmaps(batch);
    rn_vk *vk = batch->vk;
    if (!batch->inTransferStream) {
        VkPipelineStageFlags2 srcStage2 = VK_PIPELINE_STAGE_2_HOST_BIT;
        VkAccessFlags2 srcAccess2 = VK_ACCESS_2_HOST_WRITE_BIT;
        if (batch->dirtyCompute) {
            srcStage2 |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            srcAccess2 |= VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        }
        if (batch->dirtyGfx) {
            srcStage2 |= VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
            srcAccess2 |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        }
        if (batch->dirtyTransfer || batch->transferWrittenOverflow) {
            srcStage2 |= VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            srcAccess2 |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
        }
        rn_cmd_mem_barrier2(vk, batch->cb, srcStage2, srcAccess2,
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, 0);
        batch->inTransferStream = 1;
        batch->transferWrittenCount = 0;
        batch->transferWrittenOverflow = 0;
        batch->transferReadCount = 0;
        batch->transferReadOverflow = 0;
        batch->dirtyCompute = batch->dirtyGfx = batch->dirtyTransfer = 0;
        batch->dirtyGfxStorage = batch->dirtyGfxDepth = batch->dirtyGfxColorAll = batch->dirtyGfxColorCount = 0;
    } else {
        int hazard = batch->transferWrittenOverflow || (dst && batch->transferReadOverflow);
        if (!hazard) {
            for (unsigned i = 0; i < batch->transferWrittenCount; i++) {
                if ((src && batch->transferWritten[i] == src) || (dst && batch->transferWritten[i] == dst)) {
                    hazard = 1;
                    break;
                }
            }
        }
        if (!hazard && dst) {
            for (unsigned i = 0; i < batch->transferReadCount; i++) {
                if (batch->transferRead[i] == dst) {
                    hazard = 1;
                    break;
                }
            }
        }
        if (hazard) {
            rn_cmd_mem_barrier2(vk, batch->cb,
                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, 0);
            batch->transferWrittenCount = 0;
            batch->transferWrittenOverflow = 0;
            batch->transferReadCount = 0;
            batch->transferReadOverflow = 0;
        }
    }
    if (src) {
        int seen = 0;
        for (unsigned i = 0; i < batch->transferReadCount; i++) {
            if (batch->transferRead[i] == src) { seen = 1; break; }
        }
        if (!seen) {
            if (batch->transferReadCount < RN_VK_TRANSFER_WRITTEN_MAX)
                batch->transferRead[batch->transferReadCount++] = src;
            else
                batch->transferReadOverflow = 1;
        }
    }
    if (dst) {
        int seen = 0;
        for (unsigned i = 0; i < batch->transferWrittenCount; i++) {
            if (batch->transferWritten[i] == dst) { seen = 1; break; }
        }
        if (!seen) {
            if (batch->transferWrittenCount < RN_VK_TRANSFER_WRITTEN_MAX)
                batch->transferWritten[batch->transferWrittenCount++] = dst;
            else
                batch->transferWrittenOverflow = 1;
        }
    }
    batch->transferNeedsFlush = 1;
}

static int submit_render_batch(rn_vk_render_batch *batch) {
    rn_vk *vk = batch->vk;
    batch_flush_compute_stream(batch);
    batch_flush_transfer_stream(batch);
    if (!batch->count && !batch->opCount && !batch->hostUploadCount) {
        if (batch->slot) lock_submit(vk);
        return 0;
    }
    if (batch->readbackCount && !batch->deferAllReadbacks) {
        unsigned needReadback = 0;
        for (size_t i = 0; i < batch->readbackCount; i++) {
            rn_vk_image *r = batch->readback[i].image;
            if (!batch->readback[i].skip && !batch->readback[i].discard && r->stage && !r->deferReadback) needReadback++;
        }
        if (needReadback) {
            VkMemoryBarrier toTransfer = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
            vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 1, &toTransfer, 0, NULL, 0, NULL);
            for (size_t i = 0; i < batch->readbackCount; i++) {
                rn_vk_image *r = batch->readback[i].image;
                if (batch->readback[i].skip || batch->readback[i].discard || !r->stage || r->deferReadback) continue;
                transfer_image(vk, batch->cb, r, 0);
            }
            VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
            vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                0, 1, &hb, 0, NULL, 0, NULL);
        }
    }
    if (batch->gpuSample)
        vk->CmdWriteTimestamp(batch->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk->readbackQueries, 3);
    VkResult ended = vk->EndCommandBuffer(batch->cb);
    const char *path = batch->slot ? "render_async" : "render";
    rn_profile_end("record", path, batch->recordStart, 0, ended);
    if (ended == VK_SUCCESS) batch->fence = fence_acquire(vk);
    if (batch->slot) lock_submit(vk);
    if (ended != VK_SUCCESS || !batch->fence || vk->deviceFailed)
        return 2;
    return submit_command(vk, path, batch->cb, batch->fence, &batch->serial) == VK_SUCCESS ? 0 : 2;
}

static int retire_render_batch_observed(rn_vk_render_batch *batch, int executed, int rc, int unlockRecord, int holdSubmit,
                                        const rn_vk_retire_observer *observer) {
    rn_vk *vk = batch->vk;
    uint64_t retire = rn_profile_start();
    if (!executed) undo_buffer_inits(vk, &batch->inits, 0);
    if (batch->indirect) {
        rn_indirect_dispatch *id = &vk->indirect;
        // The usual batch fence makes this diagnostic flag visible. The CPU
        // never inspects the indirect command or its grid data.
        if (executed && !rc && ((const uint32_t *)id->scratch->map)[3]) {
            vk_err(vk, "indirect threadgroup counts exceed the device or the 32-bit grid limit");
            rc = 5;
        }
    }
    if (executed) {
        for (size_t i = 0; i < batch->readbackCount; i++) {
            rn_vk_image *root = batch->readback[i].image;
            if (root->mirrorValid) root->mirrorValid = 0;
            if (root->gpuSeedValid) root->gpuSeedValid = 0;
            if (root->hostImported) root->hostImported = 0;
            if (root->hostDigestValid) root->hostDigestValid = 0;
            if (batch->readback[i].skip || batch->readback[i].discard ||
                batch->deferAllReadbacks || root->deferReadback) {
                if (root->stage) root->hostStale = 1;
            } else if (root->stage) {
                root->hostStale = 0;
                atomic_store_explicit(&root->stageNeedsZero, 0, memory_order_release);
            }
        }
        if (batch->hostSync) {
            batch->hostSync->hostStale = 0;
            atomic_store_explicit(&batch->hostSync->stageNeedsZero, 0, memory_order_release);
        }
        for (size_t i = 0; i < batch->hostUploadCount; i++) {
            rn_vk_image *root = batch->hostUploads[i];
            root->initialized = 1;
            clear_image_upload(root);
            root->mirrorValid = 0;
            root->hostStale = root->stage != NULL;
        }
    } else {
        for (size_t i = batch->changedCount; i > 0; i--) restore_image_state(&batch->changed[i - 1]);
        if (batch->managedUploads) batch->restoreManaged(batch->managedUploads);
    }
    VkFence fence = batch->fence;
    batch->fence = VK_NULL_HANDLE;
    const int devFailed = atomic_load_explicit(&vk->deviceFailed, memory_order_acquire);
    const int devClosing = __atomic_load_n(&vk->closing, __ATOMIC_ACQUIRE);
    const int devQuarantined = atomic_load_explicit(&vk->quarantined, memory_order_acquire);
    const int reuseFence = executed && rc != RN_VK_UNCONFIRMED && !devFailed;
    const int keep = rc == 0 && !devClosing && !devFailed && !devQuarantined;
    const char *path = batch->slot ? "render_async" : "render";
    if (batch->slot) {
        const int stashCb = batch->cbCached && vk->ResetCommandBuffer && rc != RN_VK_UNCONFIRMED && !devFailed && !devClosing;
        // FreeCommandBuffers touches the slot's exclusive command pool, so run it before releasing frameSlots.
        if (!stashCb && batch->cb) {
            vk->FreeCommandBuffers(vk->dev, batch->pool, 1, &batch->cb);
            batch->cb = VK_NULL_HANDLE;
        }
        pthread_mutex_lock(&vk->renderPoolLock);
        if (stashCb && batch->cb && !vk->frameCbs[batch->slot - 1])
            vk->frameCbs[batch->slot - 1] = batch->cb;
        vk->frameSlots &= ~(1u << (batch->slot - 1));
        pthread_mutex_unlock(&vk->renderPoolLock);
    } else {
        if (batch->cbCached && vk->ResetCommandBuffer && rc != RN_VK_UNCONFIRMED && !devFailed && !devClosing && !vk->syncCb)
            vk->syncCb = batch->cb;
        else if (batch->cb)
            vk->FreeCommandBuffers(vk->dev, batch->pool, 1, &batch->cb);
    }
    if (holdSubmit) unlock_submit(vk);
    if (unlockRecord) unlock_record(vk);
    if (observer && observer->visible && executed && keep && !holdSubmit && !unlockRecord)
        observer->visible(observer->context);
    if (!holdSubmit && !unlockRecord) drain_retired(vk);
    // Vulkan object teardown and pool recycling run outside recordLock and submitLock so queue submissions
    // on the recording thread never stall waiting on ResetFences / ResetDescriptorPool.
    if (fence) fence_release(vk, fence, reuseFence);
    if (batch->managedUploads) batch->releaseManaged(batch->managedUploads);
    free(batch->inits.grown);
    for (unsigned i = 0; i < batch->count; i++) {
        if (batch->passes[i].framebuffer) vk->DestroyFramebuffer(vk->dev, batch->passes[i].framebuffer, NULL);
        if (batch->passes[i].resolveFramebuffer) vk->DestroyFramebuffer(vk->dev, batch->passes[i].resolveFramebuffer, NULL);
        if (batch->passes[i].resolvePass) vk->DestroyRenderPass(vk->dev, batch->passes[i].resolvePass, NULL);
        if (batch->passes[i].occPool && vk->DestroyQueryPool) vk->DestroyQueryPool(vk->dev, batch->passes[i].occPool, NULL);
        if (batch->passes[i].timestampPool) vk->DestroyQueryPool(vk->dev, batch->passes[i].timestampPool, NULL);
        render_pool_release(vk, i, &batch->passes[i].descriptors, rc == 0);
    }
    if (batch->computePoolCount) {
        rn_descriptor_pool *cpools = batch->computePools ? batch->computePools : batch->computePoolInline;
        for (unsigned i = 0; i < batch->computePoolCount; i++)
            compute_batch_pool_release(vk, &cpools[i], rc == 0);
    }
    if (batch->computePools && batch->computePools != batch->computePoolInline) free(batch->computePools);
    free(batch->computeDescCache);
    if (batch->dbOverflow) {
        rn_vk_descbuf_free_list(vk, batch->dbOverflow);
        batch->dbOverflow = NULL;
    }
    if (batch->count) memset(batch->passes, 0, batch->count * sizeof(batch->passes[0]));
    if (batch->arenaCount) {
        rn_vk_buffer **arenas = batch->arenas ? batch->arenas : batch->arenaInline;
        for (unsigned i = 0; i < batch->arenaCount; i++) {
            rn_vk_buffer *ab = arenas[i];
            if (!ab) continue;
            int pooled = 0;
            if (keep) {
                pthread_mutex_lock(&vk->renderPoolLock);
                if (vk->uploadArenaPoolCount < RN_VK_UPLOAD_ARENA_POOL) {
                    vk->uploadArenaPool[vk->uploadArenaPoolCount++] = ab;
                    pooled = 1;
                }
                pthread_mutex_unlock(&vk->renderPoolLock);
            }
            if (!pooled) rn_vk_buffer_destroy(vk, ab);
        }
    }
    if (batch->extraUploadCount) {
        rn_vk_buffer **extras = batch->extraUploads ? batch->extraUploads : batch->extraUploadInline;
        for (unsigned i = 0; i < batch->extraUploadCount; i++) {
            if (!extras[i]) continue;
            if (rc == 0) rn_vk_upload_release(vk, extras[i]);
            else rn_vk_buffer_destroy(vk, extras[i]);
        }
    }
    if (batch->arenas && batch->arenas != batch->arenaInline) free(batch->arenas);
    if (batch->extraUploads && batch->extraUploads != batch->extraUploadInline) free(batch->extraUploads);
    if (batch->hostUploads && batch->hostUploads != batch->hostUploadInline) free(batch->hostUploads);
    batch_free_or_pool(vk, batch, keep);
    rn_profile_end("retire", path, retire, 0, rc);
    return rc;
}

static int retire_render_batch(rn_vk_render_batch *batch, int executed, int rc, int unlockRecord, int holdSubmit) {
    return retire_render_batch_observed(batch, executed, rc, unlockRecord, holdSubmit, NULL);
}

int rn_vk_render_batch_finish(rn_vk_render_batch *batch) {
    return rn_vk_render_batch_finish_timed(batch, NULL);
}

int rn_vk_render_batch_finish_timed(rn_vk_render_batch *batch, rn_vk_batch_timing *timing) {
    rn_vk *vk = batch->vk;
    const uint64_t begin = timing ? rn_profile_now() : 0;
    int rc = submit_render_batch(batch), executed = 0;
    if (timing) timing->submit_ns += rn_profile_now() - begin;
    vk->asyncRecording = 0;
    if (!rc && batch->serial)
        rc = wait_command_timed(vk, "render", batch->fence, batch->serial, &executed, timing);
    if (executed && batch->gpuSample)
        profile_gpu_time(vk, "render_gpu_sample", "render", 2, 0);
    if (rc == RN_VK_UNCONFIRMED) {
        unlock_submit(vk);
        unlock_record(vk);
        return rc;
    }
    return retire_render_batch(batch, executed, rc, 1, 1);
}

void rn_vk_render_batch_abort(rn_vk_render_batch *batch) {
    const int holdSubmit = !batch->slot;
    batch->vk->asyncRecording = 0;
    retire_render_batch(batch, 0, 2, 1, holdSubmit);
}

int rn_vk_render_batch_submit(rn_vk_render_batch *batch) {
    rn_vk *vk = batch->vk;
    if (batch->indirect) {
        const int holdSubmit = !batch->slot;
        vk->asyncRecording = 0;
        return retire_render_batch(batch, 0, 2, 1, holdSubmit);
    }
    int rc = submit_render_batch(batch);
    vk->asyncRecording = 0;
    if (rc) return retire_render_batch(batch, 0, rc, 1, 1);
    unlock_submit(vk);
    unlock_record(vk);
    return 0;
}

int rn_vk_render_batch_retire(rn_vk_render_batch *batch) {
    return rn_vk_render_batch_retire_observed(batch, NULL);
}

static int retire_batch_timed(rn_vk_render_batch *batch, const rn_vk_retire_observer *observer, rn_vk_batch_timing *timing) {
    rn_vk *vk = batch->vk;
    uint64_t start = rn_profile_start();
    VkResult waited = batch->serial ?
        wait_batch_fence(vk, batch->fence, timing) : VK_SUCCESS;
    uint64_t elapsed = start ? rn_profile_now() - start : 0;
    if (!batch->serial) return retire_render_batch(batch, 0, 0, 0, 0);
    if (waited == VK_SUCCESS) {
        // Success fast path avoids submitLock completely so retirement never stalls behind
        // an in-flight QueueSubmit on the recording thread.
        const uint64_t comp = advance_completed_serial(vk, batch->serial);
        if (start) {
            const uint64_t sub = __atomic_load_n(&vk->submitted, __ATOMIC_ACQUIRE);
            rn_profile_emit("fence_wait", "render_async", elapsed, 0, waited, sub >= comp ? sub - comp : 0);
        }
        if (elapsed) __atomic_fetch_add(&rn_vk_fence_ticks, elapsed, __ATOMIC_RELAXED);
        return retire_render_batch_observed(batch, 1, 0, 0, 0, observer);
    }
    lock_submit(vk);
    int executed;
    int rc = resolve_fence_wait(vk, "render_async", batch->fence, batch->serial, waited, start, elapsed, &executed);
    if (rc == RN_VK_UNCONFIRMED) {
        unlock_submit(vk);
        return rc;
    }
    return retire_render_batch(batch, executed, rc, 0, 1);
}

int rn_vk_render_batch_retire_observed(rn_vk_render_batch *batch, const rn_vk_retire_observer *observer) {
    return retire_batch_timed(batch, observer, NULL);
}

int rn_vk_render_batch_retire_timed(rn_vk_render_batch *batch, rn_vk_batch_timing *timing) {
    return retire_batch_timed(batch, NULL, timing);
}

static int batch_record_image_state(rn_vk_render_batch *batch, rn_vk_image *image) {
    size_t j = 0;
    while (j < batch->changedCount && batch->changed[j].image != image) j++;
    if (j < batch->changedCount) return 1;
    if (batch->changedCount == batch->changedCapacity) {
        const size_t capacity = batch->changedCapacity ? 2 * batch->changedCapacity : 16;
        rn_image_state *states = realloc(batch->changed, capacity * sizeof(*states));
        if (!states) return 0;
        batch->changed = states;
        batch->changedCapacity = capacity;
    }
    batch->changed[batch->changedCount++] = save_image_state(image);
    return 1;
}

static void batch_image_transition(rn_vk_render_batch *batch, rn_vk_image *im, VkImageLayout newLayout, int discardOld) {
    if (!batch || !im) return;
    rn_vk_image *root = im->base ? im->base : im;
    if (root->isBufferView || !root->img || (root->sharedDirectBuf && root->sharedDirectBuf->sharedImg)) return;
    if (root->initialized && root->layout == newLayout) return;
    (void)batch_record_image_state(batch, root);
    image_transition(batch->vk, batch->cb, root, newLayout, discardOld);
}

static void batch_image_transition_queued(rn_vk_render_batch *batch, rn_img_barrier_batch *bb,
                                          rn_vk_image *im, VkImageLayout newLayout, int discardOld) {
    if (!batch || !bb || !im) return;
    rn_vk_image *root = im->base ? im->base : im;
    if (root->isBufferView || !root->img || (root->sharedDirectBuf && root->sharedDirectBuf->sharedImg)) return;
    if (root->initialized && root->layout == newLayout) return;
    (void)batch_record_image_state(batch, root);
    const VkImageLayout oldLayout = (!root->initialized || discardOld) ? VK_IMAGE_LAYOUT_UNDEFINED : root->layout;
    VkAccessFlags dstAccess;
    VkPipelineStageFlags dstStage;
    image_transition_params(newLayout, &dstAccess, &dstStage);
    if (bb->count == sizeof(bb->barriers) / sizeof(bb->barriers[0]))
        img_barrier_batch_flush(batch->vk, batch->cb, bb);
    bb->barriers[bb->count++] = (VkImageMemoryBarrier){
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = oldLayout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = dstAccess,
        .oldLayout = oldLayout,
        .newLayout = newLayout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = root->img,
        .subresourceRange = image_range(root),
    };
    bb->srcStage |= oldLayout == VK_IMAGE_LAYOUT_UNDEFINED
        ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    bb->dstStage |= dstStage;
    root->layout = newLayout;
    root->initialized = 1;
}

static int host_copies_valid(const rn_vk_host_copy *copies, unsigned count) {
    if (!copies || !count) return 0;
    for (unsigned i = 0; i < count; i++) {
        rn_vk_image *root = copies[i].image;
        rn_vk_buffer *source = copies[i].source;
        const size_t pitch = copies[i].pitch;
        const size_t offset = copies[i].offset;
        if (!root || root->base || !source || root->d != 1 || root->layers != 1 || root->levels != 1 ||
            root->samples != VK_SAMPLE_COUNT_1_BIT || root->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
            !root->texel || !root->h || !root->w || (offset & 3) || offset % root->texel || offset > source->size ||
            pitch % root->texel || pitch / root->texel > UINT32_MAX || pitch / root->texel < root->w ||
            (size_t)root->w * root->texel > source->size - offset ||
            root->h - 1 > (source->size - offset - (size_t)root->w * root->texel) / pitch)
            return 0;
    }
    return 1;
}

static int batch_encode_host_copies(rn_vk_render_batch *batch, const rn_vk_host_copy *copies, unsigned count) {
    if (!batch || batch->hostUploadCount || !host_copies_valid(copies, count)) return -1;
    batch_flush_compute_stream(batch);
    batch_flush_transfer_stream(batch);
    rn_vk *vk = batch->vk;
    rn_vk_image **uploads = count <= sizeof(batch->hostUploadInline) / sizeof(batch->hostUploadInline[0])
        ? batch->hostUploadInline : calloc(count, sizeof(*uploads));
    VkImageMemoryBarrier stackBarriers[8];
    VkImageMemoryBarrier *barriers = count <= 8 ? stackBarriers : calloc(count, sizeof(*barriers));
    if (!uploads || !barriers) {
        if (uploads && uploads != batch->hostUploadInline) free(uploads);
        if (barriers && barriers != stackBarriers) free(barriers);
        return -1;
    }
    const size_t prevChanged = batch->changedCount;
    for (unsigned i = 0; i < count; i++) {
        rn_vk_image *root = copies[i].image;
        if (!batch_realize_surface(batch, root)) {
            batch->changedCount = prevChanged;
            if (uploads != batch->hostUploadInline) free(uploads);
            if (barriers != stackBarriers) free(barriers);
            return 0;
        }
        if (!batch_record_image_state(batch, root)) {
            batch->changedCount = prevChanged;
            if (uploads != batch->hostUploadInline) free(uploads);
            if (barriers != stackBarriers) free(barriers);
            return -1;
        }
        uploads[i] = root;
        barriers[i] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = root->initialized ? VK_ACCESS_MEMORY_WRITE_BIT : 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = root->img, .subresourceRange = image_range(root)};
    }
    // Upload from the IOSurface pages while the caller holds their read locks.
    const VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, NULL, count, barriers);
    if (barriers != stackBarriers) free(barriers);
    typedef struct {
        unsigned copyIdx;
        size_t bounceOffset;
    } rn_bounce_pending;
    rn_bounce_pending stackPending[8];
    rn_bounce_pending *pending = count <= 8 ? stackPending : calloc(count, sizeof(*pending));
    unsigned pendingCount = 0;
    size_t bounceCursor = 0;
    VkBuffer bounce = VK_NULL_HANDLE;
    int bounceChecked = 0;
    for (unsigned i = 0; i < count; i++) {
        rn_vk_image *root = copies[i].image;
        const size_t rowBytes = (size_t)root->w * root->texel;
        const size_t spanBytes = (size_t)(root->h - 1) * copies[i].pitch + rowBytes;
        const int wantBounce = !copies[i].source->inVram && pending != NULL &&
            spanBytes >= RN_VK_BOUNCE_MIN_BYTES && spanBytes <= RN_VK_BOUNCE_BYTES;
        if (wantBounce && !bounceChecked) {
            bounce = bounce_buffer_for(vk, spanBytes);
            bounceChecked = 1;
        }
        rn_bounce_alloc ba = {0, 0};
        if (wantBounce && bounce != VK_NULL_HANDLE &&
            rn_bounce_suballoc(&bounceCursor, spanBytes, (size_t)vk->bounceSize, &ba)) {
            int dupRoot = 0;
            for (unsigned p = 0; p < pendingCount; p++) {
                if (copies[pending[p].copyIdx].image == root) { dupRoot = 1; break; }
            }
            if (pendingCount > 0 && (ba.needs_flush_before || dupRoot)) {
                const VkMemoryBarrier out = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
                vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, 1, &out, 0, NULL, 0, NULL);
                for (unsigned p = 0; p < pendingCount; p++) {
                    const rn_vk_host_copy *hc = &copies[pending[p].copyIdx];
                    rn_vk_image *dstImg = hc->image;
                    const VkBufferImageCopy copy = {.bufferOffset = pending[p].bounceOffset,
                        .bufferRowLength = (uint32_t)(hc->pitch / dstImg->texel),
                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {dstImg->w, dstImg->h, 1}};
                    vk->CmdCopyBufferToImage(batch->cb, bounce, dstImg->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                }
                pendingCount = 0;
                if (dupRoot && !ba.needs_flush_before) {
                    bounceCursor = spanBytes;
                    ba.offset = 0;
                }
            }
            if (pendingCount == 0) {
                const VkMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
                vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &in, 0, NULL, 0, NULL);
            }
            const VkBufferCopy step = {.srcOffset = copies[i].offset, .dstOffset = ba.offset, .size = spanBytes};
            vk->CmdCopyBuffer(batch->cb, copies[i].source->buf, bounce, 1, &step);
            pending[pendingCount].copyIdx = i;
            pending[pendingCount].bounceOffset = ba.offset;
            pendingCount++;
        } else {
            const VkBufferImageCopy copy = {.bufferOffset = copies[i].offset,
                .bufferRowLength = (uint32_t)(copies[i].pitch / root->texel),
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {root->w, root->h, 1}};
            vk->CmdCopyBufferToImage(batch->cb, copies[i].source->buf, root->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        }
        root->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        root->initialized = 1;
        clear_image_upload(root);
    }
    if (pendingCount > 0) {
        const VkMemoryBarrier out = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
        vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 1, &out, 0, NULL, 0, NULL);
        for (unsigned p = 0; p < pendingCount; p++) {
            const rn_vk_host_copy *hc = &copies[pending[p].copyIdx];
            rn_vk_image *dstImg = hc->image;
            const VkBufferImageCopy copy = {.bufferOffset = pending[p].bounceOffset,
                .bufferRowLength = (uint32_t)(hc->pitch / dstImg->texel),
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {dstImg->w, dstImg->h, 1}};
            vk->CmdCopyBufferToImage(batch->cb, bounce, dstImg->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        }
    }
    if (pending && pending != stackPending) free(pending);
    const VkMemoryBarrier after = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = vk->isNavi33 ? kRnVkGpuDstAccessMask : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)};
    vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
        vk->isNavi33 ? kRnVkGpuAllStageMask : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        0, 1, &after, 0, NULL, 0, NULL);
    batch->hostUploads = uploads;
    batch->hostUploadCount = count;
    batch->dirtyTransfer = 1;
    return 1;
}

int rn_vk_render_batch_import_host(rn_vk_render_batch *batch, const rn_vk_host_copy *copies, unsigned count) {
    return batch_encode_host_copies(batch, copies, count);
}

static int batch_push_buffer(rn_vk_buffer *buf, rn_vk_buffer **inlineArr, unsigned inlineCap,
    rn_vk_buffer ***heapArr, unsigned *count, unsigned *cap) {
    rn_vk_buffer **arr = *heapArr ? *heapArr : inlineArr;
    const unsigned curCap = *heapArr ? *cap : inlineCap;
    if (*count == curCap) {
        if (curCap > UINT32_MAX / 2) return 0;
        const unsigned nextCap = curCap * 2;
        rn_vk_buffer **grown = malloc((size_t)nextCap * sizeof(*grown));
        if (!grown) return 0;
        memcpy(grown, arr, (size_t)(*count) * sizeof(*grown));
        if (*heapArr) free(*heapArr);
        *heapArr = grown;
        *cap = nextCap;
        arr = grown;
    }
    arr[(*count)++] = buf;
    return 1;
}

int rn_vk_render_batch_upload(rn_vk_render_batch *batch, const void *data, size_t bytes, size_t align,
    rn_vk_buffer **out_buf, uint64_t *out_offset) {
    if (!batch || !out_buf || !out_offset) return 0;
    rn_vk *vk = batch->vk;
    const size_t nbytes = bytes ? bytes : 1;
    size_t a = align ? align : 16;
    if (vk->uniformAlign > a) a = (size_t)vk->uniformAlign;
    if (vk->storageAlign > a) a = (size_t)vk->storageAlign;
    if (nbytes > RN_VK_UPLOAD_ARENA_BYTES) {
        rn_vk_buffer *buf = rn_vk_upload_acquire(vk, nbytes);
        if (!buf) return 0;
        void *dst = rn_vk_buffer_contents(buf);
        if (!dst) { rn_vk_buffer_destroy(vk, buf); return 0; }
        if (bytes && data) memcpy(dst, data, bytes);
        else memset(dst, 0, nbytes);
        clear_buffer_needs_zero(vk, buf);
        if (!batch_push_buffer(buf, batch->extraUploadInline, 4, &batch->extraUploads, &batch->extraUploadCount, &batch->extraUploadCap)) {
            rn_vk_buffer_destroy(vk, buf);
            return 0;
        }
        *out_buf = buf;
        *out_offset = 0;
        return 1;
    }
    uint64_t alignedPos = batch->curArena
        ? (((a & (a - 1)) == 0) ? ((batch->curArenaPos + a - 1) & ~(uint64_t)(a - 1))
                                : (((batch->curArenaPos + a - 1) / a) * a))
        : 0;
    const size_t minEnd = nbytes <= RN_VK_UPLOAD_DYN_RANGE ? RN_VK_UPLOAD_DYN_RANGE : nbytes;
    if (!batch->curArena || alignedPos + minEnd > RN_VK_UPLOAD_ARENA_BYTES) {
        rn_vk_buffer *arena = NULL;
        pthread_mutex_lock(&vk->renderPoolLock);
        if (vk->uploadArenaPoolCount) arena = vk->uploadArenaPool[--vk->uploadArenaPoolCount];
        pthread_mutex_unlock(&vk->renderPoolLock);
        if (!arena) {
            arena = rn_vk_buffer_create(vk, RN_VK_UPLOAD_ARENA_BYTES);
            if (!arena) return 0;
            arena->noCache = 1;
            if (!rn_vk_buffer_contents(arena)) { rn_vk_buffer_destroy(vk, arena); return 0; }
        }
        clear_buffer_needs_zero(vk, arena);
        if (!batch_push_buffer(arena, batch->arenaInline, 4, &batch->arenas, &batch->arenaCount, &batch->arenaCap)) {
            rn_vk_buffer_destroy(vk, arena);
            return 0;
        }
        batch->curArena = arena;
        batch->curArenaPos = 0;
        alignedPos = 0;
    }
    uint8_t *dst = (uint8_t *)rn_vk_buffer_contents(batch->curArena) + alignedPos;
    if (bytes && data) memcpy(dst, data, bytes);
    else memset(dst, 0, nbytes);
    batch->curArenaPos = alignedPos + nbytes;
    *out_buf = batch->curArena;
    *out_offset = alignedPos;
    return 1;
}

int rn_vk_surfaces_copy_from_host(rn_vk *vk, const rn_vk_host_copy *copies, unsigned count) {
    return rn_vk_surfaces_copy_from_host_timed(vk, copies, count, NULL);
}

int rn_vk_surfaces_copy_from_host_timed(rn_vk *vk, const rn_vk_host_copy *copies, unsigned count,
                                        rn_vk_batch_timing *timing) {
    if (!vk || !host_copies_valid(copies, count)) return -1;
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return -1;
    const int encoded = batch_encode_host_copies(batch, copies, count);
    if (encoded <= 0) {
        rn_vk_render_batch_abort(batch);
        return encoded;
    }
    return rn_vk_render_batch_finish_timed(batch, timing) ? -1 : 1;
}

int rn_vk_surface_copy_from_host(rn_vk *vk, rn_vk_image *root, rn_vk_buffer *source, size_t pitch) {
    const rn_vk_host_copy copy = {root, source, pitch, 0};
    return rn_vk_surfaces_copy_from_host(vk, &copy, 1);
}

int rn_vk_image_sync_to_host(rn_vk *vk, rn_vk_image *image) {
    if (!vk || vk->deviceFailed || !image || is_3d_slice_view(image) || !image_allows_raw_mirror(image)) return 0;
    rn_vk_image *root = image->base ? image->base : image;
    if (!root->stage && !rn_vk_image_ensure_staging_ex(vk, root, 0)) return 0;
    if (!root->hostStale) {
        ensure_stage_zeroed(root);
        return 1;
    }
    if (root->hostTransfer && vk->hostImageCopy && vk->CopyImageToMemory && root->img &&
        root->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
        uint8_t *base = (uint8_t *)rn_vk_buffer_contents(root->stage);
        int ok = base != NULL;
        for (uint32_t lv = 0; lv < root->levels && ok; lv++) {
            const uint32_t mw = mip_size(root->w, lv);
            const uint32_t mh = mip_size(root->h, lv);
            const uint32_t md = mip_size(root->d, lv);
            const size_t sliceSz = mip_slice_bytes(root, lv);
            uint8_t *mipBase = base + mip_offset(root, lv);
            for (uint32_t ly = 0; ly < root->layers && ok; ly++) {
                VkImageToMemoryCopy reg = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY,
                    .pHostPointer = mipBase + sliceSz * ly,
                    .memoryRowLength = 0,
                    .memoryImageHeight = 0,
                    .imageSubresource = {root->aspect, lv, ly, 1u},
                    .imageOffset = {0, 0, 0},
                    .imageExtent = {mw, mh, md},
                };
                VkCopyImageToMemoryInfo ci = {
                    .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO,
                    .srcImage = root->img,
                    .srcImageLayout = root->layout,
                    .regionCount = 1u,
                    .pRegions = &reg,
                };
                if (vk->CopyImageToMemory(vk->dev, &ci) != VK_SUCCESS) ok = 0;
            }
        }
        if (ok) {
            atomic_store_explicit(&root->stageNeedsZero, 0, memory_order_release);
            atomic_store_explicit(&root->hostStale, 0, memory_order_release);
            root->gpudirty = 0;
            return 1;
        }
    }
    uint64_t start = rn_profile_start();
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) {
        rn_profile_end("host_sync", "texture", start, 0, -1);
        return 0;
    }
    if (root->hostStale) {
        VkMemoryBarrier read = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
        vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 1, &read, 0, NULL, 0, NULL);
        transfer_image(vk, batch->cb, root, 0);
        VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 1, &host, 0, NULL, 0, NULL);
        batch->hostSync = root;
        batch->count = 1;
    }
    int result = rn_vk_render_batch_finish(batch);
    rn_profile_end("host_sync", "texture", start, 0, result);
    return result == 0;
}

int rn_vk_scanout_copy_ex(rn_vk *vk, rn_vk_image *image, uint32_t surface, int target10Bit) {
    if (!vk || !image) return 0;
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 0;
    const int encoded = encode_scanout_copy(vk, batch->cb, image->base ? image->base : image, surface, target10Bit);
    batch->count = encoded != 0;
    const int rc = rn_vk_render_batch_finish(batch);
    return encoded && rc == 0;
}

int rn_vk_scanout_copy(rn_vk *vk, rn_vk_image *image, uint32_t surface) {
    return rn_vk_scanout_copy_ex(vk, image, surface, 0);
}

int rn_vk_render_batch_writes_image(const rn_vk_render_batch *batch, const rn_vk_image *image) {
    const rn_vk_image *root = image->base ? image->base : image;
    for (size_t i = 0; i < batch->readbackCount; i++)
        if (batch->readback[i].image == root && !batch->readback[i].discard) return 1;
    return 0;
}

void rn_vk_render_batch_skip_readback(rn_vk_render_batch *batch, rn_vk_image *image) {
    if (!batch || !image) return;
    rn_vk_image *root = image->base ? image->base : image;
    for (size_t i = 0; i < batch->readbackCount; i++)
        if (batch->readback[i].image == root) batch->readback[i].skip = 1;
}

void rn_vk_render_batch_defer_readbacks(rn_vk_render_batch *batch) {
    if (batch) batch->deferAllReadbacks = 1;
}

int rn_vk_render_batch_scanout_ex(rn_vk_render_batch *batch, rn_vk_image *image, uint32_t surface, int target10Bit) {
    batch_flush_compute_stream(batch);
    batch_flush_transfer_stream(batch);
    return (batch->count || batch->opCount) && rn_vk_render_batch_writes_image(batch, image) &&
        encode_scanout_copy(batch->vk, batch->cb, image->base ? image->base : image, surface, target10Bit);
}

int rn_vk_render_batch_scanout(rn_vk_render_batch *batch, rn_vk_image *image, uint32_t surface) {
    return rn_vk_render_batch_scanout_ex(batch, image, surface, 0);
}

static int export_pitch_prepare(rn_vk *vk) {
    if (vk->exportPitcher && (vk->exportPitcher->pushDesc || vk->exportPitchPool)) return 1;
    if (vk->exportPitchTried || vk->deviceFailed || !vk->CreateDescriptorPool ||
        !vk->AllocateDescriptorSets || !vk->UpdateDescriptorSets ||
        !vk->CmdBindPipeline || !vk->CmdBindDescriptorSets ||
        !vk->CmdPushConstants || !vk->CmdDispatch || !vk->maxComputeGroupCount[0])
        return 0;
    vk->exportPitchTried = 1;
    const rn_vk_binding bindings[2] = {
        {.binding = 0, .kind = RN_VK_BUFFER, .writable = 0},
        {.binding = 1, .kind = RN_VK_BUFFER, .writable = 1},
    };
    rn_vk_compute *shader = rn_vk_compute_create(vk, rn_export_pitch_spv, sizeof(rn_export_pitch_spv),
        2, bindings, 4 * sizeof(uint32_t), 0);
    if (!shader) return 0;
    if (shader->pushDesc) {
        vk->exportPitcher = shader;
        return 1;
    }
    const uint32_t totalSets = (RN_VK_FRAME_SLOTS + 1) * RN_VK_EXPORT_PITCH_SETS_PER_SLOT;
    const uint32_t dynPerSet = (shader->isDyn[0] ? 1u : 0u) + (shader->isDyn[1] ? 1u : 0u);
    const uint32_t staticPerSet = 2u - dynPerSet;
    VkDescriptorPoolSize poolSizes[2];
    uint32_t poolSizeCount = 0;
    if (dynPerSet) {
        poolSizes[poolSizeCount++] = (VkDescriptorPoolSize){
            .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .descriptorCount = totalSets * dynPerSet};
    }
    if (staticPerSet) {
        poolSizes[poolSizeCount++] = (VkDescriptorPoolSize){
            .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = totalSets * staticPerSet};
    }
    const VkDescriptorPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = totalSets, .poolSizeCount = poolSizeCount, .pPoolSizes = poolSizes};
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (vk->CreateDescriptorPool(vk->dev, &pci, NULL, &pool) != VK_SUCCESS) {
        rn_vk_compute_destroy(vk, shader);
        return 0;
    }
    VkDescriptorSetLayout layouts[(RN_VK_FRAME_SLOTS + 1) * RN_VK_EXPORT_PITCH_SETS_PER_SLOT];
    for (uint32_t i = 0; i < totalSets; i++) layouts[i] = shader->dsl;
    const VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool, .descriptorSetCount = totalSets, .pSetLayouts = layouts};
    if (vk->AllocateDescriptorSets(vk->dev, &ai, vk->exportPitchSets) != VK_SUCCESS) {
        vk->DestroyDescriptorPool(vk->dev, pool, NULL);
        rn_vk_compute_destroy(vk, shader);
        return 0;
    }
    vk->exportPitcher = shader;
    vk->exportPitchPool = pool;
    return 1;
}

static int batch_export_image(rn_vk_render_batch *batch, rn_vk_image *image, rn_vk_buffer *dest,
                              size_t pitch, size_t offset, int toHost) {
    batch_flush_compute_stream(batch);
    batch_flush_transfer_stream(batch);
    if (!batch || (!batch->count && !batch->opCount) || !image || !rn_vk_render_batch_writes_image(batch, image)) return 0;
    rn_vk *vk = batch->vk;
    rn_vk_image *root = image->base ? image->base : image;
    const rn_vk_host_copy layout = {root, dest, pitch, offset};
    if (!root->initialized || root->dirty || rn_vk_format_block_dim(root->format) != 1 ||
        !host_copies_valid(&layout, 1)) return 0;
    const size_t rowBytes = (size_t)root->w * root->texel;
    const size_t bytes = rowBytes * root->h;
    VkBuffer bounce = VK_NULL_HANDLE;
    const int bounceSized = toHost && bytes >= RN_VK_BOUNCE_MIN_BYTES && bytes <= RN_VK_BOUNCE_BYTES;
    const int usePackedBounce = bounceSized && pitch == rowBytes && (bounce = bounce_buffer_for(vk, bytes)) != VK_NULL_HANDLE;
    int usePitchedBounce = 0;
    uint32_t rowWords = 0, pitchWords = 0, dstBaseWords = 0, groupsX = 0, groupsY = 0;
    if (!usePackedBounce && bounceSized && pitch != rowBytes &&
        (rowBytes & 3u) == 0 && (pitch & 3u) == 0 && (offset & 3u) == 0 &&
        rowBytes <= UINT32_MAX && pitch <= UINT32_MAX && offset <= UINT32_MAX &&
        batch->slot <= RN_VK_FRAME_SLOTS && ((vk->exportPitcher && vk->exportPitcher->pushDesc) || batch->exportPitchUsed < RN_VK_EXPORT_PITCH_SETS_PER_SLOT)) {
        rowWords = (uint32_t)(rowBytes / 4u);
        pitchWords = (uint32_t)(pitch / 4u);
        dstBaseWords = (uint32_t)(offset / 4u);
        const uint64_t dstEndWords = (uint64_t)dstBaseWords + (uint64_t)(root->h - 1u) * pitchWords + rowWords;
        const uint64_t srcEndWords = (uint64_t)root->h * rowWords;
        const uint32_t vec4Cols = (rowWords + 3u) / 4u;
        groupsX = (vec4Cols + 63u) / 64u;
        groupsY = root->h;
        if (groupsX > 0 && groupsY > 0 && dstEndWords <= UINT32_MAX && srcEndWords <= UINT32_MAX &&
            groupsX <= vk->maxComputeGroupCount[0] && groupsY <= vk->maxComputeGroupCount[1] &&
            (bounce = bounce_buffer_for(vk, bytes)) != VK_NULL_HANDLE && export_pitch_prepare(vk)) {
            usePitchedBounce = 1;
        }
    }
    const int useBounce = usePackedBounce || usePitchedBounce;
    const int needRootTrans = !root->isBufferView && root->img &&
        !(root->sharedDirectBuf && root->sharedDirectBuf->sharedImg) &&
        root->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (needRootTrans) (void)batch_record_image_state(batch, root);
    const VkImageMemoryBarrier rootTrans = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = root->layout,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = root->img,
        .subresourceRange = image_range(root),
    };
    VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | (useBounce ? (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT) : 0),
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | (useBounce ? VK_ACCESS_TRANSFER_WRITE_BIT : 0)};
    vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 1, &before, 0, NULL, needRootTrans ? 1 : 0, needRootTrans ? &rootTrans : NULL);
    if (needRootTrans) root->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (usePackedBounce) {
        const VkBufferImageCopy toBounce = {.bufferOffset = 0, .bufferRowLength = root->w,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {root->w, root->h, 1}};
        vk->CmdCopyImageToBuffer(batch->cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bounce, 1, &toBounce);
        const VkMemoryBarrier mid = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
        vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 1, &mid, 0, NULL, 0, NULL);
        const VkBufferCopy step = {.srcOffset = 0, .dstOffset = offset, .size = bytes};
        vk->CmdCopyBuffer(batch->cb, bounce, dest->buf, 1, &step);
    } else if (usePitchedBounce) {
        const VkBufferImageCopy toBounce = {.bufferOffset = 0, .bufferRowLength = root->w,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {root->w, root->h, 1}};
        vk->CmdCopyImageToBuffer(batch->cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bounce, 1, &toBounce);
        const VkMemoryBarrier mid = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
        vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 1, &mid, 0, NULL, 0, NULL);
        rn_vk_compute *shader = vk->exportPitcher;
        const VkDescriptorBufferInfo infos[2] = {
            {.buffer = bounce, .offset = 0, .range = bytes},
            {.buffer = dest->buf, .offset = 0, .range = dest->size},
        };
        vk->CmdBindPipeline(batch->cb, VK_PIPELINE_BIND_POINT_COMPUTE, shader->variants[0].pipe);
        if (shader->pushDesc) {
            const VkWriteDescriptorSet writes[2] = {
                {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0,
                 .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[0]},
                {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1,
                 .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[1]},
            };
            vk->CmdPushDescriptorSetKHR(batch->cb, VK_PIPELINE_BIND_POINT_COMPUTE, shader->pl, 0, 2, writes);
        } else {
            const unsigned setIdx = batch->slot * RN_VK_EXPORT_PITCH_SETS_PER_SLOT + batch->exportPitchUsed++;
            VkDescriptorSet set = vk->exportPitchSets[setIdx];
            const VkDescriptorType dtype0 = shader->isDyn[0] ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            const VkDescriptorType dtype1 = shader->isDyn[1] ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            const VkWriteDescriptorSet writes[2] = {
                {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
                 .descriptorCount = 1, .descriptorType = dtype0, .pBufferInfo = &infos[0]},
                {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
                 .descriptorCount = 1, .descriptorType = dtype1, .pBufferInfo = &infos[1]},
            };
            vk->UpdateDescriptorSets(vk->dev, 2, writes, 0, NULL);
            const uint32_t dynOffs[2] = {0, 0};
            vk->CmdBindDescriptorSets(batch->cb, VK_PIPELINE_BIND_POINT_COMPUTE, shader->pl, 0, 1, &set,
                shader->dynCount, shader->dynCount ? dynOffs : NULL);
        }
        const uint32_t push[4] = {rowWords, pitchWords, root->h, dstBaseWords};
        vk->CmdPushConstants(batch->cb, shader->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        vk->CmdDispatch(batch->cb, groupsX, groupsY, 1);
    } else {
        VkBufferImageCopy copy = {.bufferOffset = offset, .bufferRowLength = (uint32_t)(pitch / root->texel),
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {root->w, root->h, 1}};
        vk->CmdCopyImageToBuffer(batch->cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dest->buf, 1, &copy);
    }
    // For cross-process shared-VRAM exports (toHost == 0), include HOST_READ_BIT / HOST_BIT
    // so RADV emits a global L2 writeback/flush before the producer fence retires.
    VkMemoryBarrier after = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = usePitchedBounce ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = toHost ? VK_ACCESS_HOST_READ_BIT
                                : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT)};
    vk->CmdPipelineBarrier(batch->cb,
        usePitchedBounce ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
        toHost ? VK_PIPELINE_STAGE_HOST_BIT : (VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT),
        0, 1, &after, 0, NULL, 0, NULL);
    return 1;
}

int rn_vk_render_batch_export_shared(rn_vk_render_batch *batch, rn_vk_image *image, rn_vk_buffer *dest) {
    if (!image) return 0;
    rn_vk_image *root = image->base ? image->base : image;
    return batch_export_image(batch, root, dest, (size_t)root->w * root->texel, 0, 0);
}

int rn_vk_render_batch_export_host(rn_vk_render_batch *batch, rn_vk_image *image, rn_vk_buffer *dest,
                                   size_t pitch, size_t offset) {
    if (!batch_export_image(batch, image, dest, pitch, offset, 1)) return 0;
    rn_vk_render_batch_skip_readback(batch, image);
    return 1;
}

void rn_vk_render_batch_resource_barrier(rn_vk_render_batch *batch) {
    batch->inComputeStream = 0;
    batch->computeNeedsHostFlush = 0;
    batch->computeNeedsBarrier = 0;
    batch->inTransferStream = 0;
    batch->transferNeedsFlush = 0;
    batch->transferWrittenCount = 0;
    batch->transferWrittenOverflow = 0;
    batch->transferReadCount = 0;
    batch->transferReadOverflow = 0;
    VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
    batch->vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    batch->dirtyCompute = batch->dirtyGfx = batch->dirtyTransfer = 0;
    batch->dirtyGfxStorage = batch->dirtyGfxDepth = batch->dirtyGfxColorAll = batch->dirtyGfxColorCount = 0;
    batch->opCount++;
}

void rn_vk_render_batch_resource_barrier_gpu(rn_vk_render_batch *batch) {
    // At the start of a fresh Navi 33 submission, the preceding GFX11 submission on the
    // same ring already executed RELEASE_MEM(CACHE_FLUSH_AND_INV_TS_EVENT | GL2_WB | GL2_INV |
    // GLM_WB | GLM_INV) and RADV's initial_preamble_cs invalidates ICACHE/SMEM/VMEM/L2.
    if (batch->vk->isNavi33 && !batch->count && !batch->opCount && !batch->hostUploadCount &&
        !batch->dirtyCompute && !batch->dirtyGfx && !batch->dirtyTransfer)
        return;
    // Explicit GPU-only access masks (no MEMORY_READ / HOST bits) so RADV keeps data hot in L2
    // without global L2 writeback to GDDR6 between back-to-back GPU submissions.
    rn_cmd_mem_barrier2(batch->vk, batch->cb,
        VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
        VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT |
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
        VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT |
        VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, 0);
    batch->dirtyCompute = batch->dirtyGfx = batch->dirtyTransfer = 0;
    batch->dirtyGfxStorage = batch->dirtyGfxDepth = batch->dirtyGfxColorAll = batch->dirtyGfxColorCount = 0;
    batch->opCount++;
}

void rn_vk_render_batch_compute_barrier_gpu(rn_vk_render_batch *batch) {
    if (batch->vk->isNavi33 && !batch->count && !batch->opCount && !batch->hostUploadCount &&
        !batch->dirtyCompute && !batch->dirtyGfx && !batch->dirtyTransfer)
        return;
    rn_cmd_mem_barrier2(batch->vk, batch->cb,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT, 0);
    batch->computeNeedsBarrier = 0;
    batch->dirtyCompute = 0;
    batch->opCount++;
}

int rn_vk_resource_barrier(rn_vk *vk) {
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 0;
    rn_vk_render_batch_resource_barrier(batch);
    return rn_vk_render_batch_finish(batch) == 0;
}

static int batch_images_in_ex(rn_vk_render_batch *batch, rn_vk_image *const *images, unsigned count, int needInterPassBarrier,
                              int zeroNew) {
    const size_t previous = batch->changedCount;
    for (unsigned i = 0; i < count; i++) {
        rn_vk_image *image = images[i]->base ? images[i]->base : images[i];
        if (image->sharedDirectBuf && image->sharedDirectBuf->sharedImg) {
            if (!image->sharedDirectBuf->sharedImgInit) {
                const VkImageMemoryBarrier sb = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = 0,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = image->sharedDirectBuf->sharedImg,
                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                };
                batch->vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                    0, 0, NULL, 0, NULL, 1, &sb);
                image->sharedDirectBuf->sharedImgInit = 1;
            }
            continue;
        }
        if (image->initialized && !image->dirty) continue;
        size_t j = previous;
        while (j < batch->changedCount && batch->changed[j].image != image) j++;
        if (j < batch->changedCount) continue;
        if (batch->changedCount == batch->changedCapacity) {
            const size_t capacity = batch->changedCapacity ? 2 * batch->changedCapacity : 16;
            rn_image_state *states = realloc(batch->changed, capacity * sizeof(*states));
            if (!states) {
                batch->changedCount = previous;
                return 0;
            }
            batch->changed = states;
            batch->changedCapacity = capacity;
        }
        batch->changed[batch->changedCount++] = save_image_state(image);
    }
    const int anyChanged = batch->changedCount > previous;
    if (needInterPassBarrier && anyChanged && (batch->dirtyCompute || batch->dirtyGfx || batch->dirtyTransfer)) {
        // Separate Metal passes or blits can use the same image as an attachment,
        // transfer source, or a texture in the next pass.
        VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = batch->vk->isNavi33 ? kRnVkGpuWriteAccessMask : VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = batch->vk->isNavi33 ? kRnVkGpuDstAccessMask : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)};
        batch->vk->CmdPipelineBarrier(batch->cb,
            batch->vk->isNavi33 ? kRnVkGpuAllStageMask : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            batch->vk->isNavi33 ? kRnVkGpuAllStageMask : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0, 1, &barrier, 0, NULL, 0, NULL);
        batch->dirtyCompute = batch->dirtyGfx = batch->dirtyTransfer = 0;
        batch->dirtyGfxStorage = batch->dirtyGfxDepth = batch->dirtyGfxColorAll = batch->dirtyGfxColorCount = 0;
    }
    if (anyChanged && images_in_ex(batch->vk, batch->cb, images, count, zeroNew))
        batch->dirtyTransfer = 1;
    return 1;
}

static int batch_images_in(rn_vk_render_batch *batch, rn_vk_image *const *images, unsigned count) {
    return batch_images_in_ex(batch, images, count, 1, 0);
}

// Multiple passes in a Metal command buffer may draw into the same image.
// Read each backing image once, after its last use in this GPU submission.
static int batch_schedule_readback_mode(rn_vk_render_batch *batch, rn_vk_image *const *images, unsigned count, uint8_t discard) {
    const size_t previous = batch->readbackCount;
    for (unsigned i = 0; i < count; i++) {
        rn_vk_image *root = images[i]->base ? images[i]->base : images[i];
        size_t j = 0;
        while (j < batch->readbackCount && batch->readback[j].image != root) j++;
        if (j < batch->readbackCount) {
            if (!discard) batch->readback[j].discard = 0;
            continue;
        }
        if (batch->readbackCount == batch->readbackCapacity) {
            const size_t capacity = batch->readbackCapacity ? 2 * batch->readbackCapacity : 16;
            rn_batch_readback *list = realloc(batch->readback, capacity * sizeof(*list));
            if (!list) {
                batch->readbackCount = previous;
                return 0;
            }
            batch->readback = list;
            batch->readbackCapacity = capacity;
        }
        batch->readback[batch->readbackCount++] = (rn_batch_readback){root, 0, discard};
    }
    return 1;
}

static int batch_prepare_stream_images(rn_vk_render_batch *batch, rn_vk_image *const *in, unsigned nin,
    rn_vk_image *const *out, unsigned nout, int zeroNew) {
    const size_t previous = batch->readbackCount;
    if (!batch_schedule_readback_mode(batch, out, nout, 0)) return 0;
    if (batch_images_in_ex(batch, in, nin, 0, zeroNew)) return 1;
    batch->readbackCount = previous;
    return 0;
}

static int batch_prepare_render_images(rn_vk_render_batch *batch, rn_vk_image *const *in, unsigned nin,
    rn_vk_image *const *out, unsigned nout) {
    const size_t previous = batch->readbackCount;
    if (!batch_schedule_readback_mode(batch, out, nout, 0)) return 0;
    if (batch_images_in(batch, in, nin)) return 1;
    batch->readbackCount = previous;
    return 0;
}

static void indirect_dispatch_destroy(rn_vk *vk) {
    rn_indirect_dispatch *id = &vk->indirect;
    if (id->pipeline) vk->DestroyPipeline(vk->dev, id->pipeline, NULL);
    if (id->prepareLayout) vk->DestroyPipelineLayout(vk->dev, id->prepareLayout, NULL);
    if (id->pool) vk->DestroyDescriptorPool(vk->dev, id->pool, NULL);
    if (id->prepareDSL) vk->DestroyDescriptorSetLayout(vk->dev, id->prepareDSL, NULL);
    if (id->regionDSL) vk->DestroyDescriptorSetLayout(vk->dev, id->regionDSL, NULL);
    if (id->scratch) rn_vk_buffer_destroy(vk, id->scratch);
    *id = (rn_indirect_dispatch){0};
}

static int indirect_dispatch_create(rn_vk *vk) {
    rn_indirect_dispatch *id = &vk->indirect;
    if (id->pipeline) return 1;
    const VkDeviceSize alignment = rn_vk_uniform_offset_alignment(vk);
    if (alignment > UINT32_MAX - 128) return 0;
    id->regionOffset = (uint32_t)((16 + alignment - 1) / alignment * alignment);
    id->scratch = rn_vk_buffer_create_initialized(vk, id->regionOffset + 128, NULL);
    if (!id->scratch) goto fail;
    const VkDescriptorSetLayoutBinding bindings[] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
    };
    VkDescriptorSetLayoutCreateInfo dsl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2, .pBindings = bindings};
    if (vk->CreateDescriptorSetLayout(vk->dev, &dsl, NULL, &id->prepareDSL) != VK_SUCCESS) goto fail;
    dsl.bindingCount = 1;
    dsl.pBindings = &bindings[2];
    if (vk->CreateDescriptorSetLayout(vk->dev, &dsl, NULL, &id->regionDSL) != VK_SUCCESS) goto fail;
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}};
    VkDescriptorPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 2, .poolSizeCount = 2, .pPoolSizes = sizes};
    if (vk->CreateDescriptorPool(vk->dev, &pool, NULL, &id->pool) != VK_SUCCESS) goto fail;
    const VkDescriptorSetLayout layouts[] = {id->prepareDSL, id->regionDSL};
    VkDescriptorSetAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = id->pool, .descriptorSetCount = 2, .pSetLayouts = layouts};
    VkDescriptorSet sets[2];
    if (vk->AllocateDescriptorSets(vk->dev, &alloc, sets) != VK_SUCCESS) goto fail;
    id->prepareSet = sets[0];
    id->regionSet = sets[1];
    const VkDescriptorBufferInfo scratch[] = {
        {id->scratch->buf, 0, id->scratch->size}, {id->scratch->buf, id->regionOffset, 128},
    };
    const VkWriteDescriptorSet writes[] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[0], .dstBinding = 1,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &scratch[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[1], .dstBinding = 0,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &scratch[1]},
    };
    vk->UpdateDescriptorSets(vk->dev, 2, writes, 0, NULL);
    const VkPushConstantRange params = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 12 * sizeof(uint32_t)};
    const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &id->prepareDSL, .pushConstantRangeCount = 1, .pPushConstantRanges = &params};
    if (vk->CreatePipelineLayout(vk->dev, &layout, NULL, &id->prepareLayout) != VK_SUCCESS) goto fail;
    VkShaderModule module = VK_NULL_HANDLE;
    const VkShaderModuleCreateInfo shader = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(rn_indirect_prepare_spv), .pCode = rn_indirect_prepare_spv};
    if (vk->CreateShaderModule(vk->dev, &shader, NULL, &module) != VK_SUCCESS) goto fail;
    const VkComputePipelineCreateInfo pipeline = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
        .layout = id->prepareLayout};
    const VkResult made = vk->CreateComputePipelines(vk->dev, pipeline_cache_for(vk), 1, &pipeline, NULL, &id->pipeline);
    vk->DestroyShaderModule(vk->dev, module, NULL);
    if (made != VK_SUCCESS) goto fail;
    pipecache_note(vk);
    return 1;
fail:
    indirect_dispatch_destroy(vk);
    return 0;
}

static int indirect_pipeline_layout(rn_vk *vk, rn_vk_compute *c) {
    if (c->indirectLayout) return 1;
    if (!c->indirectSpirv) return 0;
    const VkDescriptorSetLayout sets[] = {c->dsl, vk->indirect.regionDSL};
    const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 2, .pSetLayouts = sets};
    VkPipelineLayout handle;
    if (vk->CreatePipelineLayout(vk->dev, &layout, NULL, &handle) != VK_SUCCESS) return 0;
    const VkShaderModuleCreateInfo module = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = c->indirectSpirvBytes, .pCode = c->indirectSpirv};
    if (vk->CreateShaderModule(vk->dev, &module, NULL, &c->indirectModule) != VK_SUCCESS) {
        vk->DestroyPipelineLayout(vk->dev, handle, NULL);
        return 0;
    }
    c->indirectLayout = handle;
    free(c->indirectSpirv);
    c->indirectSpirv = NULL;
    return 1;
}

int rn_vk_compute_uses_buffers_only(const rn_vk_compute *c) {
    if (!c) return 0;
    for (unsigned i = 0; i < c->nbind; i++)
        if (c->kinds[i] != RN_VK_BUFFER && c->kinds[i] != RN_VK_UNIFORM_BUFFER) return 0;
    return 1;
}

int rn_vk_compute_binding_writable(const rn_vk_compute *c, unsigned index) {
    if (!c || index >= c->nbind) return 1;
    return c->writable[index] != 0;
}

static inline uint64_t rn_hash_mix64(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ull;
    return h;
}

static inline uint64_t hash_stage_args(const rn_vk *vk, unsigned n, const unsigned *kinds, const unsigned *counts,
    const uint8_t *isDyn, const rn_vk_arg *args, uint64_t seed) {
    uint64_t h = rn_hash_mix64(seed, n);
    for (unsigned i = 0, ai = 0; i < n; i++) {
        const unsigned k = kinds[i];
        const unsigned cnt = counts[i] ? counts[i] : 1;
        const int dynSlot = isDyn && isDyn[i] != 0;
        for (unsigned j = 0; j < cnt; j++) {
            const rn_vk_arg *a = &args[ai + j];
            if (k == RN_VK_BUFFER || k == RN_VK_UNIFORM_BUFFER) {
                const int isUbo = k == RN_VK_UNIFORM_BUFFER;
                const VkDeviceSize dynRange = dynSlot ? arg_dyn_range(vk, isUbo, a) : 0;
                h = rn_hash_mix64(h, (uint64_t)(uintptr_t)a->buffer);
                if (dynRange) {
                    h = rn_hash_mix64(h, (uint64_t)dynRange | (1ull << 63));
                } else {
                    h = rn_hash_mix64(h, a->offset);
                    h = rn_hash_mix64(h, a->range);
                }
            } else if (k == RN_VK_SAMPLER) {
                h = rn_hash_mix64(h, (uint64_t)(uintptr_t)a->sampler);
            } else if (k == RN_VK_ACCELERATION_STRUCTURE) {
                h = rn_hash_mix64(h, (uint64_t)(uintptr_t)a->accel);
            } else if (k == RN_VK_TESS_FACTORS || k == RN_VK_VISIBLE_FUNC_TABLE || k == RN_VK_INTERSECTION_FUNC_TABLE) {
                h = rn_hash_mix64(h, (uint64_t)(uintptr_t)a->buffer);
                h = rn_hash_mix64(h, a->buffer ? a->offset : 0);
            } else if (k != RN_VK_STATIC_SAMPLER) {
                h = rn_hash_mix64(h, (uint64_t)(uintptr_t)a->image);
                h = rn_hash_mix64(h, (uint64_t)(uintptr_t)a->buffer);
            }
        }
        ai += cnt;
    }
    // Both descriptor caches mask the low bits. FNV alone leaves aligned
    // addresses and buffer offsets competing for the same short probe chain.
    h ^= h >> 33;
    h *= UINT64_C(0xff51afd7ed558ccd);
    h ^= h >> 33;
    h *= UINT64_C(0xc4ceb9fe1a85ec53);
    return h ^ (h >> 33);
}

static inline int stage_args_equal(const rn_vk *vk, unsigned n, const unsigned *kinds, const unsigned *counts,
    const uint8_t *isDyn, const rn_vk_arg *a, const rn_vk_arg *b) {
    if (a == b) return 1;
    for (unsigned i = 0, ai = 0; i < n; i++) {
        const unsigned k = kinds[i];
        const unsigned cnt = counts[i] ? counts[i] : 1;
        const int dynSlot = isDyn && isDyn[i] != 0;
        for (unsigned j = 0; j < cnt; j++) {
            const rn_vk_arg *xa = &a[ai + j], *xb = &b[ai + j];
            if (k == RN_VK_BUFFER || k == RN_VK_UNIFORM_BUFFER) {
                if (xa->buffer != xb->buffer) return 0;
                const int isUbo = k == RN_VK_UNIFORM_BUFFER;
                const VkDeviceSize ra = dynSlot ? arg_dyn_range(vk, isUbo, xa) : 0;
                const VkDeviceSize rb = dynSlot ? arg_dyn_range(vk, isUbo, xb) : 0;
                if ((ra != 0) != (rb != 0)) return 0;
                if (ra) {
                    if (ra != rb) return 0;
                } else {
                    if (xa->offset != xb->offset || xa->range != xb->range) return 0;
                }
            } else if (k == RN_VK_SAMPLER) {
                if (xa->sampler != xb->sampler) return 0;
            } else if (k == RN_VK_ACCELERATION_STRUCTURE) {
                if (xa->accel != xb->accel) return 0;
            } else if (k == RN_VK_TESS_FACTORS || k == RN_VK_VISIBLE_FUNC_TABLE || k == RN_VK_INTERSECTION_FUNC_TABLE) {
                if (xa->buffer != xb->buffer || (xa->buffer && xa->offset != xb->offset)) return 0;
            } else if (k != RN_VK_STATIC_SAMPLER) {
                if (xa->image != xb->image || xa->buffer != xb->buffer) return 0;
            }
        }
        ai += cnt;
    }
    return 1;
}

static VkDescriptorPool batch_acquire_compute_pool(rn_vk_render_batch *batch, const uint32_t need[RN_VK_DESC_TYPE_COUNT]) {
    rn_descriptor_pool *cpools = batch->computePools ? batch->computePools : batch->computePoolInline;
    if (batch->computePoolCount && batch->computePoolRemSets >= 1) {
        int fits = 1;
        for (unsigned k = 0; k < RN_VK_DESC_TYPE_COUNT; k++) fits &= batch->computePoolRem[k] >= need[k];
        if (fits) {
            batch->computePoolRemSets--;
            for (unsigned k = 0; k < RN_VK_DESC_TYPE_COUNT; k++) batch->computePoolRem[k] -= need[k];
            return cpools[batch->computePoolCount - 1].handle;
        }
    }
    rn_descriptor_pool fresh;
    if (!compute_batch_pool_acquire(batch->vk, need, &fresh)) return VK_NULL_HANDLE;
    const unsigned curCap = batch->computePools ? batch->computePoolCap : 2u;
    if (batch->computePoolCount == curCap) {
        const unsigned nextCap = curCap * 2u;
        rn_descriptor_pool *grown = malloc((size_t)nextCap * sizeof(*grown));
        if (!grown) {
            compute_batch_pool_release(batch->vk, &fresh, 0);
            return VK_NULL_HANDLE;
        }
        memcpy(grown, cpools, (size_t)batch->computePoolCount * sizeof(*grown));
        if (batch->computePools) free(batch->computePools);
        batch->computePools = grown;
        batch->computePoolCap = nextCap;
        cpools = grown;
    }
    cpools[batch->computePoolCount++] = fresh;
    batch->computePoolRemSets = fresh.sets - 1u;
    for (unsigned k = 0; k < RN_VK_DESC_TYPE_COUNT; k++)
        batch->computePoolRem[k] = fresh.counts[k] - need[k];
    return fresh.handle;
}

void rn_vk_render_batch_compute_barrier(rn_vk_render_batch *batch) {
    if (!batch) return;
    if (batch->inComputeStream) batch->computeNeedsBarrier = 1;
}

int rn_vk_render_batch_dispatch_direct_ex(rn_vk_render_batch *batch, rn_vk_compute *c, const rn_vk_arg *args,
    const void *push, const uint32_t groups[3], const uint32_t grid[3], const uint32_t local[3], int concurrent) {
    if (!batch || batch->indirect || !c) return 3;
    if (c->nbind && !args) return 6;
    rn_vk *vk = batch->vk;
    batch_flush_transfer_stream(batch);
    region regs[8];
    unsigned nregs = 1;
    if (c->dyn) {
        const int invalid = compute_thread_regions(vk, c, grid, local, regs, &nregs);
        if (invalid) return invalid;
    } else {
        regs[0] = (region){.local = {local[0], local[1], local[2]}, .groups = {groups[0], groups[1], groups[2]}};
    }
    const int invalid = validate_compute_regions(vk, c, regs, nregs);
    if (invalid) return invalid;
    VkPipeline pipes[8];
    for (unsigned i = 0; i < nregs; i++)
        if (!(pipes[i] = pipeline_for(vk, c, regs[i].local))) return 5;
    rn_compute_atomic_buffers staged;
    const rn_vk_arg *shaderArgs = args;
    const int stage = prepare_compute_atomic_buffers(vk, c, &shaderArgs, &staged);
    if (stage) return stage;

    // Fast path: if consecutive push-descriptor dispatch binds the exact same compute pipeline,
    // single region pipeline, and buffer-only args with no atomics/heap/root-table, skip
    // descriptor write construction, CmdPushDescriptorSetKHR, and CmdBindPipeline completely.
    const int canSkipBind = c->pushDesc && nregs == 1 && !staged.count && !c->hasMipViews &&
        !c->usesHeap && !c->hasRootTable && batch->inComputeStream &&
        batch->lastComputeC == c && batch->lastComputePipe == pipes[0] &&
        batch->lastComputeArgCount == c->argCount && rn_vk_compute_uses_buffers_only(c) &&
        (!c->argCount || memcmp(batch->lastComputeArgs, shaderArgs, (size_t)c->argCount * sizeof(rn_vk_arg)) == 0);

    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorBufferInfo buffers[RN_VK_MAX_BINDINGS];
    VkDescriptorImageInfo images[RN_VK_MAX_BINDINGS];
    VkBufferView views[RN_VK_MAX_BINDINGS];
    VkWriteDescriptorSet writes[RN_VK_MAX_BINDINGS];
    rn_vk_image *up[RN_VK_MAX_BINDINGS], *down[RN_VK_MAX_BINDINGS];
    unsigned nup = 0, ndown = 0;
    vk->nStoreProxies = 0;
    int imgTouched = 0;
    if (!canSkipBind) {
        // Realize any lazy surface images bound to this dispatch before creating views in fill_writes.
        unsigned argCount = 0;
        int needsStoreProxy = 0;
        for (unsigned i = 0, ai = 0; i < c->nbind; i++) {
            const unsigned cnt = c->counts[i] ? c->counts[i] : 1;
            if (cnt > RN_VK_MAX_BINDINGS - ai) return 6;
            if (c->kinds[i] == RN_VK_SAMPLED_IMAGE || c->kinds[i] == RN_VK_STORAGE_IMAGE || c->kinds[i] == RN_VK_STORAGE_MIP_CHAIN) {
                for (unsigned j = 0; j < cnt; j++) {
                    rn_vk_image *im = shaderArgs[ai + j].image;
                    if (!im || im->isBufferView) continue;
                    rn_vk_image *root = im->base ? im->base : im;
                    if (!batch_realize_surface(batch, root)) return 2;
                    if ((c->kinds[i] == RN_VK_STORAGE_IMAGE || c->kinds[i] == RN_VK_STORAGE_MIP_CHAIN) &&
                        (!im->storage || (vk_force_store_proxy && im->storeProxy)))
                        needsStoreProxy = 1;
                }
            }
            ai += cnt;
            argCount = ai;
        }
        if (c->pushDesc) {
            if (c->nbind) {
                vk->asWriteUsed = 0;
                const int rc = fill_writes(vk, "compute", c->nbind, c->kinds, c->binds, c->counts, c->statics, NULL, shaderArgs,
                    VK_NULL_HANDLE, VK_NULL_HANDLE, buffers, images, views, writes, up, &nup, down, &ndown);
                if (rc) return rc;
            }
        } else {
            int cacheHit = 0;
            uint64_t descHash = 0;
            unsigned cacheSlot = 0;
            const int canCacheDesc = c->nbind && !needsStoreProxy && !staged.count && !c->hasRootTable;
            if (canCacheDesc) {
                descHash = hash_stage_args(vk, c->nbind, c->kinds, c->counts, c->isDyn, shaderArgs,
                    rn_hash_mix64(14695981039346656037ull, (uint64_t)(uintptr_t)c));
                cacheSlot = (unsigned)(descHash & (RN_VK_COMPUTE_DESC_CACHE_SIZE - 1u));
                if (batch->computeDescCache) {
                    for (unsigned p = 0; p < 4; p++) {
                        const rn_compute_desc_entry *e = &batch->computeDescCache[(cacheSlot + p) & (RN_VK_COMPUTE_DESC_CACHE_SIZE - 1u)];
                        if (!e->pipe) break;
                        if (e->pipe == c && e->hash == descHash && e->argCount == argCount &&
                            stage_args_equal(vk, c->nbind, c->kinds, c->counts, c->isDyn, e->args, shaderArgs)) {
                            set = e->set;
                            cacheHit = 1;
                            break;
                        }
                    }
                }
            }
            if (c->nbind && !cacheHit) {
                uint32_t counts[RN_VK_DESC_TYPE_COUNT] = {0};
                for (unsigned i = 0; i < c->nbind; i++) {
                    const unsigned cnt = c->counts[i] ? c->counts[i] : 1;
                    switch (c->kinds[i]) {
                    case RN_VK_BUFFER:               counts[c->isDyn[i] ? 8 : 0] += cnt; break;
                    case RN_VK_SAMPLED_IMAGE:        counts[1] += cnt; break;
                    case RN_VK_STORAGE_IMAGE:
                    case RN_VK_STORAGE_MIP_CHAIN:    counts[2] += cnt; break;
                    case RN_VK_SAMPLER:
                    case RN_VK_STATIC_SAMPLER:       counts[3] += cnt; break;
                    case RN_VK_INPUT_ATTACHMENT:     counts[4] += cnt; break;
                    case RN_VK_UNIFORM_TEXEL_BUFFER: counts[5] += cnt; break;
                    case RN_VK_STORAGE_TEXEL_BUFFER: counts[6] += cnt; break;
                    case RN_VK_UNIFORM_BUFFER:       counts[c->isDyn[i] ? 9 : 7] += cnt; break;
                    case RN_VK_TILE_ATTACHMENT:
                    case RN_VK_IMAGEBLOCK:
                    case RN_VK_SHADOW_STENCIL:       counts[2] += cnt; break;
                    case RN_VK_HANDLE_TABLE:
                    case RN_VK_SAMPLER_TABLE:
                    case RN_VK_ROOT_TABLE:
                    case RN_VK_FUNC_TABLE_DIR:
                    case RN_VK_EXEC_STATUS:
                    case RN_VK_TESS_FACTORS:
                    case RN_VK_VISIBLE_FUNC_TABLE:
                    case RN_VK_INTERSECTION_FUNC_TABLE: counts[0] += cnt; break;
                    case RN_VK_ACCELERATION_STRUCTURE: counts[10] += cnt; break;
                    default: return 6;
                    }
                }
                VkDescriptorPool pool = batch_acquire_compute_pool(batch, counts);
                if (!pool) return 2;
                const VkDescriptorSetAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                    .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &c->dsl};
                if (vk->AllocateDescriptorSets(vk->dev, &allocate, &set) != VK_SUCCESS) return 2;
                vk->asWriteUsed = 0;
                const int rc = fill_writes(vk, "compute", c->nbind, c->kinds, c->binds, c->counts, c->statics, c->isDyn, shaderArgs,
                    set, VK_NULL_HANDLE, buffers, images, views, writes, up, &nup, down, &ndown);
                if (rc) return rc;
                vk->UpdateDescriptorSets(vk->dev, c->nbind, writes, 0, NULL);
                if (canCacheDesc && !vk->nStoreProxies) {
                    if (!batch->computeDescCache)
                        batch->computeDescCache = calloc(RN_VK_COMPUTE_DESC_CACHE_SIZE, sizeof(*batch->computeDescCache));
                    if (batch->computeDescCache) {
                        unsigned target = cacheSlot;
                        for (unsigned p = 0; p < 4; p++) {
                            const unsigned idx = (cacheSlot + p) & (RN_VK_COMPUTE_DESC_CACHE_SIZE - 1u);
                            if (!batch->computeDescCache[idx].pipe) { target = idx; break; }
                        }
                        rn_compute_desc_entry *e = &batch->computeDescCache[target];
                        e->pipe = c;
                        e->set = set;
                        e->hash = descHash;
                        e->argCount = argCount;
                        memcpy(e->args, shaderArgs, (size_t)argCount * sizeof(rn_vk_arg));
                    }
                }
            }
        }
        for (unsigned i = 0; i < vk->nStoreProxies; i++)
            if (!batch_record_image_state(batch, vk->storeProxies[i].proxy)) return 2;
        const size_t prevChanged = batch->changedCount;
        if ((nup || ndown) && !batch_prepare_stream_images(batch, up, nup, down, ndown, 0)) return 2;
        rn_img_barrier_batch imgBarriers;
        imgBarriers.srcStage = 0; imgBarriers.dstStage = 0; imgBarriers.count = 0;
        for (unsigned i = 0; i < nup; i++) {
            rn_vk_image *root = up[i]->base ? up[i]->base : up[i];
            int isOut = 0;
            for (unsigned j = 0; j < ndown; j++) if ((down[j]->base ? down[j]->base : down[j]) == root) { isOut = 1; break; }
            batch_image_transition_queued(batch, &imgBarriers, root, isOut ? VK_IMAGE_LAYOUT_GENERAL : sampled_layout_for(root), 0);
        }
        img_barrier_batch_flush(vk, batch->cb, &imgBarriers);
        imgTouched = batch->changedCount > prevChanged;
    }

    int zeroedAny = 0;
    if (__atomic_load_n(&vk->unzeroedBuffers, __ATOMIC_RELAXED) &&
        !init_bound_buffers(vk, batch->cb, &batch->inits, c->nbind, c->kinds, c->counts, args, &zeroedAny)) return 2;
    // If any active batch-resident atomic mirror is referenced by a non-atomic descriptor in this
    // dispatch, flush active atomic mirrors back to GTT first so non-atomic descriptors see fresh data.
    if (batch->activeAtomicCount) {
        int needAtomicFlush = 0;
        for (unsigned i = 0, ai = 0; i < c->nbind && !needAtomicFlush; i++) {
            const unsigned cnt = c->counts[i] ? c->counts[i] : 1;
            const int isBuf = c->kinds[i] == RN_VK_BUFFER || c->kinds[i] == RN_VK_UNIFORM_BUFFER;
            const int isTexel = c->kinds[i] == RN_VK_STORAGE_TEXEL_BUFFER || c->kinds[i] == RN_VK_UNIFORM_TEXEL_BUFFER;
            if (isBuf || isTexel) {
                for (unsigned j = 0; j < cnt; j++) {
                    rn_vk_buffer *b = isBuf ? shaderArgs[ai + j].buffer
                        : (shaderArgs[ai + j].image ? shaderArgs[ai + j].image->bufBacking : NULL);
                    if (!b) continue;
                    for (unsigned k = 0; k < batch->activeAtomicCount; k++) {
                        if (batch->activeAtomicBufs[k] == b) { needAtomicFlush = 1; break; }
                    }
                    if (needAtomicFlush) break;
                }
            }
            ai += cnt;
        }
        if (needAtomicFlush) batch_flush_atomic_mirrors(batch);
    }
    if (vk->nStoreProxies != 0) {
        batch_flush_compute_stream(batch);
        store_proxies_blit(vk, batch->cb, 1);
        copy_compute_atomic_buffers(vk, batch->cb, &staged, 1);
        const VkMemoryBarrier input = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT};
        vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &input, 0, NULL, 0, NULL);
        if (c->usesHeap) rn_vk_heap_flush_dirty_images(vk, batch->cb);
        encode_compute_regions(vk, batch->cb, c, shaderArgs, set, c->pushDesc ? writes : NULL, 0, 0,
            NULL, NULL, NULL, NULL, pipes, push, regs, nregs);
        const VkMemoryBarrier toXfer = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
        vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toXfer, 0, NULL, 0, NULL);
        copy_compute_atomic_buffers(vk, batch->cb, &staged, 0);
        store_proxies_blit(vk, batch->cb, 0);
        batch->dirtyTransfer = 1;
        batch->dirtyCompute = 0;
        batch->dirtyGfx = 0;
        batch->dirtyGfxStorage = batch->dirtyGfxDepth = batch->dirtyGfxColorAll = batch->dirtyGfxColorCount = 0;
        batch->opCount++;
        return 0;
    }
    if (staged.count != 0) {
        // Keep compute atomic mirrors VRAM-resident across consecutive compute dispatches within
        // the same batch, copying GTT->VRAM once on first use and VRAM->GTT once when leaving
        // the compute stream (or if a subsequent dispatch expands a buffer's mirrored subrange).
        int needUpload[RN_VK_MAX_BINDINGS];
        unsigned uploadCount = 0;
        int rangeExpanded = 0;
        for (unsigned s = 0; s < staged.count; s++) {
            needUpload[s] = 1;
            for (unsigned k = 0; k < batch->activeAtomicCount; k++) {
                if (batch->activeAtomicBufs[k] == staged.originals[s]) {
                    if (staged.copyOff[s] >= batch->activeAtomicOff[k] &&
                        staged.copyEnd[s] <= batch->activeAtomicEnd[k]) {
                        needUpload[s] = 0;
                    } else {
                        rangeExpanded = 1;
                    }
                    break;
                }
            }
            if (needUpload[s]) uploadCount++;
        }
        if (rangeExpanded || batch->activeAtomicCount + uploadCount > RN_VK_MAX_BINDINGS) {
            batch_flush_atomic_mirrors(batch);
            for (unsigned s = 0; s < staged.count; s++) needUpload[s] = 1;
            uploadCount = staged.count;
        }
        if (uploadCount) {
            const VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
            vk->CmdPipelineBarrier(batch->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, NULL, 0, NULL);
            for (unsigned s = 0; s < staged.count; s++) {
                if (!needUpload[s]) continue;
                rn_vk_buffer *original = staged.originals[s];
                const uint64_t off = staged.copyOff[s];
                const uint64_t len = staged.copyEnd[s] > off ? (staged.copyEnd[s] - off) : original->size;
                if (len) {
                    const VkBufferCopy copy = {.srcOffset = off, .dstOffset = off, .size = len};
                    vk->CmdCopyBuffer(batch->cb, original->buf, original->atomicMirror->buf, 1, &copy);
                }
                batch->activeAtomicBufs[batch->activeAtomicCount] = original;
                batch->activeAtomicOff[batch->activeAtomicCount] = off;
                batch->activeAtomicEnd[batch->activeAtomicCount] = off + len;
                batch->activeAtomicCount++;
            }
            batch->dirtyTransfer = 1;
        }
    }
    // Scoped pre-dispatch barrier: avoid full ALL_COMMANDS|HOST L2 flushes between consecutive
    // compute dispatches, and allow MTLDispatchTypeConcurrent dispatches to overlap until a barrier.
    if (batch->dirtyGfx || batch->dirtyTransfer || imgTouched || zeroedAny) {
        VkPipelineStageFlags2 srcStage2 = 0;
        VkAccessFlags2 srcAccess2 = 0;
        if (batch->dirtyGfx) {
            srcStage2 |= VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
            srcAccess2 |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        }
        if (batch->dirtyTransfer || imgTouched || zeroedAny) {
            srcStage2 |= VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            srcAccess2 |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
        }
        if (batch->dirtyCompute) {
            srcStage2 |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            srcAccess2 |= VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        }
        rn_cmd_mem_barrier2(vk, batch->cb, srcStage2, srcAccess2,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT, 0);
        batch->dirtyGfx = 0;
        batch->dirtyGfxStorage = batch->dirtyGfxDepth = batch->dirtyGfxColorAll = batch->dirtyGfxColorCount = 0;
        batch->dirtyTransfer = 0;
        batch->dirtyCompute = 0;
        batch->computeNeedsBarrier = 0;
    } else if (batch->dirtyCompute && (!concurrent || !batch->inComputeStream || batch->computeNeedsBarrier)) {
        rn_cmd_mem_barrier2(vk, batch->cb,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT, 0);
        batch->computeNeedsBarrier = 0;
    }
    batch->inComputeStream = 1;
    if (c->nbind) {
        if (c->pushDesc) {
            if (!canSkipBind) {
                vk->CmdPushDescriptorSetKHR(batch->cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 0, c->nbind, writes);
                if (batch->lastComputePushValid && batch->lastComputePushPl != c->pl)
                    batch->lastComputePushValid = 0;
                batch->lastBoundComputePL = VK_NULL_HANDLE;
                batch->lastBoundComputeSet = VK_NULL_HANDLE;
                batch->lastBoundComputeDynCount = 0;
            }
        } else {
            uint32_t dynOffs[RN_VK_MAX_BINDINGS];
            if (c->dynCount) compute_collect_dyn_offsets(vk, c, shaderArgs, dynOffs);
            const int sameSet = batch->lastBoundComputePL == c->pl && batch->lastBoundComputeSet == set &&
                batch->lastBoundComputeDynCount == c->dynCount &&
                (!c->dynCount || memcmp(batch->lastBoundComputeDynOffs, dynOffs, c->dynCount * sizeof(uint32_t)) == 0);
            if (!sameSet) {
                vk->CmdBindDescriptorSets(batch->cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 0, 1, &set,
                    c->dynCount, c->dynCount ? dynOffs : NULL);
                if (batch->lastComputePushValid && batch->lastComputePushPl != c->pl)
                    batch->lastComputePushValid = 0;
                batch->lastBoundComputePL = c->pl;
                batch->lastBoundComputeSet = set;
                batch->lastBoundComputeDynCount = c->dynCount;
                if (c->dynCount) memcpy(batch->lastBoundComputeDynOffs, dynOffs, c->dynCount * sizeof(uint32_t));
            }
        }
    }
    if (c->usesHeap) {
        rn_vk_heap_flush_dirty_images(vk, batch->cb);
        VkDescriptorSet hset = rn_vk_heap_set(vk);
        if (hset) {
            vk->CmdBindDescriptorSets(batch->cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 2, 1, &hset, 0, NULL);
            if (batch->lastComputePushValid && batch->lastComputePushPl != c->pl)
                batch->lastComputePushValid = 0;
            if (batch->lastBoundComputePL && batch->lastBoundComputePL != c->pl) {
                batch->lastBoundComputePL = VK_NULL_HANDLE;
                batch->lastBoundComputeSet = VK_NULL_HANDLE;
                batch->lastBoundComputeDynCount = 0;
                batch->lastComputeC = NULL;
            }
        }
    }
    rn_vk_buffer *bSlotBufs[32];
    uint64_t bSlotOffsets[32];
    uint32_t bSlotTexLevels[32];
    uint64_t bRootBda = 0;
    if (c->npushFields || c->hasRootTable) {
        collect_compute_slot_info(c, shaderArgs, bSlotBufs, bSlotOffsets, bSlotTexLevels);
        if (c->hasRootTable) rn_vk_heap_prepare_root_table(vk, bSlotBufs, bSlotOffsets, 32, &bRootBda, NULL);
    }
    for (unsigned i = 0; i < nregs; i++) {
        if (batch->lastComputePipe != pipes[i]) {
            vk->CmdBindPipeline(batch->cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[i]);
            batch->lastComputePipe = pipes[i];
        }
        region r = regs[i];
        for (unsigned k = 0, ai = 0; c->hasMipViews && k < c->nbind; ai += c->counts[k] ? c->counts[k] : 1, k++)
            if (c->kinds[k] == RN_VK_STORAGE_MIP_CHAIN) r.pc[c->levelCountOffsets[k] / 4] = shaderArgs[ai].image->levels;
        uint8_t pbuf[128] = {0};
        const void *pSrc = NULL;
        uint32_t pBytes = 0;
        if (c->dyn && c->push) {
            const uint32_t cap = (c->hasMipViews || c->npushFields) ? (uint32_t)sizeof(r.pc) : 48u;
            pBytes = c->push <= cap ? c->push : cap;
            if (c->npushFields) {
                rn_vk_fill_push_fields(vk, (uint8_t *)r.pc, pBytes, c->npushFields, c->pushFields,
                    bRootBda, bSlotBufs, bSlotOffsets, bSlotTexLevels, 0, 0, 1, 1, 1);
            }
            pSrc = r.pc;
        } else if (c->push && c->npushFields) {
            pBytes = c->push <= 128u ? c->push : 128u;
            if (push) memcpy(pbuf, push, pBytes);
            rn_vk_fill_push_fields(vk, pbuf, pBytes, c->npushFields, c->pushFields,
                bRootBda, bSlotBufs, bSlotOffsets, bSlotTexLevels, 0, 0, 1, 1, 1);
            pSrc = pbuf;
        } else if (c->push && push) {
            pBytes = c->push;
            pSrc = push;
        }
        if (pSrc && pBytes) {
            const int samePush = batch->lastComputePushValid && batch->lastComputePushPl == c->pl &&
                batch->lastComputePushLen == pBytes && pBytes <= 128 &&
                memcmp(batch->lastComputePushData, pSrc, pBytes) == 0;
            if (!samePush) {
                vk->CmdPushConstants(batch->cb, c->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, pBytes, pSrc);
                if (batch->lastBoundComputePL && batch->lastBoundComputePL != c->pl) {
                    batch->lastBoundComputePL = VK_NULL_HANDLE;
                    batch->lastBoundComputeSet = VK_NULL_HANDLE;
                    batch->lastBoundComputeDynCount = 0;
                    batch->lastComputeC = NULL;
                }
                if (pBytes <= 128) {
                    batch->lastComputePushValid = 1;
                    batch->lastComputePushPl = c->pl;
                    batch->lastComputePushLen = pBytes;
                    memcpy(batch->lastComputePushData, pSrc, pBytes);
                } else {
                    batch->lastComputePushValid = 0;
                }
            }
        }
        vk->CmdDispatch(batch->cb, regs[i].groups[0], regs[i].groups[1], regs[i].groups[2]);
    }
    batch->dirtyCompute = 1;
    if (c->pushDesc && nregs == 1 && !staged.count && !c->hasMipViews &&
        !c->usesHeap && !c->hasRootTable && rn_vk_compute_uses_buffers_only(c)) {
        if (!canSkipBind) {
            batch->lastComputeC = c;
            batch->lastComputeArgCount = c->argCount;
            if (c->argCount) memcpy(batch->lastComputeArgs, shaderArgs, (size_t)c->argCount * sizeof(rn_vk_arg));
        }
    } else {
        batch->lastComputeC = NULL;
    }
    batch->opCount++;
    return 0;
}

int rn_vk_render_batch_dispatch_direct(rn_vk_render_batch *batch, rn_vk_compute *c, const rn_vk_arg *args,
    const void *push, const uint32_t groups[3], const uint32_t grid[3], const uint32_t local[3]) {
    return rn_vk_render_batch_dispatch_direct_ex(batch, c, args, push, groups, grid, local, 0);
}

int rn_vk_compute_can_batch_indirect(const rn_vk_compute *c) {
    for (unsigned i = 0; i < c->nbind; i++)
        if (c->kinds[i] != RN_VK_BUFFER && c->kinds[i] != RN_VK_UNIFORM_BUFFER &&
            c->kinds[i] != RN_VK_SAMPLER && c->kinds[i] != RN_VK_STATIC_SAMPLER) return 0;
    return 1;
}

int rn_vk_render_batch_dispatch_indirect(rn_vk_render_batch *batch, rn_vk_compute *c, const rn_vk_arg *args,
    const void *push, const uint32_t local[3], rn_vk_buffer *indirect, uint64_t offset) {
    if (!batch || batch->slot || batch->indirect) return 3;
    if (!indirect || offset % 4 || offset > indirect->size || sizeof(VkDispatchIndirectCommand) > indirect->size - offset) return 4;
    rn_vk *vk = batch->vk;
    const int native = c->dyn && (c->push == 32 || c->hasMipViews);
    const uint32_t regionBytes = c->dyn && c->push ? (native ? 32 : 48) : 0;
    if (!(local[0] && local[1] && local[2]) ||
        (c->spec && !rn_vk_compute_local_size_fits(vk, c, local)) ||
        (native && (local[0] > 1024 || local[1] > 1024 || local[2] > 1024))) return 5;
    // A private allocation with its initial clear still pending has no
    // producer. An empty dispatch should not clear the entire allocation.
    if (indirect->needsZero) return 0;
    if (regionBytes > c->push || (regionBytes == 48 && c->push != 48)) {
        vk_err(vk, "unsupported indirect dispatch region (%u push bytes)", c->push);
        return 5;
    }
    if (!indirect_dispatch_create(vk)) return 2;
    if (regionBytes && !indirect_pipeline_layout(vk, c)) {
        vk_err(vk, "the translated indirect dispatch block could not be bound");
        return 5;
    }
    const VkPipeline pipeline = pipeline_for_mode(vk, c, local, regionBytes != 0);
    if (!pipeline) return 5;
    rn_compute_atomic_buffers staged;
    const rn_vk_arg *shaderArgs = args;
    const int stage = prepare_compute_atomic_buffers(vk, c, &shaderArgs, &staged);
    if (stage) return stage;

    VkDescriptorBufferInfo bi[RN_VK_MAX_BINDINGS];
    VkDescriptorImageInfo ii[RN_VK_MAX_BINDINGS];
    VkBufferView views[RN_VK_MAX_BINDINGS];
    VkWriteDescriptorSet writes[RN_VK_MAX_BINDINGS];
    rn_vk_image *up[RN_VK_MAX_BINDINGS], *down[RN_VK_MAX_BINDINGS];
    unsigned nup = 0, ndown = 0;
    vk->nStoreProxies = 0;
    batch_flush_compute_stream(batch);
    batch_flush_transfer_stream(batch);
    if (c->nbind) {
        vk->asWriteUsed = 0;
        const int rc = fill_writes(vk, "compute", c->nbind, c->kinds, c->binds, c->counts, c->statics, c->isDyn, shaderArgs,
            c->pushDesc ? VK_NULL_HANDLE : c->ds, VK_NULL_HANDLE, bi, ii, views, writes, up, &nup, down, &ndown);
        if (rc) return rc;
        if (!c->pushDesc) vk->UpdateDescriptorSets(vk->dev, c->nbind, writes, 0, NULL);
    }
    for (unsigned i = 0; i < vk->nStoreProxies; i++)
        if (!batch_record_image_state(batch, vk->storeProxies[i].proxy)) return 2;
    if ((nup || ndown) && !batch_prepare_render_images(batch, up, nup, down, ndown)) return 2;
    for (unsigned i = 0; i < nup; i++) {
        rn_vk_image *root = up[i]->base ? up[i]->base : up[i];
        int isOut = 0;
        for (unsigned j = 0; j < ndown; j++) if ((down[j]->base ? down[j]->base : down[j]) == root) { isOut = 1; break; }
        batch_image_transition(batch, root, isOut ? VK_IMAGE_LAYOUT_GENERAL : sampled_layout_for(root), 0);
    }

    rn_indirect_dispatch *id = &vk->indirect;
    const VkDeviceSize alignment = rn_vk_storage_offset_alignment(vk);
    const VkDeviceSize sourceOffset = offset / alignment * alignment;
    const VkDescriptorBufferInfo source = {indirect->buf, sourceOffset, offset - sourceOffset + sizeof(VkDispatchIndirectCommand)};
    const VkWriteDescriptorSet sourceWrite = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = id->prepareSet, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &source};
    vk->UpdateDescriptorSets(vk->dev, 1, &sourceWrite, 0, NULL);
    if (__atomic_load_n(&vk->unzeroedBuffers, __ATOMIC_RELAXED) &&
        !init_bound_buffers(vk, batch->cb, &batch->inits, c->nbind, c->kinds, c->counts, args, NULL)) return 2;
    batch->indirect = 1;
    for (unsigned i = 0, ai = 0; i < c->nbind; ai += c->counts[i], i++) {
        if (c->kinds[i] == RN_VK_STORAGE_MIP_CHAIN) {
            uint32_t *region = (uint32_t *)((uint8_t *)id->scratch->map + id->regionOffset);
            region[c->levelCountOffsets[i] / 4] = args[ai].image->levels;
        }
    }
    VkCommandBuffer cb = batch->cb;
    store_proxies_blit(vk, cb, 1);
    copy_compute_atomic_buffers(vk, cb, &staged, 1);
    const VkMemoryBarrier readable = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &readable, 0, NULL, 0, NULL);
    const uint32_t params[] = {
        (uint32_t)((offset - sourceOffset) / 4), id->regionOffset / 4, regionBytes, local[0], local[1], local[2],
        vk->maxComputeGroupCount[0], vk->maxComputeGroupCount[1], vk->maxComputeGroupCount[2],
        UINT32_MAX / local[0], UINT32_MAX / local[1], UINT32_MAX / local[2],
    };
    vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, id->pipeline);
    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, id->prepareLayout, 0, 1, &id->prepareSet, 0, NULL);
    vk->CmdPushConstants(cb, id->prepareLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), params);
    vk->CmdDispatch(cb, 1, 1, 1);
    const VkMemoryBarrier prepared = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_HOST_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        0, 1, &prepared, 0, NULL, 0, NULL);
    const VkPipelineLayout layout = regionBytes ? c->indirectLayout : c->pl;
    if (c->usesHeap) rn_vk_heap_flush_dirty_images(vk, cb);
    vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    if (c->nbind) {
        if (c->pushDesc) {
            vk->CmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, c->nbind, writes);
        } else {
            uint32_t dynOffs[RN_VK_MAX_BINDINGS];
            if (c->dynCount) compute_collect_dyn_offsets(vk, c, shaderArgs, dynOffs);
            vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &c->ds,
                c->dynCount, c->dynCount ? dynOffs : NULL);
        }
    }
    if (c->usesHeap && !regionBytes) {
        VkDescriptorSet hset = rn_vk_heap_set(vk);
        if (hset) vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 2, 1, &hset, 0, NULL);
    }
    if (regionBytes) {
        vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 1, 1, &id->regionSet, 0, NULL);
    } else if (c->push && c->npushFields) {
        rn_vk_buffer *slotBufs[32];
        uint64_t slotOffsets[32];
        uint32_t slotTexLevels[32];
        uint64_t rootBda = 0;
        collect_compute_slot_info(c, shaderArgs, slotBufs, slotOffsets, slotTexLevels);
        if (c->hasRootTable) rn_vk_heap_prepare_root_table(vk, slotBufs, slotOffsets, 32, &rootBda, NULL);
        uint8_t pbuf[128] = {0};
        const uint32_t pbytes = c->push <= 128u ? c->push : 128u;
        if (push) memcpy(pbuf, push, pbytes);
        rn_vk_fill_push_fields(vk, pbuf, pbytes, c->npushFields, c->pushFields,
            rootBda, slotBufs, slotOffsets, slotTexLevels, 0, 0, 1, 1, 1);
        vk->CmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, pbytes, pbuf);
    } else if (c->push && push) {
        vk->CmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, c->push, push);
    }
    vk->CmdDispatchIndirect(cb, id->scratch->buf, 0);
    const VkMemoryBarrier output = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &output, 0, NULL, 0, NULL);
    copy_compute_atomic_buffers(vk, cb, &staged, 0);
    store_proxies_blit(vk, cb, 0);
    batch->lastComputeC = NULL;
    batch->lastComputePipe = VK_NULL_HANDLE;
    batch->lastComputePushValid = 0;
    batch->dirtyCompute = 0;
    batch->dirtyTransfer = 1;
    batch->opCount++;
    return 0;
}

int rn_vk_dispatch_indirect(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push,
    const uint32_t local[3], rn_vk_buffer *indirect, uint64_t offset) {
    store_proxies_prepare(vk, c, args);
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 3;
    const int rc = rn_vk_render_batch_dispatch_indirect(batch, c, args, push, local, indirect, offset);
    if (rc) { rn_vk_render_batch_abort(batch); return rc; }
    return rn_vk_render_batch_finish(batch);
}

static int image_mipmap_blit_support(const rn_vk_image *image) {
    if (!image || image->isBufferView || image->aspect != VK_IMAGE_ASPECT_COLOR_BIT || image->samples != VK_SAMPLE_COUNT_1_BIT) return -1;
    if (image->levels < 2) return 1;
    const rn_vk_image *root = image->base ? image->base : image;
    return root->linearBlit && root->texel == image->texel && rn_vk_format_block_dim(root->format) == 1;
}

int rn_vk_image_mipmaps_can_encode(const rn_vk_image *image) {
    return image && image->levels > 1 && image_mipmap_blit_support(image) == 1;
}

int rn_vk_render_batch_generate_mipmaps(rn_vk_render_batch *batch, rn_vk_image *image) {
    if (!batch) return -1;
    const int supported = image_mipmap_blit_support(image);
    if (supported <= 0 || image->levels < 2) return supported;
    rn_vk_image *root = image->base ? image->base : image;
    if (!batch_realize_surface(batch, root)) return -1;
    batch_flush_compute_stream(batch);
    const size_t prevChanged = batch->changedCount;
    if (!batch_prepare_stream_images(batch, &image, 1, &image, 1, 1)) return -1;
    if (batch->changedCount > prevChanged) batch->transferWrittenOverflow = 1;
    // Queue into the batch's wavefront mipmap list so back-to-back uploads + mipmap calls
    // across distinct textures overlap their uploads and generate each mip level in parallel.
    if (batch->pendingMipCount >= RN_VK_PENDING_MIPS_MAX || batch_has_pending_mip(batch, root))
        batch_flush_pending_mipmaps(batch);
    batch->pendingMipImages[batch->pendingMipCount] = image;
    batch->pendingMipRoots[batch->pendingMipCount] = root;
    batch->pendingMipCount++;
    batch->opCount++;
    return 1;
}

int rn_vk_generate_mipmaps(rn_vk *vk, rn_vk_image *image) {
    if (!vk || !image || image->aspect != VK_IMAGE_ASPECT_COLOR_BIT || image->samples != VK_SAMPLE_COUNT_1_BIT) return 0;
    if (image->levels < 2) return 1;
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 0;
    const int encoded = rn_vk_render_batch_generate_mipmaps(batch, image);
    if (encoded <= 0) { rn_vk_render_batch_abort(batch); return 0; }
    return rn_vk_render_batch_finish(batch) == 0;
}

int rn_vk_render_batch_copy_buffer(rn_vk_render_batch *batch, rn_vk_buffer *src, uint64_t src_off,
                                   rn_vk_buffer *dst, uint64_t dst_off, uint64_t size) {
    if (!batch || !src || !dst || src_off > src->size || size > src->size - src_off ||
        dst_off > dst->size || size > dst->size - dst_off) return -1;
    if (!size) return 1;
    rn_vk *vk = batch->vk;
    VkCommandBuffer cb = batch->cb;
    // Overlapping copy within the same buffer is disallowed by vkCmdCopyBuffer.
    if (src == dst && src_off < dst_off + size && dst_off < src_off + size) return 0;
    batch_flush_compute_stream(batch);
    int zeroed = 0;
    if (!init_buffer(vk, cb, &batch->inits, src, 0, &zeroed) ||
        !init_buffer(vk, cb, &batch->inits, dst, dst_off == 0 && size == dst->size, &zeroed)) return -1;
    if (zeroed) batch->transferWrittenOverflow = 1;
    batch_begin_transfer_op(batch, src, dst);
    VkBufferCopy region = {.srcOffset = src_off, .dstOffset = dst_off, .size = size};
    vk->CmdCopyBuffer(cb, src->buf, dst->buf, 1, &region);
    batch->opCount++;
    return 1;
}

static int batch_try_copy_regions_ex(rn_vk_render_batch *batch, rn_vk_buffer *src, rn_vk_buffer *dst,
                                     const rn_vk_buffer_copy_region *regions, unsigned count, int allowExternal) {
    if (!batch || !src || !dst || !regions || count < 2 || count > RN_VK_BUFFER_COPY_REGIONS ||
        !src->buf || !dst->buf || src->buf == dst->buf || src->heap || dst->heap ||
        (!allowExternal && (src->externalHost || dst->externalHost)) ||
        src->needsZero || dst->needsZero) return 0;
    VkBufferCopy copies[RN_VK_BUFFER_COPY_REGIONS];
    uint64_t end = 0;
    for (unsigned i = 0; i < count; i++) {
        const rn_vk_buffer_copy_region r = regions[i];
        if (!r.size || ((r.src_off | r.dst_off | r.size) & 3u) || r.dst_off < end ||
            r.src_off > src->size || r.size > src->size - r.src_off ||
            r.dst_off > dst->size || r.size > dst->size - r.dst_off) return 0;
        copies[i] = (VkBufferCopy){r.src_off, r.dst_off, r.size};
        end = r.dst_off + r.size;
    }
    // The regions have no internal dependencies. Keep normal whole-buffer
    // ordering against every operation before and after this command.
    batch_begin_transfer_op(batch, src, dst);
    batch->vk->CmdCopyBuffer(batch->cb, src->buf, dst->buf, count, copies);
    batch->opCount++;
    return 1;
}

int rn_vk_render_batch_try_copy_regions(rn_vk_render_batch *batch, rn_vk_buffer *src, rn_vk_buffer *dst,
                                        const rn_vk_buffer_copy_region *regions, unsigned count) {
    return batch_try_copy_regions_ex(batch, src, dst, regions, count, 0);
}

int rn_vk_render_batch_try_copy_regions_non_alias(rn_vk_render_batch *batch, rn_vk_buffer *src, rn_vk_buffer *dst,
                                                  const rn_vk_buffer_copy_region *regions, unsigned count) {
    return batch_try_copy_regions_ex(batch, src, dst, regions, count, 1);
}

int rn_vk_buffer_copy(rn_vk *vk, rn_vk_buffer *src, uint64_t src_off, rn_vk_buffer *dst, uint64_t dst_off, uint64_t size) {
    if (!vk || !src || !dst) return 0;
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 0;
    const int encoded = rn_vk_render_batch_copy_buffer(batch, src, src_off, dst, dst_off, size);
    if (encoded <= 0) { rn_vk_render_batch_abort(batch); return 0; }
    return rn_vk_render_batch_finish(batch) == 0;
}

int rn_vk_render_batch_fill_buffer(rn_vk_render_batch *batch, rn_vk_buffer *dst, uint64_t dst_off,
                                   uint64_t size, uint8_t value, rn_vk_buffer **out_scratch) {
    if (out_scratch) *out_scratch = NULL;
    if (!batch || !dst || dst_off > dst->size || size > dst->size - dst_off) return -1;
    if (!size) return 1;
    rn_vk *vk = batch->vk;
    VkCommandBuffer cb = batch->cb;
    // VK_WHOLE_SIZE rounds down to words and extends to the allocation,
    // not the requested length of a pooled buffer. Only fill explicit words.
    uint64_t head = (4u - (dst_off & 3u)) & 3u;
    if (head > size) head = size;
    const uint64_t wordBytes = (size - head) & ~UINT64_C(3);
    const uint64_t tail = size - head - wordBytes;
    rn_vk_buffer *scratch = NULL;
    if (head || tail) {
        if (!out_scratch) return 0;
        scratch = rn_vk_upload_acquire(vk, 8);
        if (!scratch) return -1;
        memset(rn_vk_buffer_contents(scratch), value, 8);
    }
    batch_flush_compute_stream(batch);
    int zeroed = 0;
    if (!init_buffer(vk, cb, &batch->inits, dst, dst_off == 0 && size == dst->size, &zeroed)) {
        if (scratch) rn_vk_upload_release(vk, scratch);
        return -1;
    }
    if (zeroed) batch->transferWrittenOverflow = 1;
    batch_begin_transfer_op(batch, NULL, dst);
    if (wordBytes) vk->CmdFillBuffer(cb, dst->buf, dst_off + head, wordBytes, (uint32_t)value * 0x01010101u);
    if (scratch) {
        if (wordBytes) {
            // Sub-word head/tail copies can share a 64B cache line with CmdFillBuffer.
            VkBufferMemoryBarrier bb = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = dst->buf, .offset = dst_off, .size = size};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 0, NULL, 1, &bb, 0, NULL);
        }
        VkBufferCopy regions[2];
        uint32_t nr = 0;
        if (head) regions[nr++] = (VkBufferCopy){0, dst_off, head};
        if (tail) regions[nr++] = (VkBufferCopy){4, dst_off + head + wordBytes, tail};
        vk->CmdCopyBuffer(cb, scratch->buf, dst->buf, nr, regions);
        *out_scratch = scratch;
    }
    batch->opCount++;
    return 1;
}

typedef struct {
    VkBufferImageCopy region;
    int coversBuffer;
} rn_buffer_image_copy;

// The VkBufferImageCopy of one buffer<->image region of `view`, from its own (view-relative) level and slice. -1: invalid for this view; 0: valid but not one direct copy
// (unaligned or unrepresentable offset or pitch; the caller repacks). Multisampled images, buffer views and 2D slices of a 3D image are never copied here.
static int buffer_image_copy_layout_aspect(const rn_vk_image *view, uint32_t rel_level, uint32_t rel_slice,
                                           uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
                                           const rn_vk_buffer *buf, uint64_t off, uint64_t bpr, uint64_t bpi,
                                           uint32_t aspect_sel, rn_buffer_image_copy *out) {
    if (!view || !buf || !w || !h || !d) return -1;
    const rn_vk_image *root = view->base ? view->base : view;
    if (view->isBufferView || root->isBufferView || view->samples != VK_SAMPLE_COUNT_1_BIT || root->samples != VK_SAMPLE_COUNT_1_BIT ||
        rel_level >= view->levels || rel_slice >= view->layers) return -1;
    uint32_t level, slice;
    if (__builtin_add_overflow(view->level, rel_level, &level) || __builtin_add_overflow(view->layer, rel_slice, &slice) ||
        level >= root->levels || slice >= root->layers) return -1;
    if (is_3d_slice_view(view)) return -1;   // no Z mapping for a slice view of a 3D image
    if (aspect_sel != RN_VK_BLIT_ASPECT_DEFAULT && aspect_sel != RN_VK_BLIT_ASPECT_DEPTH && aspect_sel != RN_VK_BLIT_ASPECT_STENCIL) return -1;
    VkImageAspectFlags aspect = root->aspect;
    unsigned texel = root->texel;
    const VkImageAspectFlags both = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (aspect == both) {
        if (aspect_sel == RN_VK_BLIT_ASPECT_DEPTH) {
            if (!(view->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return -1;
            if (root->format == RN_VK_DEPTH24_STENCIL8 && root->fmt != VK_FORMAT_D24_UNORM_S8_UINT) return -1;   // emulated on D32S8: no silent reinterpretation
            aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            texel = 4u;
        } else if (aspect_sel == RN_VK_BLIT_ASPECT_STENCIL) {
            if (!(view->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) return -1;
            aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
            texel = 1u;
        } else {
            return -1;
        }
    } else if (aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        if (aspect_sel != RN_VK_BLIT_ASPECT_DEFAULT || view->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return -1;
    } else {
        if ((aspect_sel == RN_VK_BLIT_ASPECT_DEPTH && aspect != VK_IMAGE_ASPECT_DEPTH_BIT) ||
            (aspect_sel == RN_VK_BLIT_ASPECT_STENCIL && aspect != VK_IMAGE_ASPECT_STENCIL_BIT) || !(view->aspect & aspect)) return -1;
    }
    const VkExtent3D e = mip_extent(root, level);
    if (ox > e.width || w > e.width - ox || oy > e.height || h > e.height - oy || oz > e.depth || d > e.depth - oz) return -1;
    const uint32_t bd = rn_vk_format_block_dim(root->format);
    if (!bd || !texel || (ox % bd) || (oy % bd)) return -1;
    const uint32_t bw = (w - 1) / bd + 1, bh = (h - 1) / bd + 1;
    const uint64_t rowBytes = (uint64_t)bw * texel;
    if (bpr < rowBytes) return -1;
    uint64_t span = 0, last = 0;
    if (__builtin_mul_overflow((uint64_t)(bh - 1), bpr, &span) || __builtin_add_overflow(span, rowBytes, &span) ||
        (d > 1 && bpi < span) || __builtin_mul_overflow((uint64_t)(d - 1), bpi, &last) ||
        __builtin_add_overflow(last, span, &last) || off > buf->size || last > buf->size - off) return -1;
    // Vulkan VkBufferImageCopy requires bufferOffset aligned to texel block size (and 4 for depth/stencil),
    // and bufferRowLength / bufferImageHeight as exact multiples of block size / row pitch.
    const uint64_t offAlign = aspect == VK_IMAGE_ASPECT_COLOR_BIT ? texel : 4u;       // every depth or stencil copy needs a 4-aligned buffer offset
    if ((off % offAlign) != 0 || (bpr % texel) != 0) return 0;
    const uint64_t rowBlocks = bpr / texel;
    if (rowBlocks > UINT32_MAX / bd) return 0;
    uint32_t imgHeight = 0;
    if (d > 1) {
        if ((bpi % bpr) != 0) return 0;
        const uint64_t imgBlocks = bpi / bpr;
        if (imgBlocks > UINT32_MAX / bd) return 0;
        imgHeight = (uint32_t)(imgBlocks * bd);
    }
    // Reaching the last byte is insufficient: every intervening row and
    // depth slice must be packed. Leave depth/stencil padding conservative.
    out->coversBuffer = aspect == VK_IMAGE_ASPECT_COLOR_BIT && !off && last == buf->size &&
        (bh == 1 || bpr == rowBytes) && (d == 1 || bpi == span);
    out->region = (VkBufferImageCopy){
        .bufferOffset = off,
        .bufferRowLength = (uint32_t)(rowBlocks * bd),
        .bufferImageHeight = imgHeight,
        .imageSubresource = {aspect, level, slice, 1},
        .imageOffset = {(int32_t)ox, (int32_t)oy, (int32_t)oz},
        .imageExtent = {w, h, d}
    };
    return 1;
}

int rn_vk_buffer_image_copy_can_encode(const rn_vk_image *image, uint32_t level, uint32_t slice,
    uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
    const rn_vk_buffer *buffer, uint64_t off, uint64_t bpr, uint64_t bpi, uint32_t aspect_sel) {
    rn_buffer_image_copy copy;
    // Vulkan limits the row length in bytes to a signed 32-bit value.
    return bpr <= INT32_MAX &&
        buffer_image_copy_layout_aspect(image, level, slice, ox, oy, oz, w, h, d, buffer, off, bpr, bpi, aspect_sel, &copy) == 1;
}

static int batch_prepare_copy_images(rn_vk_render_batch *batch, rn_vk_image *src, rn_vk_image *dst,
                                     VkOffset3D origin, VkExtent3D size) {
    // Validated extents equal to the single subresource imply zero origin.
    // A full replacement has no use for the destination's pending upload.
    // Still save its state for abort and schedule the usual host readback.
    const int plain = dst->dirty && !dst->dirtyEnd && !dst->dirtyRectCount && !dst->base &&
        dst->levels == 1 && dst->layers == 1 && dst->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        dst->samples == VK_SAMPLE_COUNT_1_BIT && dst->stage && !dst->surfId && !dst->hostmem &&
        !dst->heap && !dst->isSparse && !dst->sharedDirectBuf && (!src || (!src->base && src->img != dst->img));
    const int replace = plain && size.width == dst->w && size.height == dst->h && size.depth == dst->d;
    const uint64_t pixels = (uint64_t)dst->w * dst->h;
    const int border = plain && !replace && dst->d == 1 && pixels >= 256u * 256u &&
        (uint64_t)size.width * size.height >= pixels - pixels / 2 &&
        !(dst->texel & 3u) && rn_vk_format_block_dim(dst->format) == 1;
    if ((replace || border) && !batch_record_image_state(batch, dst)) return 0;
    if (border) {
        // Reuse the sparse upload path for the non-overwritten pixels. A
        // failure to store all four strips leaves the full upload pending.
        const uint32_t x = origin.x, y = origin.y, right = x + size.width, bottom = y + size.height;
        if ((!y || add_dirty_rect(dst, 0, 0, dst->w, y)) &&
            (bottom == dst->h || add_dirty_rect(dst, 0, bottom, dst->w, dst->h)) &&
            (!x || add_dirty_rect(dst, 0, y, x, bottom)) &&
            (right == dst->w || add_dirty_rect(dst, right, y, dst->w, bottom)))
            dst->dirtyEnd = dst->h;
        else
            dst->dirtyRectCount = 0;
    }
    rn_vk_image *in[2];
    unsigned count = 0;
    if (src) in[count++] = src;
    if (!replace) in[count++] = dst;
    // A copy that covers a one-level, one-layer image leaves nothing of it unwritten; any other destination keeps what
    // the copy leaves alone, which is zeros when nothing was written yet. A source nobody wrote reads as zeros too.
    const rn_vk_image *droot = dst->base ? dst->base : dst;
    const int whole = droot->levels == 1 && droot->layers == 1 &&
        size.width == droot->w && size.height == droot->h && size.depth == droot->d;
    if (src && whole && !batch_images_in_ex(batch, &src, 1, 0, 1)) return 0;
    if (!batch_prepare_stream_images(batch, in, count, &dst, 1, !whole)) return 0;
    if (replace) clear_image_upload(dst);
    return 1;
}

int rn_vk_render_batch_copy_buffer_to_image_aspect(rn_vk_render_batch *batch, rn_vk_buffer *src, uint64_t src_off,
                                                   uint64_t bpr, uint64_t bpi, rn_vk_image *dst, uint32_t level, uint32_t slice,
                                                   uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
                                                   uint32_t aspect_sel) {
    if (!batch || !src || !dst) return -1;
    rn_vk *vk = batch->vk;
    rn_vk_image *root = dst->base ? dst->base : dst;
    rn_buffer_image_copy copy;
    const int valid = buffer_image_copy_layout_aspect(dst, level, slice, ox, oy, oz, w, h, d, src, src_off, bpr, bpi, aspect_sel, &copy);
    if (valid <= 0) return valid;
    if (!batch_realize_surface(batch, root)) return -1;
    batch_flush_compute_stream(batch);
    int zeroed = 0;
    if (!init_buffer(vk, batch->cb, &batch->inits, src, 0, &zeroed)) return -1;
    const size_t prevChanged = batch->changedCount;
    if (!batch_prepare_copy_images(batch, NULL, dst, copy.region.imageOffset, copy.region.imageExtent)) return -1;
    if (zeroed || batch->changedCount > prevChanged) batch->transferWrittenOverflow = 1;
    batch_begin_transfer_op(batch, src, root);
    batch_image_transition(batch, root, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0);
    vk->CmdCopyBufferToImage(batch->cb, src->buf, root->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy.region);
    batch->opCount++;
    return 1;
}

int rn_vk_render_batch_copy_buffer_to_image(rn_vk_render_batch *batch, rn_vk_buffer *src, uint64_t src_off,
                                            uint64_t bpr, uint64_t bpi, rn_vk_image *dst, uint32_t level, uint32_t slice,
                                            uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d) {
    return rn_vk_render_batch_copy_buffer_to_image_aspect(batch, src, src_off, bpr, bpi, dst, level, slice, ox, oy, oz, w, h, d, RN_VK_BLIT_ASPECT_DEFAULT);
}

int rn_vk_render_batch_copy_image_to_buffer_aspect(rn_vk_render_batch *batch, rn_vk_image *src, uint32_t level, uint32_t slice,
                                                   uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
                                                   rn_vk_buffer *dst, uint64_t dst_off, uint64_t bpr, uint64_t bpi,
                                                   uint32_t aspect_sel) {
    if (!batch || !src || !dst) return -1;
    rn_vk *vk = batch->vk;
    rn_vk_image *root = src->base ? src->base : src;
    rn_buffer_image_copy copy;
    const int valid = buffer_image_copy_layout_aspect(src, level, slice, ox, oy, oz, w, h, d, dst, dst_off, bpr, bpi, aspect_sel, &copy);
    if (valid <= 0) return valid;
    if (!batch_realize_surface(batch, root)) return -1;
    batch_flush_compute_stream(batch);
    int zeroed = 0;
    if (!init_buffer(vk, batch->cb, &batch->inits, dst, copy.coversBuffer, &zeroed)) return -1;
    const size_t prevChanged = batch->changedCount;
    if (!batch_images_in_ex(batch, &src, 1, 0, 1)) return -1;
    if (zeroed || batch->changedCount > prevChanged) batch->transferWrittenOverflow = 1;
    batch_begin_transfer_op(batch, root, dst);
    batch_image_transition(batch, root, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0);
    vk->CmdCopyImageToBuffer(batch->cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->buf, 1, &copy.region);
    batch->opCount++;
    return 1;
}

int rn_vk_render_batch_copy_image_to_buffer(rn_vk_render_batch *batch, rn_vk_image *src, uint32_t level, uint32_t slice,
                                            uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
                                            rn_vk_buffer *dst, uint64_t dst_off, uint64_t bpr, uint64_t bpi) {
    return rn_vk_render_batch_copy_image_to_buffer_aspect(batch, src, level, slice, ox, oy, oz, w, h, d, dst, dst_off, bpr, bpi, RN_VK_BLIT_ASPECT_DEFAULT);
}

// ---------------------------------------------------------------------------------------------------------------------------------------- timestamp counter pools

struct rn_vk_counter_pool {
    VkQueryPool qp;
    uint32_t count;
};

rn_vk_counter_pool *rn_vk_counter_pool_create(rn_vk *vk, uint32_t sample_count) {
    if (!vk || !sample_count || !vk->timestampValidBits || !vk->CreateQueryPool) return NULL;
    rn_vk_counter_pool *pool = calloc(1, sizeof(*pool));
    if (!pool) return NULL;
    VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = sample_count};
    if (vk->CreateQueryPool(vk->dev, &info, NULL, &pool->qp) != VK_SUCCESS) { free(pool); return NULL; }
    pool->count = sample_count;
    return pool;
}

void rn_vk_counter_pool_destroy(rn_vk *vk, rn_vk_counter_pool *pool) {
    if (!pool || !vk || vk->quarantined) return;
    if (pool->qp && vk->DestroyQueryPool) vk->DestroyQueryPool(vk->dev, pool->qp, NULL);
    free(pool);
}

uint32_t rn_vk_counter_pool_count(const rn_vk_counter_pool *pool) { return pool ? pool->count : 0; }

int rn_vk_render_batch_write_timestamp(rn_vk_render_batch *batch, rn_vk_counter_pool *pool, uint32_t index, int bottom_of_pipe) {
    if (!batch || !pool || index >= pool->count || !batch->vk->CmdResetQueryPool || !batch->vk->CmdWriteTimestamp) return 0;
    rn_vk *vk = batch->vk;
    vk->CmdResetQueryPool(batch->cb, pool->qp, index, 1);
    vk->CmdWriteTimestamp(batch->cb, bottom_of_pipe ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool->qp, index);
    batch->opCount++;
    return 1;
}

int rn_vk_render_batch_resolve_counters(rn_vk_render_batch *batch, rn_vk_counter_pool *pool, uint32_t first, uint32_t count,
    rn_vk_buffer *dst, uint64_t dst_offset) {
    if (!batch || !pool || !dst || !count || first >= pool->count || count > pool->count - first ||
        (dst_offset & 7) || dst_offset > dst->size || (uint64_t)count * 8u > dst->size - dst_offset ||
        !batch->vk->CmdCopyQueryPoolResults) return 0;
    rn_vk *vk = batch->vk;
    batch_flush_compute_stream(batch);
    batch_flush_transfer_stream(batch);
    int zeroed = 0;
    if (!init_buffer(vk, batch->cb, &batch->inits, dst, !dst_offset && (uint64_t)count * 8u == dst->size, &zeroed))
        return 0;
    if (zeroed) rn_cmd_mem_barrier2(vk, batch->cb,
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 0);
    vk->CmdCopyQueryPoolResults(batch->cb, pool->qp, first, count, dst->buf, dst_offset, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    rn_cmd_mem_barrier2(vk, batch->cb,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, 0);
    batch->opCount++;
    return 1;
}

int rn_vk_counter_pool_read(rn_vk *vk, rn_vk_counter_pool *pool, uint32_t first, uint32_t count, uint64_t *out_timestamps_ns) {
    if (!vk || !pool || !out_timestamps_ns || !count || first >= pool->count || count > pool->count - first || !vk->GetQueryPoolResults) return 0;
    VkResult r = vk->GetQueryPoolResults(vk->dev, pool->qp, first, count, (size_t)count * sizeof(uint64_t),
        out_timestamps_ns, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    if (r != VK_SUCCESS) return 0;
    const double period = vk->timestampPeriod > 0.0f ? (double)vk->timestampPeriod : 1.0;
    for (uint32_t i = 0; i < count; i++)
        out_timestamps_ns[i] = (uint64_t)((double)(out_timestamps_ns[i] & vk->timestampMask) * period);
    return 1;
}

// The host clock the GPU timestamps are calibrated against. CLOCK_UPTIME_RAW is the macOS clock of
// mach_absolute_time; other hosts use the monotonic clock the rest of the backend measures with.
static uint64_t rn_uptime_raw_ns(void) {
#ifdef __APPLE__
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    return rn_profile_now();
#endif
}

int rn_vk_sample_timestamps(rn_vk *vk, uint64_t *cpu_ns, uint64_t *gpu_ns) {
    if (!vk || vk->deviceFailed || !vk->timestampValidBits) return 0;
    if (vk->GetCalibratedTimestamps && !atomic_load_explicit(&vk->calibratedTimestampsFailed, memory_order_relaxed)) {
        VkCalibratedTimestampInfoKHR info = {
            .sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,
            .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR,
        };
        uint64_t raw = 0, maxDev = 0;
        const uint64_t c0 = rn_uptime_raw_ns();
        const VkResult cr = vk->GetCalibratedTimestamps(vk->dev, 1, &info, &raw, &maxDev);
        const uint64_t c1 = rn_uptime_raw_ns();
        if (cr == VK_SUCCESS && raw != 0) {
            if (cpu_ns) *cpu_ns = c0 + ((c1 - c0) / 2);
            if (gpu_ns) *gpu_ns = raw & vk->timestampMask;
            return 1;
        }
        atomic_store_explicit(&vk->calibratedTimestampsFailed, 1, memory_order_relaxed);
    }
    if (!vk->CreateQueryPool || !vk->GetQueryPoolResults) return 0;
    uint64_t c0 = rn_uptime_raw_ns();
    lock_record(vk);
    lock_submit(vk);
    if (!vk->sampleQuery) {
        VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 1};
        if (vk->CreateQueryPool(vk->dev, &info, NULL, &vk->sampleQuery) != VK_SUCCESS) {
            unlock_submit(vk);
            unlock_record(vk);
            return 0;
        }
    }
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    int ok = 0;
    uint64_t raw = 0;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) == VK_SUCCESS) {
        if (vk->BeginCommandBuffer(cb, &cbb) == VK_SUCCESS) {
            vk->CmdResetQueryPool(cb, vk->sampleQuery, 0, 1);
            vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk->sampleQuery, 0);
            if (vk->EndCommandBuffer(cb) == VK_SUCCESS && (fence = fence_acquire(vk)) != VK_NULL_HANDLE) {
                uint64_t serial = 0;
                if (submit_command(vk, "timestamp", cb, fence, &serial) == VK_SUCCESS) {
                    int executed = 0;
                    if (wait_command(vk, "timestamp", fence, serial, &executed) == 0 && executed &&
                        vk->GetQueryPoolResults(vk->dev, vk->sampleQuery, 0, 1, sizeof(raw), &raw, sizeof(raw),
                            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
                        ok = 1;
                    }
                    fence_release(vk, fence, executed);
                } else {
                    fence_release(vk, fence, 0);
                }
            }
        }
        vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    }
    unlock_submit(vk);
    unlock_record(vk);
    if (!ok) return 0;
    uint64_t c1 = rn_uptime_raw_ns();
    if (cpu_ns) *cpu_ns = c0 + ((c1 - c0) / 2);
    if (gpu_ns) *gpu_ns = raw & vk->timestampMask;
    return 1;
}

// The validated VkImageCopy regions of one image-to-image copy between views (relative level and slice), with nothing recorded and nothing realized. -1: invalid; 0: valid colour copy
// whose source and destination overlap (the caller falls back); 1: `out[0..*count)` is ready. A depth/stencil copy needs the same Metal format, aspect and backing VkFormat on both
// views and is one region per plane the view holds (a stencil-only view copies exactly the stencil plane); overlapping depth, stencil or multisampled copies are invalid.
static int image_copy_regions(const rn_vk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, uint32_t sz,
                              const rn_vk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz,
                              uint32_t w, uint32_t h, uint32_t d, VkImageCopy out[2], uint32_t *count) {
    *count = 0;
    if (!src || !dst || !w || !h || !d) return -1;
    const rn_vk_image *sroot = src->base ? src->base : src, *droot = dst->base ? dst->base : dst;
    if (src->isBufferView || dst->isBufferView || sroot->isBufferView || droot->isBufferView) return -1;
    if (sl >= src->levels || ss >= src->layers || dl >= dst->levels || ds >= dst->layers) return -1;
    uint32_t slevel, sslice, dlevel, dslice;
    if (__builtin_add_overflow(src->level, sl, &slevel) || __builtin_add_overflow(src->layer, ss, &sslice) ||
        __builtin_add_overflow(dst->level, dl, &dlevel) || __builtin_add_overflow(dst->layer, ds, &dslice) ||
        slevel >= sroot->levels || sslice >= sroot->layers || dlevel >= droot->levels || dslice >= droot->layers) return -1;
    if (is_3d_slice_view(src) || is_3d_slice_view(dst)) return -1;                      // no Z mapping for a plane of a volume here
    if (src->samples != dst->samples || sroot->samples != droot->samples) return -1;
    const int depthStencil = sroot->aspect != VK_IMAGE_ASPECT_COLOR_BIT || droot->aspect != VK_IMAGE_ASPECT_COLOR_BIT;
    const uint32_t sbd = rn_vk_format_block_dim(sroot->format), dbd = rn_vk_format_block_dim(droot->format);
    if (!sbd || sbd != dbd) return -1;
    VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    if (depthStencil) {
        const VkImageAspectFlags planes = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        aspects = src->aspect;
        if (src->aspect != dst->aspect || src->format != dst->format || sroot->fmt != droot->fmt || !aspects || (aspects & ~planes) ||
            (aspects & ~sroot->aspect) || (aspects & ~droot->aspect)) return -1;
    } else if (sroot->texel != droot->texel || sroot->aspect != droot->aspect) {
        return -1;
    }
    if ((sx % sbd) || (sy % sbd) || (dx % dbd) || (dy % dbd) || sx > INT32_MAX || sy > INT32_MAX || sz > INT32_MAX || dx > INT32_MAX || dy > INT32_MAX || dz > INT32_MAX) return -1;
    const VkExtent3D se = mip_extent(sroot, slevel), de = mip_extent(droot, dlevel);
    // Metal sizes a compressed copy in whole blocks: on a level whose size is not a multiple of the block (every level
    // under 4x4), the size that covers the last block reaches past the level's last texel. Vulkan wants the extent to
    // stop at that texel, so it is brought back to the edge here; the checks below then see an ordinary edge copy.
    if (sbd > 1) {
        if (!(w % sbd) && sx < se.width && w > se.width - sx && w - (se.width - sx) < sbd) w = se.width - sx;
        if (!(h % sbd) && sy < se.height && h > se.height - sy && h - (se.height - sy) < sbd) h = se.height - sy;
    }
    if (sx > se.width || w > se.width - sx || sy > se.height || h > se.height - sy || sz > se.depth || d > se.depth - sz ||
        dx > de.width || w > de.width - dx || dy > de.height || h > de.height - dy || dz > de.depth || d > de.depth - dz) return -1;
    // a compressed partial block is allowed only at the end edge of both images
    if (sbd > 1 && ((w % sbd && !(sx + w == se.width && dx + w == de.width)) || (h % sbd && !(sy + h == se.height && dy + h == de.height)))) return -1;
    const int sameBacking = sroot == droot || (sroot->img && sroot->img == droot->img);
    if (sameBacking && slevel == dlevel && sslice == dslice &&
        sx < dx + w && dx < sx + w && sy < dy + h && dy < sy + h && sz < dz + d && dz < sz + d) {
        return depthStencil || sroot->samples != VK_SAMPLE_COUNT_1_BIT ? -1 : 0;
    }
    const VkImageAspectFlags list[2] = {depthStencil ? (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) : aspects, depthStencil ? (aspects & VK_IMAGE_ASPECT_STENCIL_BIT) : 0};
    for (int k = 0; k < 2; k++) {
        if (!list[k]) continue;
        out[(*count)++] = (VkImageCopy){
            .srcSubresource = {list[k], slevel, sslice, 1}, .srcOffset = {(int32_t)sx, (int32_t)sy, (int32_t)sz},
            .dstSubresource = {list[k], dlevel, dslice, 1}, .dstOffset = {(int32_t)dx, (int32_t)dy, (int32_t)dz}, .extent = {w, h, d}};
    }
    return 1;
}

int rn_vk_image_copy_can_encode(const rn_vk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, uint32_t sz,
    const rn_vk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz, uint32_t w, uint32_t h, uint32_t d) {
    VkImageCopy regions[2];
    uint32_t count;
    return image_copy_regions(src, sl, ss, sx, sy, sz, dst, dl, ds, dx, dy, dz, w, h, d, regions, &count) == 1;
}

int rn_vk_render_batch_copy_image_subresource(rn_vk_render_batch *batch, rn_vk_image *src, uint32_t sl, uint32_t ss,
                                              uint32_t sx, uint32_t sy, uint32_t sz, rn_vk_image *dst, uint32_t dl,
                                              uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz,
                                              uint32_t w, uint32_t h, uint32_t d) {
    if (!batch || !src || !dst) return -1;
    rn_vk *vk = batch->vk;
    VkImageCopy regions[2];
    uint32_t nregions = 0;
    const int valid = image_copy_regions(src, sl, ss, sx, sy, sz, dst, dl, ds, dx, dy, dz, w, h, d, regions, &nregions);
    if (!w || !h || !d) return 1;
    if (valid <= 0) return valid;
    rn_vk_image *sroot = src->base ? src->base : src;
    rn_vk_image *droot = dst->base ? dst->base : dst;
    if (!batch_realize_surface(batch, sroot) || !batch_realize_surface(batch, droot)) return -1;
    batch_flush_compute_stream(batch);
    const size_t prevChanged = batch->changedCount;
    if (!batch_prepare_copy_images(batch, src, dst, regions[0].dstOffset, regions[0].extent)) return -1;
    if (batch->changedCount > prevChanged) batch->transferWrittenOverflow = 1;
    batch_begin_transfer_op(batch, sroot, droot);
    if (sroot == droot) {
        batch_image_transition(batch, sroot, VK_IMAGE_LAYOUT_GENERAL, 0);
        vk->CmdCopyImage(batch->cb, sroot->img, VK_IMAGE_LAYOUT_GENERAL, droot->img, VK_IMAGE_LAYOUT_GENERAL, nregions, regions);
    } else {
        batch_image_transition(batch, sroot, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0);
        batch_image_transition(batch, droot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0);
        vk->CmdCopyImage(batch->cb, sroot->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, droot->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nregions, regions);
    }
    batch->opCount++;
    return 1;
}

// A transfer clear converts in the backing image's format and always clears the
// full subresource. A render pass converts in the attachment view's format
// (including channel order and sRGB) and respects a smaller renderArea.
static int prepare_view_clears(rn_vk *vk, const rn_vk_target *targets, unsigned nt,
    const rn_vk_depth_target *depth, uint32_t areaW, uint32_t areaH) {
    for (unsigned i = 0; i < nt; i++) {
        rn_vk_image *im = targets[i].image;
        if (!im || !targets[i].clear || im->clearPass) continue;
        const int partial = (areaW && areaW < im->w) || (areaH && areaH < im->h);
        if (!partial && (!im->base || im->fmt == im->base->fmt)) continue;
        VkImageView av = image_attachment_view(vk, im);
        if (!av) { vk_err(vk, "could not create the attachment view for clear %u", i); return 0; }
        const rn_vk_render desc = {.nt = 1, .fmts = {im->fmt}, .samples = im->samples};
        VkRenderPass pass = create_render_pass(vk, &desc, 1);
        if (!pass) { vk_err(vk, "could not create the clear pass for attachment view %u", i); return 0; }
        VkFramebufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = pass, .attachmentCount = 1, .pAttachments = &av,
            .width = im->w, .height = im->h, .layers = im->layers};
        VkFramebuffer framebuffer;
        if (vk->CreateFramebuffer(vk->dev, &info, NULL, &framebuffer) != VK_SUCCESS) {
            vk->DestroyRenderPass(vk->dev, pass, NULL);
            vk_err(vk, "could not create the clear framebuffer for attachment view %u", i);
            return 0;
        }
        im->clearFramebuffer = framebuffer;
        im->clearPass = pass;
    }
    if (depth && depth->image && (depth->clear_depth || depth->clear_stencil)) {
        rn_vk_image *dim = depth->image;
        const int partial = (areaW && areaW < dim->w) || (areaH && areaH < dim->h);
        if (partial && !dim->clearPass && vk->CmdClearAttachments) {
            VkImageView av = image_attachment_view(vk, dim);
            if (!av) { vk_err(vk, "could not create the attachment view for partial depth clear"); return 0; }
            const rn_vk_render desc = {.depthFormat = dim->fmt, .samples = dim->samples};
            VkRenderPass pass = create_render_pass(vk, &desc, 0);
            if (!pass) { vk_err(vk, "could not create the clear pass for partial depth clear"); return 0; }
            VkFramebufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                .renderPass = pass, .attachmentCount = 1, .pAttachments = &av,
                .width = dim->w, .height = dim->h, .layers = dim->layers};
            VkFramebuffer framebuffer;
            if (vk->CreateFramebuffer(vk->dev, &info, NULL, &framebuffer) != VK_SUCCESS) {
                vk->DestroyRenderPass(vk->dev, pass, NULL);
                vk_err(vk, "could not create the clear framebuffer for partial depth clear");
                return 0;
            }
            dim->clearFramebuffer = framebuffer;
            dim->clearPass = pass;
        }
    }
    return 1;
}

static int rn_format_is_integer(int format) {
    switch (format) {
    case RN_VK_R8U: case RN_VK_RG8U: case RN_VK_RGBA8U:
    case RN_VK_R16U: case RN_VK_RG16U: case RN_VK_RGBA16U:
    case RN_VK_R32U: case RN_VK_RG32U: case RN_VK_RGBA32U:
    case RN_VK_RGB10A2U:
    case RN_VK_R8I: case RN_VK_RG8I: case RN_VK_RGBA8I:
    case RN_VK_R16I: case RN_VK_RG16I: case RN_VK_RGBA16I:
    case RN_VK_R32I: case RN_VK_RG32I: case RN_VK_RGBA32I:
        return 1;
    default:
        return 0;
    }
}

static void fill_clear_color(int format, const float color[4], VkClearColorValue *out) {
    switch (format) {
    case RN_VK_R8U: case RN_VK_RG8U: case RN_VK_RGBA8U:
    case RN_VK_R16U: case RN_VK_RG16U: case RN_VK_RGBA16U:
    case RN_VK_R32U: case RN_VK_RG32U: case RN_VK_RGBA32U:
    case RN_VK_RGB10A2U:
        for (int c = 0; c < 4; c++) out->uint32[c] = color[c] > 0.0f ? (uint32_t)color[c] : 0u;
        break;
    case RN_VK_R8I: case RN_VK_RG8I: case RN_VK_RGBA8I:
    case RN_VK_R16I: case RN_VK_RG16I: case RN_VK_RGBA16I:
    case RN_VK_R32I: case RN_VK_RG32I: case RN_VK_RGBA32I:
        for (int c = 0; c < 4; c++) out->int32[c] = (int32_t)color[c];
        break;
    default:
        memcpy(out->float32, color, sizeof(out->float32));
        break;
    }
}

// A freshly allocated or recycled image backed by slab/pool VRAM holds stale
// contents from earlier allocations. Before a partial renderArea pass touches
// only [0..AW, 0..AH), zero-clear any target that was uninitialized (no prior
// GPU content, no dirty host upload, not hostmem) so stale VRAM never leaks
// outside the renderArea.
static int zero_init_uninitialized_targets(rn_vk *vk, VkCommandBuffer cb,
    const rn_vk_target *targets, unsigned nt, const rn_vk_depth_target *depth,
    uint8_t colorMask, int clearDepth) {
    int cleared = 0;
    for (unsigned i = 0; i < nt; i++) {
        if (!(colorMask & (1u << i))) continue;
        rn_vk_image *im = targets[i].image;
        if (!im) continue;
        rn_vk_image *root = im->base ? im->base : im;
        if (root->hostmem || root->samples != VK_SAMPLE_COUNT_1_BIT ||
            !root->img || !vk->CmdClearColorImage) continue;
        image_transition(vk, cb, root, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1);
        const VkClearColorValue zero = {0};
        const VkImageSubresourceRange rg = image_range(root);
        vk->CmdClearColorImage(cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &rg);
        cleared = 1;
    }
    if (clearDepth && depth && depth->image) {
        rn_vk_image *root = depth->image->base ? depth->image->base : depth->image;
        if (!root->hostmem && root->samples == VK_SAMPLE_COUNT_1_BIT &&
            root->img && vk->CmdClearDepthStencilImage) {
            image_transition(vk, cb, root, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1);
            const VkClearDepthStencilValue zero = {0.0f, 0u};
            const VkImageSubresourceRange rg = image_range(root);
            vk->CmdClearDepthStencilImage(cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &rg);
            cleared = 1;
        }
    }
    return cleared;
}

// A pre-clear can change an initialized attachment's layout before the draw
// loop records it. Track that first transition so abort restores the real layout.
static void clear_attachments(rn_vk_render_batch *batch, const rn_vk_target *targets, unsigned nt,
    const rn_vk_depth_target *depth, uint32_t areaW, uint32_t areaH) {
    rn_vk *vk = batch->vk;
    VkCommandBuffer cb = batch->cb;
    int clears = depth && (depth->clear_depth || depth->clear_stencil);
    for (unsigned i = 0; i < nt; i++) if (targets[i].image) clears |= targets[i].clear != 0;
    if (!clears) return;
    VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        0, 1, &before, 0, NULL, 0, NULL);
    for (unsigned i = 0; i < nt; i++) {
        if (!targets[i].image || !targets[i].clear) continue;
        rn_vk_image *im = targets[i].image;
        const uint32_t cw = (areaW && areaW < im->w) ? areaW : im->w;
        const uint32_t ch = (areaH && areaH < im->h) ? areaH : im->h;
        const int partial = (cw < im->w || ch < im->h);
        VkClearValue clear;
        fill_clear_color(im->format, targets[i].color, &clear.color);
        if (im->clearPass) {
            batch_image_transition(batch, im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, !partial && !im->base);
            VkRenderPassBeginInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .renderPass = im->clearPass, .framebuffer = im->clearFramebuffer,
                .renderArea = {{0, 0}, {cw, ch}}, .clearValueCount = 1, .pClearValues = &clear};
            vk->CmdBeginRenderPass(cb, &info, VK_SUBPASS_CONTENTS_INLINE);
            vk->CmdEndRenderPass(cb);
        } else {
            batch_image_transition(batch, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0);
            VkImageSubresourceRange rg = image_range(im);
            vk->CmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear.color, 1, &rg);
        }
    }
    if (depth && depth->image && (depth->clear_depth || depth->clear_stencil)) {
        rn_vk_image *dim = depth->image;
        const uint32_t cw = (areaW && areaW < dim->w) ? areaW : dim->w;
        const uint32_t ch = (areaH && areaH < dim->h) ? areaH : dim->h;
        const int partial = (cw < dim->w || ch < dim->h);
        VkImageAspectFlags aspect = (depth->clear_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (depth->clear_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        VkClearDepthStencilValue value = {depth->depth, depth->stencil};
        if (partial && dim->clearPass && vk->CmdClearAttachments) {
            batch_image_transition(batch, dim, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0);
            VkRenderPassBeginInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .renderPass = dim->clearPass, .framebuffer = dim->clearFramebuffer,
                .renderArea = {{0, 0}, {cw, ch}}};
            vk->CmdBeginRenderPass(cb, &info, VK_SUBPASS_CONTENTS_INLINE);
            VkClearAttachment att = {.aspectMask = aspect, .clearValue = {.depthStencil = value}};
            VkClearRect rect = {.rect = {{0, 0}, {cw, ch}}, .baseArrayLayer = 0, .layerCount = dim->layers};
            vk->CmdClearAttachments(cb, 1, &att, 1, &rect);
            vk->CmdEndRenderPass(cb);
        } else {
            batch_image_transition(batch, dim, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0);
            VkImageSubresourceRange range = image_range(dim);
            range.aspectMask = aspect;
            vk->CmdClearDepthStencilImage(cb, dim->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
        }
    }
}

static void resolve_attachments(rn_vk *vk, VkCommandBuffer cb, const rn_vk_target *targets, unsigned nt) {
    int resolves = 0;
    for (unsigned i = 0; i < nt; i++) {
        rn_vk_image *dst = targets[i].resolve, *src = targets[i].image;
        if (!dst || !src) continue;
        image_transition(vk, cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0);
        image_transition(vk, cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1);
        VkImageResolve copy = {.srcSubresource = image_subresource(src),
            .dstSubresource = image_subresource(dst), .extent = {src->w, src->h, 1}};
        vk->CmdResolveImage(cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        resolves = 1;
    }
    if (resolves) {
        rn_cmd_mem_barrier2(vk, cb,
            VK_PIPELINE_STAGE_2_RESOLVE_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, 0);
    }
}

// One plane's requested mode against what the device supports: NONE for a disabled plane, an error (never a substitute) for a mode it lacks or does not know.
static int resolve_bit_of(uint32_t mode, VkResolveModeFlags supported, VkResolveModeFlagBits *out) {
    *out = VK_RESOLVE_MODE_NONE;
    if (mode == RN_VK_RESOLVE_NONE) return 1;
    const VkResolveModeFlagBits want = mode == 0 ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : mode == 1 ? VK_RESOLVE_MODE_MIN_BIT : mode == 2 ? VK_RESOLVE_MODE_MAX_BIT : VK_RESOLVE_MODE_NONE;
    if (want == VK_RESOLVE_MODE_NONE || !(supported & want)) return 0;
    *out = want;
    return 1;
}

// The modes of a depth/stencil resolve, exactly as asked: a plane the image lacks or the caller disables is NONE; an unsupported or unknown mode, both planes NONE, and a
// combination the device's independentResolve rules refuse are errors. Used before anything is recorded and again when the pass is built.
static int depth_resolve_modes(const rn_vk *vk, const rn_vk_depth_target *depth, VkResolveModeFlagBits *dm, VkResolveModeFlagBits *sm) {
    *dm = *sm = VK_RESOLVE_MODE_NONE;
    if (!vk || !depth || !depth->image || !depth->resolve) return 0;
    const rn_vk_image *src = depth->image;
    if ((src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && !resolve_bit_of(depth->depth_resolve_mode, vk->supportedDepthResolveModes, dm)) return 0;
    if ((src->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && !resolve_bit_of(depth->stencil_resolve_mode, vk->supportedStencilResolveModes, sm)) return 0;
    if (*dm == VK_RESOLVE_MODE_NONE && *sm == VK_RESOLVE_MODE_NONE) return 0;
    if (fmt_has_depth_and_stencil(depth->resolve->fmt) && *dm != *sm) {   // the rule is about the format of the resolve attachment, not the source view
        if (*dm == VK_RESOLVE_MODE_NONE || *sm == VK_RESOLVE_MODE_NONE) return vk->independentResolve || vk->independentResolveNone;
        return vk->independentResolve != 0;
    }
    return 1;
}

static int resolve_depth_stencil(rn_vk_render_batch *batch, const rn_vk_depth_target *depth) {
    if (!depth || !depth->image || !depth->resolve) return 1;
    rn_vk *vk = batch->vk;
    const int useDyn = rn_vk_supports_dynamic_rendering(vk);
    if (!vk->depthStencilResolve || (!useDyn && (!vk->CreateRenderPass2 || !vk->CmdBeginRenderPass2 || !vk->CmdEndRenderPass2))) return 0;
    rn_vk_image *src = depth->image, *dst = depth->resolve;
    VkResolveModeFlagBits dMode, sMode;
    if (!depth_resolve_modes(vk, depth, &dMode, &sMode)) return 0;
    batch_image_transition(batch, src, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0);
    batch_image_transition(batch, dst, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0);
    if (useDyn) {
        VkImageView views[2] = {image_attachment_view(vk, src), image_attachment_view(vk, dst)};
        if (!views[0] || !views[1]) return 0;
        rn_cmd_mem_barrier2(vk, batch->cb,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, 0);
        VkRenderingAttachmentInfo dAtt = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = views[0],
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .resolveMode = dMode,
            .resolveImageView = dMode != VK_RESOLVE_MODE_NONE ? views[1] : VK_NULL_HANDLE,
            .resolveImageLayout = dMode != VK_RESOLVE_MODE_NONE ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = (depth->discard || depth->discard_depth) ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
        };
        VkRenderingAttachmentInfo sAtt = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = views[0],
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .resolveMode = sMode,
            .resolveImageView = sMode != VK_RESOLVE_MODE_NONE ? views[1] : VK_NULL_HANDLE,
            .resolveImageLayout = sMode != VK_RESOLVE_MODE_NONE ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = (depth->discard || depth->discard_stencil) ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
        };
        VkRenderingInfo ri = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = {{0, 0}, {src->w, src->h}},
            .layerCount = src->layers ? src->layers : 1u,
            .pDepthAttachment = fmt_has_depth(src->fmt) ? &dAtt : NULL,
            .pStencilAttachment = fmt_has_stencil(src->fmt) ? &sAtt : NULL,
        };
        vk->CmdBeginRendering(batch->cb, &ri);
        vk->CmdEndRendering(batch->cb);
        rn_cmd_mem_barrier2(vk, batch->cb,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT |
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0);
        return 1;
    }
    VkAttachmentDescription2 atts[2] = {
        {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, .format = src->fmt, .samples = src->samples,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = depth->discard ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .stencilStoreOp = depth->discard ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL},
        // a plane that is not resolved keeps what the destination holds: LOAD and STORE, not DONT_CARE
        {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, .format = dst->fmt, .samples = dst->samples,
         .loadOp = (fmt_has_depth(dst->fmt) && dMode == VK_RESOLVE_MODE_NONE) ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = (fmt_has_stencil(dst->fmt) && sMode == VK_RESOLVE_MODE_NONE) ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL},
    };
    VkAttachmentReference2 dsRef = {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, .attachment = 0, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkAttachmentReference2 resRef = {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, .attachment = 1, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescriptionDepthStencilResolve dsResolve = {
        .sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE,
        .depthResolveMode = dMode, .stencilResolveMode = sMode, .pDepthStencilResolveAttachment = &resRef
    };
    VkSubpassDescription2 sub = {
        .sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, .pNext = &dsResolve,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .pDepthStencilAttachment = &dsRef
    };
    VkRenderPassCreateInfo2 rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2,
        .attachmentCount = 2, .pAttachments = atts, .subpassCount = 1, .pSubpasses = &sub
    };
    VkRenderPass rp = VK_NULL_HANDLE;
    if (vk->CreateRenderPass2(vk->dev, &rpci, NULL, &rp) != VK_SUCCESS) return 0;
    VkImageView views[2] = {image_attachment_view(vk, src), image_attachment_view(vk, dst)};
    if (!views[0] || !views[1]) {
        vk->DestroyRenderPass(vk->dev, rp, NULL);
        return 0;
    }
    VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp,
        .attachmentCount = 2, .pAttachments = views, .width = src->w, .height = src->h, .layers = src->layers};
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (vk->CreateFramebuffer(vk->dev, &fbi, NULL, &fb) != VK_SUCCESS) {
        vk->DestroyRenderPass(vk->dev, rp, NULL);
        return 0;
    }
    rn_cmd_mem_barrier2(vk, batch->cb,
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, 0);
    VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp,
        .framebuffer = fb, .renderArea = {{0, 0}, {src->w, src->h}}};
    VkSubpassBeginInfo sbi = {.sType = VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO, .contents = VK_SUBPASS_CONTENTS_INLINE};
    VkSubpassEndInfo sei = {.sType = VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
    vk->CmdBeginRenderPass2(batch->cb, &rbi, &sbi);
    vk->CmdEndRenderPass2(batch->cb, &sei);
    rn_cmd_mem_barrier2(vk, batch->cb,
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT |
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0);
    batch->passes[batch->count].resolvePass = rp;
    batch->passes[batch->count].resolveFramebuffer = fb;
    return 1;
}

#ifdef RN_VK_CARET_TRACE
#include "rn_vk_caret.inc"
#endif

// A pass without draws still clears and resolves attachments.
static int clear_targets(rn_vk_render_batch *batch, const rn_vk_target *targets, unsigned nt,
    const rn_vk_depth_target *depth, uint32_t areaW, uint32_t areaH) {
    batch_flush_compute_stream(batch);
    batch_flush_transfer_stream(batch);
    rn_vk *vk = batch->vk;
    VkCommandBuffer cb = batch->cb;
    rn_vk_image *in[18], *out[18], *disc[9];
    unsigned nin = 0, nout = 0, ndisc = 0;
    for (unsigned i = 0; i < nt; i++) {
        if (!targets[i].image) continue;
        in[nin++] = targets[i].image;
        if (targets[i].resolve) {
            in[nin++] = targets[i].resolve;
            out[nout++] = targets[i].resolve;
            if (!targets[i].discard) out[nout++] = targets[i].image;
            else disc[ndisc++] = targets[i].image;
        } else if (!targets[i].discard) out[nout++] = targets[i].image;
        else disc[ndisc++] = targets[i].image;
    }
    if (depth) {
        in[nin++] = depth->image;
        if (depth->resolve) {
            in[nin++] = depth->resolve;
            out[nout++] = depth->resolve;
            if (!depth->discard) out[nout++] = depth->image;
            else disc[ndisc++] = depth->image;
        } else if (!depth->discard) out[nout++] = depth->image;
        else disc[ndisc++] = depth->image;
    }
    uint8_t uninitColorMask = 0;
    int uninitDepth = 0;
    for (unsigned i = 0; i < nt; i++) {
        rn_vk_image *im = targets[i].image;
        if (!im) continue;
        const int partial = (areaW && areaW < im->w) || (areaH && areaH < im->h);
        const rn_vk_image *root = im->base ? im->base : im;
        if (!root->initialized && !root->dirty && !root->hostmem &&
            (partial || (!targets[i].clear && !targets[i].load_dont_care)))
            uninitColorMask |= (uint8_t)(1u << i);
    }
    if (depth && depth->image) {
        const int partial = (areaW && areaW < depth->image->w) || (areaH && areaH < depth->image->h);
        const rn_vk_image *root = depth->image->base ? depth->image->base : depth->image;
        const int needD = (depth->image->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && !depth->clear_depth && !depth->load_dont_care_depth;
        const int needS = (depth->image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && !depth->clear_stencil && !depth->load_dont_care_stencil;
        if (!root->initialized && !root->dirty && !root->hostmem && (partial || needD || needS))
            uninitDepth = 1;
    }
#ifdef RN_VK_CARET_TRACE
    const unsigned tracePass = caret_begin(batch, targets, nt, depth, areaW, areaH, 0, 0);
    if (tracePass) caret_emit(tracePass, "clear_only zero_mask=%u zero_depth=%d", uninitColorMask, uninitDepth);
#endif
    const size_t prevReadback = batch->readbackCount;
    if (!prepare_view_clears(vk, targets, nt, depth, areaW, areaH) || !batch_schedule_readback_mode(batch, disc, ndisc, 1) ||
        !batch_prepare_render_images(batch, in, nin, out, nout)) {
        batch->readbackCount = prevReadback;
#ifdef RN_VK_CARET_TRACE
        if (tracePass) caret_emit(tracePass, "end rc=2");
#endif
        return 2;
    }
    if (uninitColorMask || uninitDepth)
        zero_init_uninitialized_targets(vk, cb, targets, nt, depth, uninitColorMask, uninitDepth);
    clear_attachments(batch, targets, nt, depth, areaW, areaH);
    VkMemoryBarrier fromClear = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &fromClear, 0, NULL, 0, NULL);
    resolve_attachments(vk, cb, targets, nt);
    const int resolved = !depth || !depth->resolve || resolve_depth_stencil(batch, depth);
#ifdef RN_VK_CARET_TRACE
    if (tracePass) caret_emit(tracePass, "end rc=%d", resolved ? 0 : 2);
#endif
    if (!resolved) return 2;
    batch->count++;
    return 0;
}

// A storage binding also forces a pass restart, but only a redirected
// sampled view consumes the pre-draw copy.
static int draw_samples_image(const rn_vk_draw *dr, const rn_vk_image *target, int snapshotOnly) {
    if (!dr || !dr->pipe || !dr->pipe->hasImageBind || !target) return 0;
    const rn_vk_image *troot = target->base ? target->base : target;
    for (int s = 0; s < 2; s++) {
        const rn_vk_arg *args = s ? dr->fargs : dr->vargs;
        if (!args) continue;
        for (unsigned i = 0, ai = 0; i < dr->pipe->n[s]; i++) {
            const unsigned k = dr->pipe->kinds[s][i], cnt = dr->pipe->counts[s][i] ? dr->pipe->counts[s][i] : 1;
            if (k == RN_VK_SAMPLED_IMAGE || (!snapshotOnly && k == RN_VK_STORAGE_IMAGE)) {
                for (unsigned j = 0; j < cnt; j++) {
                    const rn_vk_image *im = args[ai + j].image;
                    if (!im) continue;
                    if (snapshotOnly ? snapshot_view_matches(im, troot) : (im->base ? im->base : im) == troot) return 1;
                }
            }
            ai += cnt;
        }
    }
    return 0;
}

// Apple TBDR GPUs clear attachments in tile memory without modifying the backing
// texture in device memory until storeAction runs at end-of-pass. When a cleared
// color target is also sampled by the pass's first draw (e.g., Core Image /
// RenderBox icon passes), render into a cached private scratch attachment and
// copy the rendered region back to the real target after CmdEndRenderPass.
static rn_vk_image *scratch_for_color_target(rn_vk *vk, const rn_vk_image *im,
    rn_vk_image *const used[8], unsigned nused) {
    for (unsigned i = 0; i < 8; i++) {
        rn_vk_image *s = vk->clrScratch[i];
        if (!s || s->format != im->format || s->fmt != im->fmt ||
            s->w != im->w || s->h != im->h || s->samples != im->samples || s->layers != im->layers) continue;
        int inUse = 0;
        for (unsigned u = 0; u < nused; u++) if (used[u] == s) { inUse = 1; break; }
        if (!inUse) {
            profile_choice("cache", "clear_scratch_hit");
            return s;
        }
    }
    rn_vk_image *fresh = rn_vk_image_create_private_swizzle(vk, im->format, im->w, im->h, 1,
        im->samples, 1, im->layers, im->layers > 1 ? RN_IMAGE_2D_ARRAY : RN_IMAGE_2D, NULL);
    if (!fresh) return NULL;
    unsigned slot = 8;
    for (unsigned i = 0; i < 8; i++) if (!vk->clrScratch[i]) { slot = i; break; }
    if (slot == 8) {
        for (unsigned step = 0; step < 8; step++) {
            const unsigned cand = (vk->clrScratchNext + step) & 7u;
            int inUse = 0;
            for (unsigned u = 0; u < nused; u++) if (used[u] == vk->clrScratch[cand]) { inUse = 1; break; }
            if (!inUse) { slot = cand; break; }
        }
        // An earlier pass or an in-flight submission may still reference the
        // victim. Leave the cache intact unless retirement has been queued.
        if (slot == 8 || !retire_defer_after_next_image(vk, vk->clrScratch[slot])) {
            image_destroy_now(vk, fresh);
            return NULL;
        }
        vk->clrScratchNext = (slot + 1u) & 7u;
    }
    vk->clrScratch[slot] = fresh;
    profile_choice("cache", "clear_scratch_new");
    return fresh;
}

// A barrier between draws orders them, but cannot make an attachment safe to
// sample while that same draw is writing it. Refresh the snapshot outside
// rendering, including on restarts that reuse an existing descriptor set.
// Copy the whole image: the shader can read outside the render area/scissor.
static void snapshot_color_feedback(rn_vk_render_batch *batch, rn_img_barrier_batch *barriers,
                                    const rn_color_feedback *feedback, VkImageLayout attachmentLayout) {
    rn_vk_image *src = feedback->target, *dst = feedback->snapshot;
    batch_image_transition_queued(batch, barriers, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0);
    batch_image_transition_queued(batch, barriers, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0);
    img_barrier_batch_flush(batch->vk, batch->cb, barriers);
    const VkImageCopy copy = {.srcSubresource = image_subresource(src), .dstSubresource = image_subresource(dst),
                              .extent = {src->w, src->h, 1}};
    batch->vk->CmdCopyImage(batch->cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    batch_image_transition_queued(batch, barriers, src, attachmentLayout, 0);
    batch_image_transition_queued(batch, barriers, dst, sampled_layout_for(dst), 0);
    img_barrier_batch_flush(batch->vk, batch->cb, barriers);
}

// Does a draw sample one of the pass's own render targets (QuartzCore reads the destination as a texture when the device has no framebuffer fetch, and relies on Metal's texture
// barrier between draws)? Such a draw needs the earlier draws' writes made visible first, and the next draw must not overtake its reads.
static int samples_target(const rn_vk_draw *dr, const rn_vk_target *targets, unsigned nt) {
    if (!dr->pipe->hasImageBind) return 0;
    for (int s = 0; s < 2; s++) {
        const rn_vk_arg *args = s ? dr->fargs : dr->vargs;
        if (!args) continue;
        for (unsigned i = 0, ai = 0; i < dr->pipe->n[s]; i++) {
            const unsigned k = dr->pipe->kinds[s][i], cnt = dr->pipe->counts[s][i] ? dr->pipe->counts[s][i] : 1;
            if (k == RN_VK_SAMPLED_IMAGE || k == RN_VK_STORAGE_IMAGE) {
                for (unsigned j = 0; j < cnt; j++) {
                    if (!args[ai + j].image) continue;
                    const rn_vk_image *r = args[ai + j].image->base ? args[ai + j].image->base : args[ai + j].image;
                    for (unsigned t = 0; t < nt; t++) if (targets[t].image && (targets[t].image->base ? targets[t].image->base : targets[t].image) == r) return 1;
                }
            }
            ai += cnt;
        }
    }
    return 0;
}

typedef struct {
    uint64_t offset;
    uint32_t index, mode;
} rn_visibility_query;

static int visibility_query_compare(const void *a, const void *b) {
    const rn_visibility_query *x = a, *y = b;
    if (x->offset != y->offset) return x->offset < y->offset ? -1 : 1;
    return x->index < y->index ? -1 : x->index > y->index;
}

static int plan_visibility_queries(rn_vk *vk, const rn_vk_target *targets, unsigned nt, const rn_vk_draw *draws,
    unsigned nd, rn_vk_visibility_policy policy, rn_visibility_query *queries, uint32_t *count, uint32_t *slots) {
    for (unsigned d = 0; d < nd; d++) {
        const rn_vk_draw *dr = &draws[d];
        if (!dr->visibility_mode) continue;
        const rn_vk_draw *prev = d ? &draws[d - 1] : NULL;
        if (prev && prev->visibility_mode == dr->visibility_mode && prev->visibility_offset == dr->visibility_offset) {
            if (!dr->barrier_before && !samples_target(dr, targets, nt) && !samples_target(prev, targets, nt)) continue;
            if (policy == RN_VK_VISIBILITY_LEGACY) {
                vk_err(vk, "draw %u continues a visibility query across a split of the render pass", d);
                return 0;
            }
        }
        const uint32_t index = (*count)++;
        queries[index] = (rn_visibility_query){dr->visibility_offset, index, dr->visibility_mode};
    }
    qsort(queries, *count, sizeof(*queries), visibility_query_compare);
    for (uint32_t i = 0; i < *count; i++) {
        if (!i || queries[i].offset != queries[i - 1].offset) (*slots)++;
        else if (policy == RN_VK_VISIBILITY_LEGACY) {
            vk_err(vk, "two visibility queries of one pass write the offset %llu", (unsigned long long)queries[i].offset);
            return 0;
        }
    }
    return 1;
}

typedef struct {
    rn_vk_buffer *scratch;
    uint64_t offset;
    uint64_t size;
    VkBufferCopy *copies;
    VkDescriptorSet set;
    int active;
} rn_visibility_reduce;

static int prepare_visibility_reduce(rn_vk_render_batch *batch, rn_descriptor_pool *pool, const rn_visibility_query *queries,
    uint32_t count, uint32_t slots, rn_visibility_reduce *reduce) {
    rn_vk *vk = batch->vk;
    const uint64_t size = 16ull * slots + 16ull * count;
    if (size > vk->maxStorageBufferRange || !vk->maxComputeGroupCount[0]) return 0;
    reduce->copies = calloc(slots, sizeof(*reduce->copies));
    if (!reduce->copies || !rn_vk_render_batch_upload(batch, NULL, (size_t)size, vk->storageAlign < 8 ? 8 : vk->storageAlign,
                                                      &reduce->scratch, &reduce->offset)) return 0;
    // Each group carries its 64-bit accumulator and the range of query/mode
    // pairs that feed it. The queries themselves are copied into the gap by Vulkan.
    uint32_t *words = (uint32_t *)((uint8_t *)rn_vk_buffer_contents(reduce->scratch) + reduce->offset);
    uint32_t *order = words + (size_t)slots * 4 + (size_t)count * 2;
    uint32_t slot = 0;
    for (uint32_t i = 0; i < count;) {
        const uint32_t first = i;
        const uint64_t offset = queries[first].offset;
        do {
            order[2 * (size_t)i] = queries[i].index;
            order[2 * (size_t)i + 1] = queries[i].mode;
            i++;
        } while (i < count && queries[i].offset == offset);
        uint32_t *group = words + 4 * (size_t)slot;
        group[2] = first;
        group[3] = i - first;
        reduce->copies[slot] = (VkBufferCopy){offset, reduce->offset + 16ull * slot, 8};
        slot++;
    }
    if (!vk->visibilityReducer) {
        const rn_vk_binding binding = {.kind = RN_VK_BUFFER, .writable = 1};
        vk->visibilityReducer = rn_vk_compute_create(vk, rn_visibility_reduce_spv, sizeof(rn_visibility_reduce_spv),
            1, &binding, 2 * sizeof(uint32_t), 0);
        if (!vk->visibilityReducer) return 0;
    }
    reduce->size = size;
    reduce->active = 1;
    if (!vk->visibilityReducer->pushDesc) {
        const VkDescriptorSetAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = pool->handle, .descriptorSetCount = 1, .pSetLayouts = &vk->visibilityReducer->dsl};
        if (vk->AllocateDescriptorSets(vk->dev, &alloc, &reduce->set) != VK_SUCCESS) return 0;
        const VkDescriptorBufferInfo buffer = {reduce->scratch->buf, reduce->offset, size};
        const VkDescriptorType visType = vk->visibilityReducer->dynCount
            ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = reduce->set,
            .descriptorCount = 1, .descriptorType = visType, .pBufferInfo = &buffer};
        vk->UpdateDescriptorSets(vk->dev, 1, &write, 0, NULL);
    }
    return 1;
}

static void resolve_visibility(rn_vk *vk, VkCommandBuffer cb, const rn_vk_pass_extra *extra, VkQueryPool pool,
    const rn_visibility_query *queries, uint32_t count, uint32_t slots, rn_visibility_reduce *reduce) {
    const VkBuffer output = extra->visibility_buffer->buf;
    const VkQueryResultFlags flags = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT;
    const VkMemoryBarrier toCopy = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 1, &toCopy, 0, NULL, 0, NULL);
    if (!reduce->active) {
        for (uint32_t i = 0; i < count; i++)
            vk->CmdCopyQueryPoolResults(cb, pool, queries[i].index, 1, output, queries[i].offset, 8, flags);
    } else {
        const VkBuffer scratch = reduce->scratch->buf;
        if (extra->visibility_policy == RN_VK_VISIBILITY_ACCUMULATE)
            vk->CmdCopyBuffer(cb, output, scratch, slots, reduce->copies);
        vk->CmdCopyQueryPoolResults(cb, pool, 0, count, scratch, reduce->offset + 16ull * slots, 8, flags);
        const VkMemoryBarrier toCompute = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &toCompute, 0, NULL, 0, NULL);
        rn_vk_compute *shader = vk->visibilityReducer;
        vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, shader->variants[0].pipe);
        if (shader->pushDesc) {
            const VkDescriptorBufferInfo buffer = {reduce->scratch->buf, reduce->offset, reduce->size};
            const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer};
            vk->CmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, shader->pl, 0, 1, &write);
        } else {
            const uint32_t visDynOff = 0;
            vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, shader->pl, 0, 1, &reduce->set,
                shader->dynCount, shader->dynCount ? &visDynOff : NULL);
        }
        const uint32_t push[] = {slots, count};
        vk->CmdPushConstants(cb, shader->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        const uint32_t groups = (slots + 63u) / 64u;
        if (groups > vk->maxComputeGroupCount[0]) {
            fprintf(stderr, "rednavi: visibility reduction clamped from %u to %u workgroups\n",
                    groups, vk->maxComputeGroupCount[0]);
        }
        vk->CmdDispatch(cb, groups < vk->maxComputeGroupCount[0] ? groups : vk->maxComputeGroupCount[0], 1, 1);
        const VkMemoryBarrier fromCompute = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 1, &fromCompute, 0, NULL, 0, NULL);
        for (uint32_t i = 0; i < slots; i++) {
            VkBufferCopy *copy = &reduce->copies[i];
            *copy = (VkBufferCopy){copy->dstOffset, copy->srcOffset, copy->size};
        }
        vk->CmdCopyBuffer(cb, scratch, output, slots, reduce->copies);
    }
    const VkMemoryBarrier after = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        0, 1, &after, 0, NULL, 0, NULL);
}

int rn_vk_render_pass(rn_vk_render_batch *batch, const rn_vk_target *targets, unsigned nt, const rn_vk_draw *draws, unsigned nd) {
    return rn_vk_render_pass_attachments(batch, targets, nt, NULL, draws, nd);
}

static int grow_scratch(void **ptr, size_t need, size_t elem) {
    void *grown = realloc(*ptr, need * elem);
    if (!grown) return 0;
    *ptr = grown;
    return 1;
}

static int ensure_render_set_scratch(rn_vk *vk, unsigned nd) {
    const size_t needSets = 3 * (size_t)nd;
    if (needSets > vk->passSetCap) {
        size_t cap = vk->passSetCap ? vk->passSetCap : 32;
        while (cap < needSets) cap *= 2;
        if (!grow_scratch((void **)&vk->passLayouts, cap, sizeof(*vk->passLayouts)) ||
            !grow_scratch((void **)&vk->passAllocSets, cap, sizeof(*vk->passAllocSets)) ||
            !grow_scratch((void **)&vk->passSets, cap, sizeof(*vk->passSets)) ||
            !grow_scratch((void **)&vk->passSlotAllocIdx, cap, sizeof(*vk->passSlotAllocIdx)) ||
            !grow_scratch((void **)&vk->passStageReused, cap, sizeof(*vk->passStageReused)) ||
            !grow_scratch((void **)&vk->passPushOff, cap, sizeof(*vk->passPushOff)) ||
            !grow_scratch((void **)&vk->passDbAddr, cap, sizeof(*vk->passDbAddr)) ||
            !grow_scratch((void **)&vk->passDbOff, cap, sizeof(*vk->passDbOff)))
            return 0;
        vk->passSetCap = cap;
    }
    return 1;
}

static int ensure_render_write_scratch(rn_vk *vk, size_t totalBindings) {
    const size_t needImgs = 20 + totalBindings;
    if (needImgs > vk->passImgCap) {
        size_t cap = vk->passImgCap ? vk->passImgCap : 64;
        while (cap < needImgs) cap *= 2;
        if (!grow_scratch((void **)&vk->passIn, cap, sizeof(*vk->passIn)) ||
            !grow_scratch((void **)&vk->passOut, cap, sizeof(*vk->passOut)))
            return 0;
        vk->passImgCap = cap;
    }
    const size_t needWrites = totalBindings ? totalBindings : 1;
    if (needWrites > vk->passWriteCap) {
        size_t cap = vk->passWriteCap ? vk->passWriteCap : 64;
        while (cap < needWrites) cap *= 2;
        if (!grow_scratch((void **)&vk->passWrites, cap, sizeof(*vk->passWrites)) ||
            !grow_scratch((void **)&vk->passBufInfo, cap, sizeof(*vk->passBufInfo)) ||
            !grow_scratch((void **)&vk->passImgInfo, cap, sizeof(*vk->passImgInfo)) ||
            !grow_scratch((void **)&vk->passTexelViews, cap, sizeof(*vk->passTexelViews)))
            return 0;
        vk->passWriteCap = cap;
    }
    return 1;
}

static int valid_render_timestamps(rn_vk *vk, const rn_vk_render_timestamp *timestamps, uint32_t count, unsigned nd) {
    if (!count) return 1;
    if (!timestamps || !vk->timestampValidBits || !vk->CreateQueryPool || !vk->DestroyQueryPool ||
        !vk->CmdResetQueryPool || !vk->CmdWriteTimestamp || !vk->CmdCopyQueryPoolResults) return 0;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < count; i++) {
        const rn_vk_render_timestamp *ts = &timestamps[i];
        if (ts->after_draws < previous || ts->after_draws > nd ||
            (ts->stage != RN_VK_TIMESTAMP_VERTEX && ts->stage != RN_VK_TIMESTAMP_FRAGMENT) ||
            !ts->buffer || !ts->buffer->buf || ts->buffer->needsZero || (ts->offset & 7) ||
            ts->offset > ts->buffer->size || 8 > ts->buffer->size - ts->offset) return 0;
        previous = ts->after_draws;
    }
    return 1;
}

static VkQueryPool render_timestamp_pool(rn_vk *vk, uint32_t count) {
    const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = count};
    VkQueryPool pool;
    return vk->CreateQueryPool(vk->dev, &info, NULL, &pool) == VK_SUCCESS ? pool : VK_NULL_HANDLE;
}

static void write_render_timestamps(rn_vk *vk, VkCommandBuffer cb, VkQueryPool pool,
    const rn_vk_render_timestamp *timestamps, uint32_t count, uint32_t *next, unsigned draws) {
    while (*next < count && timestamps[*next].after_draws == draws) {
        const VkPipelineStageFlagBits stage = !draws ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT :
            timestamps[*next].stage == RN_VK_TIMESTAMP_VERTEX ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
        vk->CmdWriteTimestamp(cb, stage, pool, (*next)++);
    }
}

static void resolve_render_timestamps(rn_vk *vk, VkCommandBuffer cb, VkQueryPool pool,
    const rn_vk_render_timestamp *timestamps, uint32_t count) {
    rn_cmd_mem_barrier2(vk, cb,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 0);
    for (uint32_t i = 0; i < count; i++) {
        const rn_vk_render_timestamp *ts = &timestamps[i];
        vk->CmdCopyQueryPoolResults(cb, pool, i, 1, ts->buffer->buf, ts->offset, 8,
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        // Repeated writes to the same heap entry preserve the last sample;
        // emit an intra-loop copy-to-copy barrier only when a later copy overlaps this slot.
        if (i + 1 < count) {
            int overlapsLater = 0;
            for (uint32_t j = i + 1; j < count; j++) {
                if (timestamps[j].buffer == ts->buffer && timestamps[j].offset == ts->offset) {
                    overlapsLater = 1;
                    break;
                }
            }
            if (overlapsLater) {
                rn_cmd_mem_barrier2(vk, cb,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 0);
            }
        }
    }
    if (count) {
        rn_cmd_mem_barrier2(vk, cb,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT, 0);
    }
}

int rn_vk_render_pass_attachments(rn_vk_render_batch *batch, const rn_vk_target *targets, unsigned nt,
    const rn_vk_depth_target *depth, const rn_vk_draw *draws, unsigned nd) {
    return rn_vk_render_pass_ex(batch, targets, nt, depth, NULL, draws, nd);
}

struct rn_pass_desc_entry {
    const rn_vk_render *pipe;
    uint64_t hash;
    int allocIdx;
    unsigned drawIdx;
    uint32_t gen;
    uint8_t stage;
};

static inline int pass_desc_cache_ensure(rn_vk *vk, rn_pass_desc_entry **cacheOut, uint32_t *genOut, int *inited) {
    if (*inited) return 1;
    rn_pass_desc_entry *cache = *cacheOut;
    if (!cache) {
        cache = calloc(RN_VK_PASS_DESC_CACHE_SIZE, sizeof(*cache));
        if (!cache) return 0;
        vk->passDescCache = cache;
        *cacheOut = cache;
    }
    uint32_t gen = ++vk->passDescCacheGen;
    if (!gen) {
        memset(cache, 0, RN_VK_PASS_DESC_CACHE_SIZE * sizeof(*cache));
        gen = ++vk->passDescCacheGen;
    }
    *genOut = gen;
    *inited = 1;
    return 1;
}

static inline void pass_desc_cache_insert(const rn_vk *vk, rn_pass_desc_entry *descCache, uint32_t gen,
    const rn_vk_render *p, const rn_vk_arg *args, int allocIdx, unsigned drawIdx, int stage) {
    uint64_t seed = rn_hash_mix64(14695981039346656037ull, (uint64_t)stage | ((uint64_t)p->useDescBuf << 4));
    if (stage == 0) seed = rn_hash_mix64(seed, (uint64_t)p->set0Stages);
    const uint64_t h = hash_stage_args(vk, p->n[stage], p->kinds[stage], p->counts[stage], p->isDyn[stage], args, seed);
    const unsigned slot0 = (unsigned)(h & (RN_VK_PASS_DESC_CACHE_SIZE - 1u));
    unsigned insertAt = slot0;
    for (unsigned probe = 0; probe < 8; probe++) {
        const unsigned idx = (slot0 + probe) & (RN_VK_PASS_DESC_CACHE_SIZE - 1u);
        if (descCache[idx].gen != gen) { insertAt = idx; break; }
    }
    descCache[insertAt] = (rn_pass_desc_entry){
        .pipe = p, .hash = h, .allocIdx = allocIdx, .drawIdx = drawIdx, .gen = gen, .stage = (uint8_t)stage
    };
}

static inline int rn_stencil_face_eq(const rn_vk_stencil_state *a, const rn_vk_stencil_state *b) {
    return a->compare == b->compare && a->fail == b->fail && a->depth_fail == b->depth_fail &&
        a->pass == b->pass && a->read_mask == b->read_mask && a->write_mask == b->write_mask;
}

static inline int rn_raw_vp_eq(const double a[6], const double b[6]) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3] && a[4] == b[4] && a[5] == b[5];
}

static inline int rn_vp_eq(const VkViewport *a, const VkViewport *b) {
    return a->x == b->x && a->y == b->y && a->width == b->width && a->height == b->height &&
        a->minDepth == b->minDepth && a->maxDepth == b->maxDepth;
}

static inline int rn_raw_sc_eq(const uint32_t a[4], const uint32_t b[4]) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

static inline int rn_sc_eq(const VkRect2D *a, const VkRect2D *b) {
    return a->offset.x == b->offset.x && a->offset.y == b->offset.y &&
        a->extent.width == b->extent.width && a->extent.height == b->extent.height;
}

static inline int rn_f4_eq(const float a[4], const float b[4]) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

int rn_vk_render_pass_ex(rn_vk_render_batch *batch, const rn_vk_target *targets, unsigned nt,
    const rn_vk_depth_target *depth, const rn_vk_pass_extra *extra, const rn_vk_draw *draws, unsigned nd) {
    if (batch->count == RN_VK_RENDER_BATCH_LIMIT) return 2;
    batch_flush_compute_stream(batch);
    batch_flush_transfer_stream(batch);
    rn_vk *vk = batch->vk;
    VkCommandBuffer cb = batch->cb;
    const int attachmentless = !nt && !depth && extra && extra->attachmentless_w && extra->attachmentless_h;
    if ((!nt && !depth && !attachmentless) || nt > 8) return 6;
    const rn_vk_image *first = NULL;
    unsigned nvalid = 0;
    for (unsigned i = 0; i < nt; i++) {
        if (!targets[i].image) continue;
        if (!first) first = targets[i].image;
        nvalid++;
    }
    if (!first && depth) first = depth->image;
    if (!first && !attachmentless) return 6;
    const uint32_t W = first ? first->w : extra->attachmentless_w;
    const uint32_t H = first ? first->h : extra->attachmentless_h;
    const uint32_t layers = first ? first->layers : 1u;
    ensure_vk_env();
    uint32_t AW = W, AH = H;
    if (!vk_disable_render_area) {
        if (extra && extra->render_area_w && extra->render_area_w < AW) AW = extra->render_area_w;
        if (extra && extra->render_area_h && extra->render_area_h < AH) AH = extra->render_area_h;
        for (unsigned i = 0; i < nt; i++) {
            if (targets[i].area_w && targets[i].area_w < AW) AW = targets[i].area_w;
            if (targets[i].area_h && targets[i].area_h < AH) AH = targets[i].area_h;
        }
    }
    int partialArea = (AW < W || AH < H);
    const VkSampleCountFlagBits passSamples = first ? first->samples :
        (extra->attachmentless_samples ? (VkSampleCountFlagBits)extra->attachmentless_samples : VK_SAMPLE_COUNT_1_BIT);
    if (partialArea && passSamples != VK_SAMPLE_COUNT_1_BIT) {
        int uninitMsaa = 0;
        for (unsigned i = 0; i < nt && !uninitMsaa; i++) {
            const rn_vk_image *im = targets[i].image;
            if (!im) continue;
            const rn_vk_image *root = im->base ? im->base : im;
            if (!root->initialized && !root->dirty && !root->hostmem) uninitMsaa = 1;
        }
        if (!uninitMsaa && depth && depth->image) {
            const rn_vk_image *root = depth->image->base ? depth->image->base : depth->image;
            if (!root->initialized && !root->dirty && !root->hostmem) uninitMsaa = 1;
        }
        if (uninitMsaa) { AW = W; AH = H; partialArea = 0; }
    }
    for (unsigned i = 0; i < nt; i++) {
        const rn_vk_image *im = targets[i].image, *resolve = targets[i].resolve;
        if (!im) {
            if (resolve) { vk_err(vk, "color target %u has a resolve image without a color image", i); return 6; }
            continue;
        }
        if (!im->color || im->w != W || im->h != H || im->samples != passSamples || im->layers != layers || im->levels != 1) {
            vk_err(vk, "color target %u rejected: color=%d format=%d vkfmt=%u swz=%d size=%ux%u/%ux%u samples=%u/%u layers=%u/%u levels=%u usage=0x%x",
                i, im->color, im->format, (unsigned)im->fmt, im->hasSwizzle,
                im->w, im->h, W, H, (unsigned)im->samples, (unsigned)passSamples,
                im->layers, layers, im->levels, im->mtlUsage);
            return 6;
        }
        if (resolve && (!resolve->color || resolve->w != W || resolve->h != H || resolve->fmt != im->fmt ||
            im->samples == VK_SAMPLE_COUNT_1_BIT || resolve->samples != VK_SAMPLE_COUNT_1_BIT || resolve->layers != layers || resolve->levels != 1)) {
            vk_err(vk, "color resolve %u rejected: color=%d vkfmt=%u/%u size=%ux%u/%ux%u samples=%u/%u layers=%u/%u levels=%u",
                i, resolve->color, (unsigned)resolve->fmt, (unsigned)im->fmt,
                resolve->w, resolve->h, W, H, (unsigned)resolve->samples, (unsigned)im->samples,
                resolve->layers, layers, resolve->levels);
            return 6;
        }
    }
    VkFormat depthFormat = VK_FORMAT_UNDEFINED;
    if (depth) {
        const rn_vk_image *im = depth->image, *dres = depth->resolve;
        if (!im || im->aspect == VK_IMAGE_ASPECT_COLOR_BIT || im->w != W || im->h != H || im->samples != passSamples || im->layers != layers || im->levels != 1 ||
            (depth->clear_depth && !(im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) ||
            (depth->clear_stencil && !(im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT))) {
            vk_err(vk, "depth target rejected: present=%d aspect=0x%x size=%ux%u/%ux%u samples=%u/%u layers=%u/%u levels=%u",
                im != NULL, im ? (unsigned)im->aspect : 0u, im ? im->w : 0u, im ? im->h : 0u, W, H,
                im ? (unsigned)im->samples : 0u, (unsigned)passSamples, im ? im->layers : 0u, layers, im ? im->levels : 0u);
            return 6;
        }
        VkResolveModeFlagBits dMode, sMode;
        if (dres && (!vk->depthStencilResolve || !depth_resolve_modes(vk, depth, &dMode, &sMode) || dres->aspect != im->aspect || dres->w != W || dres->h != H || dres->fmt != im->fmt ||
            im->samples == VK_SAMPLE_COUNT_1_BIT || dres->samples != VK_SAMPLE_COUNT_1_BIT || dres->layers != layers || dres->levels != 1)) {
            vk_err(vk, "depth resolve rejected: aspect=0x%x/0x%x vkfmt=%u/%u size=%ux%u/%ux%u samples=%u/%u layers=%u/%u levels=%u",
                (unsigned)dres->aspect, (unsigned)im->aspect, (unsigned)dres->fmt, (unsigned)im->fmt,
                dres->w, dres->h, W, H, (unsigned)dres->samples, (unsigned)im->samples, dres->layers, layers, dres->levels);
            return 6;
        }
        depthFormat = im->fmt;
    }
    const rn_vk_render_timestamp *timestamps = extra ? extra->timestamps : NULL;
    const uint32_t timestampCount = extra ? extra->timestamp_count : 0;
    if (!valid_render_timestamps(vk, timestamps, timestampCount, nd)) return 6;
    if (!nd) {
        if (!timestampCount) return attachmentless ? 0 : clear_targets(batch, targets, nt, depth, AW, AH);
        const unsigned slot = batch->count;
        VkQueryPool pool = render_timestamp_pool(vk, timestampCount);
        if (!pool) return 2;
        const int rc = attachmentless ? 0 : clear_targets(batch, targets, nt, depth, AW, AH);
        if (rc) { vk->DestroyQueryPool(vk->dev, pool, NULL); return rc; }
        if (attachmentless) batch->count++;
        batch->passes[slot].timestampPool = pool;
        vk->CmdResetQueryPool(cb, pool, 0, timestampCount);
        uint32_t next = 0;
        write_render_timestamps(vk, cb, pool, timestamps, timestampCount, &next, 0);
        resolve_render_timestamps(vk, cb, pool, timestamps, timestampCount);
        return 0;
    }
    rn_vk_render *p0 = draws[0].pipe;
    const rn_vk_visibility_policy visibilityPolicy = extra ? extra->visibility_policy : RN_VK_VISIBILITY_LEGACY;
    int hasIndirect = 0, passHasRestart = 0, anyUsesHeap = 0, anyDynRender = 0;
    unsigned noccDraws = 0;
    const rn_vk_render *validatedPipe = NULL;
    for (unsigned d = 0; d < nd; d++) {
        const rn_vk_draw *draw = &draws[d];
        const rn_vk_render *p = draw->pipe;
        if (!p) {
            vk_err(vk, "draw %u has no render pipeline", d);
            return 5;
        }
        if (p->usesHeap) anyUsesHeap = 1;
        if (p->useDynamicRendering) anyDynRender = 1;
        if (d && (draw->barrier_before || p->fetchPass != p0->fetchPass || p->useDynamicRendering != p0->useDynamicRendering)) passHasRestart = 1;
        if (p != validatedPipe) {
            if (p->nt != nt || p->depthFormat != depthFormat || p->samples != passSamples) {
                vk_err(vk, "draw %u pipeline/pass mismatch: colors %u/%u, depth format %u/%u, samples %u/%u", d, p->nt, nt,
                    (unsigned)p->depthFormat, (unsigned)depthFormat, (unsigned)p->samples, (unsigned)passSamples);
                return 5;
            }
            for (unsigned i = 0; i < nt; i++) {
                const VkFormat tf = targets[i].image ? targets[i].image->fmt : VK_FORMAT_UNDEFINED;
                if (p->fmts[i] != tf) {
                    vk_err(vk, "draw %u color %u pipeline/pass format %u/%u", d, i, (unsigned)p->fmts[i], (unsigned)tf);
                    return 5;
                }
            }
            validatedPipe = p;
        }
        if (draw->nviewports > RN_VK_MAX_VIEWPORTS || draw->nscissors > RN_VK_MAX_VIEWPORTS ||
            ((draw->nviewports > 1 || draw->nscissors > 1) && !p->multiViewport) ||
            (draw->nviewports > 1 && draw->nscissors > 1 && draw->nviewports != draw->nscissors)) {
            vk_err(vk, "draw %u has %u viewports and %u scissors, which this pipeline cannot use", d, draw->nviewports, draw->nscissors);
            return 5;
        }
        if (draw->has_depth_bounds && (p->depthAspects & VK_IMAGE_ASPECT_DEPTH_BIT) &&
            !(draw->depth_bounds[0] == 0.0f && draw->depth_bounds[1] == 1.0f)) {
            if (!p->dynamicDepthBounds && !p->depthBoundsTest) {
                vk_err(vk, "draw %u requires Vulkan depthBounds support", d);
                return 5;
            }
        }
        for (unsigned i = 0; i < p->nvl; i++) {
            const rn_vk_vbuf *vbf = draw->vbufs ? &draw->vbufs[p->vlbind[i]] : NULL;
            if (!vbf || !vbf->buffer || vbf->offset >= vbf->buffer->size) {
                vk_err(vk, "the vertex buffer at the binding %u has the offset %llu, which is beyond its %llu bytes",
                    p->vlbind[i], vbf ? (unsigned long long)vbf->offset : 0ull, vbf && vbf->buffer ? (unsigned long long)vbf->buffer->size : 0ull);
                return 6;
            }
        }
        if (draw->index_buffer && draw->index_offset >= draw->index_buffer->size) {
            vk_err(vk, "the index buffer of a draw has the offset %llu, which is beyond its %llu bytes",
                (unsigned long long)draw->index_offset, (unsigned long long)draw->index_buffer->size);
            return 4;
        }
        if (draw->index_length) {
            const unsigned indexSize = draw->index32 ? 4 : 2;
            if (!draw->index_buffer || draw->index_offset % indexSize || draw->index_length % indexSize ||
                draw->index_length > draw->index_buffer->size - draw->index_offset ||
                !vk->CmdBindIndexBuffer2KHR) {
                vk_err(vk, "draw %u needs a valid index range and Vulkan maintenance5", d);
                return 4;
            }
        }
        if (draw->indirect_buffer) {
            const size_t bytes = draw->pipe->isMesh ? 12u
                : (draw->index_buffer ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand));
            if (draw->indirect_offset % 4 || draw->indirect_offset > draw->indirect_buffer->size ||
                bytes > draw->indirect_buffer->size - draw->indirect_offset) return 4;
            if (draw->requires_indirect_first_instance && !vk->indirectFirstInstance) {
                vk_err(vk, "draw %u requires Vulkan drawIndirectFirstInstance", d);
                return 4;
            }
            hasIndirect = 1;
        }
        if (p->n_in) {
            if (!draw->fargs) { vk_err(vk, "draw %u reads an input attachment without fragment arguments", d); return 6; }
            for (unsigned i = 0, ai = 0; i < p->n[1]; ai += p->counts[1][i] ? p->counts[1][i] : 1, i++) {
                if (p->kinds[1][i] != RN_VK_INPUT_ATTACHMENT) continue;
                const unsigned ci = p->inputColor[i];
                rn_vk_image *want = ci < nt ? targets[ci].image : NULL;
                if (!want || draw->fargs[ai].image != want) {
                    vk_err(vk, "draw %u: the input attachment at binding %u is not colour target %u of the pass", d, p->binds[1][i], ci);
                    return 6;
                }
                rn_vk_image *root = want->base ? want->base : want;
                if (!batch_realize_surface(batch, root)) return 6;
            }
        }
        if (draw->visibility_mode) {
            const rn_vk_buffer *vb = extra ? extra->visibility_buffer : NULL;
            if (!occlusion_mode_ok(vk, draw->visibility_mode)) {
                vk_err(vk, "draw %u asks for a %s visibility result, which this device cannot give", d, draw->visibility_mode == 2 ? "counting" : draw->visibility_mode == 1 ? "boolean" : "unknown");
                return 4;
            }
            if (!vb || vb->buf == VK_NULL_HANDLE || (draw->visibility_offset & 7) ||
                draw->visibility_offset > vb->size || 8u > vb->size - draw->visibility_offset) return 4;
            noccDraws++;
        }
    }
    int rc = 2;
    rn_vk_target passTargets[8];
#ifdef RN_VK_CARET_TRACE
    unsigned tracePass = 0, traceKey = 0;
#endif
    profile_choice("render_area", partialArea ? "partial" : "full");
    rn_vk_image *clrScr[8] = {0};
    int anyClrScratch = 0, anyFetch = 0;
    for (unsigned i = 0; i < nt; i++) passTargets[i] = targets[i];
    for (unsigned d = 0; d < nd; d++) if (draws[d].pipe->n_in) { anyFetch = 1; break; }
    // Do not redirect MTLLoadActionClear passes to a scratch attachment when
    // draw 0 samples the target: skipping the clear leaves stale pre-pass
    // contents (prior Spotlight pills, result icons, black boxes) visible to
    // draw 0, which then gets copied back and compounds across blink frames.
    // Let clear=1 feedback passes go through the pre-clear + colorFeedback
    // snapshot path below so draw 0 sees the cleared target.
    if (0 && !anyFetch && !vk_disable_clear_scratch) {
        for (unsigned i = 0; i < nt; i++) {
            rn_vk_image *im = targets[i].image;
            if (!im || !targets[i].clear || im->base || im->samples != VK_SAMPLE_COUNT_1_BIT ||
                im->layers != 1 || im->d != 1 || is_3d_slice_view(im)) continue;
            const rn_vk_image *root = im->base ? im->base : im;
            // Only redirect when the target actually has prior contents to preserve
            // for draw 0 (an uninitialized image holds stale slab/pool VRAM).
            if (!root->initialized && !root->dirty && !root->hostmem) continue;
            if (!draw_samples_image(&draws[0], im, 0)) continue;
            // If a later draw explicitly requests a barrier before sampling this
            // target, it expects earlier draws' output rather than pre-pass pixels.
            int laterBarrierSample = 0;
            for (unsigned d = 1; d < nd; d++) {
                if (draws[d].barrier_before && draw_samples_image(&draws[d], im, 0)) {
                    laterBarrierSample = 1;
                    break;
                }
            }
            if (laterBarrierSample) continue;
            rn_vk_image *s = scratch_for_color_target(vk, im, clrScr, i);
            if (!s) continue;
            clrScr[i] = s;
            passTargets[i].image = s;
            anyClrScratch = 1;
        }
    }
    rn_descriptor_pool descriptors = {0};
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkQueryPool occPool = VK_NULL_HANDLE;
    VkQueryPool timestampPool = VK_NULL_HANDLE;
    const unsigned initCheckpoint = batch->inits.count;
    rn_visibility_query queriesInline[64];
    rn_visibility_query *queries = queriesInline;
    rn_visibility_reduce visibilityReduce = {0};
    uint32_t noccGroups = 0, visibilitySlots = 0;
    int fbOwned = 0;
    if (noccDraws) {
        if (noccDraws > 64 && !(queries = calloc(noccDraws, sizeof(*queries)))) goto done;
        if (!plan_visibility_queries(vk, passTargets, nt, draws, nd, visibilityPolicy, queries, &noccGroups, &visibilitySlots)) {
            rc = 4;
            goto done;
        }
    }
    const int reduceVisibility = noccGroups && (visibilitySlots < noccGroups || visibilityPolicy == RN_VK_VISIBILITY_ACCUMULATE);
    if (!ensure_render_set_scratch(vk, nd)) goto done;
    VkDescriptorSetLayout *layouts = vk->passLayouts;
    VkDescriptorSet *allocSets = vk->passAllocSets;
    VkDescriptorSet *sets = vk->passSets;               // per draw: vertex, fragment, input attachments
    // Deduplicate identical argument sets across the whole pass (ignoring offsets of dynamic buffer bindings)
    // and share one empty descriptor set per pass.
    int *slotAllocIdx = vk->passSlotAllocIdx;
    uint8_t *stageReused = vk->passStageReused;
    VkDeviceAddress *passDbAddr = vk->passDbAddr;
    VkDeviceSize *passDbOff = vk->passDbOff;
    rn_pass_desc_entry *descCache = vk->passDescCache;
    uint32_t descCacheGen = 0;
    int descCacheInited = 0;
    const rn_vk_render *prevDescPipe[2] = {NULL, NULL};
    const rn_vk_arg *prevDescArgs[2] = {NULL, NULL};
    int prevDescAlloc[2] = {-1, -1};
    unsigned prevDescDraw[2] = {0, 0};
    uint8_t prevDescCanReuse[2] = {0, 0};
    uint8_t prevInCache[2] = {0, 0};
    int emptyAlloc = -1;
    int anyPushStage = 0;
    uint32_t cnt[RN_VK_DESC_TYPE_COUNT] = {0};
    size_t writeElements = 0;
    unsigned nalloc = 0;
    for (unsigned d = 0; d < nd; d++) {
        const rn_vk_draw *dr = &draws[d];
        const rn_vk_render *p = dr->pipe;
        for (int s = 0; s < 2; s++) {
            stageReused[2 * d + s] = 0;
            passDbAddr[2 * d + s] = 0;
            passDbOff[2 * d + s] = 0;
            if (p->pushDescStage == s) {
                anyPushStage = 1;
                slotAllocIdx[3 * d + s] = -2;
                const rn_vk_arg *curArgs = s ? dr->fargs : dr->vargs;
                const int canReusePush = d > 0 && curArgs && !p->hasRootTable &&
                    prevDescCanReuse[s] && prevDescAlloc[s] == -2 && prevDescDraw[s] == d - 1 &&
                    p == prevDescPipe[s] &&
                    stage_args_equal(vk, p->n[s], p->kinds[s], p->counts[s], p->isDyn[s], curArgs, prevDescArgs[s]);
                if (canReusePush) {
                    stageReused[2 * d + s] = 3u;
                    prevDescArgs[s] = curArgs;
                    prevDescDraw[s] = d;
                    continue;
                }
                if (prevDescCanReuse[s] && (prevDescAlloc[s] >= 0 || prevDescAlloc[s] <= -100) && !prevInCache[s] && d + 1 < nd) {
                    if (pass_desc_cache_ensure(vk, &descCache, &descCacheGen, &descCacheInited))
                        pass_desc_cache_insert(vk, descCache, descCacheGen, prevDescPipe[s], prevDescArgs[s], prevDescAlloc[s], prevDescDraw[s], s);
                }
                prevDescPipe[s] = p;
                prevDescArgs[s] = curArgs;
                prevDescAlloc[s] = -2;
                prevDescDraw[s] = d;
                prevDescCanReuse[s] = (curArgs && !p->hasRootTable) ? 1u : 0u;
                prevInCache[s] = 1;
                writeElements += p->stageArgCount[s];
                continue;
            }
            const int stageEmpty = (s == 0) ? (p->n[0] == 0) : (p->n[1] == p->n_in);
            if (stageEmpty) {
                if (prevDescCanReuse[s] && (prevDescAlloc[s] >= 0 || prevDescAlloc[s] <= -100) && !prevInCache[s] && d + 1 < nd) {
                    if (pass_desc_cache_ensure(vk, &descCache, &descCacheGen, &descCacheInited))
                        pass_desc_cache_insert(vk, descCache, descCacheGen, prevDescPipe[s], prevDescArgs[s], prevDescAlloc[s], prevDescDraw[s], s);
                }
                prevDescCanReuse[s] = 0;
                prevInCache[s] = 0;
                // Fragment input attachments still receive their own writes in set 3.
                writeElements += p->stageArgCount[s];
                if (p->useDescBuf) {
                    slotAllocIdx[3 * d + s] = -3;
                    continue;
                }
                if (p->pushDescStage == 1 - s && (s == 0 || !p->n_in)) {
                    slotAllocIdx[3 * d + s] = -1;
                    continue;
                }
                if (emptyAlloc < 0) {
                    emptyAlloc = (int)nalloc;
                    layouts[nalloc++] = p->dsl[s];
                }
                slotAllocIdx[3 * d + s] = emptyAlloc;
                continue;
            }
            const rn_vk_arg *curArgs = s ? dr->fargs : dr->vargs;
            // A root table receives a fresh ring offset in fill_writes.
            const int canReuse = nd > 1 && curArgs && !p->hasRootTable && (s == 0 || !p->n_in);
            const int myAllocTag = p->useDescBuf ? -(100 + (int)d) : (int)nalloc;
            if (canReuse) {
                if (prevDescCanReuse[s] && (p->useDescBuf ? (prevDescAlloc[s] <= -100) : (prevDescAlloc[s] >= 0)) &&
                    p == prevDescPipe[s] &&
                    stage_args_equal(vk, p->n[s], p->kinds[s], p->counts[s], p->isDyn[s], curArgs, prevDescArgs[s])) {
                    slotAllocIdx[3 * d + s] = prevDescAlloc[s];
                    stageReused[2 * d + s] = 3u;
                    prevDescArgs[s] = curArgs;
                    prevDescDraw[s] = d;
                    continue;
                }
                if (descCacheInited || (prevDescCanReuse[s] && (prevDescAlloc[s] >= 0 || prevDescAlloc[s] <= -100))) {
                    if (pass_desc_cache_ensure(vk, &descCache, &descCacheGen, &descCacheInited)) {
                        if (prevDescCanReuse[s] && (prevDescAlloc[s] >= 0 || prevDescAlloc[s] <= -100) && !prevInCache[s]) {
                            pass_desc_cache_insert(vk, descCache, descCacheGen, prevDescPipe[s], prevDescArgs[s], prevDescAlloc[s], prevDescDraw[s], s);
                            prevInCache[s] = 1;
                        }
                        uint64_t seed = rn_hash_mix64(14695981039346656037ull, (uint64_t)s | ((uint64_t)p->useDescBuf << 4));
                        if (s == 0) seed = rn_hash_mix64(seed, (uint64_t)p->set0Stages);
                        const uint64_t h = hash_stage_args(vk, p->n[s], p->kinds[s], p->counts[s], p->isDyn[s], curArgs, seed);
                        const unsigned slot0 = (unsigned)(h & (RN_VK_PASS_DESC_CACHE_SIZE - 1u));
                        int found = -1;
                        unsigned matchedDraw = UINT32_MAX;
                        unsigned insertAt = slot0;
                        int hasEmpty = 0;
                        for (unsigned probe = 0; probe < 8; probe++) {
                            const unsigned idx = (slot0 + probe) & (RN_VK_PASS_DESC_CACHE_SIZE - 1u);
                            const rn_pass_desc_entry *e = &descCache[idx];
                            if (e->gen != descCacheGen) {
                                if (!hasEmpty) { insertAt = idx; hasEmpty = 1; }
                                break;
                            }
                            if (e->stage != (uint8_t)s || e->hash != h) continue;
                            const rn_vk_render *q = e->pipe;
                            const int sameLayout = (p == q) ||
                                (p->useDescBuf == q->useDescBuf && p->n[s] == q->n[s] && p->stageArgCount[s] == q->stageArgCount[s] && (!s || !q->n_in) &&
                                 (s != 0 || p->set0Stages == q->set0Stages) &&
                                 (!p->useDescBuf || p->dslSize[s] == q->dslSize[s]) &&
                                 memcmp(p->kinds[s], q->kinds[s], p->n[s] * sizeof(p->kinds[s][0])) == 0 &&
                                 memcmp(p->binds[s], q->binds[s], p->n[s] * sizeof(p->binds[s][0])) == 0 &&
                                 memcmp(p->counts[s], q->counts[s], p->n[s] * sizeof(p->counts[s][0])) == 0 &&
                                 memcmp(p->statics[s], q->statics[s], p->n[s] * sizeof(p->statics[s][0])) == 0 &&
                                 memcmp(p->isDyn[s], q->isDyn[s], p->n[s] * sizeof(p->isDyn[s][0])) == 0 &&
                                 (!p->useDescBuf || memcmp(p->bindOff[s], q->bindOff[s], p->n[s] * sizeof(p->bindOff[s][0])) == 0));
                            if (!sameLayout) continue;
                            const rn_vk_arg *prevArgs = s ? draws[e->drawIdx].fargs : draws[e->drawIdx].vargs;
                            if (prevArgs && stage_args_equal(vk, p->n[s], p->kinds[s], p->counts[s], p->isDyn[s], curArgs, prevArgs)) {
                                found = e->allocIdx;
                                matchedDraw = e->drawIdx;
                                break;
                            }
                        }
                        if (found >= 0 || found <= -100) {
                            slotAllocIdx[3 * d + s] = found;
                            stageReused[2 * d + s] = (d && matchedDraw == d - 1) ? 3u : 1u;
                            prevDescPipe[s] = p;
                            prevDescArgs[s] = curArgs;
                            prevDescAlloc[s] = found;
                            prevDescDraw[s] = d;
                            prevDescCanReuse[s] = 1;
                            prevInCache[s] = 1;
                            continue;
                        }
                        descCache[insertAt] = (rn_pass_desc_entry){
                            .pipe = p, .hash = h, .allocIdx = myAllocTag, .drawIdx = d, .gen = descCacheGen, .stage = (uint8_t)s
                        };
                        prevDescPipe[s] = p;
                        prevDescArgs[s] = curArgs;
                        prevDescAlloc[s] = myAllocTag;
                        prevDescDraw[s] = d;
                        prevDescCanReuse[s] = 1;
                        prevInCache[s] = 1;
                    } else {
                        prevDescPipe[s] = p;
                        prevDescArgs[s] = curArgs;
                        prevDescAlloc[s] = myAllocTag;
                        prevDescDraw[s] = d;
                        prevDescCanReuse[s] = 1;
                        prevInCache[s] = 0;
                    }
                } else {
                    prevDescPipe[s] = p;
                    prevDescArgs[s] = curArgs;
                    prevDescAlloc[s] = myAllocTag;
                    prevDescDraw[s] = d;
                    prevDescCanReuse[s] = 1;
                    prevInCache[s] = 0;
                }
            } else {
                if (prevDescCanReuse[s] && (prevDescAlloc[s] >= 0 || prevDescAlloc[s] <= -100) && !prevInCache[s] && d + 1 < nd) {
                    if (pass_desc_cache_ensure(vk, &descCache, &descCacheGen, &descCacheInited))
                        pass_desc_cache_insert(vk, descCache, descCacheGen, prevDescPipe[s], prevDescArgs[s], prevDescAlloc[s], prevDescDraw[s], s);
                }
                prevDescCanReuse[s] = 0;
                prevInCache[s] = 0;
            }
            writeElements += p->stageArgCount[s];
            if (p->useDescBuf) {
                slotAllocIdx[3 * d + s] = -4;
                continue;
            }
            slotAllocIdx[3 * d + s] = (int)nalloc;
            layouts[nalloc++] = p->dsl[s];
            for (unsigned i = 0; i < p->n[s]; i++) {
                const unsigned k = p->kinds[s][i];
                if (k == RN_VK_INPUT_ATTACHMENT) continue;
                const unsigned slot =
                    k == RN_VK_BUFFER ? (p->isDyn[s][i] ? 8u : 0u) :
                    k == RN_VK_UNIFORM_BUFFER ? (p->isDyn[s][i] ? 9u : 7u) :
                    k == RN_VK_SAMPLED_IMAGE ? 1u :
                    (k == RN_VK_STORAGE_IMAGE || k == RN_VK_TILE_ATTACHMENT || k == RN_VK_IMAGEBLOCK || k == RN_VK_SHADOW_STENCIL) ? 2u :
                    k == RN_VK_UNIFORM_TEXEL_BUFFER ? 5u :
                    k == RN_VK_STORAGE_TEXEL_BUFFER ? 6u :
                    k == RN_VK_ACCELERATION_STRUCTURE ? 10u :
                    (k == RN_VK_SAMPLER || k == RN_VK_STATIC_SAMPLER) ? 3u : 0u;
                cnt[slot] += p->counts[s][i] ? p->counts[s][i] : 1;
            }
        }
        if (p->n_in) {
            slotAllocIdx[3 * d + 2] = (int)nalloc;
            layouts[nalloc++] = p->dsl_in;
            cnt[4] += p->n_in;
        } else {
            slotAllocIdx[3 * d + 2] = -1;
        }
    }
    if (reduceVisibility) {
        cnt[0] += reduceVisibility;
        if (vk->maxDynStorage) cnt[8] += reduceVisibility;
    }
    // A cache hit reuses the first stage's writes, including descriptor arrays.
    if (!ensure_render_write_scratch(vk, writeElements)) goto done;
    rn_vk_image **in = vk->passIn, **out = vk->passOut;
    VkWriteDescriptorSet *w = vk->passWrites;
    VkDescriptorBufferInfo *bi = vk->passBufInfo;
    VkDescriptorImageInfo *ii = vk->passImgInfo;
    rn_vk_image *disc[9];
    unsigned nin = 0, nout = 0, ndisc = 0, nw = 0, ne = 0;
    int hasAnyResolve = 0;
    for (unsigned i = 0; i < nt; i++) {
        if (!targets[i].image) continue;
        in[nin++] = targets[i].image;
        if (targets[i].resolve) {
            hasAnyResolve = 1;
            in[nin++] = targets[i].resolve;
            out[nout++] = targets[i].resolve;
            if (!targets[i].discard) out[nout++] = targets[i].image;
            else disc[ndisc++] = targets[i].image;
        } else if (!targets[i].discard) out[nout++] = targets[i].image;
        else disc[ndisc++] = targets[i].image;
    }
    if (depth) {
        in[nin++] = depth->image;
        if (depth->resolve) {
            hasAnyResolve = 1;
            in[nin++] = depth->resolve;
            out[nout++] = depth->resolve;
            if (!depth->discard) out[nout++] = depth->image;
            else disc[ndisc++] = depth->image;
        } else if (!depth->discard) out[nout++] = depth->image;
        else disc[ndisc++] = depth->image;
    }
    const unsigned storageOutStart = nout;
    const unsigned targetInEnd = nin;
    // A redirected CLEAR already separates the attachment from the original
    // texture. Otherwise a feedback pass pre-clears the real attachment (if
    // requested) and resumes with LOAD. Snapshot its contents at each read,
    // including when QuartzCore draws a background before the first sample.
    rn_color_feedback colorFeedback = {0};
    if (nt == 1 && targets[0].image && !targets[0].load_dont_care && !anyClrScratch &&
        (!targets[0].clear || !vk_disable_clear_scratch) && !anyFetch &&
        passSamples == VK_SAMPLE_COUNT_1_BIT && vk->CmdCopyImage) {
        rn_vk_image *im = targets[0].image;
        rn_vk_image *root = im->base ? im->base : im;
        if (root->viewType == VK_IMAGE_VIEW_TYPE_2D && root->levels == 1 && root->layers == 1 &&
            root->d == 1 && !root->sharedDirectBuf && !root->isSparse && !root->hostmem)
            colorFeedback.target = root;
    }
    if (nalloc + reduceVisibility > 0) {
        if (!render_pool_acquire_ex(vk, batch->count, nalloc + reduceVisibility, cnt, &descriptors)) goto done;
    }
    if (nalloc > 0) {
        VkDescriptorSetAllocateInfo dsa = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = descriptors.handle, .descriptorSetCount = nalloc, .pSetLayouts = layouts};
        if (vk->AllocateDescriptorSets(vk->dev, &dsa, allocSets) != VK_SUCCESS) goto done;
    }
    vk->asWriteUsed = 0;
    for (unsigned d = 0; d < nd; d++) {
        const rn_vk_render *p = draws[d].pipe;
        sets[3 * d + 0] = slotAllocIdx[3 * d + 0] >= 0 ? allocSets[slotAllocIdx[3 * d + 0]] : VK_NULL_HANDLE;
        sets[3 * d + 1] = slotAllocIdx[3 * d + 1] >= 0 ? allocSets[slotAllocIdx[3 * d + 1]] : VK_NULL_HANDLE;
        sets[3 * d + 2] = slotAllocIdx[3 * d + 2] >= 0 ? allocSets[slotAllocIdx[3 * d + 2]] : VK_NULL_HANDLE;
        for (int s = 0; s < 2; s++) {
            if (p->useDescBuf) {
                if (!p->n[s]) continue;
                const int tag = slotAllocIdx[3 * d + s];
                if (tag <= -100) {
                    const unsigned refDraw = (unsigned)(-tag - 100);
                    passDbAddr[2 * d + s] = passDbAddr[2 * refDraw + s];
                    passDbOff[2 * d + s] = passDbOff[2 * refDraw + s];
                    continue;
                }
                const rn_vk_arg *args = s ? draws[d].fargs : draws[d].vargs;
                if (!args) { vk_err(vk, "draw %u is missing %s descriptor buffer arguments", d, s ? "fragment" : "vertex"); rc = 6; goto done; }
                VkDeviceAddress dbAddr = 0;
                VkDeviceSize dbOff = 0;
                uint8_t *slicePtr = rn_vk_descbuf_alloc(vk, &batch->dbCursor, &batch->dbOverflow, batch->slot,
                    p->dslSize[s], &dbAddr, &dbOff);
                if (!slicePtr) goto done;
                const int fr = rn_vk_descbuf_write_stage(vk, s ? "fragment" : "vertex", p, s, args, slicePtr,
                    in, &nin, out, &nout, &colorFeedback);
                if (fr) { rc = fr; goto done; }
                passDbAddr[2 * d + s] = dbAddr;
                passDbOff[2 * d + s] = dbOff;
                continue;
            }
            if (!p->n[s] || p->pushDescStage == s || (stageReused[2 * d + s] & 1u)) continue;
            const rn_vk_arg *args = s ? draws[d].fargs : draws[d].vargs;
            if (!args) { vk_err(vk, "draw %u is missing %s descriptor arguments", d, s ? "fragment" : "vertex"); rc = 6; goto done; }
            const int fr = fill_writes_ex(vk, s ? "fragment" : "vertex", p->n[s], p->kinds[s], p->binds[s], p->counts[s], p->statics[s], p->isDyn[s], args, sets[3 * d + s], sets[3 * d + 2], bi + ne, ii + ne, vk->passTexelViews + ne, w + nw, in, &nin, out, &nout, &colorFeedback);
            if (fr) { rc = fr; goto done; }
            nw += p->n[s];
            ne += p->stageArgCount[s];
        }
    }
    if (nw) vk->UpdateDescriptorSets(vk->dev, nw, w, 0, NULL);
    uint32_t *pushWriteOff = vk->passPushOff;
    if (anyPushStage) {
        unsigned pushCursor = nw;
        for (unsigned d = 0; d < nd; d++) {
            const rn_vk_render *p = draws[d].pipe;
            const int ps = p->pushDescStage;
            if (ps < 0) { pushWriteOff[d] = 0; continue; }
            if (stageReused[2 * d + ps] & 1u) {
                pushWriteOff[d] = pushWriteOff[d - 1];
                continue;
            }
            const rn_vk_arg *args = ps ? draws[d].fargs : draws[d].vargs;
            if (!args) { vk_err(vk, "draw %u is missing %s push descriptor arguments", d, ps ? "fragment" : "vertex"); rc = 6; goto done; }
            pushWriteOff[d] = pushCursor;
            const int fr = fill_writes_ex(vk, ps ? "fragment" : "vertex", p->n[ps], p->kinds[ps], p->binds[ps], p->counts[ps], p->statics[ps], p->isDyn[ps], args, VK_NULL_HANDLE, VK_NULL_HANDLE, bi + ne, ii + ne, vk->passTexelViews + ne, w + pushCursor, in, &nin, out, &nout, &colorFeedback);
            if (fr) { rc = fr; goto done; }
            pushCursor += p->n[ps];
            ne += p->stageArgCount[ps];
        }
    }
    if (timestampCount && !(timestampPool = render_timestamp_pool(vk, timestampCount))) goto done;
    if (noccGroups) {
        VkQueryPoolCreateInfo qpci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = noccGroups};
        if (vk->CreateQueryPool(vk->dev, &qpci, NULL, &occPool) != VK_SUCCESS) { occPool = VK_NULL_HANDLE; goto done; }
        if (reduceVisibility && !prepare_visibility_reduce(batch, &descriptors, queries, noccGroups, visibilitySlots, &visibilityReduce)) goto done;
    }
    if (!p0->useDynamicRendering) {
        if (nt == 1 && nvalid == 1 && passTargets[0].image && !depth && !p0->fetchPass) {
            rn_vk_image *im = passTargets[0].image;
            if (!im->singleFramebuffer) {
                VkImageView av = image_attachment_view(vk, im);
                if (!av) goto done;
                VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = p0->rp,
                    .attachmentCount = 1, .pAttachments = &av, .width = W, .height = H, .layers = layers};
                if (vk->CreateFramebuffer(vk->dev, &fbi, NULL, &im->singleFramebuffer) != VK_SUCCESS) goto done;
            }
            fb = im->singleFramebuffer;
        } else {
            VkImageView views[9];
            const rn_vk_image *imgs[9];
            unsigned nviews = 0;
            for (unsigned i = 0; i < nt; i++) if (passTargets[i].image) {
                VkImageView av = image_attachment_view(vk, passTargets[i].image);
                if (!av) goto done;
                views[nviews] = av;
                imgs[nviews++] = passTargets[i].image;
            }
            if (depth) {
                VkImageView av = image_attachment_view(vk, depth->image);
                if (!av) goto done;
                views[nviews] = av;
                imgs[nviews++] = depth->image;
            }
            fb = fb_cache_lookup(vk, p0->rp, W, H, layers, nviews, views);
            if (!fb) {
                VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = p0->rp,
                    .attachmentCount = nviews, .pAttachments = nviews ? views : NULL, .width = W, .height = H, .layers = layers};
                if (vk->CreateFramebuffer(vk->dev, &fbi, NULL, &fb) != VK_SUCCESS) goto done;
                fbOwned = !fb_cache_insert(vk, fb, p0->rp, W, H, layers, nviews, views, imgs);
            }
        }
    }
    int passHasFeedback = 0;
    if (nt && nin > targetInEnd) {
        const rn_vk_image *targetRoots[8];
        unsigned nTargetRoots = 0;
        for (unsigned t = 0; t < nt; t++) {
            if (passTargets[t].image)
                targetRoots[nTargetRoots++] = passTargets[t].image->base ? passTargets[t].image->base : passTargets[t].image;
        }
        int maybeFeedback = 0;
        for (unsigned i = targetInEnd; i < nin && !maybeFeedback; i++) {
            const rn_vk_image *r = in[i]->base ? in[i]->base : in[i];
            for (unsigned t = 0; t < nTargetRoots; t++) {
                if (targetRoots[t] == r) { maybeFeedback = 1; break; }
            }
        }
        if (maybeFeedback) {
            for (unsigned d = 0; d < nd; d++) {
                if (samples_target(&draws[d], passTargets, nt)) { passHasFeedback = 1; break; }
            }
        }
    }
    if (colorFeedback.snapshot && (!passHasFeedback || !batch_record_image_state(batch, colorFeedback.target) ||
                                   !batch_record_image_state(batch, colorFeedback.snapshot))) goto done;
    if (passHasFeedback && nd > 1) passHasRestart = 1;
    int resolveSampled = 0;
    if (p0->useDynamicRendering && hasAnyResolve && nin > targetInEnd) {
        for (unsigned i = targetInEnd; i < nin && !resolveSampled; i++) {
            const rn_vk_image *r = in[i]->base ? in[i]->base : in[i];
            for (unsigned t = 0; t < nt; t++) {
                if (passTargets[t].resolve &&
                    (passTargets[t].resolve->base ? passTargets[t].resolve->base : passTargets[t].resolve) == r) {
                    resolveSampled = 1;
                    break;
                }
            }
            if (!resolveSampled && depth && depth->resolve &&
                (depth->resolve->base ? depth->resolve->base : depth->resolve) == r)
                resolveSampled = 1;
        }
    }
    const int inlineDynResolve = p0->useDynamicRendering && !passHasRestart && !partialArea && !anyClrScratch && !resolveSampled;
    const int useGeneralAttach = p0->fetchPass || passHasFeedback;
    const VkImageLayout colorAttachLayout = useGeneralAttach ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkImageLayout depthAttachLayout = useGeneralAttach ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkRenderPass beginPass = p0->rp;
    VkRenderPass resumePass = p0->rp;
    VkClearValue clears[9];
    uint32_t clearCount = 0;
    int inlineClearsDone = 0;
    if (!p0->useDynamicRendering && useGeneralAttach && !p0->fetchPass) {
        VkRenderPass grp = get_render_pass_variant(vk, p0, RN_RP_KEY_GENERAL);
        if (grp) { beginPass = grp; resumePass = grp; }
    }
    uint8_t uninitColorMask = 0;
    int uninitDepth = 0;
    for (unsigned i = 0; i < nt; i++) {
        const rn_vk_image *im = targets[i].image;
        if (!im) continue;
        const rn_vk_image *root = im->base ? im->base : im;
        if (!root->initialized && !root->dirty && !root->hostmem) {
            if (passSamples != VK_SAMPLE_COUNT_1_BIT) {
                if (!passTargets[i].clear && !passTargets[i].load_dont_care) {
                    passTargets[i].clear = 1;
                    memset(passTargets[i].color, 0, sizeof(passTargets[i].color));
                }
            } else if (partialArea || (!targets[i].clear && !targets[i].load_dont_care)) {
                uninitColorMask |= (uint8_t)(1u << i);
            }
        }
    }
    if (depth && depth->image) {
        const rn_vk_image *root = depth->image->base ? depth->image->base : depth->image;
        const int needD = (depth->image->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && !depth->clear_depth && !depth->load_dont_care_depth;
        const int needS = (depth->image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && !depth->clear_stencil && !depth->load_dont_care_stencil;
        if (!root->initialized && !root->dirty && !root->hostmem &&
            passSamples == VK_SAMPLE_COUNT_1_BIT && (partialArea || needD || needS))
            uninitDepth = 1;
    }
    if (p0->useDynamicRendering) {
        inlineClearsDone = (!depth || depth->image) && !passHasFeedback;
    } else {
        const int inlineClearEligible = (!depth || depth->image) && !p0->fetchPass && !passHasFeedback;
        if (inlineClearEligible) {
            const int allowStoreDc = !passHasRestart;
            uint32_t rpKey = useGeneralAttach ? RN_RP_KEY_GENERAL : 0u;
            uint32_t ci = 0;
            for (unsigned i = 0; i < nt; i++) {
                if (!passTargets[i].image) continue;
                const unsigned lcode = passTargets[i].clear ? 1u
                    : ((passTargets[i].load_dont_care && !partialArea) ? 2u : 0u);
                rpKey |= (lcode << (2u * i));
                if (allowStoreDc && passTargets[i].discard && !passTargets[i].resolve) rpKey |= (1u << (16u + i));
                fill_clear_color(passTargets[i].image->format, passTargets[i].color, &clears[ci].color);
                ci++;
            }
            if (depth) {
                const unsigned dl = depth->clear_depth ? 1u
                    : ((depth->load_dont_care_depth && !partialArea) ? 2u : 0u);
                const unsigned sl = depth->clear_stencil ? 1u
                    : ((depth->load_dont_care_stencil && !partialArea) ? 2u : 0u);
                rpKey |= (dl << 24u) | (sl << 27u);
                if (allowStoreDc && (depth->discard_depth || depth->discard) && !depth->resolve) rpKey |= (1u << 26u);
                if (allowStoreDc && (depth->discard_stencil || depth->discard) && !depth->resolve) rpKey |= (1u << 29u);
                clears[ci].depthStencil = (VkClearDepthStencilValue){depth->depth, depth->stencil};
                ci++;
            }
            if (rpKey != 0u) {
                VkRenderPass vp = get_render_pass_variant(vk, p0, rpKey);
                if (vp) {
                    beginPass = vp;
#ifdef RN_VK_CARET_TRACE
                    traceKey = rpKey;
#endif
                    clearCount = ci;
                    inlineClearsDone = 1;
                }
            } else {
                inlineClearsDone = 1;
            }
        }
    }
    VkRenderingAttachmentInfo dynBeginColors[8], dynResumeColors[8];
    VkRenderingAttachmentInfo dynBeginDepth, dynResumeDepth;
    VkRenderingAttachmentInfo dynBeginStencil, dynResumeStencil;
    VkRenderingInfo dynBeginInfo, dynResumeInfo;
    VkRenderingFragmentShadingRateAttachmentInfoKHR vrsAttInfo = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR,
    };
    rn_vk_image *vrsImg = (extra && extra->shading_rate_image && extra->shading_rate_image->view &&
        vk->attachmentShadingRate && anyDynRender && p0->hasAttachmentShadingRate)
        ? extra->shading_rate_image : NULL;
    if (vrsImg) {
        vrsAttInfo.imageView = vrsImg->view;
        vrsAttInfo.imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        vrsAttInfo.shadingRateAttachmentTexelSize = (VkExtent2D){
            vk->vrsTexelWidth ? vk->vrsTexelWidth : 8u,
            vk->vrsTexelHeight ? vk->vrsTexelHeight : 8u,
        };
    }
    VkResolveModeFlagBits dynDepthResMode = VK_RESOLVE_MODE_NONE, dynStencilResMode = VK_RESOLVE_MODE_NONE;
    int inlineColorResolveDone = 0, inlineDepthResolveDone = 0;
    if (anyDynRender) {
        const int allowStoreDc = !passHasRestart;
        const int needResumeInfo = passHasRestart;
        for (unsigned i = 0; i < nt; i++) {
            if (!passTargets[i].image) {
                dynBeginColors[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                if (needResumeInfo)
                    dynResumeColors[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                continue;
            }
            VkImageView av = image_attachment_view(vk, passTargets[i].image);
            if (!av) goto done;
            VkClearValue cv = {0};
            fill_clear_color(passTargets[i].image->format, passTargets[i].color, &cv.color);
            const VkAttachmentLoadOp cLoad = !inlineClearsDone ? VK_ATTACHMENT_LOAD_OP_LOAD
                : (passTargets[i].clear ? VK_ATTACHMENT_LOAD_OP_CLEAR
                    : ((passTargets[i].load_dont_care && !partialArea) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD));
            const int doInlineRes = inlineDynResolve && passTargets[i].resolve != NULL;
            VkImageView rv = VK_NULL_HANDLE;
            if (doInlineRes) {
                rv = image_attachment_view(vk, passTargets[i].resolve);
                if (!rv) goto done;
                inlineColorResolveDone = 1;
            }
            const VkAttachmentStoreOp cStore = (allowStoreDc && passTargets[i].discard && (!passTargets[i].resolve || doInlineRes))
                ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
            dynBeginColors[i] = (VkRenderingAttachmentInfo){
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = av,
                .imageLayout = colorAttachLayout,
                .resolveMode = doInlineRes
                    ? (rn_format_is_integer(passTargets[i].image->format) ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_AVERAGE_BIT)
                    : VK_RESOLVE_MODE_NONE,
                .resolveImageView = rv,
                .resolveImageLayout = doInlineRes ? colorAttachLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                .loadOp = cLoad,
                .storeOp = cStore,
                .clearValue = cv,
            };
            if (needResumeInfo) {
                dynResumeColors[i] = (VkRenderingAttachmentInfo){
                    .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                    .imageView = av,
                    .imageLayout = colorAttachLayout,
                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                };
            }
        }
        int dynHasDepth = 0, dynHasStencil = 0;
        if (depth && depth->image) {
            VkImageView dav = image_attachment_view(vk, depth->image);
            if (!dav) goto done;
            VkImageView drv = VK_NULL_HANDLE;
            const int doInlineDRes = inlineDynResolve && depth->resolve != NULL;
            if (doInlineDRes) {
                if (!depth_resolve_modes(vk, depth, &dynDepthResMode, &dynStencilResMode)) { rc = 6; goto done; }
                drv = image_attachment_view(vk, depth->resolve);
                if (!drv) goto done;
                inlineDepthResolveDone = 1;
            }
            const VkClearValue dcv = {.depthStencil = {depth->depth, depth->stencil}};
            if (fmt_has_depth(depth->image->fmt)) {
                dynHasDepth = 1;
                const VkAttachmentLoadOp dLoad = !inlineClearsDone ? VK_ATTACHMENT_LOAD_OP_LOAD
                    : (depth->clear_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR
                        : ((depth->load_dont_care_depth && !partialArea) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD));
                const VkAttachmentStoreOp dStore = (allowStoreDc && (depth->discard_depth || depth->discard) && (!depth->resolve || doInlineDRes))
                    ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
                const int resD = doInlineDRes && dynDepthResMode != VK_RESOLVE_MODE_NONE;
                dynBeginDepth = (VkRenderingAttachmentInfo){
                    .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                    .imageView = dav,
                    .imageLayout = depthAttachLayout,
                    .resolveMode = resD ? dynDepthResMode : VK_RESOLVE_MODE_NONE,
                    .resolveImageView = resD ? drv : VK_NULL_HANDLE,
                    .resolveImageLayout = resD ? depthAttachLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                    .loadOp = dLoad,
                    .storeOp = dStore,
                    .clearValue = dcv,
                };
                if (needResumeInfo) {
                    dynResumeDepth = (VkRenderingAttachmentInfo){
                        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                        .imageView = dav,
                        .imageLayout = depthAttachLayout,
                        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                    };
                }
            }
            if (fmt_has_stencil(depth->image->fmt)) {
                dynHasStencil = 1;
                const VkAttachmentLoadOp sLoad = !inlineClearsDone ? VK_ATTACHMENT_LOAD_OP_LOAD
                    : (depth->clear_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR
                        : ((depth->load_dont_care_stencil && !partialArea) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD));
                const VkAttachmentStoreOp sStore = (allowStoreDc && (depth->discard_stencil || depth->discard) && (!depth->resolve || doInlineDRes))
                    ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
                const int resS = doInlineDRes && dynStencilResMode != VK_RESOLVE_MODE_NONE;
                dynBeginStencil = (VkRenderingAttachmentInfo){
                    .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                    .imageView = dav,
                    .imageLayout = depthAttachLayout,
                    .resolveMode = resS ? dynStencilResMode : VK_RESOLVE_MODE_NONE,
                    .resolveImageView = resS ? drv : VK_NULL_HANDLE,
                    .resolveImageLayout = resS ? depthAttachLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                    .loadOp = sLoad,
                    .storeOp = sStore,
                    .clearValue = dcv,
                };
                if (needResumeInfo) {
                    dynResumeStencil = (VkRenderingAttachmentInfo){
                        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                        .imageView = dav,
                        .imageLayout = depthAttachLayout,
                        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                    };
                }
            }
        }
        dynBeginInfo = (VkRenderingInfo){
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .pNext = vrsImg ? &vrsAttInfo : NULL,
            .renderArea = {{0, 0}, {AW, AH}},
            .layerCount = layers ? layers : 1u,
            .colorAttachmentCount = nt,
            .pColorAttachments = nt ? dynBeginColors : NULL,
            .pDepthAttachment = dynHasDepth ? &dynBeginDepth : NULL,
            .pStencilAttachment = dynHasStencil ? &dynBeginStencil : NULL,
        };
        if (needResumeInfo) {
            dynResumeInfo = (VkRenderingInfo){
                .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                .pNext = vrsImg ? &vrsAttInfo : NULL,
                .renderArea = {{0, 0}, {AW, AH}},
                .layerCount = layers ? layers : 1u,
                .colorAttachmentCount = nt,
                .pColorAttachments = nt ? dynResumeColors : NULL,
                .pDepthAttachment = dynHasDepth ? &dynResumeDepth : NULL,
                .pStencilAttachment = dynHasStencil ? &dynResumeStencil : NULL,
            };
        }
    }
    rn_vk_image *uninitInputs[32];
    unsigned nUninitInputs = 0;
    for (unsigned i = 0; i < nin && nUninitInputs < 32u; i++) {
        rn_vk_image *root = in[i]->base ? in[i]->base : in[i];
        if (root->initialized || root->dirty || root->hostmem || root->sharedDirectBuf ||
            root->samples != VK_SAMPLE_COUNT_1_BIT || !root->img) continue;
        int isAtt = 0;
        for (unsigned t = 0; t < nt; t++) {
            if (targets[t].image && (targets[t].image->base ? targets[t].image->base : targets[t].image) == root) { isAtt = 1; break; }
            if (targets[t].resolve && (targets[t].resolve->base ? targets[t].resolve->base : targets[t].resolve) == root) { isAtt = 1; break; }
        }
        if (!isAtt && depth) {
            if (depth->image && (depth->image->base ? depth->image->base : depth->image) == root) isAtt = 1;
            if (depth->resolve && (depth->resolve->base ? depth->resolve->base : depth->resolve) == root) isAtt = 1;
        }
        if (isAtt) continue;
        int dup = 0;
        for (unsigned u = 0; u < nUninitInputs; u++) if (uninitInputs[u] == root) { dup = 1; break; }
        if (!dup) uninitInputs[nUninitInputs++] = root;
    }
#ifdef RN_VK_CARET_TRACE
    tracePass = caret_begin(batch, targets, nt, depth, AW, AH, nd, passHasFeedback);
    if (tracePass) {
        caret_emit(tracePass, "plan inline_clear=%d partial=%d restart_possible=%d zero_mask=%u zero_depth=%d snapshot_eligible=%d",
                   inlineClearsDone, partialArea, passHasRestart, uninitColorMask, uninitDepth, !!colorFeedback.target);
        for (unsigned i = 0; i < nt; i++) {
            const rn_vk_target *t = &passTargets[i];
            if (!t->image) continue;
            const VkAttachmentLoadOp load = p0->useDynamicRendering ? dynBeginColors[i].loadOp
                : rp_load_op((traceKey >> (2u * i)) & 3u);
            const int discard = p0->useDynamicRendering ? dynBeginColors[i].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE
                : (traceKey >> (16u + i)) & 1u;
            caret_emit(tracePass, "attachment slot=%u image=%u scratch=%d begin_load=%s begin_store=%s preclear=%d",
                       i, caret_image(t->image), !!clrScr[i],
                       caret_load(load == VK_ATTACHMENT_LOAD_OP_CLEAR, load == VK_ATTACHMENT_LOAD_OP_DONT_CARE),
                       discard ? "discard" : "store", !inlineClearsDone && t->clear);
        }
    }
#endif
    const size_t prevReadback = batch->readbackCount;
    if (vrsImg && vrsImg->dirty) in[nin++] = vrsImg;
    if (!inlineClearsDone && !prepare_view_clears(vk, passTargets, nt, depth, AW, AH)) goto done;
    if (!batch_schedule_readback_mode(batch, disc, ndisc, 1) ||
        !batch_prepare_render_images(batch, in, nin, out, nout)) {
        batch->readbackCount = prevReadback;
        goto done;
    }
    int didPreWork = 0;
    if ((uninitColorMask || uninitDepth) &&
        zero_init_uninitialized_targets(vk, cb, targets, nt, depth, uninitColorMask, uninitDepth))
        didPreWork = 1;
    for (unsigned i = 0; i < nUninitInputs; i++) {
        rn_vk_image *root = uninitInputs[i];
        if (root->aspect == VK_IMAGE_ASPECT_COLOR_BIT && image_format_zero_fills(vk, root)) {
            // A block-compressed texture cannot be cleared: zero_fill_image copies zeros into it instead.
            image_transition(vk, cb, root, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1);
            if (zero_fill_image(vk, cb, root)) didPreWork = 1;
        } else if (root->aspect != VK_IMAGE_ASPECT_COLOR_BIT && vk->CmdClearDepthStencilImage) {
            image_transition(vk, cb, root, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1);
            const VkClearDepthStencilValue zero = {0.0f, 0u};
            const VkImageSubresourceRange rg = image_range(root);
            vk->CmdClearDepthStencilImage(cb, root->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &rg);
            didPreWork = 1;
        }
    }
    if (!inlineClearsDone) {
        int anyClear = (depth && (depth->clear_depth || depth->clear_stencil));
        for (unsigned i = 0; i < nt && !anyClear; i++) if (passTargets[i].image && passTargets[i].clear) anyClear = 1;
        if (anyClear) {
            clear_attachments(batch, passTargets, nt, depth, AW, AH);
            didPreWork = 1;
        }
    }
    // Batch all sampled-input and attachment layout transitions into one vkCmdPipelineBarrier.
    rn_img_barrier_batch imgBarriers;
    imgBarriers.srcStage = 0; imgBarriers.dstStage = 0; imgBarriers.count = 0;
    int colorTransitioned = 0;
    int anyDepthSampledWithoutTransition = 0;
    int anyColorSampledWithoutTransition = 0;
    for (unsigned i = 0; i < nin; i++) {
        rn_vk_image *root = in[i]->base ? in[i]->base : in[i];
        int isTarget = 0;
        for (unsigned t = 0; t < nt; t++) {
            if (passTargets[t].image && (passTargets[t].image->base ? passTargets[t].image->base : passTargets[t].image) == root) { isTarget = 1; break; }
            if (inlineColorResolveDone && passTargets[t].resolve &&
                (passTargets[t].resolve->base ? passTargets[t].resolve->base : passTargets[t].resolve) == root) { isTarget = 1; break; }
        }
        if (!isTarget && depth && depth->image && (depth->image->base ? depth->image->base : depth->image) == root) isTarget = 1;
        if (!isTarget && inlineDepthResolveDone && depth && depth->resolve &&
            (depth->resolve->base ? depth->resolve->base : depth->resolve) == root) isTarget = 1;
        if (isTarget) continue;
        if (vrsImg && root == (vrsImg->base ? vrsImg->base : vrsImg)) continue;
        int isStorageOut = 0;
        for (unsigned o = storageOutStart; o < nout; o++)
            if (out[o] && (out[o]->base ? out[o]->base : out[o]) == root) { isStorageOut = 1; break; }
        const unsigned beforeCnt = imgBarriers.count;
        batch_image_transition_queued(batch, &imgBarriers, root, isStorageOut ? VK_IMAGE_LAYOUT_GENERAL : sampled_layout_for(root), 0);
        if (imgBarriers.count > beforeCnt) {
            if (batch->dirtyGfxColorCount) {
                for (unsigned ci = 0; ci < batch->dirtyGfxColorCount; ) {
                    if (batch->dirtyGfxColorRoots[ci] == root) {
                        batch->dirtyGfxColorRoots[ci] = batch->dirtyGfxColorRoots[--batch->dirtyGfxColorCount];
                        colorTransitioned = 1;
                    } else ci++;
                }
            }
        } else if (root->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
            anyDepthSampledWithoutTransition = 1;
        } else if (batch->dirtyGfxColorCount) {
            for (unsigned ci = 0; ci < batch->dirtyGfxColorCount; ci++) {
                if (batch->dirtyGfxColorRoots[ci] == root) {
                    anyColorSampledWithoutTransition = 1;
                    break;
                }
            }
        }
    }
    int colorOverlapHazard = 0;
    for (unsigned i = 0; i < nt; i++) {
        if (!passTargets[i].image) continue;
        const rn_vk_image *troot = passTargets[i].image->base ? passTargets[i].image->base : passTargets[i].image;
        // A recycled scratch may still be sampled by an earlier draw. Keep its
        // prior layout as the source of the execution dependency, even on CLEAR.
        const int discOld = !clrScr[i] && inlineClearsDone && !partialArea &&
            !passTargets[i].image->base && (passTargets[i].clear || passTargets[i].load_dont_care);
        const unsigned beforeCnt = imgBarriers.count;
        batch_image_transition_queued(batch, &imgBarriers, passTargets[i].image, colorAttachLayout, discOld);
        if (imgBarriers.count > beforeCnt) {
            for (unsigned ci = 0; ci < batch->dirtyGfxColorCount; ) {
                if (batch->dirtyGfxColorRoots[ci] == troot) {
                    batch->dirtyGfxColorRoots[ci] = batch->dirtyGfxColorRoots[--batch->dirtyGfxColorCount];
                    colorTransitioned = 1;
                } else ci++;
            }
        } else if (batch->dirtyGfxColorCount) {
            for (unsigned ci = 0; ci < batch->dirtyGfxColorCount; ci++) {
                if (batch->dirtyGfxColorRoots[ci] == troot) { colorOverlapHazard = 1; break; }
            }
        }
        if (inlineColorResolveDone && passTargets[i].resolve) {
            batch_image_transition_queued(batch, &imgBarriers, passTargets[i].resolve, colorAttachLayout,
                !passTargets[i].resolve->base);
        }
    }
    (void)colorTransitioned;
    if (depth && depth->image) {
        const int hasD = (depth->image->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
        const int hasS = (depth->image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
        const int discD = !hasD || depth->clear_depth || depth->load_dont_care_depth;
        const int discS = !hasS || depth->clear_stencil || depth->load_dont_care_stencil;
        const int discOld = inlineClearsDone && !partialArea && !depth->image->base && discD && discS;
        batch_image_transition_queued(batch, &imgBarriers, depth->image, depthAttachLayout, discOld);
        if (inlineDepthResolveDone && depth->resolve) {
            const int keepD = fmt_has_depth(depth->resolve->fmt) && dynDepthResMode == VK_RESOLVE_MODE_NONE;
            const int keepS = fmt_has_stencil(depth->resolve->fmt) && dynStencilResMode == VK_RESOLVE_MODE_NONE;
            batch_image_transition_queued(batch, &imgBarriers, depth->resolve, depthAttachLayout,
                !depth->resolve->base && !keepD && !keepS);
        }
    }
    if (vrsImg) {
        batch_image_transition_queued(batch, &imgBarriers, vrsImg,
            VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR, 0);
    }
    img_barrier_batch_flush(vk, cb, &imgBarriers);
    if (noccGroups && !init_buffer(vk, cb, &batch->inits, extra->visibility_buffer, 0, &didPreWork)) goto done;
    if (__atomic_load_n(&vk->unzeroedBuffers, __ATOMIC_RELAXED) > 0) {
        for (unsigned d = 0; d < nd; d++) {
            const rn_vk_draw *dr = &draws[d];
            const rn_vk_render *p = dr->pipe;
            for (unsigned i = 0; i < p->nvl; i++)
                if (!init_buffer(vk, cb, &batch->inits, dr->vbufs[p->vlbind[i]].buffer, 0, &didPreWork)) goto done;
            if (!init_buffer(vk, cb, &batch->inits, dr->index_buffer, 0, &didPreWork) ||
                !init_buffer(vk, cb, &batch->inits, dr->indirect_buffer, 0, &didPreWork)) goto done;
            for (int s = 0; s < 2; s++) {
                const rn_vk_arg *args = s ? dr->fargs : dr->vargs;
                if (args && !init_bound_buffers(vk, cb, &batch->inits, p->n[s], p->kinds[s], p->counts[s],
                                                args, &didPreWork)) goto done;
            }
        }
    }
    if (occPool) vk->CmdResetQueryPool(cb, occPool, 0, noccGroups);
    if (timestampPool) vk->CmdResetQueryPool(cb, timestampPool, 0, timestampCount);
    if (anyUsesHeap && rn_vk_heap_flush_dirty_images(vk, cb)) {
        didPreWork = 1;
    }
    const int needGfxStorage = batch->dirtyGfx && (batch->dirtyGfxStorage || batch->dirtyGfxColorAll);
    const int needGfxDepth = batch->dirtyGfx && batch->dirtyGfxDepth && (depth != NULL || anyDepthSampledWithoutTransition);
    const int needGfxColorSampled = batch->dirtyGfx && anyColorSampledWithoutTransition;
    const int needGfxColor = batch->dirtyGfx && colorOverlapHazard;
    if (batch->dirtyCompute || needGfxStorage || needGfxDepth || needGfxColorSampled || needGfxColor || batch->dirtyTransfer || didPreWork) {
        if (!batch->dirtyCompute && !needGfxStorage && !needGfxDepth && !needGfxColorSampled && !batch->dirtyTransfer && !didPreWork) {
            rn_cmd_mem_barrier2(vk, cb,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, 0);
            batch->dirtyGfxColorCount = 0;
        } else {
            VkPipelineStageFlags2 srcStage2 = 0;
            VkAccessFlags2 srcAccess2 = 0;
            if (batch->dirtyCompute) {
                srcStage2 |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                srcAccess2 |= VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            }
            if (needGfxStorage || needGfxDepth || needGfxColorSampled || needGfxColor) {
                srcStage2 |= VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
                if (needGfxColorSampled || needGfxColor || needGfxStorage) srcAccess2 |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                if (needGfxDepth || needGfxStorage) srcAccess2 |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                if (needGfxStorage) srcAccess2 |= VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            }
            if (batch->dirtyTransfer || didPreWork) {
                srcStage2 |= VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
                srcAccess2 |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
                if (didPreWork && !inlineClearsDone) {
                    srcStage2 |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                    srcAccess2 |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                }
            }
            const VkAccessFlags2 dstAccess2 = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
                VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT |
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                (vrsImg ? VK_ACCESS_2_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR : 0) |
                (vk->fetchInputLimit ? VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT : 0);
            rn_cmd_mem_barrier2(vk, cb, srcStage2, srcAccess2, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, dstAccess2, 0);
            batch->dirtyCompute = batch->dirtyTransfer = 0;
            if (needGfxStorage) {
                batch->dirtyGfx = 0;
                batch->dirtyGfxStorage = batch->dirtyGfxDepth = batch->dirtyGfxColorAll = batch->dirtyGfxColorCount = 0;
            } else {
                if (needGfxDepth) batch->dirtyGfxDepth = 0;
                if (needGfxColorSampled || needGfxColor) batch->dirtyGfxColorCount = 0;
            }
        }
    }
    if (hasIndirect) {
        rn_cmd_mem_barrier2(vk, cb,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT |
            VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT,
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, 0);
    }
    VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = beginPass,
        .framebuffer = fb, .renderArea = {{0, 0}, {AW, AH}},
        .clearValueCount = clearCount, .pClearValues = clearCount ? clears : NULL};
    int activeDynRender = p0->useDynamicRendering;
    int colorLocNonIdentity = 0;
    uint32_t activeColorLocs[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    const int firstSnapshot = colorFeedback.snapshot && draw_samples_image(&draws[0], colorFeedback.target, 1);
    if (firstSnapshot) snapshot_color_feedback(batch, &imgBarriers, &colorFeedback, colorAttachLayout);
    if (activeDynRender) vk->CmdBeginRendering(cb, &dynBeginInfo);
    else vk->CmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    const int applySampleLocs = extra && extra->sample_position_count > 0 && vk->sampleLocations && vk->CmdSetSampleLocationsEXT &&
        ((vk->sampleLocationCounts & p0->samples) != 0);
    VkSampleLocationEXT passSampleLocs[16];
    VkSampleLocationsInfoEXT passSampleLocInfo = {
        .sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT,
        .sampleLocationsPerPixel = p0->samples,
        .sampleLocationGridSize = {1, 1},
    };
    if (applySampleLocs) {
        uint32_t sc = extra->sample_position_count <= 16u ? extra->sample_position_count : 16u;
        for (uint32_t si = 0; si < sc; si++) {
            passSampleLocs[si].x = extra->sample_positions[si][0];
            passSampleLocs[si].y = extra->sample_positions[si][1];
        }
        passSampleLocInfo.sampleLocationsCount = sc;
        passSampleLocInfo.pSampleLocations = passSampleLocs;
        vk->CmdSetSampleLocationsEXT(cb, &passSampleLocInfo);
    }
    const int applyShadingRate = ((vrsImg != NULL) ||
        (extra && (extra->shading_rate_size[0] > 1 || extra->shading_rate_size[1] > 1))) &&
        (vk->pipelineShadingRate || vk->attachmentShadingRate) && vk->CmdSetFragmentShadingRateKHR;
    VkExtent2D passFragSize = {
        vrsImg ? 1u : ((extra && extra->shading_rate_size[0]) ? extra->shading_rate_size[0] : 1u),
        vrsImg ? 1u : ((extra && extra->shading_rate_size[1]) ? extra->shading_rate_size[1] : 1u),
    };
    VkFragmentShadingRateCombinerOpKHR passFsrComb[2] = {
        VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
        vrsImg ? VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR : VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
    };
    if (applyShadingRate) vk->CmdSetFragmentShadingRateKHR(cb, &passFragSize, passFsrComb);
    rbi.renderPass = resumePass;
    rbi.clearValueCount = 0;
    rbi.pClearValues = NULL;
    int currentFetchPass = p0->fetchPass;
    VkFramebuffer activeFb = fb;
    int prevFeedback = 0;
    int queryActive = 0;
    uint32_t queryMode = 0, noccUsed = 0;
    uint64_t queryOff = 0;
    int pipeValid = 0, dynValid = 0, primRestartValid = 0, depthDynValid = 0, stencilOpValid = 0, depthBoundsValid = 0, vpValid = 0, blendValid = 0, dsRefValid = 0;
    int depthClampValid = 0, polyModeValid = 0, provValid = 0, patchCpValid = 0;
    int prevDynPipe = 0, prevMultiVp = 0, prevDynDepthBounds = 0, prevStaticDepthBounds = 0;
    int prevDynDepthClamp = 0, prevDynPolyMode = 0, prevDynProv = 0, prevDynPatchCp = 0;
    VkPipeline lastPipe = VK_NULL_HANDLE;
    unsigned lastPIdx = 0;
    VkBool32 lastPrimRestart = VK_FALSE;
    VkBool32 lastDepthClamp = VK_FALSE;
    VkPolygonMode lastPolygonMode = VK_POLYGON_MODE_FILL;
    VkProvokingVertexModeEXT lastProvokingMode = VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;
    uint32_t lastPatchCp = 0;
    VkCullModeFlags lastCull = 0;
    VkFrontFace lastFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    VkBool32 lastDepthTest = VK_FALSE, lastDepthWrite = VK_FALSE, lastStencilTest = VK_FALSE, lastDepthBoundsEnable = VK_FALSE;
    VkCompareOp lastDepthCmp = VK_COMPARE_OP_ALWAYS;
    rn_vk_depth_state lastDepthState = {0};
    VkViewport lastVp = {0};
    VkRect2D lastSc = {{0, 0}, {0, 0}};
    float lastBlendColor[4] = {0};
    uint32_t lastStencilRef[2] = {0};
    float lastDepthBias[3] = {0};
    float lastDepthBounds[2] = {0.0f, 1.0f};
    VkPipelineLayout lastPL = VK_NULL_HANDLE;
    VkPipelineLayout lastPushPL = VK_NULL_HANDLE;
    int lastPushSetIdx = -1;
    const VkWriteDescriptorSet *lastPushWrites = NULL;
    uint32_t lastPushCount = 0;
    const rn_vk_render *lastBoundPipe[2] = {NULL, NULL};
    const rn_vk_arg *lastBoundArgs[2] = {NULL, NULL};
    VkDescriptorSet lastSet[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDescriptorSet lastHeapSet = VK_NULL_HANDLE;
    VkDeviceAddress lastDbBoundAddr = 0;
    VkDeviceSize lastDbOff[2] = {UINT64_MAX, UINT64_MAX};
    uint8_t lastDynCount[2] = {0, 0};
    uint32_t lastDynOffs[2][RN_VK_MAX_BINDINGS];
    uint32_t vbufBoundMask = 0;
    VkBuffer lastVbuf[RN_VK_MAX_VERTEX_BINDINGS];
    VkDeviceSize lastVoff[RN_VK_MAX_VERTEX_BINDINGS];
    VkDeviceSize lastVstride[RN_VK_MAX_VERTEX_BINDINGS];
    uint8_t lastVdyn[RN_VK_MAX_VERTEX_BINDINGS];
    int idxBound = 0;
    VkBuffer lastIdxBuf = VK_NULL_HANDLE;
    VkDeviceSize lastIdxOff = 0, lastIdxLength = 0;
    VkIndexType lastIdxType = VK_INDEX_TYPE_UINT16;
    uint32_t nextTimestamp = 0;
    const int useDs = rn_vk_use_drawsync(vk);
    const int useBs = rn_vk_use_blendsync(vk);
    int lastHasVp = -1, lastHasSc = -1, lastHasBlend = -1;
    double lastRawVp[6] = {0};
    uint32_t lastRawSc[4] = {0};
    int gfxPushValid = 0;
    VkPipelineLayout lastGfxPushPl = VK_NULL_HANDLE;
    VkShaderStageFlags lastGfxPushStages = 0;
    uint32_t lastGfxPushBytes = 0;
    uint8_t lastGfxPushData[128];
    for (unsigned d = 0; d < nd; d++) {
        if (timestampPool) write_render_timestamps(vk, cb, timestampPool, timestamps, timestampCount, &nextTimestamp, d);
        const rn_vk_draw *dr = &draws[d];
        const int feedback = !passHasFeedback ? 0 :
            ((d && (stageReused[2 * d + 0] & 2u) && (stageReused[2 * d + 1] & 2u))
                ? prevFeedback : samples_target(dr, passTargets, nt));
        const int fetchChanged = d && (dr->pipe->fetchPass != currentFetchPass);
        const int modeChanged = d && (dr->pipe->useDynamicRendering != activeDynRender);
        const int restarted = d && (dr->barrier_before || feedback || prevFeedback || fetchChanged || modeChanged);
        const int snapshot = d ? (feedback && colorFeedback.snapshot && draw_samples_image(dr, colorFeedback.target, 1))
                               : firstSnapshot;
        int emittedOrderedBarrier = 0;
        if (restarted) {
            if (queryActive && occPool) { vk->CmdEndQuery(cb, occPool, noccUsed - 1); queryActive = 0; }
            if (activeDynRender) vk->CmdEndRendering(cb);
            else vk->CmdEndRenderPass(cb);
            if (fetchChanged) {
                currentFetchPass = dr->pipe->fetchPass;
                const VkImageLayout nextColor = (currentFetchPass || passHasFeedback) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                const VkImageLayout nextDepth = (currentFetchPass || passHasFeedback) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                for (unsigned ti = 0; ti < nt; ti++)
                    if (passTargets[ti].image) batch_image_transition(batch, passTargets[ti].image, nextColor, 0);
                if (depth && depth->image) batch_image_transition(batch, depth->image, nextDepth, 0);
                if (anyDynRender) {
                    for (unsigned ti = 0; ti < nt; ti++)
                        if (passTargets[ti].image) dynResumeColors[ti].imageLayout = nextColor;
                    if (depth && depth->image) {
                        dynResumeDepth.imageLayout = nextDepth;
                        dynResumeStencil.imageLayout = nextDepth;
                    }
                }
            }
            activeDynRender = dr->pipe->useDynamicRendering;
            if (!activeDynRender && (fetchChanged || modeChanged)) {
                VkRenderPass nextRp = (passHasFeedback && !currentFetchPass)
                    ? (get_render_pass_variant(vk, dr->pipe, RN_RP_KEY_GENERAL) ?: dr->pipe->rp)
                    : dr->pipe->rp;
                rbi.renderPass = nextRp;
                VkImageView rviews[9];
                const rn_vk_image *rimgs[9];
                unsigned rnviews = 0;
                for (unsigned ti = 0; ti < nt; ti++) if (passTargets[ti].image) {
                    rviews[rnviews] = image_attachment_view(vk, passTargets[ti].image);
                    rimgs[rnviews++] = passTargets[ti].image;
                }
                if (depth && depth->image) {
                    rviews[rnviews] = image_attachment_view(vk, depth->image);
                    rimgs[rnviews++] = depth->image;
                }
                VkFramebuffer nfb = fb_cache_lookup(vk, nextRp, W, H, layers, rnviews, rviews);
                if (!nfb) {
                    VkFramebufferCreateInfo nfbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = nextRp,
                        .attachmentCount = rnviews, .pAttachments = rnviews ? rviews : NULL, .width = W, .height = H, .layers = layers};
                    if (vk->CreateFramebuffer(vk->dev, &nfbi, NULL, &nfb) == VK_SUCCESS) {
                        if (!fb_cache_insert(vk, nfb, nextRp, W, H, layers, rnviews, rviews, rimgs)) {
                            if (!fbOwned && !fb) { fb = nfb; fbOwned = 1; }
                            else { vk->DestroyFramebuffer(vk->dev, nfb, NULL); rc = 2; goto done; }
                        }
                    } else {
                        rc = 2;
                        goto done;
                    }
                }
                activeFb = nfb;
                rbi.framebuffer = activeFb;
            }
            rn_cmd_mem_barrier2(vk, cb,
                VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, 0);
            if (snapshot) snapshot_color_feedback(batch, &imgBarriers, &colorFeedback, colorAttachLayout);
            if (activeDynRender) vk->CmdBeginRendering(cb, &dynResumeInfo);
            else vk->CmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            colorLocNonIdentity = 0;
            if (applySampleLocs) vk->CmdSetSampleLocationsEXT(cb, &passSampleLocInfo);
            if (applyShadingRate) vk->CmdSetFragmentShadingRateKHR(cb, &passFragSize, passFsrComb);
            pipeValid = dynValid = primRestartValid = depthDynValid = stencilOpValid = depthBoundsValid = vpValid = blendValid = dsRefValid = 0;
            depthClampValid = polyModeValid = provValid = patchCpValid = 0;
            lastHasVp = lastHasSc = lastHasBlend = -1;
            lastPL = VK_NULL_HANDLE;
            lastPushPL = VK_NULL_HANDLE;
            lastPushSetIdx = -1;
            lastPushWrites = NULL;
            lastPushCount = 0;
            lastBoundPipe[0] = lastBoundPipe[1] = NULL;
            lastBoundArgs[0] = lastBoundArgs[1] = NULL;
            lastSet[0] = lastSet[1] = lastSet[2] = VK_NULL_HANDLE;
            lastHeapSet = VK_NULL_HANDLE;
            lastDbBoundAddr = 0;
            lastDbOff[0] = lastDbOff[1] = UINT64_MAX;
            lastDynCount[0] = lastDynCount[1] = 0;
            vbufBoundMask = 0;
            idxBound = 0;
            gfxPushValid = 0;
        } else if (d && vk->orderedColorBlend && nt && (vk->orderedAllDraws || dr->pipe->blendEnabled)) {
            const VkPipelineStageFlags2 syncStages = vk->orderedAllDraws
                ? (vk->fetchInputLimit
                    ? (VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT)
                    : (VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT))
                : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            rn_cmd_mem_barrier2(vk, cb, syncStages, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                syncStages, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_DEPENDENCY_BY_REGION_BIT);
            emittedOrderedBarrier = 1;
        }
#ifdef RN_VK_CARET_TRACE
        if (tracePass && snapshot)
            caret_emit(tracePass, "snapshot d=%u source=%u image=%u", d, caret_image(colorFeedback.target),
                       caret_image(colorFeedback.snapshot));
#endif
        const int hadPrevFeedback = prevFeedback;
        prevFeedback = feedback;
        if (d && !restarted && useDs && !emittedOrderedBarrier && dr->pipe->nvl)
            rn_cmd_mem_barrier2(vk, cb, VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT, VK_ACCESS_2_NONE, 0);
        if (d && useBs && !emittedOrderedBarrier && dr->pipe->blendEnabled && !(feedback || hadPrevFeedback)) {
            rn_cmd_mem_barrier2(vk, cb,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_DEPENDENCY_BY_REGION_BIT);
        }
        if (!vk->orderedFetch && (dr->pipe->n_in || (d && draws[d - 1].pipe->n_in))) {
            // Framebuffer fetch: order the colour writes and input reads of the earlier draw (and the load or clear, for the first) before this draw's reads and writes, per pixel.
            const VkPipelineStageFlags2 fbStages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            rn_cmd_mem_barrier2(vk, cb,
                fbStages, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT,
                fbStages, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT,
                VK_DEPENDENCY_BY_REGION_BIT);
        }
        if (!pipeValid || dr->pipe->pipe != lastPipe) {
            vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pipe);
            if (pipeValid) {
                if (!dr->pipe->dynamicState || !prevDynPipe) dynValid = primRestartValid = depthDynValid = stencilOpValid = 0;
                if (!dr->pipe->dynamicDepthClamp || !prevDynDepthClamp) depthClampValid = 0;
                if (!dr->pipe->dynamicPolygonMode || !prevDynPolyMode) polyModeValid = 0;
                if (!dr->pipe->dynamicProvokingVertex || !prevDynProv) provValid = 0;
                if (!dr->pipe->dynamicPatchControlPoints || !prevDynPatchCp) patchCpValid = 0;
                if (dr->pipe->dynamicDepthBounds != prevDynDepthBounds ||
                    dr->pipe->depthBoundsTest != prevStaticDepthBounds) depthBoundsValid = 0;
                if (dr->pipe->multiViewport || prevMultiVp) vpValid = 0;
            }
            lastPipe = dr->pipe->pipe;
            prevDynPipe = dr->pipe->dynamicState;
            prevDynDepthClamp = dr->pipe->dynamicDepthClamp;
            prevDynPolyMode = dr->pipe->dynamicPolygonMode;
            prevDynProv = dr->pipe->dynamicProvokingVertex;
            prevDynPatchCp = dr->pipe->dynamicPatchControlPoints;
            prevDynDepthBounds = dr->pipe->dynamicDepthBounds;
            prevStaticDepthBounds = dr->pipe->depthBoundsTest;
            prevMultiVp = dr->pipe->multiViewport;
            pipeValid = 1;
        }
        if (activeDynRender && nt && vk->CmdSetRenderingAttachmentLocations) {
            if (dr->pipe->hasColorLocationMap) {
                if (!colorLocNonIdentity || memcmp(activeColorLocs, dr->pipe->colorLocationMap, nt * sizeof(uint32_t)) != 0) {
                    const VkRenderingAttachmentLocationInfo locInfo = {
                        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO,
                        .colorAttachmentCount = nt,
                        .pColorAttachmentLocations = dr->pipe->colorLocationMap,
                    };
                    vk->CmdSetRenderingAttachmentLocations(cb, &locInfo);
                    memcpy(activeColorLocs, dr->pipe->colorLocationMap, nt * sizeof(uint32_t));
                    colorLocNonIdentity = 1;
                }
            } else if (colorLocNonIdentity) {
                static const uint32_t identityLocs[8] = {0, 1, 2, 3, 4, 5, 6, 7};
                const VkRenderingAttachmentLocationInfo locInfo = {
                    .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO,
                    .colorAttachmentCount = nt,
                    .pColorAttachmentLocations = identityLocs,
                };
                vk->CmdSetRenderingAttachmentLocations(cb, &locInfo);
                colorLocNonIdentity = 0;
            }
        }
        if (dr->pipe->dynamicState) {
            static const VkPrimitiveTopology dynTopo[5] = {
                VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
            };
            const unsigned prim = dr->has_dyn_state ? dr->dyn_topology : dr->pipe->topology;
            const unsigned pIdx = prim < 5 ? prim : 3;
            const VkCullModeFlags cull = dr->has_dyn_state ? (VkCullModeFlags)dr->dyn_cull_mode : dr->pipe->cullMode;
            const VkFrontFace face = (dr->has_dyn_state ? dr->dyn_front_cw : dr->pipe->frontClockwise)
                ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
            if (!dr->pipe->isMesh && !dr->pipe->isTess && (!dynValid || pIdx != lastPIdx)) {
                vk->CmdSetPrimitiveTopologyEXT(cb, dynTopo[pIdx]);
                lastPIdx = pIdx;
            }
            if (dr->pipe->dynamicPrimRestart) {
                const VkBool32 wantRestart = (pIdx == 2 || pIdx == 4) ? VK_TRUE : VK_FALSE;
                if (!primRestartValid || wantRestart != lastPrimRestart) {
                    vk->CmdSetPrimitiveRestartEnableEXT(cb, wantRestart);
                    lastPrimRestart = wantRestart;
                    primRestartValid = 1;
                }
            }
            if (!dynValid || cull != lastCull) {
                vk->CmdSetCullModeEXT(cb, cull);
                lastCull = cull;
            }
            if (!dynValid || face != lastFace) {
                vk->CmdSetFrontFaceEXT(cb, face);
                lastFace = face;
            }
            if (dr->pipe->dynamicDepthClamp) {
                const VkBool32 wantClamp = (dr->has_dyn_state ? dr->dyn_depth_clamp : dr->pipe->depthClampDefault) ? VK_TRUE : VK_FALSE;
                if (!depthClampValid || wantClamp != lastDepthClamp) {
                    vk->CmdSetDepthClampEnableEXT(cb, wantClamp);
                    lastDepthClamp = wantClamp;
                    depthClampValid = 1;
                }
            }
            if (dr->pipe->dynamicPolygonMode) {
                const VkPolygonMode wantPoly = (dr->has_dyn_state ? dr->dyn_polygon_line : dr->pipe->polygonLineDefault)
                    ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
                if (!polyModeValid || wantPoly != lastPolygonMode) {
                    vk->CmdSetPolygonModeEXT(cb, wantPoly);
                    lastPolygonMode = wantPoly;
                    polyModeValid = 1;
                }
            }
            if (dr->pipe->dynamicProvokingVertex) {
                const VkProvokingVertexModeEXT wantProv = (dr->has_dyn_state ? dr->dyn_provoking_last : dr->pipe->provokingLastDefault)
                    ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;
                if (!provValid || wantProv != lastProvokingMode) {
                    vk->CmdSetProvokingVertexModeEXT(cb, wantProv);
                    lastProvokingMode = wantProv;
                    provValid = 1;
                }
            }
            if (dr->pipe->dynamicPatchControlPoints) {
                uint32_t wantCp = (dr->has_dyn_state && dr->dyn_patch_control_points)
                    ? (uint32_t)dr->dyn_patch_control_points : dr->pipe->patchControlPoints;
                if (!wantCp) wantCp = 1u;
                if (!patchCpValid || wantCp != lastPatchCp) {
                    vk->CmdSetPatchControlPointsEXT(cb, wantCp);
                    lastPatchCp = wantCp;
                    patchCpValid = 1;
                }
            }
            dynValid = 1;
            if (depthFormat != VK_FORMAT_UNDEFINED) {
                const rn_vk_depth_state *ds = dr->has_dyn_state ? &dr->dyn_depth : &dr->pipe->defaultDepth;
                const VkBool32 hasDepth = (dr->pipe->depthAspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0 ? VK_TRUE : VK_FALSE;
                const VkBool32 hasStencil = (dr->pipe->depthAspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 ? VK_TRUE : VK_FALSE;
                const VkBool32 wantDepthWrite = (hasDepth && ds->depth_write) ? VK_TRUE : VK_FALSE;
                const VkCompareOp wantDepthCmp = (VkCompareOp)(ds->depth_compare <= VK_COMPARE_OP_ALWAYS ? ds->depth_compare : VK_COMPARE_OP_ALWAYS);
                const VkBool32 wantStencilTest = (hasStencil && ds->stencil_test) ? VK_TRUE : VK_FALSE;
                if (!depthDynValid || hasDepth != lastDepthTest) {
                    vk->CmdSetDepthTestEnableEXT(cb, hasDepth);
                    lastDepthTest = hasDepth;
                }
                if (!depthDynValid || wantDepthWrite != lastDepthWrite) {
                    vk->CmdSetDepthWriteEnableEXT(cb, wantDepthWrite);
                    lastDepthWrite = wantDepthWrite;
                }
                if (!depthDynValid || wantDepthCmp != lastDepthCmp) {
                    vk->CmdSetDepthCompareOpEXT(cb, wantDepthCmp);
                    lastDepthCmp = wantDepthCmp;
                }
                if (!depthDynValid || wantStencilTest != lastStencilTest) {
                    vk->CmdSetStencilTestEnableEXT(cb, wantStencilTest);
                    lastStencilTest = wantStencilTest;
                }
                depthDynValid = 1;
                if (!stencilOpValid ||
                    !rn_stencil_face_eq(&ds->front, &lastDepthState.front) ||
                    !rn_stencil_face_eq(&ds->back, &lastDepthState.back)) {
                    vk->CmdSetStencilOpEXT(cb, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp)ds->front.fail, (VkStencilOp)ds->front.pass,
                        (VkStencilOp)ds->front.depth_fail, (VkCompareOp)(ds->front.compare <= VK_COMPARE_OP_ALWAYS ? ds->front.compare : VK_COMPARE_OP_ALWAYS));
                    vk->CmdSetStencilOpEXT(cb, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp)ds->back.fail, (VkStencilOp)ds->back.pass,
                        (VkStencilOp)ds->back.depth_fail, (VkCompareOp)(ds->back.compare <= VK_COMPARE_OP_ALWAYS ? ds->back.compare : VK_COMPARE_OP_ALWAYS));
                    vk->CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_BIT, ds->front.read_mask);
                    vk->CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_BACK_BIT, ds->back.read_mask);
                    vk->CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_BIT, ds->front.write_mask);
                    vk->CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_BACK_BIT, ds->back.write_mask);
                    lastDepthState.front = ds->front;
                    lastDepthState.back = ds->back;
                    stencilOpValid = 1;
                }
            }
        }
        {
            uint32_t dynOffs[2 * RN_VK_MAX_BINDINGS];
            const int ps = dr->pipe->pushDescStage;
            const int samePl = (dr->pipe->pl == lastPL);
            if (!samePl) {
                lastPL = dr->pipe->pl;
                lastSet[0] = lastSet[1] = lastSet[2] = VK_NULL_HANDLE;
                lastHeapSet = VK_NULL_HANDLE;
                lastDbOff[0] = lastDbOff[1] = UINT64_MAX;
                lastBoundPipe[0] = lastBoundPipe[1] = NULL;
                lastBoundArgs[0] = lastBoundArgs[1] = NULL;
                lastDynCount[0] = lastDynCount[1] = 0;
                lastPushPL = VK_NULL_HANDLE;
                lastPushSetIdx = -1;
                lastPushWrites = NULL;
                lastPushCount = 0;
            }
            if (dr->pipe->useDescBuf) {
                const VkDeviceAddress a0 = dr->pipe->n[0] ? passDbAddr[2 * d + 0] : 0;
                const VkDeviceAddress a1 = dr->pipe->n[1] ? passDbAddr[2 * d + 1] : 0;
                const VkDeviceSize o0 = passDbOff[2 * d + 0];
                const VkDeviceSize o1 = passDbOff[2 * d + 1];
                if (a0 && a1 && a0 != a1) {
                    const VkDescriptorBufferBindingInfoEXT bi2[2] = {
                        {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT, .address = a0,
                         .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT},
                        {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT, .address = a1,
                         .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT},
                    };
                    vk->CmdBindDescriptorBuffersEXT(cb, 2u, bi2);
                    const uint32_t idxs[2] = {0u, 1u};
                    const VkDeviceSize offs[2] = {o0, o1};
                    vk->CmdSetDescriptorBufferOffsetsEXT(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 0u, 2u, idxs, offs);
                    lastDbBoundAddr = 0;
                    lastDbOff[0] = o0;
                    lastDbOff[1] = o1;
                } else {
                    const VkDeviceAddress commonAddr = a0 ? a0 : a1;
                    int reboundBuf = 0;
                    if (commonAddr && commonAddr != lastDbBoundAddr) {
                        VkDescriptorBufferBindingInfoEXT biDb = {
                            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
                            .address = commonAddr,
                            .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT |
                                     VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT,
                        };
                        vk->CmdBindDescriptorBuffersEXT(cb, 1u, &biDb);
                        lastDbBoundAddr = commonAddr;
                        reboundBuf = 1;
                    }
                    const int need0 = dr->pipe->n[0] && (reboundBuf || !samePl || o0 != lastDbOff[0]);
                    const int need1 = dr->pipe->n[1] && (reboundBuf || !samePl || o1 != lastDbOff[1]);
                    if (need0 && need1) {
                        const uint32_t idxs[2] = {0u, 0u};
                        const VkDeviceSize offs[2] = {o0, o1};
                        vk->CmdSetDescriptorBufferOffsetsEXT(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 0u, 2u, idxs, offs);
                        lastDbOff[0] = o0;
                        lastDbOff[1] = o1;
                    } else if (need0) {
                        const uint32_t idx0 = 0u;
                        vk->CmdSetDescriptorBufferOffsetsEXT(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 0u, 1u, &idx0, &o0);
                        lastDbOff[0] = o0;
                    } else if (need1) {
                        const uint32_t idx1 = 0u;
                        vk->CmdSetDescriptorBufferOffsetsEXT(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 1u, 1u, &idx1, &o1);
                        lastDbOff[1] = o1;
                    }
                }
            } else if (ps >= 0) {
                const VkWriteDescriptorSet *pw = w + pushWriteOff[d];
                const uint32_t pcnt = dr->pipe->n[ps];
                if (lastPushPL != dr->pipe->pl || lastPushSetIdx != ps || lastPushWrites != pw || lastPushCount != pcnt) {
                    vk->CmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, (uint32_t)ps, pcnt, pw);
                    lastPushPL = dr->pipe->pl;
                    lastPushSetIdx = ps;
                    lastPushWrites = pw;
                    lastPushCount = pcnt;
                }
                const int os = 1 - ps;
                if (sets[3 * d + os] != VK_NULL_HANDLE) {
                    const uint8_t dco = dr->pipe->dynCount[os];
                    const rn_vk_arg *oargs = os ? dr->fargs : dr->vargs;
                    int osSame = 0;
                    if (samePl && dr->pipe == lastBoundPipe[os] && sets[3 * d + os] == lastSet[os] &&
                        dco == lastDynCount[os] && oargs == lastBoundArgs[os]) {
                        osSame = 1;
                    } else {
                        osSame = (samePl && sets[3 * d + os] == lastSet[os] && dco == lastDynCount[os]);
                        for (unsigned i = 0; i < dco; i++) {
                            const rn_vk_arg *a = &oargs[dr->pipe->dynArgIdx[os][i]];
                            const uint32_t off = arg_uses_dynamic_offset(vk, dr->pipe->dynIsUbo[os][i], a) ? (uint32_t)a->offset : 0u;
                            dynOffs[i] = off;
                            if (osSame && off != lastDynOffs[os][i]) osSame = 0;
                        }
                    }
                    if (!osSame) {
                        vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, (uint32_t)os, 1,
                            &sets[3 * d + os], dco, dco ? dynOffs : NULL);
                        lastBoundPipe[os] = dr->pipe;
                        lastBoundArgs[os] = oargs;
                        lastSet[os] = sets[3 * d + os];
                        lastDynCount[os] = dco;
                        for (unsigned i = 0; i < dco; i++) lastDynOffs[os][i] = dynOffs[i];
                    }
                }
            } else {
                const uint8_t dc0 = dr->pipe->dynCount[0], dc1 = dr->pipe->dynCount[1];
                int s0Same = 0, s1Same = 0;
                if (samePl && dr->pipe == lastBoundPipe[0] && sets[3 * d] == lastSet[0] && dc0 == lastDynCount[0] && dr->vargs == lastBoundArgs[0]) {
                    s0Same = 1;
                } else {
                    s0Same = (samePl && sets[3 * d] == lastSet[0] && dc0 == lastDynCount[0]);
                    for (unsigned i = 0; i < dc0; i++) {
                        const rn_vk_arg *a = &dr->vargs[dr->pipe->dynArgIdx[0][i]];
                        const uint32_t off = arg_uses_dynamic_offset(vk, dr->pipe->dynIsUbo[0][i], a) ? (uint32_t)a->offset : 0u;
                        dynOffs[i] = off;
                        if (s0Same && off != lastDynOffs[0][i]) s0Same = 0;
                    }
                }
                if (samePl && dr->pipe == lastBoundPipe[1] && sets[3 * d + 1] == lastSet[1] && dc1 == lastDynCount[1] && dr->fargs == lastBoundArgs[1]) {
                    s1Same = 1;
                } else {
                    s1Same = (samePl && sets[3 * d + 1] == lastSet[1] && dc1 == lastDynCount[1]);
                    for (unsigned i = 0; i < dc1; i++) {
                        const rn_vk_arg *a = &dr->fargs[dr->pipe->dynArgIdx[1][i]];
                        const uint32_t off = arg_uses_dynamic_offset(vk, dr->pipe->dynIsUbo[1][i], a) ? (uint32_t)a->offset : 0u;
                        dynOffs[dc0 + i] = off;
                        if (s1Same && off != lastDynOffs[1][i]) s1Same = 0;
                    }
                }
                const uint32_t dcTotal = (uint32_t)dc0 + (uint32_t)dc1;
                if (!samePl || (!s0Same && !s1Same)) {
                    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 0, 2, &sets[3 * d],
                        dcTotal, dcTotal ? dynOffs : NULL);
                    lastBoundPipe[0] = lastBoundPipe[1] = dr->pipe;
                    lastBoundArgs[0] = dr->vargs;
                    lastBoundArgs[1] = dr->fargs;
                    lastSet[0] = sets[3 * d];
                    lastSet[1] = sets[3 * d + 1];
                    lastDynCount[0] = dc0;
                    lastDynCount[1] = dc1;
                    for (unsigned i = 0; i < dc0; i++) lastDynOffs[0][i] = dynOffs[i];
                    for (unsigned i = 0; i < dc1; i++) lastDynOffs[1][i] = dynOffs[dc0 + i];
                } else if (!s0Same) {
                    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 0, 1, &sets[3 * d],
                        dc0, dc0 ? dynOffs : NULL);
                    lastBoundPipe[0] = dr->pipe;
                    lastBoundArgs[0] = dr->vargs;
                    lastSet[0] = sets[3 * d];
                    lastDynCount[0] = dc0;
                    for (unsigned i = 0; i < dc0; i++) lastDynOffs[0][i] = dynOffs[i];
                } else if (!s1Same) {
                    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 1, 1, &sets[3 * d + 1],
                        dc1, dc1 ? (dynOffs + dc0) : NULL);
                    lastBoundPipe[1] = dr->pipe;
                    lastBoundArgs[1] = dr->fargs;
                    lastSet[1] = sets[3 * d + 1];
                    lastDynCount[1] = dc1;
                    for (unsigned i = 0; i < dc1; i++) lastDynOffs[1][i] = dynOffs[dc0 + i];
                }
            }
        }
        if (dr->pipe->usesHeap) {
            VkDescriptorSet hset = rn_vk_heap_set(vk);
            if (hset && hset != lastHeapSet) {
                vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 2, 1, &hset, 0, NULL);
                lastHeapSet = hset;
            }
        }
        if (dr->pipe->n_in && sets[3 * d + 2] != lastSet[2]) {
            vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 3, 1, &sets[3 * d + 2], 0, NULL);
            lastSet[2] = sets[3 * d + 2];
        }
        if (dr->pipe->pushBytes && (dr->pipe->npushFields[0] || dr->pipe->npushFields[1] || dr->pipe->isTess)) {
            uint8_t gpush[128] = {0};
            const uint32_t vpCnt = dr->nviewports ? dr->nviewports : 1u;
            const uint32_t baseV = dr->index_buffer ? (uint32_t)dr->base_vertex : dr->first_vertex;
            const uint32_t baseI = dr->first_instance;
            const uint32_t instC = dr->instance_count ? dr->instance_count : 1u;
            for (int s = 0; s < 2; s++) {
                if (!dr->pipe->npushFields[s]) continue;
                const uint8_t needsSlots = dr->pipe->pushNeedsStageSlots[s];
                const int needBufs = (needsSlots & 1u) || dr->pipe->hasRootTable;
                const int needLvls = (needsSlots & 2u) != 0;
                if (!needBufs && !needLvls) {
                    rn_vk_fill_push_fields_staged(vk, gpush, dr->pipe->pushBytes, dr->pipe->npushFields[s], dr->pipe->pushFields[s],
                        0, NULL, NULL, NULL, 0u, baseV, baseI, instC, vpCnt, layers);
                    continue;
                }
                const unsigned nstages = dr->pipe->pushStageCount[s] ? (unsigned)dr->pipe->pushStageCount[s] : 1u;
                rn_vk_buffer *stageBufs[5][32];
                uint64_t stageOffs[5][32];
                uint32_t stageLvls[5][32];
                if (needBufs) {
                    memset(stageBufs, 0, nstages * sizeof(stageBufs[0]));
                    memset(stageOffs, 0, nstages * sizeof(stageOffs[0]));
                }
                if (needLvls) {
                    for (unsigned st = 0; st < nstages; st++)
                        for (unsigned k = 0; k < 32; k++) stageLvls[st][k] = 1u;
                }
                const rn_vk_arg *sArgs = s ? dr->fargs : dr->vargs;
                if (sArgs) {
                    for (unsigned bi = 0, ai = 0; bi < dr->pipe->n[s]; bi++) {
                        const unsigned cnt = dr->pipe->counts[s][bi] ? dr->pipe->counts[s][bi] : 1;
                        const unsigned stTag = (dr->pipe->metalIndex[s][bi] >> 16) & 0xffffu;
                        const unsigned st = stTag < nstages ? stTag : 0u;
                        const unsigned m = dr->pipe->metalIndex[s][bi] & 0xffffu;
                        const unsigned k = dr->pipe->kinds[s][bi];
                        if (needBufs && (k == RN_VK_BUFFER || k == RN_VK_UNIFORM_BUFFER)) {
                            for (unsigned j = 0; j < cnt && m + j < 32u; j++) {
                                stageBufs[st][m + j] = sArgs[ai + j].buffer;
                                stageOffs[st][m + j] = sArgs[ai + j].offset;
                            }
                        } else if (needLvls && (k == RN_VK_SAMPLED_IMAGE || k == RN_VK_STORAGE_IMAGE)) {
                            for (unsigned j = 0; j < cnt && m + j < 32u; j++) {
                                if (sArgs[ai + j].image) stageLvls[st][m + j] = sArgs[ai + j].image->levels ? sArgs[ai + j].image->levels : 1u;
                            }
                        }
                        ai += cnt;
                    }
                }
                uint64_t rootBda = 0;
                if (dr->pipe->hasRootTable) rn_vk_heap_prepare_root_table(vk, stageBufs[0], stageOffs[0], 32, &rootBda, NULL);
                rn_vk_fill_push_fields_staged(vk, gpush, dr->pipe->pushBytes, dr->pipe->npushFields[s], dr->pipe->pushFields[s],
                    rootBda, needBufs ? (rn_vk_buffer *const (*)[32])stageBufs : NULL,
                    needBufs ? (const uint64_t (*)[32])stageOffs : NULL,
                    needLvls ? (const uint32_t (*)[32])stageLvls : NULL, nstages, baseV, baseI, instC, vpCnt, layers);
            }
            if (dr->pipe->isTess) {
                const uint32_t off = dr->pipe->tessPushOffset;
                const float tscale = dr->tess_factor_scale != 0.0f ? dr->tess_factor_scale : 1.0f;
                uint32_t scaleBits = 0;
                memcpy(&scaleBits, &tscale, 4);
                const uint32_t twords[6] = {
                    dr->tess_factor_offset, dr->tess_factor_stride, scaleBits,
                    dr->patch_index_offset, dr->patch_index_bound, dr->ctrl_pt_index_offset
                };
                if (off + 20u <= dr->pipe->pushBytes) {
                    const uint32_t nbytes = (off + 24u <= dr->pipe->pushBytes) ? 24u : 20u;
                    memcpy(gpush + off, twords, nbytes);
                }
                for (unsigned i = 0; i < dr->pipe->npushFields[0]; i++) {
                    const rn_vk_push_field *f = &dr->pipe->pushFields[0][i];
                    if (f->offset + 4u > dr->pipe->pushBytes) continue;
                    uint32_t val = 0;
                    int write = 1;
                    switch (f->kind) {
                    case RN_PUSH_TESS_FACTOR_OFFSET: val = twords[0]; break;
                    case RN_PUSH_TESS_FACTOR_STRIDE: val = twords[1]; break;
                    case RN_PUSH_TESS_FACTOR_SCALE: val = twords[2]; break;
                    case RN_PUSH_PATCH_INDEX_OFFSET: val = twords[3]; break;
                    case RN_PUSH_PATCH_INDEX_BOUND: val = twords[4]; break;
                    case RN_PUSH_CTRL_POINT_INDEX_OFFSET: val = twords[5]; break;
                    default: write = 0; break;
                    }
                    if (write) memcpy(gpush + f->offset, &val, 4);
                }
            }
            if (!gfxPushValid || lastGfxPushPl != dr->pipe->pl || lastGfxPushStages != dr->pipe->pushStages ||
                lastGfxPushBytes != dr->pipe->pushBytes || memcmp(lastGfxPushData, gpush, dr->pipe->pushBytes) != 0) {
                vk->CmdPushConstants(cb, dr->pipe->pl, dr->pipe->pushStages, 0, dr->pipe->pushBytes, gpush);
                lastGfxPushPl = dr->pipe->pl;
                lastGfxPushStages = dr->pipe->pushStages;
                lastGfxPushBytes = dr->pipe->pushBytes;
                memcpy(lastGfxPushData, gpush, dr->pipe->pushBytes);
                gfxPushValid = 1;
            }
        }
        // Metal's clip space is y-up, Vulkan's y-down: the viewport is flipped (origin at the bottom, negative height)
        if (dr->pipe->multiViewport && vk->CmdSetViewportWithCountEXT && vk->CmdSetScissorWithCountEXT) {
            VkViewport vps[RN_VK_MAX_VIEWPORTS];
            VkRect2D scs[RN_VK_MAX_VIEWPORTS];
            unsigned nvp = dr->nviewports;
            if (nvp > RN_VK_MAX_VIEWPORTS) nvp = RN_VK_MAX_VIEWPORTS;
            if (nvp) {
                for (unsigned vi = 0; vi < nvp; vi++) {
                    const double *v = dr->viewports[vi];
                    vps[vi] = (VkViewport){(float)v[0], (float)(v[1] + v[3]), (float)v[2], (float)-v[3], (float)v[4], (float)v[5]};
                }
            } else {
                const double *v = dr->viewport;
                vps[0] = dr->has_viewport ? (VkViewport){(float)v[0], (float)(v[1] + v[3]), (float)v[2], (float)-v[3], (float)v[4], (float)v[5]}
                    : (VkViewport){0, (float)AH, (float)AW, -(float)AH, 0.0f, 1.0f};
                nvp = 1;
            }
            unsigned nsc = dr->nscissors;
            if (nsc > RN_VK_MAX_VIEWPORTS) nsc = RN_VK_MAX_VIEWPORTS;
            if (nsc) {
                for (unsigned si = 0; si < nsc; si++) {
                    uint32_t sx = dr->scissors[si][0], sy = dr->scissors[si][1];
                    uint32_t sw = dr->scissors[si][2], sh = dr->scissors[si][3];
                    if (partialArea) {
                        if (sx >= AW || sy >= AH) { sx = sy = sw = sh = 0; }
                        else {
                            if (sw > AW - sx) sw = AW - sx;
                            if (sh > AH - sy) sh = AH - sy;
                        }
                    }
                    scs[si] = (VkRect2D){{(int32_t)sx, (int32_t)sy}, {sw, sh}};
                }
            } else {
                if (dr->has_scissor) {
                    uint32_t sx = dr->scissor[0], sy = dr->scissor[1];
                    uint32_t sw = dr->scissor[2], sh = dr->scissor[3];
                    if (partialArea) {
                        if (sx >= AW || sy >= AH) { sx = sy = sw = sh = 0; }
                        else {
                            if (sw > AW - sx) sw = AW - sx;
                            if (sh > AH - sy) sh = AH - sy;
                        }
                    }
                    scs[0] = (VkRect2D){{(int32_t)sx, (int32_t)sy}, {sw, sh}};
                } else {
                    scs[0] = (VkRect2D){{0, 0}, {AW, AH}};
                }
                nsc = 1;
            }
            const unsigned count = nvp > nsc ? nvp : nsc;
            for (unsigned j = nvp; j < count; j++) vps[j] = vps[0];
            for (unsigned j = nsc; j < count; j++) scs[j] = scs[0];
            vk->CmdSetViewportWithCountEXT(cb, count, vps);
            vk->CmdSetScissorWithCountEXT(cb, count, scs);
#ifdef RN_VK_CARET_TRACE
            if (tracePass) caret_draw(tracePass, d, dr, restarted, feedback, vps, scs, count);
#endif
            vpValid = 0;
            lastHasVp = lastHasSc = -1;
        } else {
            if (!vpValid || dr->has_viewport != lastHasVp ||
                (dr->has_viewport && !rn_raw_vp_eq(dr->viewport, lastRawVp))) {
                const double *v = dr->viewport;
                VkViewport vp = dr->has_viewport ? (VkViewport){(float)v[0], (float)(v[1] + v[3]), (float)v[2], (float)-v[3], (float)v[4], (float)v[5]} : (VkViewport){0, (float)AH, (float)AW, -(float)AH, 0.0f, 1.0f};
                if (!vpValid || !rn_vp_eq(&vp, &lastVp)) {
                    vk->CmdSetViewport(cb, 0, 1, &vp);
                    lastVp = vp;
                }
                lastHasVp = dr->has_viewport;
                if (dr->has_viewport) for (unsigned i = 0; i < 6; i++) lastRawVp[i] = dr->viewport[i];
            }
            if (!vpValid || dr->has_scissor != lastHasSc ||
                (dr->has_scissor && !rn_raw_sc_eq(dr->scissor, lastRawSc))) {
                VkRect2D sc = (VkRect2D){{0, 0}, {AW, AH}};
                if (dr->has_scissor) {
                    uint32_t sx = dr->scissor[0], sy = dr->scissor[1];
                    uint32_t sw = dr->scissor[2], sh = dr->scissor[3];
                    if (partialArea) {
                        if (sx >= AW || sy >= AH) { sx = sy = sw = sh = 0; }
                        else {
                            if (sw > AW - sx) sw = AW - sx;
                            if (sh > AH - sy) sh = AH - sy;
                        }
                    }
                    sc = (VkRect2D){{(int32_t)sx, (int32_t)sy}, {sw, sh}};
                }
                if (!vpValid || !rn_sc_eq(&sc, &lastSc)) {
                    vk->CmdSetScissor(cb, 0, 1, &sc);
                    lastSc = sc;
                }
                lastHasSc = dr->has_scissor;
                if (dr->has_scissor) for (unsigned i = 0; i < 4; i++) lastRawSc[i] = dr->scissor[i];
            }
            vpValid = 1;
#ifdef RN_VK_CARET_TRACE
            if (tracePass) caret_draw(tracePass, d, dr, restarted, feedback, &lastVp, &lastSc, 1);
#endif
        }
        if (!blendValid || dr->has_blend_color != lastHasBlend ||
            (dr->has_blend_color && !rn_f4_eq(dr->blend_color, lastBlendColor))) {
            const float *bc = dr->has_blend_color ? dr->blend_color : (const float[4]){0, 0, 0, 0};
            if (!blendValid || !rn_f4_eq(bc, lastBlendColor)) {
                vk->CmdSetBlendConstants(cb, bc);
                for (unsigned i = 0; i < 4; i++) lastBlendColor[i] = bc[i];
            }
            blendValid = 1;
            lastHasBlend = dr->has_blend_color;
        }
        if (depthFormat != VK_FORMAT_UNDEFINED) {
            const float clamp = vk->depthBiasClamp ? dr->depth_bias[2] : 0;
            if (!dsRefValid || dr->stencil_ref[0] != lastStencilRef[0]) {
                vk->CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, dr->stencil_ref[0]);
                lastStencilRef[0] = dr->stencil_ref[0];
            }
            if (!dsRefValid || dr->stencil_ref[1] != lastStencilRef[1]) {
                vk->CmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, dr->stencil_ref[1]);
                lastStencilRef[1] = dr->stencil_ref[1];
            }
            if (!dsRefValid || dr->depth_bias[0] != lastDepthBias[0] || dr->depth_bias[1] != lastDepthBias[1] || clamp != lastDepthBias[2]) {
                vk->CmdSetDepthBias(cb, dr->depth_bias[0], clamp, dr->depth_bias[1]);
                lastDepthBias[0] = dr->depth_bias[0];
                lastDepthBias[1] = dr->depth_bias[1];
                lastDepthBias[2] = clamp;
            }
            dsRefValid = 1;
            if (dr->pipe->dynamicDepthBounds) {
                const VkBool32 hasDepth = (dr->pipe->depthAspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0 ? VK_TRUE : VK_FALSE;
                const VkBool32 wantDB = (hasDepth && dr->has_depth_bounds &&
                    !(dr->depth_bounds[0] == 0.0f && dr->depth_bounds[1] == 1.0f)) ? VK_TRUE : VK_FALSE;
                const float minB = wantDB ? dr->depth_bounds[0] : 0.0f;
                const float maxB = wantDB ? dr->depth_bounds[1] : 1.0f;
                if (!depthBoundsValid || wantDB != lastDepthBoundsEnable) {
                    vk->CmdSetDepthBoundsTestEnableEXT(cb, wantDB);
                    lastDepthBoundsEnable = wantDB;
                }
                if (!depthBoundsValid || minB != lastDepthBounds[0] || maxB != lastDepthBounds[1]) {
                    vk->CmdSetDepthBounds(cb, minB, maxB);
                    lastDepthBounds[0] = minB;
                    lastDepthBounds[1] = maxB;
                }
                depthBoundsValid = 1;
            } else if (dr->pipe->depthBoundsTest && vk->CmdSetDepthBounds) {
                const float minB = dr->has_depth_bounds ? dr->depth_bounds[0] : 0.0f;
                const float maxB = dr->has_depth_bounds ? dr->depth_bounds[1] : 1.0f;
                if (!depthBoundsValid || minB != lastDepthBounds[0] || maxB != lastDepthBounds[1]) {
                    vk->CmdSetDepthBounds(cb, minB, maxB);
                    lastDepthBounds[0] = minB;
                    lastDepthBounds[1] = maxB;
                }
                depthBoundsValid = 1;
            }
        }
        for (unsigned i = 0; i < dr->pipe->nvl; i++) {
            const unsigned bind = dr->pipe->vlbind[i];
            const rn_vk_vbuf *vbf = &dr->vbufs[bind];
            VkBuffer vbuf = vbf->buffer->buf;
            VkDeviceSize voff = vbf->offset;
            const uint8_t wantDyn = (dr->pipe->dynamicVstride && vk->CmdBindVertexBuffers2EXT) != 0;
            const VkDeviceSize stride = wantDyn
                ? (dr->pipe->vlconstant[i] ? 0 : dr->has_vstride[bind] ? (VkDeviceSize)dr->vstrides[bind] : (VkDeviceSize)dr->pipe->vlstride[i])
                : 0;
            const uint32_t bit = 1u << bind;
            if ((vbufBoundMask & bit) && lastVbuf[bind] == vbuf && lastVoff[bind] == voff &&
                lastVdyn[bind] == wantDyn && (!wantDyn || lastVstride[bind] == stride))
                continue;
            if (wantDyn)
                vk->CmdBindVertexBuffers2EXT(cb, bind, 1, &vbuf, &voff, NULL, &stride);
            else
                vk->CmdBindVertexBuffers(cb, bind, 1, &vbuf, &voff);
            lastVbuf[bind] = vbuf;
            lastVoff[bind] = voff;
            lastVstride[bind] = stride;
            lastVdyn[bind] = wantDyn;
            vbufBoundMask |= bit;
        }
        if (occPool) {
            if (queryActive && (dr->visibility_mode != queryMode || dr->visibility_offset != queryOff)) {
                vk->CmdEndQuery(cb, occPool, noccUsed - 1);
                queryActive = 0;
            }
            if (!queryActive && dr->visibility_mode) {
                const uint32_t qidx = noccUsed++;
                const VkQueryControlFlags qflags = (dr->visibility_mode == 2 && vk->occlusionQueryPrecise) ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
                vk->CmdBeginQuery(cb, occPool, qidx, qflags);
                queryActive = 1;
                queryMode = dr->visibility_mode;
                queryOff = dr->visibility_offset;
            }
        }
#ifdef RN_VK_CARET_TRACE
        if (tracePass && caret_active()) {
            // Never read indirect arguments from GPU or client buffers.
            if (dr->pipe->isMesh) {
                if (dr->indirect_buffer && vk->CmdDrawMeshTasksIndirectEXT)
                    caret_emit(tracePass, "command d=%u op=vkCmdDrawMeshTasksIndirectEXT", d);
                else if (vk->CmdDrawMeshTasksEXT)
                    caret_emit(tracePass, "command d=%u op=vkCmdDrawMeshTasksEXT", d);
            } else if (dr->indirect_buffer) {
                caret_emit(tracePass, "command d=%u op=%s", d,
                           dr->index_buffer ? "vkCmdDrawIndexedIndirect" : "vkCmdDrawIndirect");
            } else {
                caret_emit(tracePass, "command d=%u op=%s count=%u instances=%u first=%u base_vertex=%d first_instance=%u",
                           d, dr->index_buffer ? "vkCmdDrawIndexed" : "vkCmdDraw", dr->vertex_count,
                           dr->instance_count ? dr->instance_count : 1, dr->index_buffer ? 0 : dr->first_vertex,
                           dr->index_buffer ? dr->base_vertex : 0, dr->first_instance);
            }
        }
#endif
        if (dr->pipe->isMesh) {
            if (dr->indirect_buffer && vk->CmdDrawMeshTasksIndirectEXT) {
                vk->CmdDrawMeshTasksIndirectEXT(cb, dr->indirect_buffer->buf, dr->indirect_offset, 1, 12);
            } else if (vk->CmdDrawMeshTasksEXT) {
                vk->CmdDrawMeshTasksEXT(cb, dr->mesh_groups[0] ? dr->mesh_groups[0] : 1u,
                    dr->mesh_groups[1] ? dr->mesh_groups[1] : 1u,
                    dr->mesh_groups[2] ? dr->mesh_groups[2] : 1u);
            }
        } else if (dr->index_buffer) {
            const VkBuffer ib = dr->index_buffer->buf;
            const VkIndexType itype = dr->index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
            if (!idxBound || lastIdxBuf != ib || lastIdxOff != dr->index_offset ||
                lastIdxLength != dr->index_length || lastIdxType != itype) {
                if (dr->index_length)
                    vk->CmdBindIndexBuffer2KHR(cb, ib, dr->index_offset, dr->index_length, itype);
                else
                    vk->CmdBindIndexBuffer(cb, ib, dr->index_offset, itype);
                lastIdxBuf = ib;
                lastIdxOff = dr->index_offset;
                lastIdxLength = dr->index_length;
                lastIdxType = itype;
                idxBound = 1;
            }
            if (dr->indirect_buffer) vk->CmdDrawIndexedIndirect(cb, dr->indirect_buffer->buf, dr->indirect_offset, 1, sizeof(VkDrawIndexedIndirectCommand));
            else vk->CmdDrawIndexed(cb, dr->vertex_count, dr->instance_count ? dr->instance_count : 1, 0, dr->base_vertex, dr->first_instance);
        } else if (dr->indirect_buffer) {
            vk->CmdDrawIndirect(cb, dr->indirect_buffer->buf, dr->indirect_offset, 1, sizeof(VkDrawIndirectCommand));
        } else {
            vk->CmdDraw(cb, dr->vertex_count, dr->instance_count ? dr->instance_count : 1, dr->first_vertex, dr->first_instance);
        }
    }
    if (timestampPool) write_render_timestamps(vk, cb, timestampPool, timestamps, timestampCount, &nextTimestamp, nd);
    if (queryActive && occPool) vk->CmdEndQuery(cb, occPool, noccUsed - 1);
    if (activeDynRender) vk->CmdEndRendering(cb);
    else vk->CmdEndRenderPass(cb);
    if (anyClrScratch) {
        int needCopyBack = 0;
        for (unsigned i = 0; i < nt; i++)
            if (clrScr[i] && !targets[i].discard) { needCopyBack = 1; break; }
        if (needCopyBack) {
            rn_cmd_mem_barrier2(vk, cb,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, 0);
            rn_img_barrier_batch copyBarriers;
            copyBarriers.srcStage = 0; copyBarriers.dstStage = 0; copyBarriers.count = 0;
            for (unsigned i = 0; i < nt; i++) {
                if (!clrScr[i] || targets[i].discard) continue;
                batch_image_transition_queued(batch, &copyBarriers, clrScr[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0);
                batch_image_transition_queued(batch, &copyBarriers, targets[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    !partialArea && !targets[i].image->base);
            }
            img_barrier_batch_flush(vk, cb, &copyBarriers);
            for (unsigned i = 0; i < nt; i++) {
                if (!clrScr[i] || targets[i].discard) continue;
                rn_vk_image *dst = targets[i].image;
                VkImageCopy rgn = {
                    .srcSubresource = image_subresource(clrScr[i]),
                    .dstSubresource = image_subresource(dst),
                    .extent = {AW, AH, 1}};
                vk->CmdCopyImage(cb, clrScr[i]->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rgn);
            }
            rn_cmd_mem_barrier2(vk, cb,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT, 0);
        }
    }
    if (noccUsed != noccGroups) {
        vk_err(vk, "render pass recorded %u of %u planned visibility queries", noccUsed, noccGroups);
        goto done;
    }
    if (occPool) resolve_visibility(vk, cb, extra, occPool, queries, noccGroups, visibilitySlots, &visibilityReduce);
    int anyColorResolve = 0;
    if (!inlineColorResolveDone) {
        for (unsigned i = 0; i < nt; i++) if (passTargets[i].image && passTargets[i].resolve) { anyColorResolve = 1; break; }
    }
    const int needDepthResolve = depth && depth->resolve && !inlineDepthResolveDone;
    const int needPostGfxBarrier = anyColorResolve || needDepthResolve || timestampPool != VK_NULL_HANDLE;
    if (needPostGfxBarrier) {
        VkPipelineStageFlags2 postDst2 = 0;
        VkAccessFlags2 postDstAccess2 = 0;
        if (anyColorResolve) {
            postDst2 |= VK_PIPELINE_STAGE_2_RESOLVE_BIT;
            postDstAccess2 |= VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        }
        if (needDepthResolve) {
            postDst2 |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            postDstAccess2 |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        }
        if (timestampPool != VK_NULL_HANDLE) {
            postDst2 |= VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            postDstAccess2 |= VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        }
        rn_cmd_mem_barrier2(vk, cb,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
            postDst2, postDstAccess2, 0);
    }
    if (anyColorResolve) resolve_attachments(vk, cb, passTargets, nt);
    if (needDepthResolve && !resolve_depth_stencil(batch, depth)) goto done;
    if (timestampPool) resolve_render_timestamps(vk, cb, timestampPool, timestamps, timestampCount);
    batch->dirtyGfx = 1;
    int passWritesStorage = (useGeneralAttach || passHasFeedback || anyColorResolve || needDepthResolve ||
                             timestampPool != VK_NULL_HANDLE || occPool != VK_NULL_HANDLE || anyClrScratch) ? 1 : 0;
    if (!passWritesStorage) {
        for (unsigned d = 0; d < nd; d++) {
            if (draws[d].pipe->writesStorage) { passWritesStorage = 1; break; }
        }
    }
    if (passWritesStorage) {
        batch->dirtyGfxStorage = 1;
    } else {
        if (depth && depth->image && !depth->discard) batch->dirtyGfxDepth = 1;
        for (unsigned i = 0; i < nt && !batch->dirtyGfxColorAll; i++) {
            if (!passTargets[i].image) continue;
            const rn_vk_image *troot = passTargets[i].image->base ? passTargets[i].image->base : passTargets[i].image;
            int found = 0;
            for (unsigned ci = 0; ci < batch->dirtyGfxColorCount; ci++) {
                if (batch->dirtyGfxColorRoots[ci] == troot) { found = 1; break; }
            }
            if (!found) {
                if (batch->dirtyGfxColorCount < 32u) batch->dirtyGfxColorRoots[batch->dirtyGfxColorCount++] = troot;
                else batch->dirtyGfxColorAll = 1;
            }
        }
    }
    batch->lastComputeC = NULL;
    batch->lastComputePipe = VK_NULL_HANDLE;
    batch->lastComputePushValid = 0;
    batch->passes[batch->count].framebuffer = fbOwned ? fb : VK_NULL_HANDLE;
    batch->passes[batch->count].occPool = occPool;
    batch->passes[batch->count].timestampPool = timestampPool;
    batch->passes[batch->count].descriptors = descriptors;
    batch->count++;
    rc = 0;
done:
#ifdef RN_VK_CARET_TRACE
    if (tracePass) caret_emit(tracePass, "end rc=%d", rc);
#endif
    if (queries != queriesInline) free(queries);
    free(visibilityReduce.copies);
    if (rc) {
        undo_buffer_inits(vk, &batch->inits, initCheckpoint);
        if (occPool && vk->DestroyQueryPool) vk->DestroyQueryPool(vk->dev, occPool, NULL);
        if (timestampPool) vk->DestroyQueryPool(vk->dev, timestampPool, NULL);
        if (fbOwned && fb) vk->DestroyFramebuffer(vk->dev, fb, NULL);
        render_pool_release(vk, batch->count, &descriptors, 1);
    }
    return rc;
}

// Latency of the submit and wait path with no work in the command buffer: what one render pass costs the compositor before the card has done anything. Logs min / average / max over n round trips.
void rn_vk_latency_probe(rn_vk *vk, unsigned n, double *min_us, double *avg_us, double *max_us) {
    *min_us = *avg_us = *max_us = 0;
    lock_record(vk);
    lock_submit(vk);
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) { unlock_submit(vk); unlock_record(vk); return; }
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto out;
    double sum = 0, mn = 1e9, mx = 0; unsigned ok = 0;
    for (unsigned i = 0; i < n; i++) {
        VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vk->ResetCommandBuffer(cb, 0);
        if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS || vk->EndCommandBuffer(cb) != VK_SUCCESS) break;
        vk->ResetFences(vk->dev, 1, &fence);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        const uint64_t t0 = rn_profile_now();
        if (vk->QueueSubmit(vk->queue, 1, &si, fence) != VK_SUCCESS) break;
        if (vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS) break;
        const double us = (double)(rn_profile_now() - t0) / 1e3;
        sum += us; if (us < mn) mn = us; if (us > mx) mx = us; ok++;
    }
    if (ok) { *min_us = mn; *avg_us = sum / ok; *max_us = mx; }
out:
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
    vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    unlock_submit(vk);
    unlock_record(vk);
}

// Bulk transfer time of a 1920 x 1080 BGRA image between host memory and the card (a copy command, not shader accesses): upload = host staging to the image, download = the image to
// the host staging. Milliseconds per copy, averaged over n copies; compares with the 3 to 5 ms a compositor pass takes with its surfaces in system memory.
void rn_vk_bandwidth_probe(rn_vk *vk, int format, unsigned n, double *up_ms, double *down_ms) {
    *up_ms = *down_ms = 0;
    rn_vk_image *im = rn_vk_image_create(vk, format, 1920, 1080);
    if (!im) return;
    double up = 0, down = 0;
    lock_record(vk);
    lock_submit(vk);
    for (unsigned i = 0; i < n; i++) {
        VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) break;
        VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        rn_vk_image *one[1] = {im};
        im->dirty = 1;
        if (vk->BeginCommandBuffer(cb, &cbb) == VK_SUCCESS) {
            images_in(vk, cb, one, 1);
            if (vk->EndCommandBuffer(cb) == VK_SUCCESS && vk->CreateFence(vk->dev, &fci, NULL, &fence) == VK_SUCCESS) {
                VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                const uint64_t t0 = rn_profile_now();
                if (vk->QueueSubmit(vk->queue, 1, &si, fence) == VK_SUCCESS) vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 2000000000ull);
                up += (double)(rn_profile_now() - t0) / 1e6;
            }
        }
        if (fence) vk->DestroyFence(vk->dev, fence, NULL);
        vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
        im->gpudirty = 1;
        const uint64_t t1 = rn_profile_now();
        image_readback_now(vk, im);
        down += (double)(rn_profile_now() - t1) / 1e6;
    }
    unlock_submit(vk);
    unlock_record(vk);
    *up_ms = up / n; *down_ms = down / n;
    rn_vk_image_destroy(vk, im);
}

// A symbol of the Vulkan driver library (it is loaded RTLD_LOCAL): the bridge's scanout and present helpers.
void *rn_vk_symbol(rn_vk *vk, const char *name) { return vk && vk->lib ? dlsym(vk->lib, name) : NULL; }

// Copies the whole of one image to another of the same format and size on the card (both stay in GENERAL layout), submitted and waited for. For a render result in VRAM into the
// display's own surface: the copy runs at memory speed, with no PCIe traffic when the destination is VRAM. 0 on success.
static void record_copy(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *src, rn_vk_image *dst) {
    rn_vk_image *both[2] = {src, dst};
    images_in(vk, cb, both, 2);
    rn_cmd_mem_barrier2(vk, cb,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
        VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, 0);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {src->w, src->h, 1}};
    vk->CmdCopyImage(cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    images_mark_gpu(&dst, 1);                    // the destination's host copy is older than the image now: without the mark a later host access worked on the old pixels and uploaded them again
    rn_cmd_mem_barrier2(vk, cb,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT, 0);
}
int rn_vk_render_batch_copy_image(rn_vk_render_batch *batch, rn_vk_image *src, rn_vk_image *dst) {
    if (!src || !dst || src->w != dst->w || src->h != dst->h || src->fmt != dst->fmt ||
        !batch_record_image_state(batch, src) || !batch_record_image_state(batch, dst)) return 0;
    record_copy(batch->vk, batch->cb, src, dst);
    batch->opCount++;
    return 1;
}

int rn_vk_image_copy(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst) {
    if (!src || !dst || src->w != dst->w || src->h != dst->h || src->fmt != dst->fmt) return 6;
    lock_record(vk);
    lock_submit(vk);                             // the command pool and the queue are single: also when the caller is not the committing thread
    if (vk->deviceFailed || vk->quarantined) { unlock_submit(vk); unlock_record(vk); return 3; }
    __atomic_store_n(&g_readback_vk, vk, __ATOMIC_RELEASE); // a copy can be the first thing a process does on the card: the destination must be readable afterwards
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; int rc = 2; int unconfirmed = 0;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) { unlock_submit(vk); unlock_record(vk); return 2; }
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
    record_copy(vk, cb, src, dst);
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) goto done;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto done;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (vk->QueueSubmit(vk->queue, 1, &si, fence) != VK_SUCCESS) goto done;
    {
        const uint64_t serial = __atomic_add_fetch(&vk->submitted, 1, __ATOMIC_ACQ_REL);
        const uint64_t start = rn_profile_start();
        const VkResult wr = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull);
        const uint64_t elapsed = start ? rn_profile_now() - start : 0;
        int executed = 0;
        rc = resolve_fence_wait(vk, "image_copy", fence, serial, wr, start, elapsed, &executed);
        if (rc == RN_VK_UNCONFIRMED) unconfirmed = 1;
    }
done:
    if (!unconfirmed) {
        if (fence) vk->DestroyFence(vk->dev, fence, NULL);
        vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    }
    unlock_submit(vk);
    unlock_record(vk);
    return rc;
}

static void record_copy_region(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *src, rn_vk_image *dst, uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) {
    rn_vk_image *both[2] = {src, dst};
    images_in_ex(vk, cb, both, 2, 1);                     // the rest of a new destination reads as zeros, not as what its storage held
    rn_cmd_mem_barrier2(vk, cb,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
        VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, 0);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffset = {(int32_t)sx, (int32_t)sy, 0}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffset = {(int32_t)dx, (int32_t)dy, 0}, .extent = {w, h, 1}};
    vk->CmdCopyImage(cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    images_mark_gpu(&dst, 1);
    rn_cmd_mem_barrier2(vk, cb,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT, 0);
}
// A rectangle of one image into another of the same format on the card (a blit between surfaces): both stay in GENERAL layout. Submitted and waited for; 0 on success.
int rn_vk_image_copy_region(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst, uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) {
    if (!src || !dst || src->fmt != dst->fmt || sx + w > src->w || sy + h > src->h || dx + w > dst->w || dy + h > dst->h) return 6;
    lock_record(vk);
    lock_submit(vk);
    if (vk->deviceFailed || vk->quarantined) { unlock_submit(vk); unlock_record(vk); return 3; }
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; int rc = 2; int unconfirmed = 0;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) { unlock_submit(vk); unlock_record(vk); return 2; }
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
    record_copy_region(vk, cb, src, dst, sx, sy, dx, dy, w, h);
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) goto done;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto done;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (vk->QueueSubmit(vk->queue, 1, &si, fence) != VK_SUCCESS) goto done;
    {
        const uint64_t serial = __atomic_add_fetch(&vk->submitted, 1, __ATOMIC_ACQ_REL);
        const uint64_t start = rn_profile_start();
        const VkResult wr = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull);
        const uint64_t elapsed = start ? rn_profile_now() - start : 0;
        int executed = 0;
        rc = resolve_fence_wait(vk, "image_copy_region", fence, serial, wr, start, elapsed, &executed);
        if (rc == RN_VK_UNCONFIRMED) unconfirmed = 1;
    }
done:
    if (!unconfirmed) {
        if (fence) vk->DestroyFence(vk->dev, fence, NULL);
        vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    }
    unlock_submit(vk);
    unlock_record(vk);
    return rc;
}
