// SPDX-License-Identifier: GPL-3.0-only
// Recording-only transport for command and lifetime assertions. No rendering,
// application launch, descriptor passing or connection to a GPU.
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
#import "ReadyNativeTrack.h"
#include <sys/mman.h>
#import <Foundation/Foundation.h>
#include <assert.h>
#include <inttypes.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <spawn.h>
#include <stdatomic.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static unsigned samplerStages, samplerCreates, sourceRequests;
static BOOL usedRenderOptions;
static int seen[64];
static int submits;
static int writes, reads;
static uint64_t partialID;
static dispatch_semaphore_t ringEntered, ringResume;
static uint8_t partialDevice[1 << 20], *partialGuard;
static size_t partialReads, partialBytes;
static uint64_t lastRead;
static size_t transferred;
static size_t lastOffset, lastLength;
static uint64_t nextID = 1;
@interface FailedDrawable : NSObject <RNMHostedDrawable>
@property(strong) id<MTLTexture> texture;
@property NSUInteger failures, attempts;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
@implementation FailedDrawable
- (void)rnmPresentationFailed {
    self.failures++;
}
- (NSString *)rnmPresentMode:(uint32_t)mode time:(CFTimeInterval)time gpuSeconds:(double)duration {
    self.attempts++;
    return @"test presentation refusal";
}
@end
#pragma clang diagnostic pop

static bool reject;
// Asynchronous session double. Buffers may be "shared": their memory is then
// ours and any write or read through the transport is a failure.
static bool asyncMode, shareMemory, pyrowaveRoute, manyHeap;
static uint64_t manySpan; // contiguous bytes a heap of manyHeap reports
static NSMutableDictionary<NSNumber *, NSMutableData *> *sharedBuffers;
static NSMutableDictionary<NSNumber *, NSNumber *> *bufferLengths;
static NSMutableSet<NSNumber *> *releasedHandles;
static NSLock *handleLock;
static NSCountedSet<NSNumber *> *releaseCounts; // nil outside the lifetime tests
static bool isShared(uint64_t handle) {
    [handleLock lock];
    BOOL shared = sharedBuffers[@(handle)] != nil;
    [handleLock unlock];
    return shared;
}
static void noteLength(uint64_t handle, uint64_t length) {
    [handleLock lock];
    bufferLengths[@(handle)] = @(length);
    [handleLock unlock];
}
// Synthetic shader values from the recording transport. The low and high
// words deliberately differ from every local object handle.
static _Atomic bool connected = true;
static uint64_t eventBuffer;
static uint8_t eventBytes[16];
static uint32_t reportedTier = UINT32_MAX, reportedSamplers;
static uint64_t samplerHandle, textureHandle, bufferHandle;
static uint64_t samplerWord;
static const uint64_t textureWord = UINT64_C(0xe271014000000017);
static const uint64_t addressWord = UINT64_C(0x0010234567000200);
static unsigned resourceQueries, addressQueries;
bool RNMConnected(void) { return connected; }
uint32_t RNMArgumentTier(void) { return connected ? reportedTier : UINT32_MAX; }
uint32_t RNMArgumentSamplers(void) { return connected ? reportedSamplers : 0; }
uint64_t RNMResourceID(uint64_t resource) {
    assert(connected);
    resourceQueries++;
    if (resource == samplerHandle) return samplerWord;
    if (resource == textureHandle) return textureWord;
    // The translator can still return a format word for a non-indexed image.
    return UINT64_C(0x1234000000000000);
}
uint64_t RNMBufferGPUAddress(uint64_t buffer) {
    assert(connected);
    addressQueries++;
    return buffer == bufferHandle ? addressWord : 0;
}
bool RNMExternalDisplay(void) { return false; }
bool RNMPyrowave(void) { return pyrowaveRoute; }
bool RNMEncodedFrame(uint64_t texture, uint32_t width, uint32_t height, const void **bytes, size_t *size) {
    return false;
}
bool RNMPresentTexture(uint64_t texture, uint32_t width, uint32_t height) { return false; }
const char *RNMDeviceName(void) { return "command test double"; }
const char *RNMError(void) { return "expected test rejection"; }
uint64_t RNMRegistryID(void) { return 1; }
uint64_t RNMMemorySize(void) { return 123; }
uint32_t RNMMaxThreads(void) { return 1024; }
uint32_t RNMThreadgroupMemoryLength(uint64_t pipeline) { return pipeline ? 128 : 32768; }
uint32_t RNMSubgroupSize(void) { return 32; }
static uint32_t writeMask = 2;
static uint64_t renderMasks;
uint64_t RNMRenderWriteMasks(uint64_t pipeline) { return renderMasks; }
static uint64_t recordedGPUInterval;
uint32_t RNMComputeWriteMask(uint64_t a) { return writeMask; }
bool RNMComputeLimits(uint64_t a, uint32_t *w, uint32_t *t) {
    *w = 32;
    *t = 1024;
    return true;
}
bool RNMLibraryFunctions(uint64_t l, void (*visit)(void *, const char *, uint32_t), void *c) {
    visit(c, "vertex", 1);
    visit(c, "fragment", 2);
    visit(c, "kernel", 3);
    return true;
}
uint64_t RNMCreateLibrary(const void *m, size_t n) {
    assert(n == 4);
    return nextID++;
}
uint64_t RNMCreateLibraryFromSource(const void *source, size_t length, uint32_t version, bool fastMath) {
    assert(source && length == 8 && !memcmp(source, "localMSL", 8));
    if (!sourceRequests)
        assert(version == 0 && fastMath);
    else
        assert(version == MTLLanguageVersion3_0 && !fastMath);
    sourceRequests++;
    return nextID++;
}
uint64_t RNMCreateSampler(const RNMSampler *sampler) {
    assert(sampler && sampler->normalized && sampler->maxAnisotropy == 1);
    assert(sampler->s == MTLSamplerAddressModeRepeat && sampler->t == MTLSamplerAddressModeClampToEdge);
    assert(sampler->magFilter == MTLSamplerMinMagFilterLinear && sampler->minFilter == MTLSamplerMinMagFilterNearest);
    assert(sampler->mipFilter == MTLSamplerMipFilterNotMipmapped);
    assert(!sampler->reserved[0] && !sampler->reserved[1]);
    if (sampler->argumentBuffers) {
        assert(sampler->argumentBuffers == 1 && reportedSamplers && reportedTier <= 1);
        samplerHandle = nextID++;
        return samplerHandle;
    }
    if (samplerCreates) assert(sampler->lodMinBits == 0 && sampler->lodMaxBits == 0x3f800000);
    samplerCreates++;
    return nextID++;
}
static RNMRenderTargets recordedTargets;
static uint32_t recordedFormat, recordedDepth, recordedStencil;
static bool recordedFragment, recordedDiscardRaster;
uint64_t RNMCreateRenderTargets(uint64_t vl, const char *v, uint64_t fl, const char *f, uint32_t format,
                                uint32_t depth, uint32_t stencil, bool discardRaster, const RNMRenderTargets *targets) {
    assert(vl && !strcmp(v, "vertex") && targets);
    assert(fl ? f && !strcmp(f, "fragment") : !f);
    recordedFragment = fl != 0;
    recordedDiscardRaster = discardRaster;
    recordedFormat = format;
    recordedDepth = depth;
    recordedStencil = stencil;
    recordedTargets = *targets;
    return nextID++;
}
uint64_t RNMCreateRenderEx(uint64_t vl, const char *v, uint64_t fl, const char *f, uint32_t format, uint32_t depth,
                           const RNMRenderOptions *options) {
    assert(options && options->blend && options->writeMask == (MTLColorWriteMaskRed | MTLColorWriteMaskAlpha));
    assert(options->srcRGB == MTLBlendFactorSourceAlpha && options->dstRGB == MTLBlendFactorOneMinusSourceAlpha);
    assert(options->rgbOp == MTLBlendOperationAdd && options->alphaOp == MTLBlendOperationMax);
    assert(options->attributes[0].format == MTLVertexFormatFloat2 && options->attributes[1].offset == 16);
    assert(options->attributes[1].index == 3 && options->layouts[3].stride == 24);
    assert(options->layouts[3].step == MTLVertexStepFunctionPerVertex && options->layouts[3].rate == 1);
    assert(!options->attributes[2].format && !options->layouts[2].stride);
    usedRenderOptions = YES;
    return RNMCreateRender(vl, v, fl, f, format, depth);
}
uint64_t RNMCreateBuffer(uint64_t n, uint32_t mode) {
    assert(n <= 1048576 || shareMemory);
    uint64_t handle = nextID++;
    noteLength(handle, n);
    return handle;
}
static uint64_t parameterBase;
static unsigned char parameters[3][16];
// Two disjoint ranges supplied by the recording renderer. Its chosen
// alignment and allocation sizes differ from the logical resource lengths.
typedef struct {
    uint64_t handle, buffer, texture, secondTexture, further, size;
    uint32_t type, storage;
} HeapRecord;
static HeapRecord heapRecords[2];
static uint8_t heapBytes[257];
static uint64_t heapMapped;
static unsigned heapReleases;
static uint64_t aliasTexture;
static unsigned aliasReturns, aliasReleases;
static bool refuseAlias;
// manyHeap: runs while the renderer takes a reservation back.
static void (^aliasHook)(void);
static unsigned manyAliases, manyAliasesOfNothing;
static HeapRecord *heapRecord(uint64_t handle) {
    for (unsigned i = 0; i < 2; i++)
        if (handle && heapRecords[i].handle == handle) return &heapRecords[i];
    return NULL;
}
static uint64_t manyUsed; // placement cursor of the manyHeap double
uint64_t RNMCreateHeap(uint64_t size, uint32_t storage, uint32_t type) {
    if (manyHeap) {
        manyUsed = 0;
        return nextID++;
    }
    assert((size == 4096 || size == 8192) && type <= 1 && (storage == 0 || storage == 2));
    HeapRecord *r = &heapRecords[type];
    assert(!r->handle);
    *r = (HeapRecord){.handle = nextID++, .type = type, .storage = storage, .size = size};
    return r->handle;
}
bool RNMHeapBufferSize(uint64_t length, uint64_t options, RNMHeapInfo *info) {
    if (manyHeap) {
        *info = (RNMHeapInfo){length == 8192 ? 8192 : 4096, 256};
        return true;
    }
    if (length != 257) return false;
    *info = (RNMHeapInfo){512, 256};
    return true;
}
bool RNMHeapTextureSize(const RNMHeapTexture *d, RNMHeapInfo *info) {
    if (d->type == MTLTextureType2DArray && d->format == MTLPixelFormatRGBA16Float) {
        assert(d->width == 16 && d->height == 16 && d->levels == 5 && d->arrayLength == 1);
        *info = (RNMHeapInfo){4096, 256};
        return true;
    }
    assert(d->width == 8 && d->height == 8 && d->format == MTLPixelFormatRGBA8Unorm && d->type == MTLTextureType2D);
    assert(d->usage == MTLTextureUsageShaderRead && d->levels == 1 && d->arrayLength == 1);
    *info = (RNMHeapInfo){1024, 1024};
    return true;
}
// The release that follows gives this double its range back.
void RNMHeapReturn(uint64_t heap, uint64_t resource) {
    assert((manyHeap || heapRecord(heap)) && resource);
}
bool RNMHeapAliasTexture(uint64_t heap, uint64_t texture) {
    if (manyHeap) {
        // As the transport: no handle, no return.
        if (!texture) ++manyAliasesOfNothing;
        else ++manyAliases;
        void (^hook)(void) = aliasHook;
        aliasHook = nil;
        if (hook) hook();
        return texture != 0;
    }
    HeapRecord *r = heapRecord(heap);
    assert(r && r->type == MTLHeapTypeAutomatic && r->storage == MTLStorageModePrivate);
    assert(texture && (texture == r->texture || texture == r->further) && !aliasTexture);
    if (refuseAlias) return false;
    aliasTexture = texture;
    ++aliasReturns;
    if (texture == r->texture) r->texture = 0;
    else r->further = 0;
    return true;
}
// The 8192 byte automatic heap has a further block to offer when asked to.
static bool allowFurther;
static uint64_t furtherBlock = 1ULL << 48 | 1ULL << 32; // 64 KiB long
bool RNMHeapRoom(uint64_t heap, uint64_t alignment, RNMHeapInfo *info) {
    HeapRecord *r = heapRecord(heap);
    assert(r && !r->type && r->storage == MTLStorageModePrivate);
    if (!RNMHeapStats(heap, alignment, info)) return false;
    if (allowFurther && !r->further && info->second < 4096) info->second = 4096;
    return true;
}
bool RNMHeapStats(uint64_t heap, uint64_t alignment, RNMHeapInfo *info) {
    if (manyHeap) {
        *info = (RNMHeapInfo){0, manySpan};
        return true;
    }
    HeapRecord *r = heapRecord(heap);
    assert(r && (alignment == 0 || alignment == 256 || alignment == 1024));
    if (r->size == 8192) {
        info->first = (r->texture ? 4096 : 0) + (r->secondTexture ? 4096 : 0);
        info->second = r->size - info->first;
        return true;
    }
    info->first = (r->buffer ? 512 : 0) + (r->texture ? 1024 : 0);
    info->second = r->texture ? 2048 : r->buffer ? 3072 : 4096;
    return true;
}
uint64_t RNMHeapBuffer(uint64_t heap, uint64_t offset, uint64_t length, uint64_t options, RNMHeapInfo *info) {
    if (manyHeap) {
        *info = (RNMHeapInfo){manyUsed, 4096};
        manyUsed += 4096;
        uint64_t handle = nextID++;
        noteLength(handle, length);
        return handle;
    }
    HeapRecord *r = heapRecord(heap);
    assert(r && ((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift) == r->storage);
    if (r->buffer || length != 257 || offset != (r->type == MTLHeapTypeAutomatic ? UINT64_MAX : 512)) return 0;
    *info = (RNMHeapInfo){512, 512};
    r->buffer = nextID++;
    noteLength(r->buffer, length);
    if (r->storage == MTLStorageModeShared) {
        heapMapped = r->buffer;
        memset(heapBytes, 0x55, sizeof heapBytes);
    }
    return r->buffer;
}
uint64_t RNMHeapNewTexture(uint64_t heap, uint64_t offset, const RNMHeapTexture *d, RNMHeapInfo *info) {
    HeapRecord *r = heapRecord(heap);
    assert(r && r->storage == d->storage);
    if (r->size == 8192) {
        assert(RNMHeapTextureSize(d, info) && info->first == 4096);
        if (!r->type) {
            assert(offset == UINT64_MAX);
            if (allowFurther && r->texture && r->secondTexture && !r->further) {
                *info = (RNMHeapInfo){furtherBlock, 4096};
                return r->further = nextID++;
            }
            offset = r->texture ? 4096 : 0;
        }
        assert(offset == 0 || offset == 4096);
        uint64_t *slot = offset ? &r->secondTexture : &r->texture;
        if (*slot) return 0;
        *info = (RNMHeapInfo){offset, 4096};
        return *slot = nextID++;
    }
    if (r->texture || offset != (r->type == MTLHeapTypeAutomatic ? UINT64_MAX : 1024)) return 0;
    assert(RNMHeapTextureSize(d, info));
    info->first = 1024;
    r->texture = nextID++;
    return r->texture;
}
bool RNMWriteBuffer(uint64_t b, uint64_t o, const void *bytes, size_t length) {
    assert(!isShared(b));
    if (b == partialID && b) {
        assert(o <= sizeof partialDevice && length <= sizeof partialDevice - o);
        memcpy(partialDevice + o, bytes, length);
    }
    if(b==eventBuffer){
        assert(o<=sizeof eventBytes && length<=sizeof eventBytes-o);
        memcpy(eventBytes+o,bytes,length);
    }
    if (b == heapMapped) {
        assert(o <= sizeof heapBytes && length <= sizeof heapBytes - o);
        memcpy(heapBytes + o, bytes, length);
    }
    if (parameterBase && b >= parameterBase && b - parameterBase < 3) {
        size_t slot = b - parameterBase;
        assert(o <= sizeof parameters[slot] && length <= sizeof parameters[slot] - o);
        memcpy(parameters[slot] + o, bytes, length);
    }
    writes++;
    transferred += length;
    lastOffset = o;
    lastLength = length;
    return true;
}
static unsigned batches;
bool RNMWriteBufferBatch(uint64_t b, const RNMUploadSpan *parts, size_t count) {
    assert(parts && count > 0 && count <= 32);
    if (count > 1) batches++;
    uint64_t end = 0;
    for (size_t i = 0; i < count; ++i) {
        assert(parts[i].offset >= end && parts[i].bytes && parts[i].length);
        end = parts[i].offset + parts[i].length;
        if (!RNMWriteBuffer(b, parts[i].offset, parts[i].bytes, parts[i].length)) return false;
    }
    return true;
}
bool RNMReadBuffer(uint64_t b, uint64_t o, void *bytes, size_t length) {
    assert(!isShared(b));
    if (b == partialID && b) {
        assert(o <= sizeof partialDevice && length <= sizeof partialDevice - o);
        if (ringEntered) {
            dispatch_semaphore_t gate = ringEntered;
            dispatch_semaphore_signal(gate);
            assert(!dispatch_semaphore_wait(ringResume, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)));
            ringEntered = nil;
        }
        ++partialReads;
        partialBytes += length;
        memcpy(bytes, partialDevice + o, length);
        return true;
    }
    if(b==eventBuffer){
        assert(o<=sizeof eventBytes && length<=sizeof eventBytes-o);
        memcpy(bytes,eventBytes+o,length);
        return true;
    }
    reads++;
    lastRead = b;
    if (b == heapMapped) {
        assert(o <= sizeof heapBytes && length <= sizeof heapBytes - o);
        memcpy(bytes, heapBytes + o, length);
    } else
        memset(bytes, 0, length);
    return true;
}
bool RNMReadDirtyBuffer(uint64_t b, uint64_t offset, size_t length, void *scratch,
                        void (*publish)(void *, uint64_t, uint8_t *, size_t), void *context) {
    if (!RNMReadBuffer(b, offset, scratch, length)) return false;
    publish(context, offset, scratch, length);
    return true;
}
static bool bcEnabled;
static uint64_t latestTexture[8];
static uint64_t latestRegion[9];
static RNMCommand textureRecords[64];
static size_t textureCount;
bool RNMSupportsBC(void) { return bcEnabled; }
// Independent sizes for the fixture formats. The device test links the
// production transport and checks every supported layout against Apple.
uint64_t RNMTextureView(uint64_t source, uint32_t format, uint32_t kind, uint32_t level,
                         uint32_t levels, uint32_t first, uint32_t slices, uint64_t swizzle) {
    assert(source && levels && slices);
    return nextID++;
}
uint64_t RNMTextureOverBuffer(uint64_t buffer,uint64_t offset,uint64_t pitch,const RNMHeapTexture *d) {
    assert(buffer && d);
    return nextID++;
}
uint64_t RNMLinearAlignment(uint32_t format,bool bufferTexture) { return 256; }
bool RNMTextureLayout(uint32_t f, uint32_t w, uint32_t h, size_t *row, size_t *rows) {
    *rows = h;
    switch (f) {
    case MTLPixelFormatRGBA32Float:
        *row = 16 * w;
        return true;
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatDepth32Float_Stencil8:
        *row = 8 * w;
        return true;
    case MTLPixelFormatStencil8:
        *row = w;
        return true;
    case MTLPixelFormatDepth16Unorm:
    case MTLPixelFormatRG8Unorm:
        *row = 2 * w;
        return true;
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatDepth32Float:
        *row = 4 * w;
        return true;
    case MTLPixelFormatBC1_RGBA:
        *row = ((w + 3) / 4) * 8;
        *rows = (h + 3) / 4;
        return true;
    default:
        return false;
    }
}
uint64_t RNMCreateTextureEx(uint32_t w, uint32_t h, uint32_t f, uint32_t usage, uint32_t storage, uint32_t type,
                            uint32_t levels, uint32_t count) {
    uint64_t copy[] = {w, h, f, usage, storage, type, levels, count};
    memcpy(latestTexture, copy, sizeof copy);
    return nextID++;
}
bool RNMWriteTextureRegion(uint64_t t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t f, uint32_t s,
                           uint32_t l, const void *bytes, size_t pitch) {
    uint64_t copy[] = {t, x, y, w, h, f, s, l, pitch};
    memcpy(latestRegion, copy, sizeof copy);
    return bytes != NULL;
}
bool RNMReadTextureRegion(uint64_t t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t f, uint32_t s,
                          uint32_t l, void *bytes, size_t pitch) {
    uint64_t read[] = {t, x, y, w, h, f, s, l, pitch};
    return bytes && !memcmp(read, latestRegion, sizeof read);
}
uint64_t RNMCreateTexture(uint32_t w, uint32_t h, uint32_t f, uint32_t u, uint32_t m) {
    assert((w == 64 && h == 64) || (w == 1280 && h == 720 && f == MTLPixelFormatBGRA8Unorm));
    return nextID++;
}
bool RNMWriteTexture(uint64_t t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *p, size_t r) {
    return false;
}
bool RNMReadTexture(uint64_t t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *p, size_t r) { return false; }
static RNMFunctionConstant recordedConstants[64];
static uint32_t specializedCalls, recordedCount;
static uint64_t capturedFunction, capturedPipelineSource, capturedVertex, capturedFragment;
static _Atomic uint64_t trackedFunction;
static _Atomic unsigned functionReleases;
static bool rejectSpecialization;
uint64_t RNMCreateSpecializedFunction(uint64_t library, const char *function, const RNMFunctionConstant *values,
                                      uint32_t count) {
    assert(library && function && count <= 64);
    specializedCalls++;
    if (rejectSpecialization) return 0;
    for (uint32_t i = 0; i < count; i++) {
        assert(!values[i].reserved && (!i || values[i - 1].index < values[i].index));
        recordedConstants[i] = values[i];
    }
    recordedCount = count;
    capturedFunction = nextID++;
    return capturedFunction;
}
uint64_t RNMCreateCompute(uint64_t l, const char *k) {
    assert(!strcmp(k, "kernel"));
    capturedPipelineSource = l;
    return nextID++;
}
uint64_t RNMCreateRender(uint64_t vl, const char *v, uint64_t fl, const char *f, uint32_t format, uint32_t depth) {
    assert(vl && fl && !strcmp(v, "vertex") && !strcmp(f, "fragment"));
    capturedVertex = vl;
    capturedFragment = fl;
    assert(format == MTLPixelFormatBGRA8Unorm && depth == MTLPixelFormatDepth32Float);
    return nextID++;
}
static _Atomic uint64_t fenceHandle;
static _Atomic unsigned fenceReleases;
uint64_t RNMCreateFence(void) {
    fenceHandle = nextID++;
    return fenceHandle;
}
static _Atomic uint64_t exportBase;
static _Atomic unsigned exportReleaseMask;
// A release held on its way, as when its thread is not running.
static uint64_t slowRelease;
static dispatch_semaphore_t slowReleaseBegan;
void RNMRelease(uint64_t h) {
    if (h && h == slowRelease) {
        slowRelease = 0;
        dispatch_semaphore_signal(slowReleaseBegan);
        usleep(20000);
    }
    [handleLock lock];
    [releasedHandles addObject:@(h)];
    [releaseCounts addObject:@(h)];
    [sharedBuffers removeObjectForKey:@(h)];
    [handleLock unlock];
    uint64_t base = exportBase;
    if (base && h >= base && h - base < 4) {
        unsigned bit = 1u << (h - base);
        assert(!(atomic_fetch_or(&exportReleaseMask, bit) & bit));
    }
    if (aliasTexture && h == aliasTexture) {
        ++aliasReleases;
        aliasTexture = 0;
    }
    if (h == fenceHandle) fenceReleases++;
    if (h == trackedFunction) functionReleases++;
    for (unsigned i = 0; i < 2; i++) {
        HeapRecord *r = &heapRecords[i];
        if (r->buffer == h) r->buffer = 0;
        if (r->texture == h) r->texture = 0;
        if (r->secondTexture == h) r->secondTexture = 0;
        if (r->further == h) r->further = 0;
        if (r->handle == h) {
            assert(!r->buffer && !r->texture && !r->secondTexture && !r->further);
            r->handle = 0;
            heapReleases++;
        }
    }
}
static bool captureBarrier, anyBytes;
static uint8_t barrierPayload[192];
static unsigned largePasses;
static const uint8_t *expectedHeapUpload, *expectedIndirectUpload;
static bool flightEnabled, recordingDeferred, flightReceiptFails;
static bool flightPollingHeld;
static unsigned flightOutstanding, flightPeak;
static uint64_t flightTokens[4];

bool RNMSubmit(const RNMCommand *c, size_t count, const void *data, size_t size, uint64_t *gpu) {
    submits++;
    assert(recordingDeferred || !flightOutstanding);
    if (reject) return false;
    if (gpu) *gpu = recordedGPUInterval;
    if (captureBarrier) {
        assert(data && size == sizeof barrierPayload);
        memcpy(barrierPayload, data, size);
    }
    if (largePasses) {
        const size_t span = 65536 / largePasses + 3;
        assert(count == span * largePasses && size == 16 * largePasses);
        for (unsigned i = 0; i < largePasses; ++i) {
            const RNMCommand *pass = c + i * span;
            assert(pass[0].op == RNMBeginRender && pass[span - 1].op == RNMEndEncoding);
            assert(pass[1].op == RNMBytes && pass[1].args[1] == 16 * i && pass[1].args[2] == 16);
            for (size_t j = 2; j < span - 1; ++j) assert(pass[j].op == RNMSetCullMode);
        }
        largePasses = 0;
        return true;
    }
    assert(count <= sizeof textureRecords / sizeof textureRecords[0]);
    textureCount = count;
    memcpy(textureRecords, c, count * sizeof(*c));
    for (size_t i = 0; i < count; i++) {
        assert(c[i].op < sizeof seen / sizeof seen[0]);
        seen[c[i].op]++;
        if (partialID) {
            const uint64_t *a = c[i].args;
            if (c[i].op == RNMDispatchIndirect && a[0] == partialID && expectedIndirectUpload)
                assert(!memcmp(partialDevice, expectedIndirectUpload, sizeof partialDevice));
            if (c[i].op == RNMFillBuffer && a[0] == partialID) memset(partialDevice + a[1], a[3], a[2]);
            if (c[i].op == RNMCopyBuffer && a[0] == partialID && a[2] == partialID)
                memmove(partialDevice + a[3], partialDevice + a[1], a[4]);
            if (c[i].op == RNMCopyTextureToBuffer && a[5] == partialID) {
                for (uint64_t row = 0; row < a[4]; ++row) memset(partialDevice + a[6] + row * a[7], 0x66, a[3] * 4);
                if (partialGuard) { *partialGuard = 0x73; partialGuard = NULL; }
            }
            if (c[i].op == RNMVisibility && a[0]) memset(partialDevice + a[1], 0x45, 8);
            if (c[i].op == RNMUseResource && a[0] == partialID) partialDevice[512] = 0x88;
        }
        if(c[i].op==RNMUseResource && eventBuffer && c[i].args[0]==eventBuffer)
            assert(eventBytes[4]==0x55);
        if(c[i].op==RNMFillBuffer && eventBuffer && c[i].args[0]==eventBuffer){
            assert(count==3 && c[i].args[1]==0 && c[i].args[2]==sizeof eventBytes);
            if(c[i].args[3]==0x22)assert(eventBytes[0]==0x7a);
            memset(eventBytes,(int)c[i].args[3],sizeof eventBytes);
        }
        if (c[i].op == RNMUseHeap && !manyHeap) {
            assert(!c[i].flags && heapRecord(c[i].args[0]));
            for (unsigned j = 2; j < 10; j++)
                assert(!c[i].args[j]);
            if (c[i].args[0] == heapRecords[0].handle && heapRecords[0].buffer == heapMapped &&
                heapMapped && !c[i].args[1]) {
                if (expectedHeapUpload) assert(!memcmp(heapBytes, expectedHeapUpload, sizeof heapBytes));
                else assert(heapBytes[31] == 0xcc);
            }
        }
        // useHeap declares reads; only an explicit writable use changes
        // the mapped member in this fixture.
        if (c[i].op == RNMUseResource && c[i].args[0] == heapMapped && heapMapped &&
            (c[i].args[1] & MTLResourceUsageWrite)) heapBytes[40] = 0xaa;
        if (c[i].op == RNMSamplerState) {
            assert(c[i].flags <= RNMFragmentStage && c[i].args[0] == 0 && c[i].args[1] != 0);
            samplerStages |= 1u << c[i].flags;
        }
        if (c[i].op == RNMSetBlendColor) {
            assert(c[i].args[0] == 0x3f800000 && c[i].args[1] == 0x3f000000 && !c[i].args[2] && !c[i].args[3]);
        }
        if (c[i].op == RNMDrawIndexed) {
            assert(c[i].args[1] == 3 && c[i].args[2] == MTLIndexTypeUInt32);
        }
        if (c[i].op == RNMBeginRender) {
            assert(c[i].args[0] && c[i].args[7]);
        }
        if (c[i].op == RNMBytes && !anyBytes) {
            assert(c[i].args[2] == 16 && c[i].args[1] + 16 <= size);
        }
    }
    return true;
}
bool RNMDeferredSupported(void) { return flightEnabled; }
bool RNMSubmitDeferred(const RNMCommand *c, size_t count, const void *data, size_t size) {
    assert(flightEnabled && flightOutstanding < 4);
    recordingDeferred = true;
    bool ok = RNMSubmit(c, count, data, size, NULL);
    recordingDeferred = false;
    if (ok) {
        flightTokens[flightOutstanding++] = recordedGPUInterval + submits;
        flightPeak = MAX(flightOutstanding, flightPeak);
    }
    return ok;
}
bool RNMDrain(uint64_t *gpuNS) {
    assert(flightEnabled && flightOutstanding && gpuNS);
    *gpuNS = flightTokens[0];
    memmove(flightTokens, flightTokens + 1, --flightOutstanding * sizeof *flightTokens);
    bool failed = flightReceiptFails;
    flightReceiptFails = false;
    return !failed;
}

bool RNMPoll(uint64_t *gpuNS) {
    if (flightPollingHeld) {
        *gpuNS = UINT64_MAX;
        return true;
    }
    return RNMDrain(gpuNS);
}

static id<MTLTexture> renderTarget(id<MTLDevice> device, MTLPixelFormat format) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                              width:64 height:64 mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> texture = [device newTextureWithDescriptor:d];
    assert(texture && texture.pixelFormat == format);
    return texture;
}

// Expose only the recording ledger to exercise the exact 64 MiB boundary
// without allocating 64 MiB of padding on the test machine.
@protocol RecordingBudget
- (NSUInteger)remainingCommandBytes;
- (BOOL)reserveCommandBytes:(NSUInteger)bytes;
@end

static void commandCapacityTests(id<MTLDevice> d, id<MTLCommandQueue> q) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = renderTarget(d, MTLPixelFormatBGRA8Unorm);
    const NSUInteger limit = 64u << 20;
    const NSUInteger record = sizeof(RNMCommand);
    const uint32_t bytes[4] = {1, 2, 3, 4};
    for (unsigned passes = 1; passes <= 2; ++passes) @autoreleasepool {
        int prior = submits;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<RecordingBudget> budget = (id)cb;
        id<MTLParallelRenderCommandEncoder> parallel = nil;
        if (passes == 2) parallel = [cb parallelRenderCommandEncoderWithDescriptor:pass];
        for (unsigned i = 0; i < passes; ++i) {
            id<MTLRenderCommandEncoder> e = parallel ? [parallel renderCommandEncoder]
                                                    : [cb renderCommandEncoderWithDescriptor:pass];
            assert(e);
            [e setFragmentBytes:bytes length:sizeof bytes atIndex:0];
            // Each a change: a repeated value would not be recorded again.
            for (unsigned j = 0; j < 65536 / passes; ++j) [e setCullMode:j & 1 ? MTLCullModeBack : MTLCullModeFront];
            [e endEncoding];
        }
        [parallel endEncoding];
        assert(!cb.error && budget.remainingCommandBytes == limit - (65536 + 3 * passes) * record - passes * sizeof bytes);
        largePasses = passes;
        [cb commit];
        [cb waitUntilCompleted];
        assert(!cb.error && submits == prior + 1 && !largePasses);
    }

    // Previous event segments and each copy of the render header count.
    int prior = submits;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<RecordingBudget> budget = (id)cb;
    id<MTLComputeCommandEncoder> compute = [cb computeCommandEncoder];
    [compute setBytes:bytes length:sizeof bytes atIndex:0];
    assert([budget reserveCommandBytes:limit - sizeof bytes - 7 * record]);
    [compute endEncoding];
    [cb encodeSignalEvent:[d newEvent] value:1];
    assert(budget.remainingCommandBytes == 4 * record);
    id<MTLParallelRenderCommandEncoder> parallel = [cb parallelRenderCommandEncoderWithDescriptor:pass];
    assert(parallel);
    [[parallel renderCommandEncoder] endEncoding];
    [[parallel renderCommandEncoder] endEncoding];
    assert(![parallel renderCommandEncoder]);
    [parallel endEncoding];
    assert([cb.error.localizedDescription containsString:@"headers"] && submits == prior);

    cb = [q commandBuffer];
    compute = [cb computeCommandEncoder];
    budget = (id)cb;
    assert(![budget reserveCommandBytes:NSUIntegerMax]);
    assert([cb.error.localizedDescription containsString:@"64 MiB"] && budget.remainingCommandBytes == limit - record);
    [compute endEncoding];
    puts("Large serial and parallel command buffers, event accounting and payload limits passed.");
}

static void parallelTests(id<MTLDevice> d, id<MTLCommandQueue> q) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = renderTarget(d, MTLPixelFormatBGRA8Unorm);
    pass.colorAttachments[7].texture = renderTarget(d, MTLPixelFormatRGBA8Unorm);
    pass.depthAttachment.texture = renderTarget(d, MTLPixelFormatDepth32Float_Stencil8);
    pass.stencilAttachment.texture = pass.depthAttachment.texture;
    pass.colorAttachments[0].loadAction = pass.colorAttachments[7].loadAction = MTLLoadActionClear;
    pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = pass.colorAttachments[7].storeAction = MTLStoreActionUnknown;
    pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionUnknown;
    pass.visibilityResultBuffer = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> prior = [cb computeCommandEncoder];
    uint32_t blob[] = {7, 2, 1, 0};
    [prior setBytes:blob length:sizeof blob atIndex:1];
    [prior endEncoding];
    id<MTLParallelRenderCommandEncoder> p = [cb parallelRenderCommandEncoderWithDescriptor:pass];
    assert(p);
    id<MTLRenderCommandEncoder> first = [p renderCommandEncoder];
    id<MTLRenderCommandEncoder> second = [p renderCommandEncoder];
    assert(first && second && first != second);
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    MTLViewport v = {0, 0, 64, 64, 0, 1};
    MTLScissorRect scissor = {0, 0, 64, 64};
    [second setFragmentBytes:blob length:sizeof blob atIndex:3];
    [second setScissorRects:&scissor count:1];
    [second setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8];
    [second endEncoding];
    [first setVertexBytes:blob length:sizeof blob atIndex:2];
    [first setViewports:&v count:1];
    [first setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
    [first endEncoding];
    [p setColorStoreAction:MTLStoreActionStore atIndex:0];
    [p setColorStoreAction:MTLStoreActionDontCare atIndex:7];
    [p setDepthStoreAction:MTLStoreActionDontCare];
    [p setStencilStoreAction:MTLStoreActionStore];
    [p endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && textureCount == 21);
    for (unsigned child = 0; child < 2; ++child) {
        const RNMCommand *cmd = textureRecords + 3 + child * 9;
        for (unsigned j = 0; j < 4; ++j) {
            assert(cmd[j].op == RNMAttachment);
            assert(cmd[j].args[3] == (child ? MTLLoadActionLoad : MTLLoadActionClear));
            assert(cmd[j].args[4] == ((!child || !j || j == 3) ? MTLStoreActionStore : MTLStoreActionDontCare));
        }
        assert(cmd[4].op == RNMBeginAttachments && cmd[4].args[2]);
        assert(cmd[5].op == RNMBytes && cmd[5].args[0] == 2 + child && cmd[5].args[1] == (child ? 80 : 16));
        assert(cmd[6].op == (child ? RNMScissors : RNMViewports) && cmd[6].args[0] == (child ? 96 : 32));
        assert(cmd[7].op == RNMVisibility && cmd[7].args[1] == child * 8 && cmd[8].op == RNMEndEncoding);
    }
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = pass.colorAttachments[7].storeAction = MTLStoreActionStore;
    pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
    cb = [q commandBuffer];
    p = [cb parallelRenderCommandEncoderWithDescriptor:pass];
    [p endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && textureCount == 6 && textureRecords[0].args[3] == MTLLoadActionClear &&
           textureRecords[5].op == RNMEndEncoding);
    for (unsigned bad = 0; bad < 3; ++bad) {
        int before = submits;
        cb = [q commandBuffer];
        p = [cb parallelRenderCommandEncoderWithDescriptor:pass];
        first = [p renderCommandEncoder];
        if (bad == 1) [first setVertexBytes:blob length:sizeof blob atIndex:31];
        if (bad == 2) [p setColorStoreAction:MTLStoreActionStore atIndex:8];
        if (bad) [first endEncoding];
        [p endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        assert(cb.error && before == submits);
    }
    puts("Parallel child order, blob offsets, visibility, MRT, empty clear and rejection passed.");
}

static void attachmentTests(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> library) {
    NSError *error = nil;
    @autoreleasepool {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"vertex"];
        d.rasterizationEnabled = NO;
        id<MTLRenderPipelineState> vertexOnly = [device newRenderPipelineStateWithDescriptor:d error:&error];
        assert(vertexOnly && !error && !recordedFragment && recordedDiscardRaster && !recordedFormat &&
               !recordedStencil && !recordedDepth);
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.renderTargetWidth = 128;
        pass.renderTargetHeight = 96;
        pass.defaultRasterSampleCount = 1;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
        assert(r);
        [r setRenderPipelineState:vertexOnly];
        [r endEncoding];
        MTLComputePassDescriptor *concurrent = [MTLComputePassDescriptor new];
        concurrent.dispatchType = MTLDispatchTypeConcurrent;
        id<MTLComputeCommandEncoder> c = [cb computeCommandEncoderWithDescriptor:concurrent];
        assert(c);
        [c endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        assert(!cb.error && textureCount == 5);
        assert(textureRecords[0].op == RNMBeginAttachments && textureRecords[0].args[0] == 128 &&
               textureRecords[0].args[1] == 96 && !textureRecords[0].args[2]);
        assert(textureRecords[3].op == RNMBeginCompute && textureRecords[3].flags == MTLDispatchTypeConcurrent);
    }
    MTLRenderPipelineDescriptor *pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = [library newFunctionWithName:@"vertex"];
    pipeline.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> zOnly = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    assert(zOnly && !error && !recordedFragment && !recordedFormat && !recordedStencil && !recordedDiscardRaster);
    assert(recordedDepth == MTLPixelFormatDepth32Float);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.depthAttachment.texture = renderTarget(device, MTLPixelFormatDepth32Float);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> draw = [cb renderCommandEncoderWithDescriptor:pass];
    assert(draw);
    [draw setRenderPipelineState:zOnly];
    [draw endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && textureCount == 4 && textureRecords[0].op == RNMAttachment && textureRecords[0].flags == 8);
    assert(textureRecords[1].op == RNMBeginAttachments && textureRecords[2].op == RNMPipeline);

    // Independent blend state at the last output location. Keep 1..6 absent.
    pipeline.fragmentFunction = [library newFunctionWithName:@"fragment"];
    pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pipeline.colorAttachments[7].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pipeline.colorAttachments[7].blendingEnabled = YES;
    pipeline.colorAttachments[7].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    pipeline.colorAttachments[7].writeMask = MTLColorWriteMaskRed;
    pipeline.depthAttachmentPixelFormat = pipeline.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> multi = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    assert(multi && !error && recordedFragment && recordedFormat == MTLPixelFormatBGRA8Unorm);
    assert(recordedDepth == MTLPixelFormatDepth32Float_Stencil8 && recordedStencil == recordedDepth);
    for (unsigned i = 0; i < 6; ++i) assert(!recordedTargets.additional[i].format);
    RNMColorTarget last = recordedTargets.additional[6];
    assert(last.format == MTLPixelFormatRGBA8Unorm && last.blend && last.writeMask == MTLColorWriteMaskRed);
    assert(last.srcRGB == MTLBlendFactorSourceAlpha && !recordedTargets.base.blend);

    MTLDepthStencilDescriptor *desc = [MTLDepthStencilDescriptor new];
    desc.depthCompareFunction = MTLCompareFunctionLess;
    desc.depthWriteEnabled = YES;
    desc.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
    desc.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
    desc.frontFaceStencil.readMask = 0x75;
    desc.frontFaceStencil.writeMask = 0x32;
    desc.backFaceStencil.depthFailureOperation = MTLStencilOperationIncrementWrap;
    id<MTLDepthStencilState> state = [device newDepthStencilStateWithDescriptor:desc];
    assert(state);
    desc.frontFaceStencil.readMask = 0;
    pass.colorAttachments[0].texture = renderTarget(device, MTLPixelFormatBGRA8Unorm);
    pass.colorAttachments[7].texture = renderTarget(device, MTLPixelFormatRGBA8Unorm);
    pass.colorAttachments[7].loadAction = MTLLoadActionClear;
    pass.colorAttachments[7].clearColor = MTLClearColorMake(1,0,0,1);
    pass.depthAttachment.texture = renderTarget(device, MTLPixelFormatDepth32Float_Stencil8);
    pass.stencilAttachment.texture = pass.depthAttachment.texture;
    pass.depthAttachment.loadAction = MTLLoadActionLoad;
    pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.stencilAttachment.storeAction = MTLStoreActionStore;
    pass.stencilAttachment.clearStencil = 74;
    cb = [queue commandBuffer];
    draw = [cb renderCommandEncoderWithDescriptor:pass];
    assert(draw);
    [draw setRenderPipelineState:multi];
    [draw setDepthStencilState:state];
    [draw setStencilReferenceValue:11];
    [draw setStencilFrontReferenceValue:12 backReferenceValue:13];
    [draw setDepthStencilState:nil];
    [draw endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && textureCount == 11);
    assert(textureRecords[0].flags == 0 && textureRecords[1].flags == 7 && textureRecords[1].args[5] == 0x3f800000);
    assert(textureRecords[2].flags == 8 && textureRecords[3].flags == 9);
    assert(textureRecords[2].args[0] == textureRecords[3].args[0] && textureRecords[2].args[3] == MTLLoadActionLoad);
    assert(textureRecords[3].args[3] == MTLLoadActionClear && textureRecords[3].args[5] == 74);
    const RNMCommand *ds = textureRecords + 6;
    assert(ds->op == RNMSetDepthStencil && ds->args[0] == MTLCompareFunctionLess && ds->args[1]);
    assert(ds->args[2] == MTLCompareFunctionEqual && ds->args[3] == (MTLStencilOperationReplace << 16));
    assert(ds->args[4] == 0x75 && ds->args[5] == 0x32 && ds->args[7] == (MTLStencilOperationIncrementWrap << 8));
    assert(ds[1].op == RNMStencilReference && ds[1].args[0] == 11 && ds[1].args[1] == 11);
    assert(ds[2].op == RNMStencilReference && ds[2].args[0] == 12 && ds[2].args[1] == 13);
    assert(ds[3].op == RNMSetDepthState && ds[3].args[0] == MTLCompareFunctionAlways && !ds[3].args[1]);

    pass.depthAttachment.texture = renderTarget(device, MTLPixelFormatDepth16Unorm);
    pass.stencilAttachment.texture = renderTarget(device, MTLPixelFormatStencil8);
    assert(![[queue commandBuffer] renderCommandEncoderWithDescriptor:pass]);
    pipeline.rasterSampleCount = 4;
    assert(![device newRenderPipelineStateWithDescriptor:pipeline error:&error] && error);
    printf("Depth-only, sparse MRT, stencil operations, masks, references and invalid attachments passed.\n");
}

static void textureTests(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA
                                                                                    size:16
                                                                               mipmapped:YES];
    d.textureType = MTLTextureTypeCubeArray;
    d.arrayLength = 2;
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    assert(!device.supportsBCTextureCompression && ![device newTextureWithDescriptor:d]);
    bcEnabled = true;
    id<MTLTexture> cube = [device newTextureWithDescriptor:d];
    assert(cube && device.supportsBCTextureCompression && cube.arrayLength == 2 && cube.mipmapLevelCount == 5);
    assert(cube.textureType == MTLTextureTypeCubeArray && cube.allocatedSize == 12 * (128 + 32 + 8 + 8 + 8));
    assert(latestTexture[5] == MTLTextureTypeCubeArray && latestTexture[6] == 5 && latestTexture[7] == 2);
    uint8_t bytes[8] = {0};
    MTLRegion tail = MTLRegionMake2D(0, 0, 1, 1);
    [cube replaceRegion:tail mipmapLevel:4 slice:11 withBytes:bytes bytesPerRow:8 bytesPerImage:8];
    assert(latestRegion[3] == 1 && latestRegion[4] == 1 && latestRegion[5] == MTLPixelFormatBC1_RGBA);
    assert(latestRegion[6] == 11 && latestRegion[7] == 4 && latestRegion[8] == 8);
    [cube getBytes:bytes bytesPerRow:8 bytesPerImage:8 fromRegion:tail mipmapLevel:4 slice:11];
    @try {
        [cube replaceRegion:MTLRegionMake2D(1, 0, 4, 4)
                mipmapLevel:0
                      slice:0
                  withBytes:bytes
                bytesPerRow:8
              bytesPerImage:8];
        assert(false);
    } @catch (NSException *exception) {
        assert([exception.name isEqual:NSInvalidArgumentException]);
    }
    d.arrayLength = 342;
    assert(![device newTextureWithDescriptor:d]);
    // The base image alone fits the cap. The rest of the chain does not.
    d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:16384
                                                          height:8192
                                                       mipmapped:YES];
    assert(![device newTextureWithDescriptor:d]);
    d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:64
                                                          height:64
                                                       mipmapped:YES];
    d.textureType = MTLTextureType2DArray;
    d.arrayLength = 4;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> color = [device newTextureWithDescriptor:d];
    d.pixelFormat = MTLPixelFormatDepth32Float;
    id<MTLTexture> depth = [device newTextureWithDescriptor:d];
    assert(color && depth && color.mipmapLevelCount == 7 && color.arrayLength == 4);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].level = 1;
    pass.colorAttachments[0].slice = 2;
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.level = 1;
    pass.depthAttachment.slice = 1;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit generateMipmapsForTexture:color];
    [blit copyFromTexture:color
              sourceSlice:0
              sourceLevel:1
             sourceOrigin:MTLOriginMake(2, 3, 0)
               sourceSize:MTLSizeMake(9, 8, 1)
                toTexture:color
         destinationSlice:3
         destinationLevel:2
        destinationOrigin:MTLOriginMake(4, 5, 0)];
    // 12 x 8 BC1 texels need two block rows. The last row has no padding.
    id<MTLBuffer> buffer = [device newBufferWithLength:256 + 24 options:MTLResourceStorageModeShared];
    [blit copyFromTexture:cube
                     sourceSlice:10
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(4, 4, 0)
                      sourceSize:MTLSizeMake(12, 8, 1)
                        toBuffer:buffer
               destinationOffset:0
          destinationBytesPerRow:256
        destinationBytesPerImage:0];
    [blit copyFromBuffer:buffer
               sourceOffset:0
          sourceBytesPerRow:256
        sourceBytesPerImage:0
                 sourceSize:MTLSizeMake(2, 2, 1)
                  toTexture:cube
           destinationSlice:9
           destinationLevel:3
          destinationOrigin:MTLOriginMake(0, 0, 0)
                    options:MTLBlitOptionNone];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && textureCount == 9);
    assert(textureRecords[0].op == RNMRenderSubresource && textureRecords[1].op == RNMBeginRender);
    uint64_t subresource[] = {2, 1, 1, 1};
    assert(!memcmp(subresource, textureRecords[0].args, sizeof subresource));
    assert(textureRecords[4].op == RNMGenerateMipmaps && textureRecords[4].args[0] == textureRecords[1].args[0]);
    const RNMCommand *copy = &textureRecords[5];
    assert(copy->op == RNMCopyTexture && copy->flags == ((9u << 16) | 8));
    uint64_t expected[] = {copy->args[0], 0, 1, 2, 3, copy->args[0], 3, 2, 4, 5};
    assert(!memcmp(expected, copy->args, sizeof expected));
    assert(textureRecords[6].op == RNMCopyTextureToBuffer && textureRecords[6].args[8] == 10 &&
           textureRecords[6].args[9] == 0);
    assert(textureRecords[7].op == RNMCopyBufferToTexture && textureRecords[7].args[8] == 9 &&
           textureRecords[7].args[9] == 3);
    int before = submits;
    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit copyFromTexture:color
              sourceSlice:3
              sourceLevel:1
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(8, 8, 1)
                toTexture:color
         destinationSlice:3
         destinationLevel:1
        destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.error && submits == before);
    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit generateMipmapsForTexture:cube];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.error && submits == before);
    printf("Texture regions, BC block tails, render subresources, mipmaps, blit records and bounds passed.\n");
}

static void constantTests(id<MTLDevice> device, id<MTLLibrary> library) {
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    NSError *error = nil;
    int32_t n = 3;
    float factor = 1.5f;
    uint32_t array[2] = {11, 22};
    bool yes = true;
    int16_t small = -3;
    RNMRecordConstants(values, &factor, MTLDataTypeFloat, NSMakeRange(4, 1));
    RNMRecordConstants(values, &n, MTLDataTypeInt, NSMakeRange(0, 1));
    RNMRecordConstants(values, array, MTLDataTypeUInt, NSMakeRange(1, 2));
    RNMRecordConstants(values, &yes, MTLDataTypeBool, NSMakeRange(3, 1));
    RNMRecordConstants(values, &small, MTLDataTypeShort, NSMakeRange(17, 1));
    uint16_t halfBits = 0xbc00, ushort = 65534;
    int8_t signedByte = -121;
    uint8_t unsignedByte = 251;
    RNMRecordConstants(values, &halfBits, MTLDataTypeHalf, NSMakeRange(UINT16_MAX, 1));
    RNMRecordConstants(values, &ushort, MTLDataTypeUShort, NSMakeRange(18, 1));
    RNMRecordConstants(values, &signedByte, MTLDataTypeChar, NSMakeRange(19, 1));
    RNMRecordConstants(values, &unsignedByte, MTLDataTypeUChar, NSMakeRange(20, 1));
    MTLFunctionConstantValues *copy = [values copy];
    RNMCopyConstants(values, copy);
    n = -9;
    RNMRecordConstants(values, &n, MTLDataTypeInt, NSMakeRange(0, 1));
    @autoreleasepool {
        __attribute__((objc_precise_lifetime)) id<MTLComputePipelineState> retained;
        @autoreleasepool {
            id<MTLFunction> k = [library newFunctionWithName:@"kernel" constantValues:values error:&error];
            assert(k && !error && recordedCount == 10);
            trackedFunction = capturedFunction;
            assert(recordedConstants[0].index == 0 && recordedConstants[0].type == MTLDataTypeInt &&
                   recordedConstants[0].bits == (uint32_t)-9);
            assert(recordedConstants[1].bits == 11 && recordedConstants[2].bits == 22 &&
                   recordedConstants[1].type == MTLDataTypeUInt);
            assert(recordedConstants[3].type == MTLDataTypeBool && recordedConstants[3].bits == 1);
            assert(recordedConstants[4].type == MTLDataTypeFloat && recordedConstants[4].bits == 0x3fc00000);
            assert(recordedConstants[5].index == 17 && recordedConstants[5].bits == (uint16_t)-3);
            assert(recordedConstants[5].type == MTLDataTypeShort);
            assert(recordedConstants[6].type == MTLDataTypeUShort && recordedConstants[6].bits == ushort);
            assert(recordedConstants[7].type == MTLDataTypeChar && recordedConstants[7].bits == (uint8_t)signedByte);
            assert(recordedConstants[8].type == MTLDataTypeUChar && recordedConstants[8].bits == unsignedByte);
            assert(recordedConstants[9].type == MTLDataTypeHalf && recordedConstants[9].index == UINT16_MAX &&
                   recordedConstants[9].bits == halfBits);
            retained = [device newComputePipelineStateWithFunction:k error:&error];
            assert(retained && capturedPipelineSource == trackedFunction && !error);
        }
        assert(functionReleases == 0);
    }
    assert(functionReleases == 1);

    // Independent snapshots survive reset, copy and later asynchronous use.
    RNMResetConstants(values);
    id<MTLFunction> vertex = [library newFunctionWithName:@"vertex" constantValues:copy error:&error];
    uint64_t vertexHandle = capturedFunction;
    assert(vertex && recordedCount == 10 && recordedConstants[0].bits == 3);
    id<MTLFunction> fragment = [library newFunctionWithName:@"fragment" constantValues:values error:&error];
    assert(fragment && recordedCount == 0 && capturedFunction != vertexHandle);
    MTLRenderPipelineDescriptor *pass = [MTLRenderPipelineDescriptor new];
    pass.vertexFunction = vertex;
    pass.fragmentFunction = fragment;
    pass.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    pass.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> render = [device newRenderPipelineStateWithDescriptor:pass error:&error];
    assert(render && !error && capturedVertex == vertexHandle && capturedFragment == capturedFunction);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [library newFunctionWithName:@"kernel"
                  constantValues:copy
               completionHandler:^(id<MTLFunction> k, NSError *error) {
                   assert(k && !error && recordedCount == 10 && recordedConstants[0].bits == 3);
                   dispatch_semaphore_signal(done);
               }];
    RNMResetConstants(copy);
    assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));

    uint32_t before = specializedCalls;
    uint8_t invalidBool = 2;
    RNMRecordConstants(values, &invalidBool, MTLDataTypeBool, NSMakeRange(0, 1));
    assert(![library newFunctionWithName:@"kernel" constantValues:values error:&error] && error);
    RNMResetConstants(values);
    error = nil;
    RNMRecordConstants(values, &n, MTLDataTypeInt, NSMakeRange(UINT16_MAX, 2));
    assert(![library newFunctionWithName:@"kernel" constantValues:values error:&error] && error);
    RNMResetConstants(values);
    error = nil;
    RNMRejectNamedConstants(values);
    assert(![library newFunctionWithName:@"kernel" constantValues:values error:&error] && error);
    RNMResetConstants(values);
    error = nil;
    RNMRecordConstants(values, &n, MTLDataTypeInt4, NSMakeRange(0, 1));
    assert(![library newFunctionWithName:@"kernel" constantValues:values error:&error] && error);
    RNMResetConstants(values);
    error = nil;
    RNMRecordConstants(values, &n, MTLDataTypeInt, NSMakeRange(NSUIntegerMax, 2));
    assert(![library newFunctionWithName:@"kernel" constantValues:values error:&error] && error);
    RNMResetConstants(values);
    error = nil;
    int32_t entries[64] = {0};
    RNMRecordConstants(values, entries, MTLDataTypeInt, NSMakeRange(0, 64));
    RNMRecordConstants(values, &n, MTLDataTypeInt, NSMakeRange(64, 1));
    assert(![library newFunctionWithName:@"kernel" constantValues:values error:&error] && error);
    assert(specializedCalls == before);
    RNMResetConstants(values);
    error = nil;
    RNMRecordConstants(values, &n, MTLDataTypeInt, NSMakeRange(0, 1));
    rejectSpecialization = true;
    assert(![library newFunctionWithName:@"kernel" constantValues:values error:&error] && error);
    assert(specializedCalls == before + 1);
    rejectSpecialization = false;
    printf("Scalar constants, ordering, snapshots, async delivery, pipeline lifetimes and rejection passed.\n");
}

// Two serial submissions with the next command committed from the
// completion callback. A queue of depth one must retire its slot first.
static void incrementalTests(id<MTLDevice> device) {
    id<MTLLibrary> library = [device newDefaultLibrary];
    assert(library && [library.functionNames containsObject:@"kernel"]);
    MTLFunctionConstantValues *settings = [MTLFunctionConstantValues new];
    int32_t scene = 1;
    RNMRecordConstants(settings, &scene, MTLDataTypeInt, NSMakeRange(0, 1));
    NSError *error = nil;
    id<MTLFunction> kernel = [library newFunctionWithName:@"kernel" constantValues:settings error:&error];
    writeMask = 0;
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithFunction:kernel error:&error];
    writeMask = 2;
    id<MTLCommandQueue> queue = [device newCommandQueueWithMaxCommandBufferCount:1];
    assert(kernel && state && queue && !error);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                 width:1280
                                                                                height:720
                                                                             mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    uint64_t accumulationID = nextID;
    id<MTLTexture> accumulation = [device newTextureWithDescriptor:d];
    assert(accumulation && accumulation.allocatedSize == 1280 * 720 * 16 && accumulation.usage == d.usage);
    assert(latestTexture[2] == MTLPixelFormatRGBA32Float && latestTexture[3] == d.usage &&
           latestTexture[4] == MTLStorageModePrivate && latestTexture[5] == MTLTextureType2D);
    d.pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.usage |= MTLTextureUsageRenderTarget;
    uint64_t outputID = nextID;
    id<MTLTexture> output = [device newTextureWithDescriptor:d];
    assert(output && output.usage == d.usage && output.width == 1280 && output.height == 720);
    d.usage = MTLTextureUsageUnknown;
    id<MTLTexture> implicit = [device newTextureWithDescriptor:d];
    assert(implicit && implicit.usage == MTLTextureUsageUnknown);

    uint64_t base = nextID;
    parameterBase = base;
    id<MTLBuffer> time = [device newBufferWithLength:4 options:0];
    id<MTLBuffer> rays = [device newBufferWithLength:8 options:0];
    id<MTLBuffer> tile = [device newBufferWithLength:16 options:0];
    *(float *)time.contents = 0.25f;
    *(int64_t *)rays.contents = 8;
    *(uint64_t *)tile.contents = 40;
    const unsigned readsBefore = reads;
    NSMutableArray *trace = [NSMutableArray array];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    recordedGPUInterval = 12345678;
    id<MTLCommandBuffer> first = [queue commandBuffer];
    [first addScheduledHandler:^(id<MTLCommandBuffer> cb) {
        assert(cb.status == MTLCommandBufferStatusScheduled && !cb.GPUStartTime && !cb.GPUEndTime);
        [trace addObject:@1];
    }];
    [first addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        assert(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
        assert(fabs((cb.GPUEndTime - cb.GPUStartTime) - 0.012345678) < 1e-8);
        assert(textureCount == 9 && textureRecords[0].op == RNMBeginCompute && textureRecords[1].op == RNMPipeline);
        for (unsigned i = 0; i < 2; i++) {
            RNMCommand cmd = textureRecords[i + 2];
            assert(cmd.op == RNMTexture && cmd.flags == RNMComputeStage && cmd.args[0] == i &&
                   cmd.args[1] == accumulationID);
        }
        for (unsigned i = 0; i < 3; i++) {
            RNMCommand cmd = textureRecords[i + 4];
            assert(cmd.op == RNMBuffer && cmd.flags == RNMComputeStage && cmd.args[0] == i && cmd.args[1] == base + i &&
                   !cmd.args[2]);
        }
        float timestamp;
        uint64_t count, grid[2];
        memcpy(&timestamp, parameters[0], sizeof timestamp);
        memcpy(&count, parameters[1], sizeof count);
        memcpy(grid, parameters[2], sizeof grid);
        assert(timestamp == 0.25f && count == 8 && grid[0] == 40 && grid[1] == 0);
        uint64_t expected[] = {5, 90, 1, 8, 8, 1};
        assert(textureRecords[7].op == RNMDispatch && !memcmp(textureRecords[7].args, expected, sizeof expected));
        assert(textureRecords[8].op == RNMEndEncoding && reads == readsBefore);
        [trace addObject:@2];
        recordedGPUInterval = 0;
        id<MTLCommandBuffer> next = [queue commandBuffer];
        [next addScheduledHandler:^(id<MTLCommandBuffer> scheduled) {
            [trace addObject:@4];
        }];
        [next addCompletedHandler:^(id<MTLCommandBuffer> completed) {
            assert(completed.status == MTLCommandBufferStatusCompleted && !completed.error);
            assert(completed.GPUStartTime == 0 && completed.GPUEndTime == 0);
            assert(textureRecords[2].args[1] == accumulationID && textureRecords[3].args[1] == outputID);
            [trace addObject:@5];
            dispatch_semaphore_signal(done);
        }];
        id<MTLComputeCommandEncoder> display = [next computeCommandEncoder];
        [display setComputePipelineState:state];
        [display setTexture:accumulation atIndex:0];
        [display setTexture:output atIndex:1];
        [display dispatchThreadgroups:MTLSizeMake(160, 90, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [display endEncoding];
        [next commit];
    }];
    [first addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        [trace addObject:@3];
    }];
    id<MTLComputeCommandEncoder> compute = [first computeCommandEncoder];
    [compute setComputePipelineState:state];
    [compute setTexture:accumulation atIndex:0];
    [compute setTexture:accumulation atIndex:1];
    [compute setBuffer:time offset:0 atIndex:0];
    [compute setBuffer:rays offset:0 atIndex:1];
    [compute setBuffer:tile offset:0 atIndex:2];
    [compute dispatchThreadgroups:MTLSizeMake(5, 90, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [compute endEncoding];
    [first commit];
    assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    parameterBase = 0;
    NSArray *expected = @[ @1, @2, @3, @4, @5 ];
    assert([trace isEqual:expected]);
    for (NSUInteger i = 127; i <= 128; i++) {
        int before = submits;
        id<MTLCommandBuffer> check = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [check computeCommandEncoder];
        [encoder setTexture:implicit atIndex:i];
        [encoder endEncoding];
        [check commit];
        [check waitUntilCompleted];
        if (i == 127)
            assert(!check.error && submits == before + 1);
        else
            assert(check.error && submits == before);
    }
    for (unsigned n = 0; n < 2; n++) {
        int before = submits;
        id<MTLCommandBuffer> check = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [check computeCommandEncoder];
        [encoder setBuffer:time offset:n ? 0 : time.length atIndex:n ? 31 : 0];
        [encoder endEncoding];
        [check commit];
        [check waitUntilCompleted];
        assert(check.error && submits == before);
    }
    puts("Default library, incremental bindings, callback order and GPU interval checks passed.");
}

static uint64_t resourceBits(MTLResourceID identifier) {
    uint64_t bits;
    memcpy(&bits, &identifier, sizeof bits);
    return bits;
}
static void checkUsage(size_t index, uint32_t kind, uint64_t handle, MTLResourceUsage usage, MTLRenderStages stages) {
    assert(index < textureCount);
    const RNMCommand *cmd = &textureRecords[index];
    assert(cmd->op == RNMUseResource && cmd->flags == kind && cmd->args[0] == handle);
    assert(cmd->args[1] == usage && cmd->args[2] == stages);
    for (int i = 3; i < 10; i++)
        assert(!cmd->args[i]);
}
static void argumentTests(id<MTLDevice> device, id<MTLCommandQueue> queue, MTLSamplerDescriptor *descriptor,
                          MTLRenderPassDescriptor *pass) {
    MTLSamplerDescriptor *indirect = [descriptor copy];
    indirect.supportArgumentBuffers = YES;
    assert(device.argumentBuffersSupport == UINT32_MAX && !device.maxArgumentBufferSamplerCount);
    assert(![device newSamplerStateWithDescriptor:indirect]);
    reportedTier = MTLArgumentBuffersTier1;
    reportedSamplers = 37;
    assert(device.argumentBuffersSupport == MTLArgumentBuffersTier1 && device.maxArgumentBufferSamplerCount == 37);
    reportedTier = MTLArgumentBuffersTier2;
    reportedSamplers = 3999;
    assert(device.argumentBuffersSupport == MTLArgumentBuffersTier2 && device.maxArgumentBufferSamplerCount == 3999);
    samplerWord = 0;
    assert(![device newSamplerStateWithDescriptor:indirect]);
    samplerWord = UINT64_C(0x8765432100000007);
    resourceQueries = addressQueries = 0;
    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:indirect];
    assert(sampler && resourceBits(sampler.gpuResourceID) == samplerWord);
    assert(resourceBits(sampler.gpuResourceID) == samplerWord && resourceQueries == 1);

    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:64
                                                                                height:64
                                                                             mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    textureHandle = nextID;
    id<MTLTexture> tex = [device newTextureWithDescriptor:d];
    assert(tex && resourceBits(tex.gpuResourceID) == textureWord);
    assert(resourceBits(tex.gpuResourceID) == textureWord && resourceQueries == 2);
    assert(!resourceBits(pass.depthAttachment.texture.gpuResourceID));
    bufferHandle = nextID;
    id<MTLBuffer> data = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    assert(data && data.gpuAddress == addressWord && data.gpuAddress == addressWord && addressQueries == 1);
    assert(data.gpuAddress != bufferHandle && resourceBits(tex.gpuResourceID) != textureHandle);
    assert(resourceBits(sampler.gpuResourceID) != samplerHandle);

    // useResource has to keep the declaration alive through completion even
    // without any direct buffer slot. Its mapped bytes participate both ways.
    ((uint8_t *)data.contents)[11] = 0x20;
    int previousWrites = writes, previousReads = reads;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> compute = [cb computeCommandEncoder];
    id<MTLResource> resources[] = {tex, data};
    [compute useResources:resources count:2 usage:MTLResourceUsageRead];
    [compute useResource:data usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    [compute endEncoding];
    id<MTLRenderCommandEncoder> draw = [cb renderCommandEncoderWithDescriptor:pass];
    [draw useResource:tex usage:MTLResourceUsageSample];
    [draw useResources:resources count:2 usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
    [draw useResource:data usage:MTLResourceUsageWrite stages:MTLRenderStageFragment];
    [draw endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
    assert(textureCount == 11 && writes == previousWrites + 1 && reads == previousReads + 1 &&
           lastRead == bufferHandle);
    assert(lastOffset == 11 && lastLength == 1);
    checkUsage(1, 1, textureHandle, MTLResourceUsageRead, 0);
    checkUsage(2, 0, bufferHandle, MTLResourceUsageRead, 0);
    checkUsage(3, 0, bufferHandle, MTLResourceUsageRead | MTLResourceUsageWrite, 0);
    checkUsage(6, 1, textureHandle, MTLResourceUsageSample, MTLRenderStageVertex | MTLRenderStageFragment);
    checkUsage(7, 1, textureHandle, MTLResourceUsageRead, MTLRenderStageVertex);
    checkUsage(8, 0, bufferHandle, MTLResourceUsageRead, MTLRenderStageVertex);
    checkUsage(9, 0, bufferHandle, MTLResourceUsageWrite, MTLRenderStageFragment);
    // The indirect-capable object is also valid in an ordinary slot.
    cb = [queue commandBuffer];
    compute = [cb computeCommandEncoder];
    [compute setSamplerState:sampler atIndex:0];
    [compute endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && textureCount == 3 && textureRecords[1].op == RNMSamplerState);
    assert(textureRecords[1].args[1] == samplerHandle && textureRecords[1].args[1] != samplerWord);
    const int before = submits;
    for (unsigned n = 0; n < 3; n++) {
        id<MTLCommandBuffer> invalid = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [invalid renderCommandEncoderWithDescriptor:pass];
        if (!n)
            [e useResource:tex usage:MTLResourceUsageRead stages:MTLRenderStageTile];
        else if (n == 1)
            [e useResource:data usage:(MTLResourceUsage)8 stages:MTLRenderStageFragment];
        else
            [e useResource:(id)[NSObject new] usage:MTLResourceUsageRead];
        [e endEncoding];
        [invalid commit];
        [invalid waitUntilCompleted];
        assert(invalid.error && submits == before);
    }
    connected = false;
    assert(!data.gpuAddress && !resourceBits(tex.gpuResourceID) && !resourceBits(sampler.gpuResourceID));
    connected = true;
    puts("Session shader IDs, buffer addresses, sampler capability and indirect resource usage passed.");
}

static void partialReadbackTests(id<MTLDevice> d, id<MTLCommandQueue> q, MTLRenderPassDescriptor *pass) {
    partialID = nextID;
    id<MTLBuffer> data = [d newBufferWithLength:sizeof partialDevice options:MTLResourceStorageModeShared];
    uint8_t *map = data.contents;
    assert(map);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit fillBuffer:data range:NSMakeRange(16, 16) value:0x11];
    [blit fillBuffer:data range:NSMakeRange(24, 24) value:0x22];
    [blit copyFromBuffer:data sourceOffset:16 toBuffer:data destinationOffset:48 size:16];
    [blit fillBuffer:data range:NSMakeRange(65536, 4) value:0x33];
    [blit endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> finished) {
        assert(!finished.error && map[16] == 0x11 && map[24] == 0x22 && map[48] == 0x11 && map[65539] == 0x33);
    }];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && partialReads == 2 && partialBytes == 52);

    // Gaps in a padded image belong to the CPU, even when grouped into
    // one read. Simulate a CPU write to a gap after commit and before the
    // mock device replies. The next upload must still see that write.
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:4 height:256 mipmapped:YES];
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [d newTextureWithDescriptor:desc];
    assert(tex);
    partialReads = partialBytes = 0;
    partialGuard = map + 4096 + 17;
    cb = [q commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
               sourceSize:MTLSizeMake(4,256,1) toBuffer:data destinationOffset:4096
    destinationBytesPerRow:256 destinationBytesPerImage:65536];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && partialReads == 1 && partialBytes == 255 * 256 + 16);
    assert(map[4096] == 0x66 && map[4096 + 255 * 256 + 15] == 0x66 && map[4096 + 17] == 0x73);

    writes = 0;
    partialReads = partialBytes = 0;
    cb = [q commandBuffer];
    blit = [cb blitCommandEncoder];
    for (unsigned i = 0; i < 40; ++i)
        [blit fillBuffer:data range:NSMakeRange(i * 8192, 4) value:0x77];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && writes == 1 && lastOffset == 4096 + 17 && lastLength == 1);
    assert(partialDevice[4096 + 17] == 0x73 && partialReads <= 32 && partialBytes < sizeof partialDevice);
    for (unsigned i = 0; i < 40; ++i) assert(map[i * 8192] == 0x77);

    // Two distant padded rows must not fetch the intervening half MiB.
    partialReads = partialBytes = 0;
    cb = [q commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
               sourceSize:MTLSizeMake(4,2,1) toBuffer:data destinationOffset:0
    destinationBytesPerRow:524288 destinationBytesPerImage:1048576];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && partialReads == 2 && partialBytes == 32 && map[524288] == 0x66);

    // Visibility writes refer only to enabled result slots.
    partialReads = partialBytes = 0;
    pass.visibilityResultBuffer = data;
    cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
    [r setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:256];
    [r setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    [r endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    pass.visibilityResultBuffer = nil;
    assert(!cb.error && partialReads == 1 && partialBytes == 8 && map[263] == 0x45);

    // An unknown shader write overrides known ranges in either order.
    for (unsigned order = 0; order < 2; ++order) {
        partialReads = partialBytes = 0;
        cb = [q commandBuffer];
        for (unsigned i = 0; i < 2; ++i) {
            if (i == order) {
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                [e useResource:data usage:MTLResourceUsageWrite];
                [e endEncoding];
            } else {
                blit = [cb blitCommandEncoder];
                [blit fillBuffer:data range:NSMakeRange(16, 4) value:0x30];
                [blit endEncoding];
            }
        }
        [cb commit];
        [cb waitUntilCompleted];
        assert(!cb.error && partialReads == 1 && partialBytes == sizeof partialDevice && map[512] == 0x88);
    }

    partialReads = partialBytes = 0;
    id<MTLSharedEvent> event = [d newSharedEvent];
    cb = [q commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit fillBuffer:data range:NSMakeRange(0, 4) value:0x11];
    [blit endEncoding];
    [cb encodeSignalEvent:event value:1];
    [cb encodeWaitForEvent:event value:2];
    blit = [cb blitCommandEncoder];
    [blit fillBuffer:data range:NSMakeRange(64, 4) value:0x22];
    [blit endEncoding];
    [cb commit];
    assert([event waitUntilSignaledValue:1 timeoutMS:3000] && map[0] == 0x11 && partialBytes == 4);
    event.signaledValue = 2;
    [cb waitUntilCompleted];
    assert(!cb.error && map[64] == 0x22 && partialReads == 2 && partialBytes == 8);
    partialID = 0;
    puts("Bounded buffer readbacks: merged ranges, padded rows, dirty CPU gaps, visibility, full fallback and events passed.");
}

static id<MTLCommandBuffer> queueRingUpload(id<MTLCommandQueue> queue, id<MTLBuffer> data) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setBuffer:data offset:0 atIndex:1];
    [e endEncoding];
    [cb commit];
    return cb;
}

// Force an incoming GPU update to overlap two coalesced CPU transfers in
// time and address range, with all actual writes to disjoint bytes. The
// previous read must never erase the next frame's arguments. Conversely,
// its GPU result must survive in the gaps of the queued upload packets.
static void ringWriteTests(id<MTLDevice> d) {
    id<MTLCommandQueue> q = [d newCommandQueueWithMaxCommandBufferCount:4];
    for (unsigned full = 0; full < 2; ++full) @autoreleasepool {
        memset(partialDevice, 0, sizeof partialDevice);
        partialID = nextID;
        id<MTLBuffer> data = [d newBufferWithLength:sizeof partialDevice options:MTLResourceStorageModeShared];
        uint8_t *map = data.contents;
        assert(map);
        id<MTLCommandBuffer> first = [q commandBuffer];
        if (full) {
            id<MTLComputeCommandEncoder> e = [first computeCommandEncoder];
            [e useResource:data usage:MTLResourceUsageWrite];
            [e endEncoding];
        } else {
            id<MTLBlitCommandEncoder> e = [first blitCommandEncoder];
            [e fillBuffer:data range:NSMakeRange(512, 4) value:0x88];
            [e endEncoding];
        }
        ringEntered = dispatch_semaphore_create(0);
        ringResume = dispatch_semaphore_create(0);
        [first commit];
        assert(!dispatch_semaphore_wait(ringEntered, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)));
        map[500] = 0xa1;
        map[530] = 0xb1;
        id<MTLCommandBuffer> second = queueRingUpload(q, data);
        map[501] = 0xa2;
        map[531] = 0xb2;
        id<MTLCommandBuffer> third = queueRingUpload(q, data);
        map[502] = 0xa3; // has not yet been submitted
        map[532] = 0xb3;
        dispatch_semaphore_signal(ringResume);
        [third waitUntilCompleted];
        assert(!first.error && !second.error && !third.error);
        assert(map[500] == 0xa1 && map[501] == 0xa2 && map[502] == 0xa3 && map[512] == 0x88);
        assert(map[530] == 0xb1 && map[531] == 0xb2 && map[532] == 0xb3);
        assert(partialDevice[500] == 0xa1 && partialDevice[501] == 0xa2 && !partialDevice[502]);
        assert(partialDevice[512] == 0x88 && partialDevice[531] == 0xb2 && !partialDevice[532]);
        id<MTLCommandBuffer> last = queueRingUpload(q, data);
        [last waitUntilCompleted];
        assert(!last.error && !memcmp(map, partialDevice, sizeof partialDevice));
        partialID = 0;
        ringResume = nil;
        ringEntered = nil;
    }
    puts("In-flight readback preserves disjoint CPU edits and rebases two queued uploads.");
}

static void heapTests(id<MTLDevice> d, id<MTLCommandQueue> q, MTLRenderPassDescriptor *pass) {
    NSUInteger baseline = d.currentAllocatedSize;
    @autoreleasepool {
        MTLHeapDescriptor *desc = [MTLHeapDescriptor new];
        desc.size = 4096;
        desc.storageMode = MTLStorageModeShared;
        desc.hazardTrackingMode = MTLHazardTrackingModeTracked;
        id<MTLHeap> automatic = [d newHeapWithDescriptor:desc];
        assert(automatic && automatic.type == MTLHeapTypeAutomatic && automatic.size == desc.size);
        assert(automatic.currentAllocatedSize == 4096 && automatic.hazardTrackingMode == MTLHazardTrackingModeTracked);
        desc.type = MTLHeapTypePlacement;
        desc.storageMode = MTLStorageModePrivate;
        id<MTLHeap> placed = [d newHeapWithDescriptor:desc];
        assert(placed && placed.type == MTLHeapTypePlacement && placed.usedSize == 0);
        assert([placed maxAvailableSizeWithAlignment:256] == 4096 && ![placed maxAvailableSizeWithAlignment:3]);
        MTLSizeAndAlign buf = [d heapBufferSizeAndAlignWithLength:257 options:MTLResourceStorageModePrivate];
        assert(buf.size == 512 && buf.align == 256);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:8
                                                                                     height:8
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead;
        MTLSizeAndAlign tex = [d heapTextureSizeAndAlignWithDescriptor:td];
        assert(tex.size == 1024 && tex.align == 1024);
        id<MTLBuffer> data = [automatic newBufferWithLength:257 options:MTLResourceStorageModeShared];
        id<MTLBuffer> priv = [placed newBufferWithLength:257 options:MTLResourceStorageModePrivate offset:512];
        id<MTLTexture> image = [placed newTextureWithDescriptor:td offset:1024];
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> automaticImage = [automatic newTextureWithDescriptor:td];
        assert(data && priv && image && automaticImage);
        assert(data.heap == automatic && data.heapOffset == 0 && data.allocatedSize == 512 && data.length == 257);
        assert(data.hazardTrackingMode == automatic.hazardTrackingMode);
        assert(priv.heap == placed && priv.heapOffset == 512 && !priv.contents);
        assert(image.heap == placed && image.heapOffset == 1024 && image.allocatedSize == 1024);
        assert(automaticImage.heap == automatic && automaticImage.heapOffset == 0);
        assert(placed.usedSize == 1536 && automatic.usedSize == 1536 &&
               [automatic maxAvailableSizeWithAlignment:256] == 2048);
        assert(d.currentAllocatedSize == baseline + 8192);
        assert(![automatic newBufferWithLength:257 options:0 offset:0]);
        assert(![placed newBufferWithLength:257 options:MTLResourceStorageModePrivate]);
        assert(![placed newTextureWithDescriptor:td offset:1024]);
        assert(![placed newBufferWithLength:257 options:MTLResourceStorageModePrivate offset:512]);
        uint8_t *mapped = data.contents;
        assert(mapped && mapped[31] == 0x55);
        mapped[31] = 0xcc;
        id<MTLCommandBuffer> first = [q commandBuffer];
        id<MTLComputeCommandEncoder> compute = [first computeCommandEncoder];
        id<MTLHeap> heaps[] = {automatic, placed};
        [compute useHeaps:heaps count:2];
        [compute useResource:data usage:MTLResourceUsageWrite];
        [compute endEncoding];
        id<MTLCommandBuffer> second = [q commandBuffer];
        id<MTLRenderCommandEncoder> render = [second renderCommandEncoderWithDescriptor:pass];
        [render useHeap:placed];
        [render useHeaps:heaps count:2 stages:MTLRenderStageVertex];
        [render endEncoding];
        bufferHandle = heapRecords[1].buffer;
        assert(priv.gpuAddress == addressWord);
        [priv makeAliasable];
        [priv makeAliasable];
        assert(priv.isAliasable && !priv.gpuAddress && placed.usedSize == 1536);
        [first commit];
        [first waitUntilCompleted];
        assert(!first.error && mapped[31] == 0xcc && mapped[40] == 0xaa);
        assert(textureCount == 5 && textureRecords[1].op == RNMUseHeap && textureRecords[2].op == RNMUseHeap);
        assert(textureRecords[1].args[0] == heapRecords[0].handle && !textureRecords[1].args[1]);
        assert(placed.usedSize == 1536); // second still references the block
        [second commit];
        [second waitUntilCompleted];
        assert(!second.error && textureCount == 5 && textureRecords[1].op == RNMUseHeap);
        assert(textureRecords[1].args[1] == 3 && textureRecords[2].args[1] == 1 && textureRecords[3].args[1] == 1);
        assert(placed.usedSize == 1024);
        id<MTLBuffer> replacement = [placed newBufferWithLength:257 options:MTLResourceStorageModePrivate offset:512];
        assert(replacement && replacement.heap == placed && replacement.heapOffset == 512);
        // An abandoned encoder also releases its reservation.
        @autoreleasepool {
            id<MTLCommandBuffer> unused = [q commandBuffer];
            id<MTLComputeCommandEncoder> e = [unused computeCommandEncoder];
            [e setBuffer:replacement offset:0 atIndex:0];
            [e endEncoding];
            [replacement makeAliasable];
            assert(placed.usedSize == 1536);
        }
        assert(placed.usedSize == 1024);
        [image makeAliasable];
        [data makeAliasable];
        [automaticImage makeAliasable];
        assert(!data.contents && !automatic.usedSize && !placed.usedSize);
        assert([placed maxAvailableSizeWithAlignment:0] == 4096);
    }
    assert(heapReleases == 2 && d.currentAllocatedSize == baseline);
    puts("Heap sizing, placement, indirect use, shared bytes, alias retirement and lifetime passed.");
}

// A frame graph marks the image aliasable, then builds per-mip views.
// An explicit binding pins the object, not the contents of an explicitly
// aliasable private image. Placement retains the original exclusion.
static void aliasViewTests(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    for (unsigned type = 0; type <= 1; ++type) {
        __weak id<MTLHeap> weakHeap;
        __weak id<MTLTexture> weakImage, weakLeaf;
        @autoreleasepool {
            MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
            hd.size = 8192;
            hd.type = (MTLHeapType)type;
            hd.storageMode = MTLStorageModePrivate;
            id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
            assert(heap);
            weakHeap = heap;
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                        width:16 height:16 mipmapped:YES];
            d.textureType = MTLTextureType2DArray;
            d.storageMode = MTLStorageModePrivate;
            d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> (^allocate)(NSUInteger) = ^id<MTLTexture>(NSUInteger offset) {
                return type ? [heap newTextureWithDescriptor:d offset:offset] : [heap newTextureWithDescriptor:d];
            };
            id<MTLTexture> image = allocate(0);
            weakImage = image;
            assert(image && heap.usedSize == 4096);
            const uint64_t original = heapRecords[type].texture;
            const unsigned previousReturns = aliasReturns;
            [image makeAliasable];
            [image makeAliasable];
            assert(image.isAliasable && !heap.usedSize && [heap maxAvailableSizeWithAlignment:256] == 8192);
            NSMutableArray<id<MTLTexture>> *views = [NSMutableArray array];
            for (NSUInteger level = 0; level < 5; ++level) {
                id<MTLTexture> view = [image newTextureViewWithPixelFormat:d.pixelFormat textureType:d.textureType
                                                                   levels:NSMakeRange(level, 1) slices:NSMakeRange(0, 1)];
                assert(view && view.isAliasable && view.width == (16 >> level) && view.parentTexture == image);
                [views addObject:view];
            }
            textureHandle = nextID;
            id<MTLTexture> leaf = [views[4] newTextureViewWithPixelFormat:d.pixelFormat];
            weakLeaf = leaf;
            assert(leaf && resourceBits(leaf.gpuResourceID) == textureWord);
            id<MTLTexture> other = allocate(4096);
            assert(other && heapRecords[type].texture == original && heap.usedSize == 4096);
            id<MTLSharedEvent> gate = [device newSharedEvent];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            [cb encodeWaitForEvent:gate value:1];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            if (type == MTLHeapTypeAutomatic) {
                [e useHeap:heap];
                assert(heap.usedSize == 4096);
            }
            [e setTexture:leaf atIndex:0];
            [e endEncoding];
            assert(!cb.error && heap.usedSize == 8192);
            if (type == MTLHeapTypePlacement) assert(!allocate(0));
            [cb commit];
            [cb waitUntilScheduled];
            // Leave the first pass waiting behind a real event. Discarding
            // another recording must not release its texture or its views.
            @autoreleasepool {
                id<MTLCommandBuffer> abandoned = [queue commandBuffer];
                id<MTLComputeCommandEncoder> recording = [abandoned computeCommandEncoder];
                [recording setTexture:leaf atIndex:0];
                [recording endEncoding];
            }
            assert(aliasReturns == previousReturns && heapRecords[type].texture == original && heap.usedSize == 8192);
            if (type == MTLHeapTypePlacement) {
                assert(!allocate(0));
                gate.signaledValue = 1;
                [cb waitUntilCompleted];
                assert(!cb.error && heap.usedSize == 4096);
            }
            id<MTLCommandBuffer> next = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [next computeCommandEncoder];
            if (type == MTLHeapTypeAutomatic) {
                [encoder useHeap:heap];
                // The old handle is retained by both this recording and
                // the committed command. Neither may lose its descriptor.
                [encoder setTexture:leaf atIndex:0];
                assert(heap.usedSize == 8192);
                refuseAlias = true;
                assert(!allocate(0) && aliasReturns == previousReturns && heapRecords[type].texture == original);
                refuseAlias = false;
            }
            id<MTLTexture> fresh = allocate(0);
            assert(fresh && heapRecords[type].texture != original && heap.usedSize == 8192);
            if (type == MTLHeapTypeAutomatic) {
                assert(aliasReturns == 1 && aliasTexture == original && !aliasReleases);
                assert(resourceBits(leaf.gpuResourceID) == textureWord && gate.signaledValue == 0);
                assert(cb.status < MTLCommandBufferStatusCompleted);
                gate.signaledValue = 1;
                [cb waitUntilCompleted];
                assert(!cb.error && aliasTexture == original && heap.usedSize == 8192);
                id<MTLTexture> later = [leaf newTextureViewWithPixelFormat:d.pixelFormat];
                assert(later && later.parentTexture == leaf && later.isAliasable);
                uint8_t bytes[8] = {0};
                BOOL cpuBlocked = NO;
                @try {
                    [later getBytes:bytes bytesPerRow:8 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
                } @catch (NSException *exception) {
                    cpuBlocked = [exception.name isEqualToString:NSInvalidArgumentException];
                }
                assert(cpuBlocked);
                [encoder setTexture:later atIndex:0];
                [encoder endEncoding];
                [next commit];
                [next waitUntilCompleted];
                assert(!next.error && aliasTexture == original && heap.usedSize == 8192);
            } else {
                assert(!resourceBits(leaf.gpuResourceID) && ![image newTextureViewWithPixelFormat:d.pixelFormat]);
                assert(![leaf newTextureViewWithPixelFormat:d.pixelFormat]);
                [encoder setTexture:views[1] atIndex:0];
                [encoder endEncoding];
                assert(next.error);
            }
            assert(other.width == 16 && fresh.width == 16);
        }
        assert(!weakHeap && !weakImage && !weakLeaf);
        assert(aliasReturns == 1 && aliasReleases == 1 && !aliasTexture);
    }
    puts("Private heap alias, explicit pins, indirect lifetime, CPU refusal and placement retirement passed.");
}

static unsigned releasesOf(uint64_t handle) {
    [handleLock lock];
    unsigned count = (unsigned)[releaseCounts countForObject:@(handle)];
    [handleLock unlock];
    return count;
}
// Two outstanding commands declare a family whose IDs are exported, one of
// them more members later. Dropping the client's objects releases nothing
// until both have gone.
static void heapFamilyTests(id<MTLDevice> d, id<MTLCommandQueue> q) {
    releaseCounts = [NSCountedSet new];
    __weak id<MTLHeap> lifetime;
    __weak id<MTLTexture> base;
    uint64_t handles[4];
    @autoreleasepool {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 8192;
        hd.type = MTLHeapTypeAutomatic;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [d newHeapWithDescriptor:hd];
        lifetime = heap;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                   width:16 height:16 mipmapped:YES];
        td.textureType = MTLTextureType2DArray;
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead;
        __attribute__((objc_precise_lifetime)) id<MTLCommandBuffer> first, second;
        void (^declare)(id<MTLCommandBuffer>) = ^(id<MTLCommandBuffer> cb) {
            id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
            [encoder useHeap:heap];
            [encoder endEncoding];
        };
        uint64_t (^publish)(id<MTLTexture>) = ^(id<MTLTexture> texture) {
            textureHandle = nextID - 1;
            assert(resourceBits(texture.gpuResourceID) == textureWord);
            return textureHandle;
        };
        @autoreleasepool {
            id<MTLTexture> image = [heap newTextureWithDescriptor:td];
            base = image;
            handles[0] = publish(image);
            id<MTLTexture> child = [image newTextureViewWithPixelFormat:td.pixelFormat];
            handles[1] = publish(child);
            first = [q commandBuffer];
            second = [q commandBuffer];
            declare(first);
            declare(second);
            id<MTLTexture> nested = [child newTextureViewWithPixelFormat:td.pixelFormat];
            handles[2] = publish(nested);
            declare(second);
            id<MTLTexture> added = [heap newTextureWithDescriptor:td];
            handles[3] = publish(added);
            declare(second);
        }
        assert(!base && !first.error && !second.error);
        for (unsigned i = 0; i < 4; ++i) assert(!releasesOf(handles[i]));
        second = nil;
        for (unsigned i = 0; i < 4; ++i) assert(!releasesOf(handles[i]));
        first = nil;
        for (unsigned i = 0; i < 4; ++i) assert(releasesOf(handles[i]) == 1);
    }
    assert(!lifetime);
    releaseCounts = nil;
    puts("Private heap members with exported IDs live for the declarations that precede their release.");
}

// In a placement heap, an exported member keeps its bytes while work that
// declared the heap runs: one made aliasable, and one released.
static void heldBytesTests(id<MTLDevice> d, id<MTLCommandQueue> q) {
    manyHeap = true;
    manySpan = 16 * 4096;
    @autoreleasepool {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 16 * 4096;
        hd.type = MTLHeapTypePlacement;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [d newHeapWithDescriptor:hd];
        id<MTLBuffer> member[2];
        id<MTLSharedEvent> gate = [d newSharedEvent];
        __attribute__((objc_precise_lifetime)) id<MTLCommandBuffer> cb = [q commandBuffer];
        @autoreleasepool {
            for (unsigned i = 0; i < 2; ++i) {
                bufferHandle = nextID;
                member[i] = [heap newBufferWithLength:4096 options:MTLResourceStorageModePrivate offset:i * 4096];
                assert(member[i] && member[i].gpuAddress == addressWord);
            }
            [cb encodeWaitForEvent:gate value:1];
            id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
            [encoder useHeap:heap];
            [encoder endEncoding];
            [cb commit];
            [member[0] makeAliasable];
            member[1] = nil;
        }
        assert(heap.usedSize == 8192);
        gate.signaledValue = 1;
        [cb waitUntilCompleted];
        assert(!cb.error && !heap.usedSize);
    }
    manyHeap = false;
    manySpan = 0;
    puts("Exported members of a placement heap keep their bytes while declared work runs.");
}

// An exported member of a declared heap, released at every point of a command
// buffer's life: its handle is released once, and never early.
static void memberLifetimeTests(id<MTLDevice> d) {
    releaseCounts = [NSCountedSet new];
    manyHeap = true;
    __weak id<MTLHeap> lifetime;
    @autoreleasepool {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 64 * 4096;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [d newHeapWithDescriptor:hd];
        lifetime = heap;
        id<MTLCommandQueue> one = [d newCommandQueue], two = [d newCommandQueue];
        id<MTLBuffer> (^member)(BOOL) = ^id<MTLBuffer>(BOOL exported) {
            bufferHandle = nextID;
            id<MTLBuffer> buffer = [heap newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
            assert(buffer && (!exported || buffer.gpuAddress == addressWord));
            return buffer;
        };
        id<MTLCommandBuffer> (^declared)(id<MTLCommandQueue>, id<MTLSharedEvent>) =
            ^id<MTLCommandBuffer>(id<MTLCommandQueue> queue, id<MTLSharedEvent> gate) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            if (gate) [cb encodeWaitForEvent:gate value:1];
            id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
            [encoder useHeap:heap];
            [encoder endEncoding];
            return cb;
        };
        void (^finish)(id<MTLCommandBuffer>) = ^(id<MTLCommandBuffer> cb) {
            [cb waitUntilCompleted];
            assert(!cb.error);
        };
        // Released between the declaration and the commit. A declaration made
        // afterwards, still outstanding, does not extend it.
        id<MTLBuffer> buffer;
        uint64_t handle;
        id<MTLCommandBuffer> cb, later;
        id<MTLSharedEvent> gate = [d newSharedEvent], other = [d newSharedEvent];
        @autoreleasepool {
            buffer = member(YES);
            handle = bufferHandle;
            cb = declared(one, nil);
            buffer = nil;
        }
        later = declared(two, other);
        [later commit];
        assert(!releasesOf(handle));
        [cb commit];
        finish(cb);
        assert(releasesOf(handle) == 1);
        other.signaledValue = 1;
        finish(later);
        // Parked on an event, released after the commit; exported after the
        // declaration but before the commit.
        @autoreleasepool {
            buffer = member(NO);
            handle = bufferHandle;
            cb = declared(one, gate);
            assert(buffer.gpuAddress == addressWord);
            [cb commit];
            buffer = nil;
        }
        assert(!releasesOf(handle));
        gate.signaledValue = 1;
        finish(cb);
        assert(releasesOf(handle) == 1);
        // Committed before the member was exported: nothing to wait for.
        gate = [d newSharedEvent];
        cb = declared(one, gate);
        [cb commit];
        @autoreleasepool {
            buffer = member(YES);
            handle = bufferHandle;
            buffer = nil;
        }
        assert(releasesOf(handle) == 1);
        gate.signaledValue = 1;
        finish(cb);
        // Never exported: only a binding holds it.
        @autoreleasepool {
            cb = declared(one, nil);
            buffer = member(NO);
            handle = bufferHandle;
            buffer = nil;
        }
        assert(releasesOf(handle) == 1);
        // It is not left open: its epoch would hold what follows.
        [cb commit];
        finish(cb);
        // Dropped without a commit.
        @autoreleasepool {
            buffer = member(YES);
            handle = bufferHandle;
            __attribute__((objc_precise_lifetime)) id<MTLCommandBuffer> dropped = declared(one, nil);
            buffer = nil;
            assert(!releasesOf(handle));
        }
        assert(releasesOf(handle) == 1);
        // Released by another thread while two queues have work outstanding,
        // in both orders of completion.
        for (unsigned order = 0; order < 2; ++order) @autoreleasepool {
            id<MTLSharedEvent> gates[2] = {[d newSharedEvent], [d newSharedEvent]};
            __block id<MTLBuffer> owned;
            @autoreleasepool {
                owned = member(YES);
            }
            handle = bufferHandle;
            id<MTLCommandBuffer> work[2] = {declared(one, gates[0]), declared(two, gates[1])};
            [work[0] commit];
            [work[1] commit];
            dispatch_sync(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                @autoreleasepool {
                    owned = nil;
                }
            });
            assert(!releasesOf(handle));
            gates[order].signaledValue = 1;
            finish(work[order]);
            assert(!releasesOf(handle));
            gates[!order].signaledValue = 1;
            finish(work[!order]);
            assert(releasesOf(handle) == 1);
        }
        for (NSNumber *released in releaseCounts) assert([releaseCounts countForObject:released] == 1);
    }
    assert(!lifetime);
    manyHeap = false;
    releaseCounts = nil;
    puts("Exported heap members are released once, after every declaration that preceded their release.");
}

// A texture made aliasable can still be bound, and reached through its ID by
// work that declares the heap afterwards: its release waits for that work, and
// nothing placed over it takes it away meanwhile.
static void aliasedTextureTests(id<MTLDevice> d, id<MTLCommandQueue> q) {
    releaseCounts = [NSCountedSet new];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:8 height:8 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead;
    // Exported before or after it became aliasable; let go by the application
    // or by a placement over it.
    for (unsigned way = 0; way < 4; ++way) @autoreleasepool {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 4096;
        hd.type = MTLHeapTypePlacement;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [d newHeapWithDescriptor:hd];
        __attribute__((objc_precise_lifetime)) id<MTLCommandBuffer> cb = [q commandBuffer];
        uint64_t handle;
        @autoreleasepool {
            id<MTLTexture> texture = [heap newTextureWithDescriptor:td offset:1024];
            assert(texture);
            handle = textureHandle = nextID - 1;
            if (way & 1) assert(resourceBits(texture.gpuResourceID) == textureWord);
            [texture makeAliasable];
            assert(resourceBits(texture.gpuResourceID) == textureWord);
            id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
            [encoder useHeap:heap];
            [encoder endEncoding];
            if (way & 2) assert(![heap newTextureWithDescriptor:td offset:1024]);
        }
        assert(!releasesOf(handle));
        [cb commit];
        [cb waitUntilCompleted];
        assert(!cb.error && releasesOf(handle) == 1);
    }
    releaseCounts = nil;
    puts("Aliasable textures with exported IDs live for the work that declares their heap.");
}

// A command completes while the renderer takes back the reservations that an
// allocation needs: none of them goes away under that allocation.
static void reservationReturnTests(id<MTLDevice> d, id<MTLCommandQueue> q) {
    manyHeap = true;
    manySpan = 8192;
    manyAliases = manyAliasesOfNothing = 0;
    @autoreleasepool {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 8192;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [d newHeapWithDescriptor:hd];
        manySpan = 0; // full from here on
        id<MTLBuffer> member[2];
        for (unsigned i = 0; i < 2; ++i)
            member[i] = [heap newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
        id<MTLSharedEvent> gate = [d newSharedEvent];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        [cb encodeWaitForEvent:gate value:1];
        id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
        for (unsigned i = 0; i < 2; ++i) [encoder useResource:member[i] usage:MTLResourceUsageRead];
        [encoder endEncoding];
        [cb commit];
        for (unsigned i = 0; i < 2; ++i) [member[i] makeAliasable];
        aliasHook = ^{
            gate.signaledValue = 1;
            [cb waitUntilCompleted];
        };
        assert(![heap newBufferWithLength:8192 options:MTLResourceStorageModePrivate]); // the double has no room
        assert(manyAliases == 2 && !manyAliasesOfNothing && cb.status == MTLCommandBufferStatusCompleted);
    }
    manyHeap = false;
    puts("Reservations being returned stay while a command completes.");
}

// A full automatic heap places in a further block: its size stays, its memory
// and statistics count the block, and aliasing works inside it.
static void heapExtensionTests(id<MTLDevice> device) {
    const NSUInteger baseline = device.currentAllocatedSize;
    const unsigned returns = aliasReturns, releases = aliasReleases;
    allowFurther = true;
    @autoreleasepool {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 8192;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                    width:16 height:16 mipmapped:YES];
        d.textureType = MTLTextureType2DArray;
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> first = [heap newTextureWithDescriptor:d], second = [heap newTextureWithDescriptor:d];
        assert(first && second && heap.usedSize == 8192 && [heap maxAvailableSizeWithAlignment:256] == 4096);
        id<MTLTexture> further = [heap newTextureWithDescriptor:d];
        assert(further && further.heap == heap && heap.size == 8192 && heap.usedSize == 8192);
        assert(heap.currentAllocatedSize == 8192 + 65536 &&
               device.currentAllocatedSize == baseline + 8192 + 65536);
        const uint64_t lent = heapRecords[0].further;
        [further makeAliasable];
        assert(heap.usedSize == 8192 && [heap maxAvailableSizeWithAlignment:256] == 65536);
        // No hole in the heap's own bytes: the reservation in the further
        // block returns before the renderer is asked again.
        id<MTLTexture> fresh = [heap newTextureWithDescriptor:d];
        assert(fresh && aliasReturns == returns + 1 && aliasTexture == lent);
        assert(heap.currentAllocatedSize == 8192 + 65536);
    }
    assert(aliasReleases == releases + 1 && !aliasTexture && device.currentAllocatedSize == baseline);
    allowFurther = false;
    puts("Heap further blocks, statistics and aliasing inside them passed.");
}

// The last reference to an aliasable texture goes on another thread. Its bytes
// are free for the application since makeAliasable: an allocation meanwhile finds
// them, and neither fails nor takes a further block.
static void leavingAliasTests(id<MTLDevice> device) {
    for (unsigned further = 0; further < 2; ++further) @autoreleasepool {
        allowFurther = further;
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 8192;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                    width:16 height:16 mipmapped:YES];
        d.textureType = MTLTextureType2DArray;
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageShaderRead;
        __block id<MTLTexture> leaving;
        id<MTLTexture> second;
        @autoreleasepool {
            leaving = [heap newTextureWithDescriptor:d];
            second = [heap newTextureWithDescriptor:d];
            assert(leaving && second && heap.usedSize == 8192);
            [leaving makeAliasable];
        }
        const uint64_t old = heapRecords[0].texture;
        assert(old);
        slowReleaseBegan = dispatch_semaphore_create(0);
        slowRelease = old;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ leaving = nil; });
        dispatch_semaphore_wait(slowReleaseBegan, DISPATCH_TIME_FOREVER);
        id<MTLTexture> fresh = [heap newTextureWithDescriptor:d];
        assert(fresh && heapRecords[0].texture && heapRecords[0].texture != old && !heapRecords[0].further);
        assert(heap.usedSize == 8192);
    }
    allowFurther = false;
    puts("An allocation waits for the release of an aliasable texture that is on its way.");
}

static void barrierTests(id<MTLDevice> device, id<MTLCommandQueue> queue,
                         id<MTLComputePipelineState> kernel, MTLRenderPassDescriptor *pass) {
    assert(device.maxThreadgroupMemoryLength == 32768 && kernel.staticThreadgroupMemoryLength == 128);
    uint64_t ids[] = {nextID, nextID + 1};
    id<MTLBuffer> buffer = [device newBufferWithLength:256 options:MTLResourceStorageModePrivate];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:64 height:64 mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> texture = [device newTextureWithDescriptor:d];
    id<MTLResource> resources[] = {buffer, texture};
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> compute = [cb computeCommandEncoder];
    [compute setThreadgroupMemoryLength:1024 atIndex:30];
    [compute memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
    [compute memoryBarrierWithResources:resources count:2];
    [compute endEncoding];
    id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
    MTLViewport v[] = {{0.125, 0, 32, 32, 0, 1}, {32, 5, 23, 24, 0.1, 0.999999999}};
    MTLScissorRect r[] = {{0, 0, 32, 32}, {32, 5, 23, 24}};
    [render setViewports:v count:2];
    [render setScissorRects:r count:2];
    [render memoryBarrierWithScope:MTLBarrierScopeRenderTargets
                       afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment];
    [render memoryBarrierWithResources:resources count:2
                           afterStages:MTLRenderStageVertex beforeStages:MTLRenderStageFragment];
    [render textureBarrier];
    [render endEncoding];
    captureBarrier = true;
    [cb commit];
    [cb waitUntilCompleted];
    captureBarrier = false;
    assert(!cb.error && textureCount == 12);
    const RNMCommand *c = textureRecords;
    assert(c[1].op == RNMThreadgroupMemory && c[1].args[0] == 1024 && c[1].args[1] == 30);
    assert(c[2].op == RNMBarrierScope && c[2].args[0] == 3 && !c[2].args[1] && !c[2].args[2]);
    assert(c[3].op == RNMBarrierResources && !c[3].args[0] && c[3].args[1] == 2);
    assert(c[6].op == RNMViewports && c[6].args[0] == 16 && c[6].args[1] == 2);
    assert(c[7].op == RNMScissors && c[7].args[0] == 112 && c[7].args[1] == 2);
    assert(c[8].op == RNMBarrierScope && c[8].args[0] == 4 && c[8].args[1] == 2 && c[8].args[2] == 2);
    assert(c[9].op == RNMBarrierResources && c[9].args[0] == 176 && c[9].args[1] == 2);
    assert(c[9].args[2] == 1 && c[9].args[3] == 2 && c[10].op == RNMTextureBarrier);
    assert(!memcmp(barrierPayload, ids, sizeof ids) && !memcmp(barrierPayload + 176, ids, sizeof ids));
    assert(!memcmp(barrierPayload + 16, v, sizeof v) && !memcmp(barrierPayload + 112, r, sizeof r));

    int before = submits;
    for (unsigned n = 0; n < 7; ++n) {
        id<MTLCommandBuffer> bad = [queue commandBuffer];
        if (n < 3) {
            id<MTLComputeCommandEncoder> e = [bad computeCommandEncoder];
            if (n == 0) [e setThreadgroupMemoryLength:16 atIndex:31];
            if (n == 1) [e setThreadgroupMemoryLength:32784 atIndex:0];
            if (n == 2) [e memoryBarrierWithScope:MTLBarrierScopeRenderTargets];
            [e endEncoding];
        } else {
            id<MTLRenderCommandEncoder> e = [bad renderCommandEncoderWithDescriptor:pass];
            if (n == 3) [e setViewports:v count:17];
            if (n == 4) [e setScissorRects:r count:0];
            if (n == 5) [e memoryBarrierWithScope:MTLBarrierScopeTextures afterStages:MTLRenderStageTile
                                     beforeStages:MTLRenderStageVertex];
            if (n == 6) [e memoryBarrierWithResources:resources count:NSUIntegerMax
                                          afterStages:MTLRenderStageVertex beforeStages:MTLRenderStageFragment];
            [e endEncoding];
        }
        [bad commit];
        [bad waitUntilCompleted];
        assert(bad.error && submits == before);
    }
    puts("Threadgroup limits, scope and resource barriers and full viewport/scissor arrays passed.");
}

static void expectShaderReads(id<MTLCommandBuffer> cb, int expected) {
    int before = reads;
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && reads == before + expected);
}

static void indirectReadTests(id<MTLDevice> d, id<MTLCommandQueue> q, MTLRenderPassDescriptor *pass,
                              id<MTLComputePipelineState> cps, id<MTLRenderPipelineState> rps,
                              id<MTLBuffer> data) {
    MTLSize one = MTLSizeMake(1,1,1);
    // The test pipelines advertise possible unbound stores. A read
    // declaration is useful only before the first such dispatch.
    for (unsigned mode = 0; mode < 7; ++mode) @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:cps];
        [e setBuffer:data offset:0 atIndex:mode == 3 ? 1 : 2];
        if (mode == 1) [e dispatchThreads:one threadsPerThreadgroup:one];
        [e useResource:data usage:MTLResourceUsageRead];
        [e dispatchThreads:one threadsPerThreadgroup:one];
        if (mode == 2) [e useResource:data usage:MTLResourceUsageWrite];
        [e endEncoding];
        if (mode == 4) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit synchronizeResource:data];
            [blit endEncoding];
        }
        if (mode >= 5) {
            id<MTLComputeCommandEncoder> another = [cb computeCommandEncoder];
            [another setComputePipelineState:cps];
            [another setBuffer:data offset:0 atIndex:2];
            if (mode == 6) [another useResource:data usage:MTLResourceUsageRead];
            [another dispatchThreads:one threadsPerThreadgroup:one];
            [another endEncoding];
        }
        expectShaderReads(cb, mode == 0 || mode == 6 ? 0 : 1);
    }

    // A handle first exposed after a read declaration may have acquired
    // other uses. Do not treat the earlier declaration as a blanket opt-out.
    @autoreleasepool {
        bufferHandle = nextID;
        id<MTLBuffer> late = [d newBufferWithLength:256 options:0];
        assert(late.contents);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:cps];
        [e useResource:late usage:MTLResourceUsageRead];
        assert(late.gpuAddress == addressWord);
        [e dispatchThreads:one threadsPerThreadgroup:one];
        [e endEncoding];
        expectShaderReads(cb, 1);
    }
    // A signal seals an independent output segment. Neither proof nor
    // uncertainty is allowed to cross the boundary, in either order.
    for (unsigned order = 0; order < 2; ++order) @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        for (unsigned step = 0; step < 2; ++step) {
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps];
            [e setBuffer:data offset:0 atIndex:2];
            if (step == order) [e useResource:data usage:MTLResourceUsageRead];
            [e dispatchThreads:one threadsPerThreadgroup:one];
            [e endEncoding];
            if (!step) [cb encodeSignalEvent:[d newSharedEvent] value:1];
        }
        expectShaderReads(cb, 1);
    }

    // Two independent parallel children. One incomplete, late or missing
    // declaration must keep the fallback for the whole segment.
    for (unsigned mode = 0; mode < 5; ++mode) @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLParallelRenderCommandEncoder> parent = [cb parallelRenderCommandEncoderWithDescriptor:pass];
        for (unsigned step = 0; step < 2; ++step) {
            id<MTLRenderCommandEncoder> r = [parent renderCommandEncoder];
            [r setRenderPipelineState:rps];
            [r setFragmentBuffer:data offset:0 atIndex:3];
            if (step && mode == 2) [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            if (step && mode >= 3) {
                [r useResource:data usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
                if (mode == 4) [r useResource:data usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            } else if (!step || mode != 1) {
                [r useResource:data usage:MTLResourceUsageRead];
            }
            [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [r endEncoding];
        }
        [parent endEncoding];
        expectShaderReads(cb, mode == 0 || mode == 4 ? 0 : 1);
    }

    @autoreleasepool {
        MTLHeapDescriptor *desc = [MTLHeapDescriptor new];
        desc.size = 4096;
        desc.storageMode = MTLStorageModeShared;
        id<MTLHeap> heap = [d newHeapWithDescriptor:desc];
        assert(heap);
        bufferHandle = nextID;
        id<MTLBuffer> member = [heap newBufferWithLength:257 options:MTLResourceStorageModeShared];
        assert(member && member.gpuAddress == addressWord && member.contents);
        ((uint8_t *)member.contents)[31] = 0xcc;
        for (unsigned mode = 0; mode < 3; ++mode) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps];
            if (mode == 2) [e dispatchThreads:one threadsPerThreadgroup:one];
            [e useHeap:heap];
            if (mode == 1) [e useResource:member usage:MTLResourceUsageWrite];
            [e dispatchThreads:one threadsPerThreadgroup:one];
            [e endEncoding];
            expectShaderReads(cb, mode ? 1 : 0);
        }
    }
    puts("Scoped indirect reads: declaration order, stage coverage, events, parallel children, direct writes and heaps passed.");
}

static void parallelCaptureTests(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    enum { buffers = 4, length = 1 << 20 };
    id<MTLBuffer> data[buffers];
    uint8_t *map[buffers];
    for (unsigned i = 0; i < buffers; ++i) {
        data[i] = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
        map[i] = data[i].contents;
        assert(map[i]);
        map[i][length - 1] = i + 1;
    }
    dispatch_semaphore_t maySubmit = dispatch_semaphore_create(0);
    id<MTLCommandBuffer> first = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [first computeCommandEncoder];
    for (unsigned i = 0; i < buffers; ++i) {
        [encoder setBuffer:data[i] offset:0 atIndex:i];
        [encoder useResource:data[i] usage:MTLResourceUsageRead];
    }
    [encoder endEncoding];
    [first addScheduledHandler:^(id<MTLCommandBuffer> command) {
        assert(!dispatch_semaphore_wait(maySubmit, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)));
    }];
    uint64_t before = transferred;
    [first commit];
    for (unsigned i = 0; i < buffers; ++i) map[i][0] = 4;
    dispatch_semaphore_signal(maySubmit);
    [first waitUntilCompleted];
    assert(!first.error && transferred - before == buffers);

    id<MTLCommandBuffer> second = [queue commandBuffer];
    encoder = [second computeCommandEncoder];
    for (unsigned i = 0; i < buffers; ++i) [encoder setBuffer:data[i] offset:0 atIndex:i];
    [encoder endEncoding];
    before = transferred;
    [second commit];
    [second waitUntilCompleted];
    assert(!second.error && transferred - before == buffers);
    puts("Parallel mapped-buffer capture freezes CPU bytes at commit and deduplicates bindings.");
}

static void mappedUploadTests(id<MTLDevice> device, id<MTLCommandQueue> queue,
                              id<MTLComputePipelineState> pipeline) {
    @autoreleasepool {
        MTLHeapDescriptor *desc = [MTLHeapDescriptor new];
        desc.size = 4096;
        desc.storageMode = MTLStorageModeShared;
        id<MTLHeap> heap = [device newHeapWithDescriptor:desc];
        id<MTLBuffer> member = [heap newBufferWithLength:sizeof heapBytes options:MTLResourceStorageModeShared];
        assert(heap && member && member.length == sizeof heapBytes);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
        [encoder useHeap:heap];
        [encoder endEncoding];
        // The first CPU mapping comes after the heap was declared and the encoder ended.
        uint8_t *map = member.contents;
        assert(map);
        uint8_t expected[sizeof heapBytes];
        memset(expected, 0x55, sizeof expected);
        expected[31] = map[31] = 0xcc;
        expected[sizeof expected - 1] = map[sizeof expected - 1] = 0x91;
        expectedHeapUpload = expected;
        [cb commit];
        [cb waitUntilCompleted];
        assert(!cb.error && !memcmp(heapBytes, expected, sizeof expected));
        expectedHeapUpload = NULL;
    }

    enum { SharedMapping, ExternalMapping, ManagedMapping };
    uint8_t *expected = calloc(1, sizeof partialDevice);
    assert(expected);
    for (unsigned mode = SharedMapping; mode <= ManagedMapping; ++mode) @autoreleasepool {
        memset(partialDevice, 0, sizeof partialDevice);
        memset(expected, 0, sizeof partialDevice);
        uint8_t *map = NULL;
        if (mode == ExternalMapping) {
            assert(!posix_memalign((void **)&map, (size_t)getpagesize(), sizeof partialDevice));
            memset(map, 0, sizeof partialDevice);
            expected[127] = map[127] = 0x46;
        }
        partialID = nextID;
        const MTLResourceOptions options =
            mode == ManagedMapping ? MTLResourceStorageModeManaged : MTLResourceStorageModeShared;
        id<MTLBuffer> arguments = mode == ExternalMapping
            ? [device newBufferWithBytesNoCopy:map length:sizeof partialDevice
                                      options:options
                                  deallocator:^(void *bytes, NSUInteger length) { free(bytes); }]
            : [device newBufferWithLength:sizeof partialDevice options:options];
        assert(arguments);
        id<MTLSharedEvent> gate = [device newSharedEvent];
        id<MTLSharedEvent> finished = [device newSharedEvent];
        const NSUInteger argumentOffset = 8192;
        for (unsigned round = 0; round < 2; ++round) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            if (round) [cb encodeWaitForEvent:gate value:1];
            id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            [encoder dispatchThreadgroupsWithIndirectBuffer:arguments indirectBufferOffset:argumentOffset
                                      threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [encoder endEncoding];
            if (round) [cb encodeSignalEvent:finished value:1];

            if (!map) map = arguments.contents;
            assert(map);
            // Keep the pointer across submissions. Managed edits start with one range,
            // then report three distant ranges for the next submission.
            const uint32_t groups[3] = {round + 2, 1, 1};
            memcpy(map + argumentOffset, groups, sizeof groups);
            memcpy(expected + argumentOffset, groups, sizeof groups);
            if (mode == ManagedMapping)
                [arguments didModifyRange:NSMakeRange(argumentOffset, sizeof groups)];
            if (round || mode != ManagedMapping) {
                const NSUInteger tail = sizeof partialDevice - 1;
                expected[17] = map[17] = 0x31 + round;
                expected[tail] = map[tail] = 0x71 + round;
                if (mode == ManagedMapping) {
                    [arguments didModifyRange:NSMakeRange(17, 1)];
                    [arguments didModifyRange:NSMakeRange(tail, 1)];
                }
            }

            expectedIndirectUpload = expected;
            [cb commit];
            if (round) {
                [cb waitUntilScheduled];
                assert(![finished waitUntilSignaledValue:1 timeoutMS:10]);
                gate.signaledValue = 1;
                assert([finished waitUntilSignaledValue:1 timeoutMS:3000]);
            }
            [cb waitUntilCompleted];
            assert(!cb.error && !memcmp(partialDevice, expected, sizeof partialDevice));
            expectedIndirectUpload = NULL;
        }
        partialID = 0;
    }
    free(expected);
    puts("Mapped uploads: late heap and indirect mappings, persistent edits, managed ranges and no-copy storage passed.");
}

static void shaderWriteTests(id<MTLDevice> d, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                             MTLRenderPipelineDescriptor *desc, MTLRenderPassDescriptor *pass) {
    NSError *error = nil;
    renderMasks = (1ull << 2) | (1ull << (32 + 30)) | (1ull << 63);
    id<MTLRenderPipelineState> rps = [d newRenderPipelineStateWithDescriptor:desc error:&error];
    renderMasks = 0;
    writeMask = (1u << 31) | (1u << 1);
    id<MTLComputePipelineState> cps = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"kernel"]
                                                                     error:&error];
    writeMask = 2;
    assert(rps && cps && !error);
    id<MTLBuffer> table = [d newBufferWithLength:4096 options:0];
    id<MTLBuffer> writer = [d newBufferWithLength:64 options:0];
    id<MTLBuffer> arguments = [d newBufferWithLength:128 options:MTLResourceStorageModePrivate];
    bufferHandle = nextID;
    id<MTLBuffer> indirect = [d newBufferWithLength:64 options:0];
    assert(indirect.gpuAddress == addressWord && arguments && table.contents && writer.contents && indirect.contents);
    for (unsigned mode = 0; mode < 7; ++mode) {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        if (mode < 4) {
            id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
            [r setRenderPipelineState:rps];
            // Rebind after each draw to ensure the actual binding was captured.
            [r setVertexBuffer:table offset:0 atIndex:0];
            [r setFragmentBuffer:table offset:0 atIndex:2];
            if (mode & 1) [r setFragmentBuffer:writer offset:0 atIndex:30];
            else [r setVertexBuffer:writer offset:0 atIndex:2];
            [r setFragmentBuffer:indirect offset:0 atIndex:3];
            if (mode == 0) [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            if (mode == 1) [r drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt32
                                          indexBuffer:arguments indexBufferOffset:0];
            if (mode == 2) [r drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:arguments indirectBufferOffset:0];
            if (mode == 3) [r drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32
                                        indexBuffer:arguments indexBufferOffset:32 indirectBuffer:arguments
                               indirectBufferOffset:0];
            [r setVertexBuffer:nil offset:0 atIndex:2];
            [r setFragmentBuffer:nil offset:0 atIndex:30];
            [r endEncoding];
        } else {
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps];
            [e setBuffer:table offset:0 atIndex:0];
            [e setBuffer:writer offset:0 atIndex:1];
            [e setBuffer:indirect offset:0 atIndex:2];
            MTLSize one = MTLSizeMake(1,1,1);
            if (mode == 4) [e dispatchThreads:one threadsPerThreadgroup:one];
            if (mode == 5) [e dispatchThreadgroups:one threadsPerThreadgroup:one];
            if (mode == 6) [e dispatchThreadgroupsWithIndirectBuffer:arguments indirectBufferOffset:0 threadsPerThreadgroup:one];
            [e endEncoding];
        }
        int before = reads;
        [cb commit];
        [cb waitUntilCompleted];
        assert(!cb.error && reads == before + 2);
    }
    indirectReadTests(d, q, pass, cps, rps, indirect);
    // A writable exported linear view makes the root buffer an indirect
    // target even though its own buffer address was never queried.
    MTLTextureDescriptor *linear = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:16 height:1 mipmapped:NO];
    linear.storageMode = MTLStorageModeShared;
    linear.usage = MTLTextureUsageShaderWrite;
    textureHandle = nextID;
    id<MTLTexture> tex = [table newTextureWithDescriptor:linear offset:0 bytesPerRow:256];
    assert(resourceBits(tex.gpuResourceID) == textureWord);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:cps];
    [e setBuffer:table offset:0 atIndex:0];
    [e useResource:table usage:MTLResourceUsageRead]; // does not cover the separate texture ID
    [e dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [e endEncoding];
    int before = reads;
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && reads == before + 1);
    puts("Direct shader outputs and indirect buffer/linear targets across all draws and dispatches passed.");
}

static void exportEpochTests(id<MTLDevice> d, MTLSamplerDescriptor *descriptor) {
    id<MTLSharedEvent> gates[3];
    id<MTLCommandBuffer> waiting[3];
    for (NSUInteger i=0; i<3; ++i) {
        gates[i] = [d newSharedEvent];
        waiting[i] = [[d newCommandQueue] commandBuffer];
        [waiting[i] encodeWaitForEvent:gates[i] value:1];
    }
    exportReleaseMask = 0;
    exportBase = nextID;
    @autoreleasepool {
        bufferHandle = nextID;
        __attribute__((objc_precise_lifetime)) id<MTLBuffer> buffer = [d newBufferWithLength:256 options:0];
        assert(buffer.gpuAddress == addressWord);
        MTLSamplerDescriptor *indirect = [descriptor copy];
        indirect.supportArgumentBuffers = YES;
        __attribute__((objc_precise_lifetime)) id<MTLSamplerState> sampler = [d newSamplerStateWithDescriptor:indirect];
        assert(resourceBits(sampler.gpuResourceID) == samplerWord);
        [waiting[0] commit];
        textureHandle = nextID;
        __attribute__((objc_precise_lifetime)) id<MTLTexture> texture = renderTarget(d, MTLPixelFormatBGRA8Unorm);
        assert(resourceBits(texture.gpuResourceID) == textureWord);
        [waiting[1] commit];
        __attribute__((objc_precise_lifetime)) id<MTLBuffer> plain = [d newBufferWithLength:256 options:0];
        assert(plain && !plain.gpuAddress); // failed query is not an export
    }
    assert(exportReleaseMask == 8);
    [waiting[2] commit]; // a later submission cannot extend any earlier release
    gates[1].signaledValue = 1;
    [waiting[1] waitUntilCompleted];
    assert(!waiting[1].error && exportReleaseMask == 12);
    gates[0].signaledValue = 1;
    [waiting[0] waitUntilCompleted];
    assert(!waiting[0].error && exportReleaseMask == 15);
    gates[2].signaledValue = 1;
    [waiting[2] waitUntilCompleted];
    assert(!waiting[2].error && exportReleaseMask == 15);
    exportBase = 0;
    puts("Address, texture and sampler releases respect earlier commits, independent queues and failed exports.");
}

static void indirectDrawTests(id<MTLDevice> device, id<MTLCommandQueue> queue,
                              id<MTLComputePipelineState> kernel, id<MTLRenderPipelineState> pipeline,
                              MTLRenderPassDescriptor *pass) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    uint64_t argsID = nextID, indicesID = nextID + 1, outputID = nextID + 2;
    __weak id<MTLBuffer> heldArgs, heldIndices;
    const int readsBefore = reads, writesBefore = writes;
    @autoreleasepool {
        id<MTLBuffer> args = [device newBufferWithLength:128 options:MTLResourceStorageModePrivate];
        id<MTLBuffer> indices = [device newBufferWithLength:128 options:MTLResourceStorageModePrivate];
        id<MTLBuffer> output = [device newBufferWithLength:128 options:MTLResourceStorageModeShared];
        heldArgs = args;
        heldIndices = indices;
        assert(output.contents != NULL);
        // Produce the arguments on the device. Even zero counts must remain
        // encoded because the CPU cannot infer them from private buffers.
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit fillBuffer:args range:NSMakeRange(0, 128) value:0];
        [blit endEncoding];
        id<MTLComputeCommandEncoder> compute = [cb computeCommandEncoder];
        [compute setComputePipelineState:kernel];
        [compute setBuffer:output offset:0 atIndex:1];
        [compute dispatchThreadgroupsWithIndirectBuffer:args
                                  indirectBufferOffset:116
                                 threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [compute endEncoding];
        id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
        [render setRenderPipelineState:pipeline];
        [render drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:args indirectBufferOffset:112];
        [render drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                            indexType:MTLIndexTypeUInt16
                          indexBuffer:indices
                    indexBufferOffset:126
                       indirectBuffer:args
                 indirectBufferOffset:108];
        [render endEncoding];
    }
    assert(heldArgs && heldIndices);
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && writes == writesBefore && reads == readsBefore + 1 && lastRead == outputID);
    uint64_t expected[3][10] = {
        {argsID, 116, 8, 8, 1},
        {MTLPrimitiveTypeTriangle, argsID, 112},
        {MTLPrimitiveTypeTriangleStrip, MTLIndexTypeUInt16, indicesID, 126, argsID, 108},
    };
    unsigned found = 0;
    for (size_t i = 0; i < textureCount; i++) {
        const RNMCommand *record = &textureRecords[i];
        if (record->op < 38 || record->op > 40) continue;
        assert(found < 3 && record->op == 38 + found && !record->flags);
        assert(!memcmp(expected[found], record->args, sizeof record->args));
        found++;
    }
    assert(found == 3);

    id<MTLBuffer> args = [device newBufferWithLength:128 options:MTLResourceStorageModePrivate];
    const int before = submits;
    for (unsigned i = 0; i < 7; i++) {
        id<MTLCommandBuffer> bad = [queue commandBuffer];
        if (i < 3) {
            id<MTLComputeCommandEncoder> c = [bad computeCommandEncoder];
            [c dispatchThreadgroupsWithIndirectBuffer:args
                                 indirectBufferOffset:i == 0 ? 2 : i == 1 ? 120 : 0
                                threadsPerThreadgroup:MTLSizeMake(i == 2 ? NSUIntegerMax : 8, 8, 1)];
            [c endEncoding];
        } else {
            id<MTLRenderCommandEncoder> r = [bad renderCommandEncoderWithDescriptor:pass];
            if (i == 3)
                [r drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:args indirectBufferOffset:116];
            else
                [r drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                               indexType:MTLIndexTypeUInt32
                             indexBuffer:args
                       indexBufferOffset:i == 4 ? 2 : i == 5 ? 128 : 0
                          indirectBuffer:args
                    indirectBufferOffset:i == 6 ? 112 : 0];
            [r endEncoding];
        }
        [bad commit];
        [bad waitUntilCompleted];
        assert(bad.error && submits == before);
    }
    puts("Indirect dispatch/draw records, private arguments, output synchronization and bounds passed.");
}

static void fenceTests(id<MTLDevice> device, id<MTLCommandQueue> queue, MTLRenderPassDescriptor *pass) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    @autoreleasepool {
        id<MTLFence> fence = [device newFence];
        fence.label = @"local";
        assert(fence && fence.device == device && [fence.label isEqualToString:@"local"]);
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit updateFence:fence];
        [blit endEncoding];
        id<MTLComputeCommandEncoder> compute = [cb computeCommandEncoder];
        [compute waitForFence:fence];
        [compute updateFence:fence];
        [compute endEncoding];
        id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
        [render waitForFence:fence beforeStages:MTLRenderStageVertex];
        [render updateFence:fence afterStages:MTLRenderStageFragment];
        [render endEncoding];
        blit = [cb blitCommandEncoder];
        [blit waitForFence:fence];
        [blit endEncoding];
    }
    assert(!fenceReleases);
    [cb commit];
    [cb waitUntilCompleted];
    assert(!cb.error && fenceReleases == 1);
    const uint32_t stages[] = {0, 0, 0, MTLRenderStageVertex, MTLRenderStageFragment, 0};
    unsigned n = 0;
    for (size_t i = 0; i < textureCount; ++i) {
        const RNMCommand *c = &textureRecords[i];
        if (c->op != RNMUpdateFence && c->op != RNMWaitForFence) continue;
        assert(n < 6 && c->op == (n % 2 ? RNMWaitForFence : RNMUpdateFence));
        assert(!c->flags && c->args[0] == fenceHandle && c->args[1] == stages[n]);
        for (unsigned j = 2; j < 10; j++) assert(!c->args[j]);
        n++;
    }
    assert(n == 6);

    const int before = submits;
    for (unsigned i = 0; i < 2; i++) {
        id<MTLCommandBuffer> invalid = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [invalid renderCommandEncoderWithDescriptor:pass];
        if (i) [encoder updateFence:[device newFence] afterStages:MTLRenderStageTile];
        else [encoder waitForFence:(id)[device newEvent] beforeStages:MTLRenderStageFragment];
        [encoder endEncoding];
        [invalid commit];
        [invalid waitUntilCompleted];
        assert(invalid.error && submits == before);
    }
    puts("Fence update/wait order, stage masks, lifetime and rejection passed.");
}

static unsigned recordsOf(uint32_t op) {
    unsigned found = 0;
    for (size_t i = 0; i < textureCount; ++i) found += textureRecords[i].op == op;
    return found;
}
// State set again to what it is goes out once, until something else replaces
// it. An object is still checked each time it is bound, sent or not.
static void repeatedStateTests(id<MTLDevice> d, id<MTLCommandQueue> q, MTLRenderPassDescriptor *pass) {
    id<MTLBuffer> buffer = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
    const float value[4] = {0};
    id<MTLCommandBuffer> cb = [q commandBuffer];
    for (unsigned encoder = 0; encoder < 2; ++encoder) {
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        for (unsigned i = 0; i < 3; ++i) {
            [e setVertexBuffer:buffer offset:16 atIndex:0];
            [e setVertexBufferOffset:16 atIndex:0];
            [e setCullMode:MTLCullModeBack];
            [e setViewport:(MTLViewport){0, 0, 64, 64, 0, 1}];
            [e setFragmentTexture:nil atIndex:0];
        }
        [e setVertexBytes:value length:sizeof value atIndex:0];
        [e setVertexBuffer:buffer offset:16 atIndex:0];
        const MTLViewport view = {0, 0, 32, 32, 0, 1};
        [e setViewports:&view count:1];
        [e setViewport:(MTLViewport){0, 0, 64, 64, 0, 1}];
        [e endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    // Each encoder starts from nothing.
    assert(!cb.error && recordsOf(RNMBuffer) == 4 && recordsOf(RNMBytes) == 2 && recordsOf(RNMSetCullMode) == 2 &&
           recordsOf(RNMViewport) == 4 && recordsOf(RNMViewports) == 2 && recordsOf(RNMTexture) == 2);

    manyHeap = true;
    MTLHeapDescriptor *descriptor = [MTLHeapDescriptor new];
    descriptor.size = 16 * 4096;
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.type = MTLHeapTypeAutomatic;
    id<MTLHeap> heap = [d newHeapWithDescriptor:descriptor];
    MTLTextureDescriptor *linear = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:4
                                                                                     height:4
                                                                                  mipmapped:NO];
    linear.storageMode = MTLStorageModeShared;
    // A buffer by itself, by offset alone, and through a view of its bytes.
    for (unsigned way = 0; way < 3; ++way) @autoreleasepool {
        id<MTLBuffer> member = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        id<MTLTexture> view = [member newTextureWithDescriptor:linear offset:0 bytesPerRow:256];
        assert(member && view);
        cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        if (way == 2) [e setFragmentTexture:view atIndex:0];
        else [e setVertexBuffer:member offset:0 atIndex:0];
        [member makeAliasable];
        if (way == 0) [e setVertexBuffer:member offset:0 atIndex:0];
        else if (way == 1) [e setVertexBufferOffset:0 atIndex:0];
        else [e setFragmentTexture:view atIndex:0];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        assert([cb.error.localizedDescription containsString:@"Retired"]);
    }
    // A child left open does not lose what it bound when its parent retires.
    id<MTLRenderCommandEncoder> open;
    @autoreleasepool {
        cb = [q commandBuffer];
        id<MTLParallelRenderCommandEncoder> parallel = [cb parallelRenderCommandEncoderWithDescriptor:pass];
        open = [parallel renderCommandEncoder];
        [open setVertexBuffer:[d newBufferWithLength:64 options:MTLResourceStorageModeShared] offset:0 atIndex:0];
        [parallel endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        assert(cb.error);
        cb = nil;
    }
    [open setVertexBufferOffset:16 atIndex:0];
    [open endEncoding];
    manyHeap = false;
    puts("Repeated state is recorded once; retired and abandoned bindings are still handled.");
}

static void deferredSubmissionTests(id<MTLDevice> device) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLSharedEvent> signaled = [device newSharedEvent];
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t resume = dispatch_semaphore_create(0);
    flightEnabled = flightPollingHeld = true;
    flightPeak = 0;
    recordedGPUInterval = 10 * NSEC_PER_MSEC;
    enum { flightCommands = 7 };
    id<MTLCommandBuffer> commands[flightCommands];
    __block unsigned completed = 0;
    unsigned submittedBefore = submits;
    for (unsigned i = 0; i < flightCommands; ++i) {
        id<MTLCommandBuffer> command = [queue commandBuffer];
        [[command blitCommandEncoder] endEncoding];
        if (i == flightCommands - 1) [command encodeSignalEvent:signaled value:1];
        if (!i) {
            [command addScheduledHandler:^(id<MTLCommandBuffer> buffer) {
                dispatch_semaphore_signal(entered);
                assert(!dispatch_semaphore_wait(resume, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)));
            }];
        }
        [command addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
            assert(completed++ == i);
            assert(buffer.status == MTLCommandBufferStatusCompleted);
            double duration = (double)(recordedGPUInterval + (i == flightCommands - 1 ? 0 : submittedBefore + i + 1)) / 1e9;
            assert(fabs((buffer.GPUEndTime - buffer.GPUStartTime) - duration) < 1e-8);
        }];
        commands[i] = command;
        [command commit];
        if (!i) assert(!dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)));
    }
    dispatch_semaphore_signal(resume);
    [commands[flightCommands - 1] waitUntilCompleted];
    assert(flightPeak >= 2 && flightPeak <= 4 && completed == flightCommands);
    assert(signaled.signaledValue == 1 && !flightOutstanding);

    id<MTLCommandBuffer> failed = [queue commandBuffer];
    [[failed blitCommandEncoder] endEncoding];
    flightReceiptFails = true;
    [failed commit];
    [failed waitUntilCompleted];
    assert(failed.error && failed.status == MTLCommandBufferStatusError && !flightOutstanding);
    flightPollingHeld = false;
    id<MTLCommandBuffer> polled = [queue commandBuffer];
    [[polled blitCommandEncoder] endEncoding];
    dispatch_semaphore_t polledCompletion = dispatch_semaphore_create(0);
    [polled addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        assert(buffer.status == MTLCommandBufferStatusCompleted);
        dispatch_semaphore_signal(polledCompletion);
    }];
    [polled commit];
    assert(!dispatch_semaphore_wait(polledCompletion, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)));
    [polled waitUntilCompleted];
    assert(!flightOutstanding);
    flightEnabled = false;
    recordedGPUInterval = 0;
    puts("Deferred command FIFO, flight limit, GPU receipts, event boundary and failure retirement passed.");
}

@protocol RNVBufferHandle
@property(readonly) uint64_t handle;
@end
typedef NSObject<RNVBufferHandle> RNVBufferHandle;
// ---- Asynchronous renderer double ---------------------------------------
// Completions and packets leave on one private "reader" thread. Held work is
// released one item at a time by the test.
@interface Submission : NSObject {
@public
    uint64_t number, gpu;
    NSData *records, *blob;
}
@end
@implementation Submission
@end
static RNMEvents asyncEvents;
static void *asyncContext;
static dispatch_queue_t readerQueue;
static NSCondition *asyncState;
static NSMutableArray<Submission *> *heldWork, *heldPackets, *posted;
static uint64_t serials, tickets;
static bool hold, asyncFailed, asyncLost;
static unsigned eventInstalls;

static void asyncPrepare(void) {
    readerQueue = dispatch_queue_create("app.ready.tests.reader", DISPATCH_QUEUE_SERIAL);
    asyncState = [NSCondition new];
    heldWork = [NSMutableArray new];
    heldPackets = [NSMutableArray new];
    posted = [NSMutableArray new];
}
bool RNMAsyncSupported(void) { return asyncMode; }
void RNMSetEvents(const RNMEvents *events, void *context) {
    assert(asyncMode && !eventInstalls++);
    asyncEvents = *events;
    asyncContext = context;
}
// ---- Twins: the transport's and the tracker's doubles -------------------
// Off unless a test turns it on. Buffers then live in one page aligned block,
// several to a page, as in a real pool; the client's arena has its own.
enum { TwinPoolShare = 1, TwinArenaShare = 2, TwinPoolBytes = 64u << 20, TwinArenaBytes = 16u << 20,
       TwinSlice = 4096 };
static bool twinEnabled, twinRefuses;
static uint8_t *twinPool, *twinArena;
static size_t twinUsed;
static NSMutableDictionary<NSNumber *, NSNumber *> *twinOffsets;   // handle: offset in the pool
static uint64_t twinArenaHandle;
static NSMutableArray<NSArray *> *twinLog;                          // wire order
static NSLock *twinLogLock;
static _Atomic unsigned twinCollects, twinAttached, twinDetached;
static _Atomic uint64_t twinReleased;                               // newest ticket given back
static RNTRun twinScript[4];
static unsigned twinScripted;
static void twinNote(NSArray *entry) {
    [twinLogLock lock];
    [twinLog addObject:entry];
    [twinLogLock unlock];
}
static void *twinMapping(uint64_t buffer) {
    [handleLock lock];
    NSNumber *offset = twinOffsets[@(buffer)];
    const size_t length = bufferLengths[@(buffer)].unsignedLongValue;
    void *mapping = NULL;
    if (offset) mapping = twinPool + offset.unsignedLongValue;
    else if (buffer == twinArenaHandle) mapping = twinArena;
    else if (length == TwinArenaBytes && !twinArena) {
        twinArena = mmap(NULL, TwinArenaBytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        twinArenaHandle = buffer;
        mapping = twinArena;
    } else if (!sharedBuffers[@(buffer)]) {
        const size_t slice = (length + TwinSlice - 1) / TwinSlice * TwinSlice;
        if (slice && slice <= TwinPoolBytes - twinUsed) {
            twinOffsets[@(buffer)] = @(twinUsed);
            mapping = twinPool + twinUsed;
            twinUsed += slice;
        }
    }
    [handleLock unlock];
    return mapping;
}
static void twinStart(void) {
    twinOffsets = [NSMutableDictionary new];
    twinLog = [NSMutableArray new];
    twinLogLock = [NSLock new];
    twinPool = mmap(NULL, TwinPoolBytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    assert(twinPool != MAP_FAILED);
    twinEnabled = true;
}
bool RNMTwinSupported(void) { return twinEnabled; }
uint64_t RNMTwin(uint64_t buffer) {
    twinNote(@[@"twin", @(buffer), @NO]);
    return twinRefuses ? 0 : (buffer << 24) + 0x800000;
}
bool RNMTwinPosted(uint64_t buffer) {
    twinNote(@[@"twin", @(buffer), @YES]);
    return true;
}
bool RNMRefresh(const RNMRefreshRecord *records, size_t count) {
    assert(twinEnabled && count);
    if (twinLog) twinNote(@[@"refresh", [NSData dataWithBytes:records length:count * sizeof(*records)]]);
    return true;
}
bool RNMBufferBlock(uint64_t buffer, uint64_t *share, void **base, size_t *length) {
    if (!twinOffsets[@(buffer)]) return false;
    *share = TwinPoolShare;
    *base = twinPool;
    *length = TwinPoolBytes;
    return true;
}
struct RNTRegion { uint32_t watched[TwinPoolBytes / 16384]; };
bool RNTStart(void) { return true; }
RNTRegion *RNTAttach(void *base, size_t length) {
    assert(base == twinPool && length == TwinPoolBytes);
    twinAttached++;
    return calloc(1, sizeof(RNTRegion));
}
void RNTDetach(RNTRegion *region) {
    twinDetached++;
    free(region);
}
void RNTWatch(RNTRegion *region, size_t offset, size_t length) {
    for (size_t i = offset / 16384; i * 16384 < offset + length; ++i) region->watched[i]++;
}
void RNTUnwatch(RNTRegion *region, size_t offset, size_t length) {
    for (size_t i = offset / 16384; i * 16384 < offset + length; ++i) { assert(region->watched[i]); region->watched[i]--; }
}
void RNTArena(void *base, size_t length) { assert(base == twinArena && length == TwinArenaBytes); }
// Every watched page, or what the test scripted.
void RNTCollect(RNTRegion *region, uint64_t ticket, void (*run)(void *, RNTRun), void *context) {
    assert(ticket);
    twinCollects++;
    if (twinScripted) {
        for (unsigned i = 0; i < twinScripted; ++i) run(context, twinScript[i]);
        twinScripted = 0;
        return;
    }
    const size_t pages = sizeof region->watched / sizeof *region->watched;
    for (size_t i = 0; i < pages;) {
        if (!region->watched[i]) { ++i; continue; }
        const size_t first = i;
        while (i < pages && region->watched[i]) ++i;
        run(context, (RNTRun){first * 16384, (i - first) * 16384, NULL});
    }
}
void RNTCompleted(uint64_t ticket) {
    if (ticket > twinReleased) twinReleased = ticket;
}
void RNTExternal(RNTRegion *region, size_t offset, size_t length) {}
void RNTPin(const void *address, size_t length) {}
void RNTUnpin(const void *address, size_t length) {}
RNTStats RNTReadStats(void) { return (RNTStats){0}; }
void *RNMBufferContents(uint64_t buffer) {
    assert(asyncMode);
    if (!shareMemory) return NULL;
    void *twinned = twinEnabled ? twinMapping(buffer) : NULL;
    if (twinned) return twinned;
    [handleLock lock];
    NSMutableData *memory = sharedBuffers[@(buffer)];
    if (!memory) {
        assert(bufferLengths[@(buffer)]);
        sharedBuffers[@(buffer)] = memory =
            [NSMutableData dataWithLength:bufferLengths[@(buffer)].unsignedLongValue];
    }
    [handleLock unlock];
    return memory.mutableBytes;
}
static void deliverCompletion(uint64_t serial, uint64_t gpu, const char *error) {
    dispatch_async(readerQueue, ^{ asyncEvents.completed(asyncContext, serial, error, gpu); });
}
// Encode.m links this transport: it takes every submission as it is, however
// large, and each completes at once.
void (*RNMTestObserve)(const RNMCommand *, size_t, const void *, size_t);
void RNMTestSession(void) {
    handleLock = [NSLock new];
    sharedBuffers = [NSMutableDictionary new];
    bufferLengths = [NSMutableDictionary new];
    releasedHandles = [NSMutableSet new];
    asyncPrepare();
    asyncMode = shareMemory = manyHeap = true;
    if (getenv("READY_TEST_TWIN")) twinStart();
}
uint64_t RNMSubmitAsync(const RNMCommand *commands, size_t count, const void *data, size_t dataLength) {
    assert(asyncMode && eventInstalls == 1 && count);
    if (twinLog) twinNote(@[@"submit"]);
    if (RNMTestObserve) {
        RNMTestObserve(commands, count, data, dataLength);
        [asyncState lock];
        const uint64_t serial = ++serials;
        deliverCompletion(serial, NSEC_PER_MSEC, NULL);
        [asyncState unlock];
        return serial;
    }
    uint64_t gpu = 0;
    if (asyncFailed || asyncLost || !RNMSubmit(commands, count, data, dataLength, &gpu)) return 0;
    Submission *work = [Submission new];
    [asyncState lock];
    work->number = ++serials;
    // Unless a test sets an interval, every segment took one millisecond.
    work->gpu = recordedGPUInterval ? recordedGPUInterval : (hold ? NSEC_PER_MSEC : 0);
    work->records = [NSData dataWithBytes:commands length:count * sizeof(*commands)];
    work->blob = [NSData dataWithBytes:data length:dataLength];
    [posted addObject:work];
    if (hold)
        [heldWork addObject:work];
    else
        deliverCompletion(work->number, work->gpu, NULL);
    [asyncState broadcast];
    [asyncState unlock];
    return work->number;
}
uint64_t RNMSubmitLent(const RNMLocalPiece pieces[2]) {
    const uint64_t serial = RNMSubmitAsync(pieces[0].bytes, pieces[0].length / sizeof(RNMCommand),
                                           pieces[1].bytes, pieces[1].length);
    // As both routes do: once, also after a refusal.
    for (unsigned i = 0; i < 2; ++i) pieces[i].release(pieces[i].owner);
    return serial;
}
uint64_t RNMPresentAsync(uint64_t texture, uint32_t width, uint32_t height) {
    assert(asyncMode && pyrowaveRoute && texture && width && height);
    if (asyncFailed || asyncLost) return 0;
    if (twinLog) twinNote(@[@"present"]);
    Submission *packet = [Submission new];
    [asyncState lock];
    packet->number = ++tickets;
    [heldPackets addObject:packet];
    [asyncState broadcast];
    [asyncState unlock];
    return packet->number;
}
static BOOL within(double seconds, BOOL (^condition)(void)) {
    CFTimeInterval deadline = CACurrentMediaTime() + seconds;
    while (!condition()) {
        if (CACurrentMediaTime() > deadline) return NO;
        usleep(200);
    }
    return YES;
}
static BOOL workPosted(uint64_t serial) {
    [asyncState lock];
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5];
    while (serials < serial && [asyncState waitUntilDate:deadline]) {}
    BOOL reached = serials >= serial;
    [asyncState unlock];
    return reached;
}
static uint64_t ticketCount(void) {
    [asyncState lock];
    uint64_t count = tickets;
    [asyncState unlock];
    return count;
}
// Releases the oldest held submission.
static void completeNext(const char *error) {
    [asyncState lock];
    assert(heldWork.count);
    Submission *work = heldWork.firstObject;
    [heldWork removeObjectAtIndex:0];
    if (error) asyncFailed = true;
    deliverCompletion(work->number, error ? 0 : work->gpu, error);
    [asyncState unlock];
}
static void deliverPacket(const char *error) {
    [asyncState lock];
    assert(heldPackets.count);
    uint64_t ticket = heldPackets.firstObject->number;
    [heldPackets removeObjectAtIndex:0];
    [asyncState unlock];
    dispatch_async(readerQueue, ^{
        uint8_t *bytes = error ? NULL : malloc(16);
        if (bytes) memset(bytes, (int)ticket, 16);
        asyncEvents.packet(asyncContext, ticket, bytes, bytes ? 16 : 0, 0, error);
    });
}
static void loseRenderer(void) {
    [asyncState lock];
    asyncLost = true;
    connected = false;
    while (heldWork.count) {
        deliverCompletion(heldWork.firstObject->number, 0, "test renderer lost");
        [heldWork removeObjectAtIndex:0];
    }
    [asyncState unlock];
    dispatch_async(readerQueue, ^{ asyncEvents.closed(asyncContext); });
}
static int runAsynchronousPass(void) {
    char path[4096];
    uint32_t size = sizeof path;
    assert(!_NSGetExecutablePath(path, &size));
    extern char **environ;
    setenv("READY_TEST_ASYNC", "1", 1);
    char *arguments[] = {path, NULL};
    pid_t child = 0;
    assert(!posix_spawn(&child, path, NULL, NULL, arguments, environ));
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static void eventTests(id<MTLDevice> device) {
    id<MTLEvent> gate=[device newEvent];
    id<MTLSharedEvent> shared=[device newSharedEvent];
    assert(gate && shared && gate.device==device && !shared.device);
    assert(![shared waitUntilSignaledValue:1 timeoutMS:2]);
    assert([shared waitUntilSignaledValue:0 timeoutMS:0]);
    shared.signaledValue=2;shared.signaledValue=1;
    assert(shared.signaledValue==2);
    dispatch_queue_t listenerQueue=dispatch_queue_create("app.ready.tests.event",DISPATCH_QUEUE_SERIAL);
    static int key;
    dispatch_queue_set_specific(listenerQueue,&key,&key,NULL);
    MTLSharedEventListener *listener=[[MTLSharedEventListener alloc]initWithDispatchQueue:listenerQueue];
    dispatch_semaphore_t notified=dispatch_semaphore_create(0);
    __block unsigned notices=0;
    [shared notifyListener:listener atValue:1 block:^(id<MTLSharedEvent> source,uint64_t value){
        assert(dispatch_get_specific(&key)==&key && value==2 && source.signaledValue==2);
        notices++;
        dispatch_semaphore_signal(notified);
    }];
    assert(!dispatch_semaphore_wait(notified,dispatch_time(DISPATCH_TIME_NOW,3*NSEC_PER_SEC)));

    id<MTLCommandQueue> a=[device newCommandQueue],b=[device newCommandQueue];
    id<MTLCommandBuffer> waiting=[a commandBuffer],later=[a commandBuffer],producer=[b commandBuffer];
    [waiting encodeWaitForEvent:gate value:7];
    [waiting encodeSignalEvent:shared value:3];
    [waiting commit];
    [waiting waitUntilScheduled];
    [later encodeSignalEvent:shared value:4];
    [later commit];
    assert(![shared waitUntilSignaledValue:3 timeoutMS:10]);
    [producer encodeSignalEvent:gate value:7];
    [producer commit];
    assert([shared waitUntilSignaledValue:4 timeoutMS:3000]);
    [later waitUntilCompleted];
    assert(!waiting.error && !later.error && !producer.error && shared.signaledValue==4);

    // Explicit enqueue order takes precedence over commit order.
    id<MTLCommandBuffer> head=[a commandBuffer],tail=[a commandBuffer];
    [head enqueue];
    [tail encodeSignalEvent:shared value:6];
    [tail commit];
    assert(![shared waitUntilSignaledValue:6 timeoutMS:2]);
    [head encodeSignalEvent:shared value:5];
    [head commit];
    assert([shared waitUntilSignaledValue:6 timeoutMS:3000]);
    [tail waitUntilCompleted];

    // The first segment's bytes must reach the CPU before the callback.
    // The second must observe CPU writes made during the event wait.
    eventBuffer=nextID;
    id<MTLBuffer> data=[device newBufferWithLength:sizeof eventBytes options:MTLResourceStorageModeShared];
    uint8_t *mapped=data.contents;
    assert(mapped);
    [shared notifyListener:listener atValue:10 block:^(id<MTLSharedEvent> source,uint64_t value){
        assert(value==10 && dispatch_get_specific(&key)==&key);
        assert(mapped[0]==0x11 && mapped[sizeof eventBytes-1]==0x11);
        mapped[0]=0x7a;
        notices++;
        source.signaledValue=11;
    }];
    int before=submits;
    recordedGPUInterval=1000000;
    id<MTLCommandBuffer> split=[a commandBuffer];
    id<MTLBlitCommandEncoder> first=[split blitCommandEncoder];
    [first fillBuffer:data range:NSMakeRange(0,sizeof eventBytes) value:0x11];
    [first endEncoding];
    [split encodeSignalEvent:shared value:10];
    [split encodeWaitForEvent:shared value:11];
    id<MTLBlitCommandEncoder> second=[split blitCommandEncoder];
    [second fillBuffer:data range:NSMakeRange(0,sizeof eventBytes) value:0x22];
    [second endEncoding];
    [split encodeSignalEvent:shared value:12];
    [split commit];
    assert([shared waitUntilSignaledValue:12 timeoutMS:3000]);
    [split waitUntilCompleted];
    assert(!split.error && mapped[0]==0x22 && submits==before+2 && notices==2);
    assert(fabs((split.GPUEndTime-split.GPUStartTime)-0.002)<1e-8);
    // A later commit using the same buffer must not consume CPU writes
    // needed by a reader that is still parked on an event.
    mapped[4]=0x55;
    id<MTLSharedEvent> release=[device newSharedEvent];
    id<MTLCommandBuffer> readers[2];
    for(unsigned i=0;i<2;i++){
        readers[i]=[a commandBuffer];
        if(!i)[readers[i]encodeWaitForEvent:release value:1];
        id<MTLComputeCommandEncoder> encoder=[readers[i]computeCommandEncoder];
        [encoder useResource:data usage:MTLResourceUsageRead];
        [encoder endEncoding];
        [readers[i]commit];
    }
    release.signaledValue=1;
    [readers[1]waitUntilCompleted];
    assert(!readers[0].error && !readers[1].error && eventBytes[4]==0x55);
    eventBuffer=0;
    recordedGPUInterval=0;

    // A rejected GPU submission cannot advance its following signal.
    reject=true;
    id<MTLCommandBuffer> failed=[a commandBuffer];
    [[failed blitCommandEncoder]endEncoding];
    [failed encodeSignalEvent:shared value:13];
    [failed commit];[failed waitUntilCompleted];
    assert(failed.error && shared.signaledValue==12);
    reject=false;
    id<MTLCommandBuffer> invalid=[a commandBuffer];
    id<MTLBlitCommandEncoder> active=[invalid blitCommandEncoder];
    [invalid encodeSignalEvent:shared value:13];
    [active endEncoding];
    [invalid commit];[invalid waitUntilCompleted];
    assert(invalid.error && shared.signaledValue==12);

    // Loss releases a parked queue, without fabricating a completion signal.
    id<MTLCommandBuffer> lost=[a commandBuffer];
    dispatch_semaphore_t retired=dispatch_semaphore_create(0);
    [lost addCompletedHandler:^(id<MTLCommandBuffer> cb){
        assert(cb.error && cb.status==MTLCommandBufferStatusError);
        dispatch_semaphore_signal(retired);
    }];
    [lost encodeWaitForEvent:gate value:8];
    [lost encodeSignalEvent:shared value:14];
    [lost commit];[lost waitUntilScheduled];
    connected=false;
    assert(!dispatch_semaphore_wait(retired,dispatch_time(DISPATCH_TIME_NOW,3*NSEC_PER_SEC)));
    [lost waitUntilCompleted];
    assert(shared.signaledValue==12);
    connected=true;
    [shared setSignaledValue:UINT64_MAX];
    assert([shared waitUntilSignaledValue:UINT64_MAX timeoutMS:0] && notices==2);
    puts("Event boundaries, FIFO, cross-queue progress, listener visibility, timeout and disconnect passed.");
}

static void bufferProfileTests(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    const NSUInteger pagedLength = 8193;
    const uint64_t sharedHandle = nextID;
    id<MTLBuffer> shared = [device newBufferWithLength:pagedLength options:MTLResourceStorageModeShared];
    uint8_t *map = shared.contents;
    assert(map);
    id<MTLCommandBuffer> command = queueRingUpload(queue, shared);
    [command waitUntilCompleted];
    assert(!command.error);
    map[3] = 0x11;
    map[10] = 0x22;
    map[4098] = 0x33;
    map[4103] = 0x44;
    command = queueRingUpload(queue, shared);
    [command waitUntilCompleted];
    assert(!command.error);
    // Two neighboring dirty pages above form a single 4101-byte span.
    // Leaving the middle page clean produces two one-byte transfers.
    map[1] = 0x55;
    map[8192] = 0x66;
    command = queueRingUpload(queue, shared);
    [command waitUntilCompleted];
    assert(!command.error);
    command = queueRingUpload(queue, shared);
    [command waitUntilCompleted];
    assert(!command.error);

    const uint64_t managedHandle = nextID;
    id<MTLBuffer> managed = [device newBufferWithLength:pagedLength options:MTLResourceStorageModeManaged];
    map = managed.contents;
    assert(map);
    map[7] = 0x12;
    map[42] = 0x34;
    [managed didModifyRange:NSMakeRange(7, 36)];
    command = queueRingUpload(queue, managed);
    [command waitUntilCompleted];
    assert(!command.error);
    command = queueRingUpload(queue, managed);
    [command waitUntilCompleted];
    assert(!command.error);

    const NSUInteger externalLength = (NSUInteger)getpagesize();
    const uint64_t externalHandle = nextID;
    assert(!posix_memalign((void **)&map, externalLength, externalLength));
    memset(map, 0x68, externalLength);
    id<MTLBuffer> external = [device newBufferWithBytesNoCopy:map length:externalLength
                                                    options:MTLResourceStorageModeShared
                                                deallocator:^(void *bytes, NSUInteger length) { free(bytes); }];
    assert(external.contents == map);
    command = queueRingUpload(queue, external);
    [command waitUntilCompleted];
    assert(!command.error);
    map[externalLength - 1] = 0x23;
    command = queueRingUpload(queue, external);
    [command waitUntilCompleted];
    assert(!command.error);

    const uint64_t heapHandle = nextID;
    MTLHeapDescriptor *descriptor = [MTLHeapDescriptor new];
    descriptor.size = 4096;
    descriptor.storageMode = MTLStorageModeShared;
    id<MTLHeap> heap = [device newHeapWithDescriptor:descriptor];
    const uint64_t memberHandle = nextID;
    id<MTLBuffer> member = [heap newBufferWithLength:257 options:MTLResourceStorageModeShared];
    map = member.contents;
    assert(map && member.heap == heap);
    map[256] = 0x10;
    command = queueRingUpload(queue, member);
    [command waitUntilCompleted];
    assert(!command.error);

    printf("buffer-profile %" PRIu64 " %" PRIu64 " %" PRIu64 " %zu %" PRIu64 " %" PRIu64 "\n",
           sharedHandle, managedHandle, externalHandle, externalLength, heapHandle, memberHandle);
}

// ---- Asynchronous session ------------------------------------------------
static BOOL signalled(dispatch_semaphore_t semaphore) {
    return !dispatch_semaphore_wait(semaphore, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
}
// One fill of a recognisable value, so that submission order can be read back.
static void fill(id<MTLCommandBuffer> command, id<MTLBuffer> buffer, uint8_t value) {
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit fillBuffer:buffer range:NSMakeRange(0, 4) value:value];
    [blit endEncoding];
}
static NSArray<NSNumber *> *fills(NSUInteger from) {
    NSMutableArray *values = [NSMutableArray new];
    [asyncState lock];
    for (NSUInteger i = from; i < posted.count; ++i) {
        const RNMCommand *c = posted[i]->records.bytes;
        for (size_t j = 0; j < posted[i]->records.length / sizeof(*c); ++j)
            if (c[j].op == RNMFillBuffer) [values addObject:@(c[j].args[3])];
    }
    [asyncState unlock];
    return values;
}
static NSUInteger postedCount(void) {
    [asyncState lock];
    NSUInteger count = posted.count;
    [asyncState unlock];
    return count;
}

static void mergingTests(id<MTLDevice> d, id<MTLComputePipelineState> pipeline, id<MTLBuffer> data) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLEvent> plain = [d newEvent];
    id<MTLSharedEvent> ready = [d newSharedEvent];
    ready.signaledValue = 5;
    static const char first[] = "first segment bytes", second[] = "second segment", third[] = "third";
    id<MTLCommandBuffer> command = [q commandBuffer];
    void (^encode)(const void *, size_t, BOOL) = ^(const void *bytes, size_t length, BOOL barrier) {
        id<MTLComputeCommandEncoder> compute = [command computeCommandEncoder];
        [compute setComputePipelineState:pipeline];
        [compute setBytes:bytes length:length atIndex:0];
        if (barrier) {
            id<MTLResource> resources[] = {data};
            [compute memoryBarrierWithResources:resources count:1];
        }
        [compute dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [compute endEncoding];
    };
    const NSUInteger before = postedCount();
    anyBytes = true;
    encode(first, sizeof first, NO);
    [command encodeSignalEvent:plain value:1];
    encode(second, sizeof second, YES);
    [command encodeWaitForEvent:ready value:5]; // satisfied already
    [command encodeSignalEvent:plain value:2];
    [command encodeWaitForEvent:plain value:2]; // by this very buffer
    encode(third, sizeof third, NO);
    [command commit];
    [command waitUntilCompleted];
    assert(!command.error);
    // The last wait needs its own signal posted first; nothing else splits.
    assert(postedCount() == before + 2);
    const char *expected[] = {first, second, third};
    const size_t lengths[] = {sizeof first, sizeof second, sizeof third};
    unsigned found = 0, barriers = 0;
    for (NSUInteger i = before; i < postedCount(); ++i) {
        const RNMCommand *c = posted[i]->records.bytes;
        const uint8_t *blob = posted[i]->blob.bytes;
        for (size_t j = 0; j < posted[i]->records.length / sizeof(*c); ++j) {
            if (c[j].op == RNMBytes) {
                assert(found < 3 && c[j].args[2] == lengths[found]);
                assert(c[j].args[1] + c[j].args[2] <= posted[i]->blob.length);
                assert(!memcmp(blob + c[j].args[1], expected[found], lengths[found]));
                found++;
            }
            if (c[j].op == RNMBarrierResources) {
                uint64_t handle = 0;
                memcpy(&handle, blob + c[j].args[0], sizeof handle);
                assert(handle == ((RNVBufferHandle *)data).handle);
                barriers++;
            }
        }
    }
    assert(found == 3 && barriers == 1);
    anyBytes = false;
}

static void eventChainTests(id<MTLDevice> d, id<MTLBuffer> data) {
    hold = true;
    // Three queues in a chain, committed forwards and backwards.
    for (unsigned backwards = 0; backwards < 2; ++backwards) {
        for (unsigned queues = 2; queues <= 3; ++queues) {
            id<MTLEvent> link[2] = {[d newEvent], [d newEvent]};
            id<MTLSharedEvent> done = [d newSharedEvent];
            NSMutableArray<id<MTLCommandBuffer>> *commands = [NSMutableArray new];
            for (unsigned i = 0; i < queues; ++i) {
                id<MTLCommandBuffer> command = [[d newCommandQueue] commandBuffer];
                if (i) [command encodeWaitForEvent:link[i - 1] value:1];
                fill(command, data, (uint8_t)(10 + i));
                if (i + 1 < queues) [command encodeSignalEvent:link[i] value:1];
                else [command encodeSignalEvent:done value:1];
                [commands addObject:command];
            }
            const NSUInteger before = postedCount();
            const uint64_t serial = serials;
            for (unsigned i = 0; i < queues; ++i) [commands[backwards ? queues - 1 - i : i] commit];
            // Posted work orders the GPU: no completion is needed to go on.
            assert(workPosted(serial + queues));
            NSArray *order = fills(before);
            for (unsigned i = 0; i < queues; ++i) assert([order[i] intValue] == (int)(10 + i));
            for (unsigned i = 0; i < queues; ++i) {
                assert(done.signaledValue == 0);
                completeNext(NULL);
            }
            assert([done waitUntilSignaledValue:1 timeoutMS:5000]);
            for (id<MTLCommandBuffer> command in commands) {
                [command waitUntilCompleted];
                assert(!command.error);
            }
        }
    }
    // A CPU signal resumes parked work; its queue stays behind it.
    id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLSharedEvent> cpu = [d newSharedEvent];
    id<MTLCommandBuffer> parked = [q commandBuffer], behind = [q commandBuffer];
    fill(parked, data, 1);
    [parked encodeWaitForEvent:cpu value:3];
    fill(parked, data, 2);
    fill(behind, data, 3);
    NSUInteger before = postedCount();
    uint64_t serial = serials;
    [parked commit];
    [behind commit];
    assert(workPosted(serial + 1));
    [parked waitUntilScheduled];
    usleep(20000);
    assert(postedCount() == before + 1 && behind.status == MTLCommandBufferStatusCommitted);
    completeNext(NULL);
    usleep(20000);
    assert(parked.status == MTLCommandBufferStatusScheduled);
    cpu.signaledValue = 3;
    assert(workPosted(serial + 3));
    assert([fills(before) isEqualToArray:(@[ @1, @2, @3 ])]);
    completeNext(NULL);
    completeNext(NULL);
    [behind waitUntilCompleted];
    assert(!parked.error && !behind.error && parked.status == MTLCommandBufferStatusCompleted);
    // Work without a serial of its own completes behind the queue's last one.
    id<MTLCommandBuffer> work = [q commandBuffer], empty = [q commandBuffer];
    id<MTLSharedEvent> value = [d newSharedEvent];
    fill(work, data, 4);
    [empty encodeSignalEvent:value value:1];
    serial = serials;
    [work commit];
    [empty commit];
    assert(workPosted(serial + 1));
    usleep(20000);
    assert(value.signaledValue == 0 && empty.status != MTLCommandBufferStatusCompleted);
    completeNext(NULL);
    [empty waitUntilCompleted];
    assert(value.signaledValue == 1 && work.status == MTLCommandBufferStatusCompleted);
    hold = false;
    puts("Async events: merged chains on two and three queues, both orders, CPU signal and parking passed.");
}

static void completionTests(id<MTLDevice> d, id<MTLBuffer> data) {
    hold = true;
    id<MTLCommandQueue> a = [d newCommandQueue], b = [d newCommandQueue];
    id<MTLSharedEvent> value = [d newSharedEvent];
    MTLSharedEventListener *listener = [MTLSharedEventListener new];
    dispatch_semaphore_t noticed = dispatch_semaphore_create(0), entered = dispatch_semaphore_create(0),
                         leave = dispatch_semaphore_create(0), inside = dispatch_semaphore_create(0),
                         elsewhere = dispatch_semaphore_create(0);
    __block BOOL early = NO;
    [value notifyListener:listener atValue:1 block:^(id<MTLSharedEvent> source, uint64_t v) {
        dispatch_semaphore_signal(noticed);
    }];
    id<MTLCommandBuffer> first = [a commandBuffer], second = [a commandBuffer], other = [b commandBuffer];
    NSMutableArray *order = [NSMutableArray new];
    fill(first, data, 1);
    [first encodeSignalEvent:value value:1];
    [first addCompletedHandler:^(id<MTLCommandBuffer> command) {
        dispatch_semaphore_signal(entered);
        // Like a handler that waits for the next frame of its own queue,
        // and then like one that waits for a drawable.
        early = [value waitUntilSignaledValue:2 timeoutMS:5000];
        dispatch_semaphore_signal(inside);
        assert(signalled(leave));
        @synchronized(order) { [order addObject:@1]; }
    }];
    fill(second, data, 2);
    [second encodeSignalEvent:value value:2];
    [second addCompletedHandler:^(id<MTLCommandBuffer> command) {
        @synchronized(order) { [order addObject:@2]; }
    }];
    fill(other, data, 3);
    [other addCompletedHandler:^(id<MTLCommandBuffer> command) {
        // Waiting from another queue's handler must not deadlock.
        dispatch_semaphore_signal(elsewhere);
        [second waitUntilCompleted];
        @synchronized(order) { [order addObject:@3]; }
    }];
    uint64_t serial = serials;
    [first commit];
    [second commit];
    assert(workPosted(serial + 2)); // queues post independently: fix the order
    [other commit];
    assert(workPosted(serial + 3));
    usleep(20000);
    assert(value.signaledValue == 0 && first.status == MTLCommandBufferStatusScheduled);
    assert(dispatch_semaphore_wait(noticed, DISPATCH_TIME_NOW));
    completeNext(NULL);
    assert(signalled(noticed) && signalled(entered));
    completeNext(NULL);
    assert(signalled(inside) && early); // shared values pass a blocked handler
    completeNext(NULL);
    assert(signalled(elsewhere));       // and another queue is not held up
    assert(second.status == MTLCommandBufferStatusScheduled);
    dispatch_semaphore_signal(leave);
    [second waitUntilCompleted];
    [other waitUntilCompleted];
    assert([order isEqualToArray:(@[ @1, @2, @3 ])]);

    // Three frames in flight, resources pinned until their completion.
    id<MTLCommandBuffer> frames[3];
    uint64_t handles[3];
    NSMutableArray *finished = [NSMutableArray new];
    serial = serials;
    for (unsigned i = 0; i < 3; ++i) {
        @autoreleasepool {
            id<MTLBuffer> scratch = [d newBufferWithLength:64 options:MTLResourceStorageModePrivate];
            handles[i] = ((RNVBufferHandle *)scratch).handle;
            frames[i] = [a commandBuffer];
            fill(frames[i], scratch, (uint8_t)i);
            [frames[i] addCompletedHandler:^(id<MTLCommandBuffer> command) {
                @synchronized(finished) { [finished addObject:@(i)]; }
            }];
            [frames[i] commit];
        }
    }
    assert(workPosted(serial + 3));
    dispatch_group_t waiters = dispatch_group_create();
    for (unsigned i = 0; i < 12; ++i) {
        id<MTLCommandBuffer> frame = frames[i % 3];
        dispatch_group_async(waiters, dispatch_get_global_queue(0, 0), ^{
            [frame waitUntilCompleted];
            assert(frame.status == MTLCommandBufferStatusCompleted);
        });
    }
    for (unsigned i = 0; i < 3; ++i) {
        usleep(20000);
        assert(frames[i].status == MTLCommandBufferStatusScheduled);
        for (unsigned j = i; j < 3; ++j) {
            [handleLock lock];
            assert(![releasedHandles containsObject:@(handles[j])]);
            [handleLock unlock];
        }
        completeNext(NULL);
        [frames[i] waitUntilCompleted]; // from the main thread
        assert(fabs((frames[i].GPUEndTime - frames[i].GPUStartTime) - .001) < 1e-8);
    }
    assert(!dispatch_group_wait(waiters, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    assert([finished isEqualToArray:(@[ @0, @1, @2 ])]);
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t handle = handles[i];
        frames[i] = nil;
        assert(within(5, ^BOOL {
            [handleLock lock];
            BOOL released = [releasedHandles containsObject:@(handle)];
            [handleLock unlock];
            return released;
        }));
    }
    hold = false;
    puts("Async completions: queue order, blocked handlers, shared values, 3 frames in flight and waiters passed.");
}

static void sharedBufferTests(id<MTLDevice> d, id<MTLCommandQueue> q) {
    hold = true;
    uint8_t seed[64];
    memset(seed, 0x37, sizeof seed);
    writes = reads = 0;
    id<MTLBuffer> direct = [d newBufferWithBytes:seed length:sizeof seed options:MTLResourceStorageModeShared];
    id<MTLBuffer> managed = [d newBufferWithLength:4096 options:MTLResourceStorageModeManaged];
    uint8_t *mapped = direct.contents;
    assert(mapped && mapped == RNMBufferContents(((RNVBufferHandle *)direct).handle) && !memcmp(mapped, seed, 64));
    [managed didModifyRange:NSMakeRange(0, 16)];
    assert(direct.gpuAddress || !direct.gpuAddress); // exported either way
    MTLTextureDescriptor *linear = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:4
                                                                                     height:4
                                                                                  mipmapped:NO];
    linear.storageMode = MTLStorageModeShared;
    id<MTLTexture> view = [direct newTextureWithDescriptor:linear offset:0 bytesPerRow:16];
    uint32_t pixels[4] = {1, 2, 3, 4}, back[4] = {0};
    [view replaceRegion:MTLRegionMake2D(1, 1, 2, 2) mipmapLevel:0 withBytes:pixels bytesPerRow:8];
    [view getBytes:back bytesPerRow:8 fromRegion:MTLRegionMake2D(1, 1, 2, 2) mipmapLevel:0];
    assert(!memcmp(pixels, back, sizeof back) && !memcmp(mapped + 16 + 4, pixels, 8) &&
           !memcmp(mapped + 32 + 4, pixels + 2, 8) && mapped[0] == 0x37);
    id<MTLCommandBuffer> command = [q commandBuffer];
    id<MTLComputeCommandEncoder> compute = [command computeCommandEncoder];
    [compute useResource:direct usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    [compute useResource:managed usage:MTLResourceUsageWrite];
    [compute endEncoding];
    uint64_t serial = serials;
    [command commit];
    assert(workPosted(serial + 1));
    completeNext(NULL);
    [command waitUntilCompleted];
    assert(!command.error && !writes && !reads && direct.contents == mapped);

    // The application's own memory keeps the old bookkeeping next to it.
    void *memory = NULL;
    assert(!posix_memalign(&memory, getpagesize(), getpagesize()));
    memset(memory, 0, getpagesize());
    id<MTLBuffer> own = [d newBufferWithBytesNoCopy:memory
                                             length:getpagesize()
                                            options:MTLResourceStorageModeShared
                                        deallocator:nil];
    assert(own.contents == memory && !isShared(((RNVBufferHandle *)own).handle));
    ((uint8_t *)memory)[8] = 9;
    id<MTLSharedEvent> go = [d newSharedEvent];
    id<MTLCommandBuffer> writer = [q commandBuffer], reader = [[d newCommandQueue] commandBuffer];
    [reader encodeWaitForEvent:go value:1];
    compute = [writer computeCommandEncoder];
    [compute useResource:own usage:MTLResourceUsageWrite];
    [compute useResource:direct usage:MTLResourceUsageWrite];
    [compute endEncoding];
    compute = [reader computeCommandEncoder];
    [compute useResource:own usage:MTLResourceUsageRead];
    [compute endEncoding];
    serial = serials;
    writes = reads = 0;
    [writer commit];
    [reader commit];
    assert(workPosted(serial + 1));
    ((uint8_t *)memory)[9] = 7; // before the signal: the reader has to see it
    go.signaledValue = 1;
    usleep(20000);
    // Its bytes are not scanned before the earlier GPU write was read back.
    assert(writes == 1 && !reads && serials == serial + 1);
    completeNext(NULL);
    assert(workPosted(serial + 2) && reads == 1);
    completeNext(NULL);
    [writer waitUntilCompleted];
    [reader waitUntilCompleted];
    assert(!writer.error && !reader.error && reads == 1 && writes == 2);
    hold = false;
    own = nil;
    free(memory);
    puts("Async shared buffers: no upload or readback; linear copies and the mixed old path passed.");
}

// ---- Packet presentation --------------------------------------------------
@interface PacketDrawable : NSObject <RNMHostedDrawable>
@property(strong) id<MTLTexture> texture;
@property(strong) dispatch_semaphore_t presented;
@property NSUInteger prepared, failures;
@property double seconds;
@property uint8_t byte;
@end
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
@implementation PacketDrawable
- (NSString *)rnmPresentMode:(uint32_t)mode time:(CFTimeInterval)time gpuSeconds:(double)duration {
    assert(!"packet route expected");
    return nil;
}
- (NSString *)rnmPreparePacketPresentMode:(uint32_t)mode time:(CFTimeInterval)time {
    self.prepared++;
    return nil;
}
- (void)rnmPresentPacket:(const void *)bytes length:(size_t)length mode:(uint32_t)mode time:(CFTimeInterval)time
              gpuSeconds:(double)duration posted:(uint64_t)postedNS arrived:(uint64_t)arrivedNS {
    assert(length == 16);
    self.byte = *(const uint8_t *)bytes;
    self.seconds = duration;
    dispatch_semaphore_signal(self.presented);
}
- (void)rnmPacketFailed:(NSString *)reason {
    self.failures++;
    dispatch_semaphore_signal(self.presented);
}
@end
#pragma clang diagnostic pop

static void presentationTests(id<MTLDevice> d, id<MTLBuffer> data) {
    hold = pyrowaveRoute = true;
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:64
                                                                                         height:64
                                                                                      mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageRenderTarget;
    id<MTLCommandQueue> q = [d newCommandQueue];
    PacketDrawable *targets[3];
    id<MTLCommandBuffer> frames[3];
    dispatch_semaphore_t blocked = dispatch_semaphore_create(0);
    const uint64_t serial = serials, ticket = tickets;
    for (unsigned i = 0; i < 3; ++i) {
        targets[i] = [PacketDrawable new];
        targets[i].texture = [d newTextureWithDescriptor:descriptor];
        targets[i].presented = dispatch_semaphore_create(0);
        frames[i] = [q commandBuffer];
        fill(frames[i], data, (uint8_t)i);
        [frames[i] presentDrawable:(id<CAMetalDrawable>)targets[i]];
        dispatch_semaphore_t presented = targets[i].presented;
        // A handler stuck until its own frame reaches the host.
        if (!i) [frames[i] addCompletedHandler:^(id<MTLCommandBuffer> command) {
            assert(signalled(presented));
            dispatch_semaphore_signal(presented);
            dispatch_semaphore_signal(blocked);
        }];
        [frames[i] commit];
    }
    assert(workPosted(serial + 3));
    assert(within(5, ^BOOL { return ticketCount() == ticket + 3; }));
    assert(targets[2].prepared == 1);
    // The first packet overtakes its completion, the others follow theirs.
    deliverPacket(NULL);
    assert(dispatch_semaphore_wait(targets[0].presented, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC)));
    completeNext(NULL);
    assert(signalled(blocked));
    completeNext(NULL);
    completeNext(NULL);
    deliverPacket(NULL);
    deliverPacket(NULL);
    for (unsigned i = 0; i < 3; ++i) {
        assert(signalled(targets[i].presented));
        [frames[i] waitUntilCompleted];
        assert(!frames[i].error && targets[i].byte == ticket + 1 + i && !targets[i].failures);
        assert(fabs(targets[i].seconds - .001) < 1e-9);
    }
    PacketDrawable *failing = [PacketDrawable new];
    failing.texture = targets[0].texture;
    failing.presented = dispatch_semaphore_create(0);
    id<MTLCommandBuffer> frame = [q commandBuffer];
    fill(frame, data, 9);
    [frame presentDrawable:(id<CAMetalDrawable>)failing];
    const uint64_t before = serials;
    [frame commit];
    assert(workPosted(before + 1));
    completeNext(NULL);
    [frame waitUntilCompleted];
    deliverPacket("test encode failure");
    assert(signalled(failing.presented) && failing.failures == 1);
    hold = pyrowaveRoute = false;
    puts("Async presentation: ticket order, GPU time at delivery and a handler blocked on the frame passed.");
}

static double processSeconds(clockid_t clock) {
    struct timespec now;
    assert(!clock_gettime(clock, &now));
    return now.tv_sec + now.tv_nsec / 1e9;
}
static int compareSeconds(const void *a, const void *b) {
    return (*(const double *)a > *(const double *)b) - (*(const double *)a < *(const double *)b);
}
// CPU time of the committing thread, and of the whole process from commit
// until the work has reached the transport.
static void measureCommit(id<MTLCommandQueue> q, const char *name, void (^use)(id<MTLComputeCommandEncoder>)) {
    enum { rounds = 401 };
    static double thread[rounds], whole[rounds];
    hold = true;
    for (unsigned i = 0; i < rounds; ++i) {
        @autoreleasepool {
            id<MTLCommandBuffer> command = [q commandBuffer];
            id<MTLComputeCommandEncoder> compute = [command computeCommandEncoder];
            use(compute);
            [compute endEncoding];
            const uint64_t serial = serials;
            const double t = processSeconds(CLOCK_THREAD_CPUTIME_ID), p = processSeconds(CLOCK_PROCESS_CPUTIME_ID);
            [command commit];
            thread[i] = processSeconds(CLOCK_THREAD_CPUTIME_ID) - t;
            [asyncState lock];
            while (serials == serial) [asyncState wait];
            [asyncState unlock];
            whole[i] = processSeconds(CLOCK_PROCESS_CPUTIME_ID) - p;
            completeNext(NULL);
            [command waitUntilCompleted];
            assert(!command.error);
        }
    }
    hold = false;
    qsort(thread, rounds, sizeof *thread, compareSeconds);
    qsort(whole, rounds, sizeof *whole, compareSeconds);
    printf("commit %s: thread CPU median %.1f us, p99 %.1f us; process CPU to posting median %.1f us, p99 %.1f us\n",
           name, thread[rounds / 2] * 1e6, thread[rounds * 99 / 100] * 1e6, whole[rounds / 2] * 1e6,
           whole[rounds * 99 / 100] * 1e6);
}
static void commitCostTests(id<MTLDevice> d) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    manyHeap = true;
    MTLHeapDescriptor *descriptor = [MTLHeapDescriptor new];
    descriptor.size = 5000 * 4096;
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.type = MTLHeapTypeAutomatic;
    id<MTLHeap> heap = [d newHeapWithDescriptor:descriptor];
    NSMutableArray *members = [NSMutableArray new];
    for (unsigned i = 0; i < 5000; ++i) {
        id<MTLBuffer> buffer = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        assert(buffer && buffer.contents);
        [members addObject:buffer];
    }
    writes = reads = 0;
    measureCommit(q, "heap of 5000 direct buffers", ^(id<MTLComputeCommandEncoder> compute) {
        [compute useHeap:heap];
    });
    // The same while an earlier command buffer keeps the heap's members pinned.
    hold = true;
    id<MTLCommandBuffer> keeper = [[d newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> compute = [keeper computeCommandEncoder];
    [compute useHeap:heap];
    [compute endEncoding];
    const uint64_t serial = serials;
    [keeper commit];
    assert(workPosted(serial + 1));
    [asyncState lock];
    Submission *held = heldWork.firstObject;
    [heldWork removeObjectAtIndex:0];
    [asyncState unlock];
    measureCommit(q, "heap of 5000 direct buffers, heap already in flight",
                  ^(id<MTLComputeCommandEncoder> encoder) { [encoder useHeap:heap]; });
    deliverCompletion(held->number, held->gpu, NULL);
    [keeper waitUntilCompleted];
    NSMutableArray<id<MTLBuffer>> *large = [NSMutableArray new];
    for (unsigned i = 0; i < 10; ++i) {
        id<MTLBuffer> buffer = [d newBufferWithLength:(158u << 20) / 10 options:MTLResourceStorageModeShared];
        assert(buffer.contents);
        [large addObject:buffer];
    }
    measureCommit(q, "ten direct buffers of 158 MiB", ^(id<MTLComputeCommandEncoder> encoder) {
        for (id<MTLBuffer> buffer in large)
            [encoder useResource:buffer usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    });
    assert(!writes && !reads);
    manyHeap = false;
}

// Last: the renderer does not come back.
static void lossTests(id<MTLDevice> d, id<MTLBuffer> data) {
    hold = true;
    id<MTLCommandQueue> a = [d newCommandQueue], b = [d newCommandQueue];
    id<MTLSharedEvent> never = [d newSharedEvent], value = [d newSharedEvent];
    id<MTLCommandBuffer> commands[4] = {[a commandBuffer], [a commandBuffer], [b commandBuffer], [b commandBuffer]};
    dispatch_group_t handlers = dispatch_group_create();
    fill(commands[0], data, 1);
    [commands[0] encodeSignalEvent:value value:1];
    fill(commands[1], data, 2);
    [commands[2] encodeWaitForEvent:never value:1];
    fill(commands[2], data, 3);
    fill(commands[3], data, 4);
    const uint64_t serial = serials;
    for (unsigned i = 0; i < 4; ++i) {
        dispatch_group_enter(handlers);
        [commands[i] addCompletedHandler:^(id<MTLCommandBuffer> command) { dispatch_group_leave(handlers); }];
        [commands[i] commit];
    }
    assert(workPosted(serial + 2));
    loseRenderer();
    assert(!dispatch_group_wait(handlers, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    for (unsigned i = 0; i < 4; ++i) {
        [commands[i] waitUntilScheduled];
        [commands[i] waitUntilCompleted];
        assert(commands[i].status == MTLCommandBufferStatusError && commands[i].error);
    }
    assert(value.signaledValue == 0 && ![value waitUntilSignaledValue:1 timeoutMS:5000]);
    puts("Async renderer loss with parked and in-flight work: every handler and waiter returned.");
}

// ---- Twins -----------------------------------------------------------------
static NSUInteger logMark(void) {
    [twinLogLock lock];
    const NSUInteger count = twinLog.count;
    [twinLogLock unlock];
    return count;
}
static uint64_t handleOf(id<MTLBuffer> buffer) { return ((RNVBufferHandle *)buffer).handle; }
// Twin requests since the mark, posted or not.
static unsigned twinRequests(uint64_t handle, NSUInteger mark, BOOL posted) {
    unsigned count = 0;
    for (NSUInteger i = mark; i < twinLog.count; ++i)
        if ([twinLog[i][0] isEqual:@"twin"] && [twinLog[i][1] unsignedLongLongValue] == handle &&
            [twinLog[i][2] boolValue] == posted) ++count;
    return count;
}
static NSUInteger firstAt(NSString *kind, NSUInteger mark) {
    for (NSUInteger i = mark; i < twinLog.count; ++i)
        if ([twinLog[i][0] isEqual:kind]) return i;
    return NSNotFound;
}
// The records that write this twin since the mark. Returns their number.
static unsigned recordsFor(uint64_t handle, NSUInteger mark, RNMRefreshRecord *last) {
    unsigned count = 0;
    for (NSUInteger i = mark; i < twinLog.count; ++i) {
        if (![twinLog[i][0] isEqual:@"refresh"]) continue;
        NSData *data = twinLog[i][1];
        const RNMRefreshRecord *records = data.bytes;
        for (NSUInteger j = 0; j < data.length / sizeof(*records); ++j) {
            assert(records[j].length && !(records[j].destinationOffset % 4));
            if (records[j].destination != handle) continue;
            if (last) *last = records[j];
            ++count;
        }
    }
    return count;
}
static BOOL whole(id<MTLBuffer> buffer, NSUInteger mark) {
    RNMRefreshRecord r;
    const uint64_t handle = handleOf(buffer);
    return recordsFor(handle, mark, &r) && r.source == handle && r.sourceOffset == 0 && r.destinationOffset == 0 &&
           r.length == buffer.length;
}
static void finish(id<MTLCommandBuffer> command) {
    [command commit];
    [command waitUntilCompleted];
    assert(!command.error);
}
static void compute(id<MTLCommandQueue> q, id<MTLComputePipelineState> kernel, NSArray<id<MTLBuffer>> *buffers) {
    id<MTLCommandBuffer> command = [q commandBuffer];
    id<MTLComputeCommandEncoder> c = [command computeCommandEncoder];
    [c setComputePipelineState:kernel];
    for (NSUInteger i = 0; i < buffers.count; ++i) [c setBuffer:buffers[i] offset:0 atIndex:i];
    [c dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [c endEncoding];
    finish(command);
}
static void twinTests(id<MTLDevice> d) {
    twinStart();
    hold = false;
    reject = false;
    memset(heapRecords, 0, sizeof heapRecords);
    partialID = eventBuffer = heapMapped = 0;
    manyHeap = shareMemory = true;
    id<MTLCommandQueue> q = [d newCommandQueue];
    NSError *error = nil;
    id<MTLLibrary> library = [d newLibraryWithData:dispatch_data_create("MTLB", 4, NULL,
                                                                         DISPATCH_DATA_DESTRUCTOR_DEFAULT)
                                             error:&error];
    id<MTLComputePipelineState> kernel =
        [d newComputePipelineStateWithFunction:[library newFunctionWithName:@"kernel"] error:&error];
    @autoreleasepool {
        const MTLResourceOptions shared = MTLResourceStorageModeShared;
        id<MTLBuffer> a = [d newBufferWithLength:300 options:shared];
        id<MTLBuffer> b = [d newBufferWithLength:1000 options:shared];
        id<MTLBuffer> blit = [d newBufferWithLength:64 options:shared];
        assert(a.contents == twinPool && b.contents == twinPool + TwinSlice);

        // A buffer that is only copied or filled never gets one.
        NSUInteger mark = logMark();
        id<MTLCommandBuffer> command = [q commandBuffer];
        fill(command, blit, 1);
        finish(command);
        assert(!twinRequests(handleOf(blit), mark, YES) && !twinAttached && firstAt(@"refresh", mark) == NSNotFound);

        // Binding asks once, without waiting; moving an offset asks nothing.
        mark = logMark();
        command = [q commandBuffer];
        id<MTLComputeCommandEncoder> c = [command computeCommandEncoder];
        [c setComputePipelineState:kernel];
        [c setBuffer:a offset:0 atIndex:0];
        [c setBufferOffset:16 atIndex:0];
        [c dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [c endEncoding];
        finish(command);
        assert(twinRequests(handleOf(a), mark, YES) == 1 && twinAttached == 1 && twinArena);
        // The whole buffer, ahead of the work, and nothing of its neighbours.
        assert(whole(a, mark) && !recordsFor(handleOf(b), mark, NULL) && !recordsFor(handleOf(blit), mark, NULL));
        assert(firstAt(@"refresh", mark) < firstAt(@"submit", mark));
        compute(q, kernel, @[a]);
        assert(twinRequests(handleOf(a), mark, YES) == 1);

        // An address is asked for at once and then known.
        mark = logMark();
        assert(b.gpuAddress == (handleOf(b) << 24) + 0x800000 && b.gpuAddress == b.gpuAddress);
        assert(twinRequests(handleOf(b), mark, NO) == 1);
        // Also for a buffer that was bound first, which is then covered again.
        assert(a.gpuAddress == (handleOf(a) << 24) + 0x800000 && twinRequests(handleOf(a), mark, NO) == 1);
        compute(q, kernel, @[]);
        assert(whole(a, mark) && whole(b, mark));
        puts("Twins: on first use, once, whole at first; blit only buffers stay as they are.");

        // Every other route.
        id<MTLBuffer> vertex = [d newBufferWithLength:64 options:shared];
        id<MTLBuffer> fragment = [d newBufferWithLength:64 options:shared];
        id<MTLBuffer> index = [d newBufferWithLength:64 options:shared];
        id<MTLBuffer> indirect = [d newBufferWithLength:64 options:shared];
        id<MTLBuffer> indirectIndex = [d newBufferWithLength:64 options:shared];
        id<MTLBuffer> dispatched = [d newBufferWithLength:64 options:shared];
        id<MTLBuffer> used = [d newBufferWithLength:64 options:shared];
        id<MTLBuffer> many[2] = {[d newBufferWithLength:64 options:shared], [d newBufferWithLength:64 options:shared]};
        id<MTLBuffer> strided = [d newBufferWithLength:64 options:shared];
        id<MTLBuffer> array[2] = {[d newBufferWithLength:64 options:shared], [d newBufferWithLength:64 options:shared]};
        MTLHeapDescriptor *heapDescriptor = [MTLHeapDescriptor new];
        heapDescriptor.size = 16 * 4096;
        heapDescriptor.storageMode = MTLStorageModeShared;
        heapDescriptor.type = MTLHeapTypeAutomatic;
        id<MTLHeap> heap = [d newHeapWithDescriptor:heapDescriptor];
        id<MTLBuffer> member = [heap newBufferWithLength:4096 options:shared];
        MTLTextureDescriptor *targetDescriptor =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                              width:64 height:64 mipmapped:NO];
        targetDescriptor.usage = MTLTextureUsageRenderTarget;
        targetDescriptor.storageMode = MTLStorageModePrivate;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = [d newTextureWithDescriptor:targetDescriptor];
        targetDescriptor.pixelFormat = MTLPixelFormatDepth32Float;
        pass.depthAttachment.texture = [d newTextureWithDescriptor:targetDescriptor];
        mark = logMark();
        command = [q commandBuffer];
        id<MTLRenderCommandEncoder> e = [command renderCommandEncoderWithDescriptor:pass];
        [e setVertexBuffer:vertex offset:0 atIndex:0];
        [e setFragmentBuffer:fragment offset:0 atIndex:0];
        const NSUInteger offsets[2] = {0, 4};
        [e setVertexBuffers:array offsets:offsets withRange:NSMakeRange(2, 2)];
        [e setVertexBuffer:strided offset:0 attributeStride:16 atIndex:5];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt32
                     indexBuffer:index indexBufferOffset:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:indirectIndex
               indexBufferOffset:0 indirectBuffer:indirect indirectBufferOffset:0];
        [e useResource:used usage:MTLResourceUsageRead];
        [e useResources:many count:2 usage:MTLResourceUsageRead];
        [e useResource:member usage:MTLResourceUsageRead];
        [e endEncoding];
        c = [command computeCommandEncoder];
        [c setComputePipelineState:kernel];
        [c dispatchThreadgroupsWithIndirectBuffer:dispatched indirectBufferOffset:0
                           threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [c endEncoding];
        finish(command);
        for (id<MTLBuffer> one in @[vertex, fragment, array[0], array[1], strided, index, indirectIndex, indirect,
                                    used, many[0], many[1], member, dispatched])
            assert(twinRequests(handleOf(one), mark, YES) == 1 && whole(one, mark));
        puts("Twins: bindings, arrays, strides, indices, indirect arguments, useResource and heap buffers.");

        // No room in video memory: the address is the master's and nothing is copied.
        id<MTLBuffer> refused = [d newBufferWithLength:64 options:shared];
        twinRefuses = true;
        bufferHandle = handleOf(refused);
        mark = logMark();
        assert(refused.gpuAddress == addressWord && refused.gpuAddress == addressWord);
        assert(twinRequests(handleOf(refused), mark, NO) == 1);
        compute(q, kernel, @[refused]);
        assert(!recordsFor(handleOf(refused), mark, NULL) && !twinRequests(handleOf(refused), mark, YES));
        twinRefuses = false;
        bufferHandle = 0;

        // A tracker's copy of a hot page is the source, cut to the buffer.
        mark = logMark();
        twinScript[0] = (RNTRun){256, 256, twinArena + 512};
        twinScripted = 1;
        compute(q, kernel, @[]);
        RNMRefreshRecord r;
        assert(recordsFor(handleOf(a), mark, &r) == 1 && r.source == twinArenaHandle && r.sourceOffset == 512 &&
               r.destinationOffset == 256 && r.length == 44);
        assert(!recordsFor(handleOf(b), mark, NULL));

        // A wait collects again when it is satisfied: bytes written before the signal.
        id<MTLSharedEvent> gate = [d newSharedEvent];
        command = [q commandBuffer];
        [command encodeWaitForEvent:gate value:1];
        c = [command computeCommandEncoder];
        [c setComputePipelineState:kernel];
        [c setBuffer:a offset:0 atIndex:0];
        [c dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [c endEncoding];
        const unsigned collects = twinCollects;
        mark = logMark();
        [command commit];
        [command waitUntilScheduled];
        assert(twinCollects == collects + 1 && firstAt(@"refresh", mark) == NSNotFound);
        // Released while its records wait in the list: they go with it.
        uint64_t gone;
        @autoreleasepool {
            id<MTLBuffer> victim = [d newBufferWithLength:64 options:shared];
            compute([d newCommandQueue], kernel, @[victim]);
            gone = handleOf(victim);
            // Another queue's commit records it again.
            id<MTLCommandBuffer> other = [[d newCommandQueue] commandBuffer];
            id<MTLSharedEvent> never = [d newSharedEvent];
            [other encodeWaitForEvent:never value:1];
            [other commit];
            [other waitUntilScheduled];
            mark = logMark();
            never.signaledValue = 1;
            [other waitUntilCompleted];
            id<MTLCommandBuffer> held = [[d newCommandQueue] commandBuffer];
            [held encodeWaitForEvent:gate value:2];
            [held commit];
            [held waitUntilScheduled];
            held = nil;
        }
        assert(within(5, ^BOOL {
            [handleLock lock];
            const BOOL released = [releasedHandles containsObject:@(gone)];
            [handleLock unlock];
            return released;
        }));
        mark = logMark();
        gate.signaledValue = 2;
        [command waitUntilCompleted];
        assert(!command.error && recordsFor(handleOf(a), mark, NULL) && !recordsFor(gone, mark, NULL));
        assert(firstAt(@"refresh", mark) < firstAt(@"submit", mark));
        assert(within(5, ^BOOL { return twinReleased > 0; }));
        puts("Twins: hot copies, recapture after a wait, release of a buffer with records, refusal.");

        // Buffers over the same bytes: each has its twin, and one can go.
        mark = logMark();
        @autoreleasepool {
            id<MTLBuffer> first = [d newBufferWithLength:64 options:shared];
            const size_t at = twinUsed - TwinSlice;
            assert((uint8_t *)first.contents == twinPool + at);
            twinUsed = at;
            id<MTLBuffer> second = [d newBufferWithLength:64 options:shared];
            assert(second.contents == first.contents);
            compute(q, kernel, @[first, second]);
            assert(whole(first, mark) && whole(second, mark));
            id<MTLBuffer> survivor = second;
            first = nil;
            second = nil;
            member = survivor;
        }
        mark = logMark();
        compute(q, kernel, @[]);
        assert(within(5, ^BOOL { return twinReleased > 0; }) && whole(member, mark));

        // A present goes behind its records, with or without other work.
        PacketDrawable *target = [PacketDrawable new];
        targetDescriptor.pixelFormat = MTLPixelFormatBGRA8Unorm;
        target.texture = [d newTextureWithDescriptor:targetDescriptor];
        target.presented = dispatch_semaphore_create(0);
        pyrowaveRoute = true;
        mark = logMark();
        command = [q commandBuffer];
        [command presentDrawable:(id<CAMetalDrawable>)target];
        [command commit];
        [command waitUntilCompleted];
        assert(!command.error && within(5, ^BOOL { return firstAt(@"present", mark) != NSNotFound; }));
        assert(firstAt(@"refresh", mark) < firstAt(@"present", mark) && firstAt(@"submit", mark) == NSNotFound);
        deliverPacket(NULL);
        assert(signalled(target.presented));
        pyrowaveRoute = false;
    }
    // The block leaves: its region goes before the mapping does.
    dispatch_sync(readerQueue, ^{ asyncEvents.unshared(asyncContext, TwinPoolShare); });
    assert(twinDetached == 1);
    const NSUInteger mark = logMark();
    compute(q, kernel, @[]);
    assert(firstAt(@"refresh", mark) == NSNotFound);
    twinEnabled = false;
    manyHeap = false;
    puts("Twins: aliased buffers, presentation order and the end of a block passed.");
}

static void asyncTests(id<MTLDevice> d) {
    asyncFailed = false;
    reject = false;
    memset(heapRecords, 0, sizeof heapRecords);
    partialID = eventBuffer = heapMapped = 0;
    recordedGPUInterval = 0;
    id<MTLCommandQueue> q = [d newCommandQueue];
    NSError *error = nil;
    id<MTLLibrary> library = [d newLibraryWithData:dispatch_data_create("MTLB", 4, NULL,
                                                                         DISPATCH_DATA_DESTRUCTOR_DEFAULT)
                                             error:&error];
    id<MTLComputePipelineState> pipeline =
        [d newComputePipelineStateWithFunction:[library newFunctionWithName:@"kernel"] error:&error];
    shareMemory = true;
    id<MTLBuffer> data = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
    mergingTests(d, pipeline, data);
    eventChainTests(d, data);
    completionTests(d, data);
    sharedBufferTests(d, q);
    presentationTests(d, data);
    commitCostTests(d);

    // An error event fails its command buffer; later work is refused.
    hold = true;
    id<MTLCommandBuffer> failed = [q commandBuffer], next = [q commandBuffer];
    id<MTLSharedEvent> value = [d newSharedEvent];
    fill(failed, data, 1);
    [failed encodeSignalEvent:value value:1];
    __block unsigned handled = 0;
    [failed addCompletedHandler:^(id<MTLCommandBuffer> command) { handled++; }];
    const uint64_t serial = serials;
    [failed commit];
    assert(workPosted(serial + 1));
    completeNext("test device fault");
    [failed waitUntilCompleted];
    assert(failed.status == MTLCommandBufferStatusError && handled == 1 && value.signaledValue == 0);
    assert([failed.error.localizedDescription containsString:@"test device fault"]);
    fill(next, data, 2);
    [next commit];
    [next waitUntilCompleted];
    assert(next.error && next.status == MTLCommandBufferStatusError);
    asyncFailed = false;
    puts("Async error propagation passed.");
    lossTests(d, data);
}

int main(void) {
    @autoreleasepool {
        handleLock = [NSLock new];
        sharedBuffers = [NSMutableDictionary new];
        bufferLengths = [NSMutableDictionary new];
        releasedHandles = [NSMutableSet new];
        asyncPrepare();
        // The second pass runs the same suite over the asynchronous protocol,
        // with buffers that keep the old bookkeeping, then what only it has.
        asyncMode = getenv("READY_TEST_ASYNC") != NULL;
        id<MTLDevice> d = RNMHostedDevice();
        assert(d && d.isRemovable && !d.hasUnifiedMemory && d.maxBufferLength == (1ULL << 30));
        id<MTLCommandQueue> q = [d newCommandQueue];
        assert(q);
        if (getenv("READY_TEST_BUFFER_PROFILE")) {
            bufferProfileTests(d, q);
            return 0;
        }
        NSError *error = nil;
        assert(d.location == MTLDeviceLocationExternal && !d.supportsRaytracing && !d.supportsDynamicLibraries);
        assert(!d.supports32BitMSAA && !d.supportsShaderBarycentricCoordinates && !d.counterSets.count);
        assert(![d supportsFamily:MTLGPUFamilyApple1] && ![d supportsTextureSampleCount:2]);
        assert(!d.currentAllocatedSize);
        id<MTLLibrary> dynamic = [d newLibraryWithSource:@"localMSL" options:nil error:&error];
        assert(dynamic && !error && sourceRequests == 1);
        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.languageVersion = MTLLanguageVersion3_0;
        opts.fastMathEnabled = NO;
        assert([d newLibraryWithSource:@"localMSL" options:opts error:&error] && !error && sourceRequests == 2);
        opts.preprocessorMacros = @{@"FEATURE" : @1};
        assert(![d newLibraryWithSource:@"localMSL" options:opts error:&error] && error && sourceRequests == 2);
        opts.preprocessorMacros = nil;
        opts.preserveInvariance = YES;
        error = nil;
        assert(![d newLibraryWithSource:@"localMSL" options:opts error:&error] && error && sourceRequests == 2);
        error = nil;
        MTLFunctionDescriptor *func = [MTLFunctionDescriptor new];
        func.name = @"vertex";
        assert([dynamic newFunctionWithDescriptor:func error:&error] && !error);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeRepeat;
        sd.label = @"test";
        id<MTLSamplerState> sampler = [d newSamplerStateWithDescriptor:sd];
        assert(!resourceBits(sampler.gpuResourceID) && resourceQueries == 0);
        assert(sampler && sampler.device == d && [sampler.label isEqualToString:@"test"]);
        dispatch_data_t data = dispatch_data_create("MTLB", 4, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        id<MTLLibrary> lib = [d newLibraryWithData:data error:&error];
        assert(lib && !error && lib.functionNames.count == 3);
        id<MTLFunction> v = [lib newFunctionWithName:@"vertex"];
        id<MTLFunction> f = [lib newFunctionWithName:@"fragment"];
        id<MTLFunction> k = [lib newFunctionWithName:@"kernel"];
        assert(![lib newFunctionWithName:@"missing"]);
        assert(v && f && k);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = v;
        rpd.fragmentFunction = f;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> rps = [d newRenderPipelineStateWithDescriptor:rpd error:&error];
        assert(rps && !error);
        assert(!usedRenderOptions);
        MTLRenderPipelineColorAttachmentDescriptor *attachment = rpd.colorAttachments[0];
        attachment.blendingEnabled = YES;
        attachment.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        attachment.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        attachment.alphaBlendOperation = MTLBlendOperationMax;
        attachment.writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskAlpha;
        MTLVertexDescriptor *layout = [MTLVertexDescriptor new];
        layout.attributes[0].format = MTLVertexFormatFloat2;
        layout.attributes[0].bufferIndex = 3;
        layout.attributes[1].format = MTLVertexFormatFloat2;
        layout.attributes[1].bufferIndex = 3;
        layout.attributes[1].offset = 16;
        layout.layouts[3].stride = 24;
        layout.layouts[3].stepFunction = MTLVertexStepFunctionPerVertex;
        layout.layouts[3].stepRate = 1;
        rpd.vertexDescriptor = layout;
        rps = [d newRenderPipelineStateWithDescriptor:rpd error:&error];
        assert(rps && usedRenderOptions && !error);
        id<MTLComputePipelineState> cps = [d newComputePipelineStateWithFunction:k error:&error];
        assert(cps && !error && cps.threadExecutionWidth == 32);
        MTLTextureDescriptor *color = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                         width:64
                                                                                        height:64
                                                                                     mipmapped:NO];
        color.storageMode = MTLStorageModePrivate;
        color.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> t = [d newTextureWithDescriptor:color];
        color.pixelFormat = MTLPixelFormatDepth32Float;
        id<MTLTexture> z = [d newTextureWithDescriptor:color];
        assert(t && z);
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = t;
        pass.depthAttachment.texture = z;
        MTLDepthStencilDescriptor *depth = [MTLDepthStencilDescriptor new];
        depth.depthWriteEnabled = YES;
        depth.depthCompareFunction = MTLCompareFunctionLess;
        id<MTLDepthStencilState> state = [d newDepthStencilStateWithDescriptor:depth];
        assert(state);
        id<MTLBuffer> b = [d newBufferWithLength:16384 options:MTLResourceStorageModeShared];
        assert(b.storageMode == MTLStorageModeShared && b.length == 16384 && b.contents != NULL);
        assert(d.currentAllocatedSize == 3 * 16384 && b.gpuAddress == 0);
        assert(t.bufferOffset == 0 && t.parentRelativeLevel == 0 && !t.remoteStorageTexture);
        ((uint8_t *)b.contents)[513] = 0xfe;
        id<MTLCommandBuffer> commands = [q commandBuffer];
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
        assert(compute);
        [compute setComputePipelineState:cps];
        [compute setSamplerState:sampler atIndex:0];
        [compute setBuffer:b offset:0 atIndex:0];
        [compute dispatchThreads:MTLSizeMake(4096, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [compute endEncoding];
        id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
        assert(render);
        [render setVertexSamplerState:sampler lodMinClamp:0 lodMaxClamp:1 atIndex:0];
        id<MTLSamplerState> samplers[] = {sampler};
        [render setFragmentSamplerStates:samplers withRange:NSMakeRange(0, 1)];
        [render setBlendColorRed:1 green:.5 blue:0 alpha:0];
        [render setRenderPipelineState:rps];
        [render setDepthStencilState:state];
        [render setTriangleFillMode:MTLTriangleFillModeFill];
        [render setVertexBuffer:b offset:0 atIndex:0];
        [render setFragmentBuffer:b offset:16 atIndex:0];
        float bytes[4] = {1.0, 2.0, 3.0, 4.0};
        [render setFragmentBytes:&bytes length:sizeof(bytes) atIndex:1];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                           indexCount:3
                            indexType:MTLIndexTypeUInt32
                          indexBuffer:b
                    indexBufferOffset:0];
        [render endEncoding];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        assert(blit);
        [blit copyFromTexture:t
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(64, 64, 1)
                            toBuffer:b
                   destinationOffset:0
              destinationBytesPerRow:256
            destinationBytesPerImage:16384];
        [blit endEncoding];
        __block int callbacks = 0;
        [commands addScheduledHandler:^(id<MTLCommandBuffer> cmd) {
            assert(cmd.status == MTLCommandBufferStatusScheduled);
            callbacks++;
        }];
        [commands addCompletedHandler:^(id<MTLCommandBuffer> cmd) {
            assert(cmd.status == MTLCommandBufferStatusCompleted);
            callbacks++;
        }];
        [commands commit];
        [commands waitUntilScheduled];
        [commands waitUntilCompleted];
        assert(seen[RNMSamplerState] == 3 && samplerStages == 7 && samplerCreates == 2 && seen[RNMSetBlendColor] == 1);
        assert(callbacks == 2 && !commands.error && writes == 1 && lastOffset == 513 && lastLength == 1);
        assert(submits == 1 && seen[RNMEndEncoding] == 3 && seen[RNMBuffer] == 3 && seen[RNMDraw] == 1 &&
               seen[RNMDrawIndexed] == 1 && seen[RNMDispatch] == 1 && seen[RNMCopyTextureToBuffer] == 1 &&
               seen[RNMSetDepthState] == 1);
        id<MTLBuffer> src = [d newBufferWithLength:1048576 options:MTLResourceStorageModeShared];
        uint64_t dstHandle = nextID;
        id<MTLBuffer> dst = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
        writes = reads = 0;
        transferred = 0;
        uint8_t *ptr = src.contents;
        assert(ptr && dst.contents && reads == 0);
        ptr[1] = 0x31;
        ptr[1048575] = 0x32;
        void (^dispatch)(void) = ^{
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
            [c setBuffer:src offset:0 atIndex:0];
            [c setBuffer:dst offset:0 atIndex:1];
            [c setComputePipelineState:cps];
            [c dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [c endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.error == nil);
        };
        dispatch();
        assert(writes == 2 && transferred == 2 && reads == 1 && lastRead == dstHandle);
        writes = reads = 0;
        transferred = 0;
        dispatch();
        assert(writes == 0 && transferred == 0 && reads == 1);
        writes = reads = 0;
        transferred = 0;
        for (unsigned i = 0; i < 64; i++)
            ptr[i * 8192 + 11] = 7;
        dispatch();
        assert(writes == 32 && reads == 1 && transferred < 1048576);
        printf("Two distant changes: 2 bytes uploaded, unchanged: 0 bytes, fragmented: %d spans, only output slot "
               "downloaded.\n",
               writes);
        id<MTLCommandBuffer> invalid = [q commandBuffer];
        id<MTLBlitCommandEncoder> invalidCopy = [invalid blitCommandEncoder];
        [invalidCopy copyFromBuffer:src sourceOffset:NSUIntegerMax toBuffer:dst destinationOffset:0 size:4];
        [invalidCopy endEncoding];
        int before = submits;
        [invalid commit];
        [invalid waitUntilCompleted];
        assert(invalid.error && invalid.status == MTLCommandBufferStatusError && submits == before);
        attachmentTests(d, q, lib);
        parallelTests(d, q);
        commandCapacityTests(d, q);
        textureTests(d, q);
        constantTests(d, lib);
        incrementalTests(d);
        argumentTests(d, q, sd, pass);
        heapTests(d, q, pass);
        aliasViewTests(d, q);
        heapFamilyTests(d, q);
        memberLifetimeTests(d);
        heldBytesTests(d, q);
        aliasedTextureTests(d, q);
        reservationReturnTests(d, q);
        heapExtensionTests(d);
        leavingAliasTests(d);
        partialReadbackTests(d, q, pass);
        ringWriteTests(d);
        mappedUploadTests(d, q, cps);
        parallelCaptureTests(d, q);
        assert(batches > 0);
        eventTests(d);
        if (!asyncMode) deferredSubmissionTests(d);
        fenceTests(d, q, pass);
        indirectDrawTests(d, q, cps, rps, pass);
        barrierTests(d, q, cps, pass);
        shaderWriteTests(d, q, lib, rpd, pass);
        exportEpochTests(d, sd);
        repeatedStateTests(d, q, pass);
        FailedDrawable *failureTarget = [FailedDrawable new];
        failureTarget.texture = t;
        id<MTLCommandBuffer> refused = [q commandBuffer];
        [refused presentDrawable:failureTarget];
        [refused commit];
        [refused waitUntilCompleted];
        assert(refused.error && failureTarget.attempts == 1 && !failureTarget.failures);
        reject = true;
        id<MTLCommandBuffer> bad = [q commandBuffer];
        [[bad computeCommandEncoder] endEncoding];
        [bad presentDrawable:failureTarget];
        [bad commit];
        [bad waitUntilCompleted];
        assert(bad.error && bad.status == MTLCommandBufferStatusError);
        assert(failureTarget.attempts == 1 && failureTarget.failures == 1);
        printf("Command recording, callbacks, changed range, transport error checks passed. No GPU work.\n");
        reject = false;
        if (asyncMode) {
            twinTests(d);
            asyncTests(d);
            return 0;
        }
        fflush(stdout);
        return runAsynchronousPass();
    }
}
