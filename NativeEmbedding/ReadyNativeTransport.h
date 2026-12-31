// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_NATIVE_TRANSPORT_H
#define READY_NATIVE_TRANSPORT_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "ReadyNativeLocal.h"

#ifdef __cplusplus
extern "C" {
#endif

// The client speaks only to the single, owner-admitted renderer: a process that
// inherited its socket to this one, or a library in this process. One of them, for
// good, selected by the environment.
// Object zero denotes nil. Metal enums use their public MTL* raw values.
bool RNMConnect(void);
bool RNMConnected(void);
bool RNMExternalDisplay(void);
bool RNMPresentTexture(uint64_t texture, uint32_t width, uint32_t height);
bool RNMPyrowave(void);
// The compressed packet is valid until the next call on this thread.
bool RNMEncodedFrame(uint64_t texture, uint32_t width, uint32_t height, const void **bytes, size_t *length);
const char *RNMError(void);
const char *RNMDeviceName(void);
uint64_t RNMRegistryID(void);
uint64_t RNMMemorySize(void);
uint32_t RNMMaxThreads(void);
// Zero selects the device limit, otherwise the compute pipeline's static usage.
uint32_t RNMThreadgroupMemoryLength(uint64_t pipeline);
// Bits 0..30 are direct writable buffer slots. Compute uses bit 31
// for indirect writes. Render packs vertex then fragment, bit 63 indirect.
uint32_t RNMComputeWriteMask(uint64_t pipeline);
uint64_t RNMRenderWriteMasks(uint64_t pipeline);
uint32_t RNMSubgroupSize(void);
// Metal ABI values for indirect bindings. These are scoped to this renderer
// session and never dereferenced by the host CPU.
uint64_t RNMResourceID(uint64_t textureOrSampler);
uint64_t RNMBufferGPUAddress(uint64_t buffer);
uint32_t RNMArgumentTier(void);
uint32_t RNMArgumentSamplers(void);

// The renderer owns the heap and all placement decisions. UINT64_MAX selects
// automatic placement. Texture fields mirror RNMCreateTextureEx in wire order.
typedef struct { uint64_t width, height, format, usage, storage, type, levels, arrayLength; } RNMHeapTexture;
typedef struct { uint64_t first, second; } RNMHeapInfo;
uint64_t RNMCreateHeap(uint64_t size, uint32_t storage, uint32_t type);
// Texture descriptors encode the depth of a 3D image in the layer field.
// swizzle is the four raw Metal component selectors, low byte first, or
// UINT64_MAX when channel selection should be inherited from the parent.
uint64_t RNMTextureView(uint64_t source, uint32_t format, uint32_t kind, uint32_t baseLevel,
                        uint32_t levels, uint32_t firstSlice, uint32_t slices, uint64_t swizzle);
uint64_t RNMTextureOverBuffer(uint64_t buffer, uint64_t offset, uint64_t pitch, const RNMHeapTexture *d);
uint64_t RNMLinearAlignment(uint32_t format, bool bufferTexture);
// Sizes return {size, alignment}, statistics {used, largest available}.
bool RNMHeapBufferSize(uint64_t length, uint64_t options, RNMHeapInfo *info);
bool RNMHeapTextureSize(const RNMHeapTexture *d, RNMHeapInfo *info);
bool RNMHeapStats(uint64_t heap, uint64_t alignment, RNMHeapInfo *info);
// As stats, with the further block a private automatic heap could take now.
// False with a renderer whose heaps do not grow.
bool RNMHeapRoom(uint64_t heap, uint64_t alignment, RNMHeapInfo *info);
// Returns just the reservation. Texture IDs and their views remain valid.
bool RNMHeapAliasTexture(uint64_t heap, uint64_t texture);
// The same for any resource of a private automatic heap that is going away
// while its release has to wait. Does not wait for an answer.
void RNMHeapReturn(uint64_t heap, uint64_t resource);
// Successful allocations also return {offset, allocated size}.
uint64_t RNMHeapBuffer(uint64_t heap, uint64_t offset, uint64_t length, uint64_t options, RNMHeapInfo *info);
uint64_t RNMHeapNewTexture(uint64_t heap, uint64_t offset, const RNMHeapTexture *d, RNMHeapInfo *info);

bool RNMComputeLimits(uint64_t pipeline, uint32_t *threadExecutionWidth, uint32_t *maxTotalThreadsPerThreadgroup);
bool RNMLibraryFunctions(uint64_t library, void (*visit)(void *, const char *, uint32_t), void *context);
uint64_t RNMCreateLibrary(const void *metallib, size_t length);
uint64_t RNMCreateLibraryFromSource(const void *source, size_t length, uint32_t languageVersion, bool fastMath);
typedef struct {
    uint32_t minFilter, magFilter, mipFilter, s, t, r, maxAnisotropy, normalized, compare, borderColor;
    uint32_t lodMinBits, lodMaxBits, lodAverage, argumentBuffers, reserved[2];
} RNMSampler;
typedef struct { uint32_t format, offset, index; } RNMVertexAttribute;
typedef struct { uint32_t stride, step, rate; } RNMVertexLayout;
typedef struct {
    uint32_t blend, writeMask, srcRGB, dstRGB, rgbOp, srcAlpha, dstAlpha, alphaOp;
    RNMVertexAttribute attributes[31];
    RNMVertexLayout layouts[31];
} RNMRenderOptions;
// Extended pipeline state. base holds color 0 and the vertex layout.
// A zero format in additional[] preserves a hole in the output locations.
typedef struct {
    uint32_t format, blend, writeMask, srcRGB, dstRGB, rgbOp, srcAlpha, dstAlpha, alphaOp;
} RNMColorTarget;
typedef struct { RNMRenderOptions base; RNMColorTarget additional[7]; } RNMRenderTargets;
uint64_t RNMCreateRenderTargets(uint64_t vertexLibrary, const char *vertex, uint64_t fragmentLibrary,
                                const char *fragment, uint32_t colorFormat, uint32_t depthFormat,
                                uint32_t stencilFormat, bool discardRaster, const RNMRenderTargets *targets);
uint64_t RNMCreateSampler(const RNMSampler *sampler);
uint64_t RNMCreateRenderEx(uint64_t vertexLibrary, const char *vertex, uint64_t fragmentLibrary,
                         const char *fragment, uint32_t colorFormat, uint32_t depthFormat, const RNMRenderOptions *options);
uint64_t RNMCreateBuffer(uint64_t length, uint32_t storageMode);
bool RNMWriteBuffer(uint64_t buffer, uint64_t offset, const void *bytes, size_t length);
// Ordered non-overlapping updates of one buffer. The bytes are borrowed
// only until return. A single span or a packet over 16 MiB uses serial writes.
typedef struct { uint64_t offset; const void *bytes; size_t length; } RNMUploadSpan;
bool RNMWriteBufferBatch(uint64_t handle, const RNMUploadSpan *spans, size_t count);
bool RNMReadBuffer(uint64_t buffer, uint64_t offset, void *bytes, size_t length);
// One aligned 32 MiB chunk (last may be shorter). Supply length bytes of
// scratch. After validation, publish synchronously receives mutable runs
// in that storage at absolute buffer offsets, outside the transport lock.
bool RNMReadDirtyBuffer(uint64_t buffer, uint64_t offset, size_t length, void *scratch,
                        void (*publish)(void *context, uint64_t offset, uint8_t *bytes, size_t size),
                        void *context);
uint64_t RNMCreateTexture(uint32_t width, uint32_t height, uint32_t pixelFormat, uint32_t usage, uint32_t storageMode);
bool RNMSupportsBC(void);
bool RNMTextureLayout(uint32_t pixelFormat, uint32_t width, uint32_t height, size_t *rowBytes, size_t *rows);
uint64_t RNMCreateTextureEx(uint32_t width, uint32_t height, uint32_t pixelFormat, uint32_t usage, uint32_t storage,
                           uint32_t type, uint32_t levels, uint32_t arrayLength);
bool RNMReadTextureRegion(uint64_t texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                          uint32_t pixelFormat, uint32_t slice, uint32_t level, void *pixels, size_t pitch);
bool RNMWriteTextureRegion(uint64_t texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                           uint32_t pixelFormat, uint32_t slice, uint32_t level, const void *pixels, size_t pitch);
bool RNMWriteTexture(uint64_t texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                     const void *pixels, size_t bytesPerRow);
bool RNMReadTexture(uint64_t texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                    void *pixels, size_t bytesPerRow);
typedef struct { uint32_t index, type, bits, reserved; } RNMFunctionConstant;
uint64_t RNMCreateSpecializedFunction(uint64_t library, const char *function,
                                      const RNMFunctionConstant *constants, uint32_t count);
uint64_t RNMCreateCompute(uint64_t library, const char *function);
uint64_t RNMCreateRender(uint64_t vertexLibrary, const char *vertex, uint64_t fragmentLibrary,
                         const char *fragment, uint32_t colorFormat, uint32_t depthFormat);
uint64_t RNMCreateFence(void);
void RNMRelease(uint64_t object);

typedef struct {
    uint32_t op, flags;
    uint64_t args[10];
} RNMCommand;

// args[] in order. All unused fields zero, floats encoded in low 32 bits.
enum {
    RNMBeginCompute = 1, // flags: MTLDispatchType (0 serial, 1 concurrent)
    RNMBeginRender = 2, // target, loadAction, storeAction, clear R G B A (floats), depthTarget, depthLoad, depthStore. flags = clearDepth (float)
    RNMBeginBlit = 3,
    RNMEndEncoding = 4,
    RNMPipeline = 5,    // pipeline
    RNMBuffer = 6,      // index, buffer, bufferOffset, stride; flags = stage (below)
    RNMBytes = 7,       // index, byteOffset in data blob, length, stride; flags = stage
    RNMTexture = 8,     // index, texture; flags = stage
    RNMDispatch = 9,    // groups x y z, threadsPerGroup x y z; flags=1 for dispatchThreads
    RNMDraw = 10,       // primitiveType, vertexStart, vertexCount, instanceCount, baseInstance
    RNMDrawIndexed = 11,// primitiveType, indexCount, indexType, indexBuffer, indexBufferOffset, instanceCount, baseVertex, baseInstance
    RNMCopyBuffer = 12, // source, sourceOffset, destination, destinationOffset, length
    RNMFillBuffer = 13, // buffer, offset, length, byte
    RNMCopyTextureToBuffer = 14, // texture, x,y,width,height,buffer,offset,bytesPerRow
    RNMCopyBufferToTexture = 15, // texture, x,y,width,height,buffer,offset,bytesPerRow
    RNMViewport = 16,   // x,y,width,height,znear,zfar (floats)
    RNMScissor = 17,    // x,y,width,height
    RNMSetCullMode = 18,// mode
    RNMSetWinding = 19, // winding
    RNMDepthBias = 49, // bias, slope scale, clamp (f32)
    RNMDepthClip = 50, // clip mode
    RNMStore = 51, // color slot 0..7, depth 8, stencil 9; final store action
    RNMVisibility = 52, // mode and byte offset into the pass query buffer
    RNMSetDepthState = 20, // compareFunction, writeEnabled
    RNMSetFillMode = 21, // triangleFillMode
    RNMSamplerState = 22, // index, sampler; flags = stage
    RNMSetBlendColor = 23, // red, green, blue, alpha (float bits)
    RNMGenerateMipmaps = 24, // texture
    RNMCopyTexture = 25, // {src,slice,level,x,y,dst,slice,level,x,y}, flags=(width<<16)|height
    RNMRenderSubresource = 26, // colorSlice, colorLevel, depthSlice, depthLevel. Immediately before RNMBeginRender.
    RNMUseResource = 27, // handle, MTLResourceUsage, MTLRenderStages (0 for compute). flags 0 buffer, 1 texture.
    RNMAttachment = 30, // flags: color 0..7, depth 8, stencil 9; texture,slice,level,load,store,clear[4]
    RNMBeginAttachments = 31, // width, height, optional visibility buffer, result type
    RNMSetDepthStencil = 32, // depth compare/write, then each face: compare, fail|zfail<<8|pass<<16, readMask, writeMask
    RNMStencilReference = 33, // front,back
    RNMUseHeap = 28, // heap, MTLRenderStages (0 for compute)
    RNMUpdateFence = 36, // fence, afterStages (0 for compute/blit)
    RNMWaitForFence = 37, // fence, beforeStages (0 for compute/blit)
    RNMThreadgroupMemory = 41, // byte length, threadgroup argument index
    RNMBarrierScope = 42, // scope, afterStages, beforeStages (both stages 0 for compute)
    RNMBarrierResources = 43, // blob offset, count of u64 handles, afterStages, beforeStages
    RNMViewports = 44, // blob offset, count of [f64; 6]
    RNMScissors = 45, // blob offset, count of [u64; 4]
    RNMTextureBarrier = 46, // render-target barrier, no arguments
    RNMOptimizeTexture = 48, // texture, slice, level; flags bit 0 CPU (else GPU), bit 1 one slice/level
    RNMDispatchIndirect = 38, // indirect buffer, byte offset, threads per group x y z
    RNMDrawIndirect = 39, // primitive, indirect buffer, byte offset
    RNMDrawIndexedIndirect = 40, // primitive, index type, indices, index byte offset, indirect buffer, byte offset
};
enum { RNMComputeStage = 0, RNMVertexStage = 1, RNMFragmentStage = 2 };

// One complete command buffer. The operation returns after GPU completion.
// gpuNS receives the GPU execution time when the device supplies timestamps.
bool RNMSubmit(const RNMCommand *commands, size_t count, const void *data, size_t dataLength, uint64_t *gpuNS);
// Deferred submission queues work in session order. Drain consumes the oldest
// receipt and returns its GPU time. Poll returns UINT64_MAX when still pending.
// The renderer permits four pending receipts.
bool RNMDeferredSupported(void);
bool RNMSubmitDeferred(const RNMCommand *commands, size_t count, const void *data, size_t dataLength);
bool RNMDrain(uint64_t *gpuNS);
bool RNMPoll(uint64_t *gpuNS);

// Asynchronous session, negotiated once at connection. Nothing below waits for
// the GPU. Work runs in the order it is posted, across all callers, and later
// work sees every write of earlier work. Outcomes arrive only as events.
typedef struct {
    // They must not block. A renderer process has them all run on one private
    // reader thread, in event order. In process they run on the thread that has the
    // news: completed and packet each in their own order, and written before the
    // completion of its work.
    // One call per serial, in serial order. error is NULL on success and borrowed.
    void (*completed)(void *context, uint64_t serial, const char *error, uint64_t gpuNS);
    // One call per ticket, in ticket order. The callee owns bytes and frees them
    // with free(). On failure bytes is NULL and error is set.
    void (*packet)(void *context, uint64_t ticket, void *bytes, size_t length, uint64_t gpuNS, const char *error);
    // The renderer has gone. Called once, after everything outstanding was failed.
    void (*closed)(void *context);
    // A shared block is about to be unmapped.
    void (*unshared)(void *context, uint64_t share);
    // The GPU writes these bytes of a buffer with a twin. Comes before the
    // completion of the work that writes them.
    void (*written)(void *context, uint64_t buffer, uint64_t offset, uint64_t length);
} RNMEvents;
bool RNMAsyncSupported(void);
// Video memory copies of shared buffers (ops 67 and 68).
bool RNMTwinSupported(void);
// The twin's address, or zero when there is none: no room, or a lost session.
uint64_t RNMTwin(uint64_t buffer);
// The same without waiting for an answer.
bool RNMTwinPosted(uint64_t buffer);
typedef struct { uint64_t source, destination, sourceOffset, destinationOffset, length; } RNMRefreshRecord;
// Copies that precede whatever GPU work is posted next.
bool RNMRefresh(const RNMRefreshRecord *records, size_t count);
// The mapped block that holds a shared buffer's contents.
bool RNMBufferBlock(uint64_t buffer, uint64_t *share, void **base, size_t *length);
// Install once, before the first asynchronous submission.
void RNMSetEvents(const RNMEvents *events, void *context);
// One command buffer segment. Returns its serial, increasing from 1, or zero.
uint64_t RNMSubmitAsync(const RNMCommand *commands, size_t count, const void *data, size_t dataLength);
// The same for records and inline data that the caller gives up: each release runs
// once, also after a failure, and nothing changes the bytes before it. In process
// the renderer reads them where they lie.
uint64_t RNMSubmitLent(const RNMLocalPiece pieces[2]);
// Encode a drawable for the PyroWave return after all work posted so far.
// Returns its ticket, increasing from 1, or zero.
uint64_t RNMPresentAsync(uint64_t texture, uint32_t width, uint32_t height);
// The buffer's own memory, valid until its release, or NULL when the
// renderer did not share it. CPU and GPU see each other's writes directly.
void *RNMBufferContents(uint64_t buffer);

#ifdef __cplusplus
}
#endif
#endif
